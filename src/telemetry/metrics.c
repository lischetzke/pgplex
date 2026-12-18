/* pgplex metrics: striped aggregation on the hot path, line protocol reports, sender thread.
 * SPDX-License-Identifier: LGPL-3.0-only */
#include "telemetry/metrics.h"
#include "telemetry/metrics_internal.h"
#include "common/config.h"
#include "common/log.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define NSHARD 16
#define SHARD_CAP 128
#define MERGE_CAP 1024
#define PENDING_MAX 30            /* intervals kept while InfluxDB is unreachable */
#define RLX memory_order_relaxed

/* ---- registry ---- */

typedef struct { char db[12], verb[12], route[8], state[8]; } key;   /* zero padded: compared with memcmp */
typedef struct {
    key k;                        /* k.db[0] == 0: free slot */
    uint64_t count, errors, rows, us_sum, us_min, us_max;
    uint32_t hist[PGX_HBUCKETS];
} agg;

static struct shard { pthread_mutex_t mu; agg t[SHARD_CAP]; } shards[NSHARD];

enum { NDB = 3, NCONN = 4 };
static const char *const db_names[NDB] = {"library", "blobs", "other"};
static const char *const conn_kinds[NCONN] = {"connect", "connect_fail", "reconnect", "close"};
static struct dbstat {
    _Atomic uint64_t tr_ok, tr_fail, tr_us_sum, tr_us_max, retyped, conn[NCONN];
    _Atomic uint64_t lk_waits, lk_busy, lk_us_sum, lk_us_max, blob_sent, blob_recv;
} dbs[NDB];
static _Atomic int64_t g_conns, g_txns;
static _Atomic uint64_t n_overflow, n_sent, n_failed, n_dropped;

enum { ST_UNINIT, ST_OFF, ST_ON, ST_NOTHREAD };    /* ST_NOTHREAD: enabled, sender not running in this pid */
static _Atomic int state;

/* ---- sender state (smu) ---- */
static pthread_mutex_t start_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t smu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t rmu = PTHREAD_MUTEX_INITIALIZER;   /* report building (merge tables) */
static pthread_cond_t scv, sdone;
static pgx_influx_cfg scfg;
static unsigned cfg_gen;
static uint64_t flush_req, flush_done;
static pthread_once_t once = PTHREAD_ONCE_INIT;
static char host_name[128] = "-", proc_name[64] = "?";

static uint64_t now_ns(clockid_t clk)
{
    struct timespec ts;
    clock_gettime(clk, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static void key_make(key *k, const char *db, const char *verb, const char *route, const char *state_)
{
    memset(k, 0, sizeof *k);
    if (db) strncpy(k->db, db, sizeof k->db - 1);
    if (verb) strncpy(k->verb, verb, sizeof k->verb - 1);
    if (route) strncpy(k->route, route, sizeof k->route - 1);
    if (state_) strncpy(k->state, state_, sizeof k->state - 1);
    if (!k->db[0]) k->db[0] = '-';
}

/* Finds or claims the slot for k; NULL when the table is full. */
static agg *slot(agg *t, unsigned cap, const key *k)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < sizeof *k; i++) h = (h ^ (unsigned char)((const char *)k)[i]) * 16777619u;
    for (unsigned i = 0; i < cap; i++) {
        agg *a = &t[(h + i) % cap];
        if (!a->k.db[0]) { a->k = *k; return a; }
        if (!memcmp(&a->k, k, sizeof *k)) return a;
    }
    return NULL;
}

static void agg_merge(agg *d, const agg *s)
{
    if (!s->count) return;
    if (!d->count || s->us_min < d->us_min) d->us_min = s->us_min;
    if (s->us_max > d->us_max) d->us_max = s->us_max;
    d->count += s->count;
    d->errors += s->errors;
    d->rows += s->rows;
    d->us_sum += s->us_sum;
    for (int i = 0; i < PGX_HBUCKETS; i++) d->hist[i] += s->hist[i];
}

static void amax(_Atomic uint64_t *m, uint64_t v)
{
    uint64_t c = atomic_load_explicit(m, RLX);
    while (v > c && !atomic_compare_exchange_weak_explicit(m, &c, v, RLX, RLX)) {}
}

static int dbi(const char *db)
{
    if (db && !strcmp(db, "library")) return 0;
    if (db && !strcmp(db, "blobs")) return 1;
    return 2;
}

/* ---- lifecycle ---- */

static void atfork_prepare(void)
{
    pthread_mutex_lock(&start_mu);
    pthread_mutex_lock(&smu);
    pthread_mutex_lock(&rmu);
    for (int i = 0; i < NSHARD; i++) pthread_mutex_lock(&shards[i].mu);
}

static void atfork_parent(void)
{
    for (int i = 0; i < NSHARD; i++) pthread_mutex_unlock(&shards[i].mu);
    pthread_mutex_unlock(&rmu);
    pthread_mutex_unlock(&smu);
    pthread_mutex_unlock(&start_mu);
}

static void init_conds(void)
{
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&scv, &ca);
    pthread_cond_init(&sdone, &ca);
    pthread_condattr_destroy(&ca);
}

static int pend_n;

static void atfork_child(void)
{
    atfork_parent();
    /* The parent reports what was recorded before the fork; the child starts empty and
     * restarts its own sender lazily. */
    for (int i = 0; i < NSHARD; i++) memset(shards[i].t, 0, sizeof shards[i].t);
    memset(dbs, 0, sizeof dbs);
    atomic_store(&n_overflow, 0);
    atomic_store(&n_sent, 0);
    atomic_store(&n_failed, 0);
    atomic_store(&n_dropped, 0);
    init_conds();
    flush_req = flush_done = 0;
    /* Now, not when the sender restarts: by then the child may have reused the socket's fd number. */
    pgx_influx_reset(1);
    /* shortcut: the parent's pending bodies leak in the child (the sender may have been inside pend_pop), rare (fork without exec) */
    pend_n = 0;
    int on = ST_ON;
    atomic_compare_exchange_strong(&state, &on, ST_NOTHREAD);
}

static void flush_at_exit(void) { pgx_metrics_flush(2000); }

static void read_identity(void)
{
    gethostname(host_name, sizeof host_name - 1);
    int fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    char buf[512];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return;
    buf[n] = 0;
    const char *base = strrchr(buf, '/');
    snprintf(proc_name, sizeof proc_name, "%s", base ? base + 1 : buf);
}

static void do_once(void)
{
    for (int i = 0; i < NSHARD; i++) pthread_mutex_init(&shards[i].mu, NULL);
    init_conds();
    read_identity();
    pthread_atfork(atfork_prepare, atfork_parent, atfork_child);
    atexit(flush_at_exit);
}

static int cfg_copy(char *dst, size_t n, const char *src)
{
    return snprintf(dst, n, "%s", src ? src : "") < (int)n;
}

static void *sender_main(void *arg);

/* Slow path of every metric call: decides once whether metrics are on, (re)starts the sender. */
static int ensure_started(void)
{
    pthread_once(&once, do_once);
    const char *err = NULL;
    int rc = 0;
    pthread_mutex_lock(&start_mu);
    int s = atomic_load(&state);
    if (s == ST_UNINIT) {
        const pgplex_config *c = pgplex_cfg();
        s = ST_OFF;
        if (c->influx_url && *c->influx_url) {
            pthread_mutex_lock(&smu);
            int ok = cfg_copy(scfg.url, sizeof scfg.url, c->influx_url) &&
                     cfg_copy(scfg.org, sizeof scfg.org, c->influx_org) &&
                     cfg_copy(scfg.bucket, sizeof scfg.bucket, c->influx_bucket) &&
                     cfg_copy(scfg.token, sizeof scfg.token, c->influx_token) &&
                     cfg_copy(scfg.ca, sizeof scfg.ca, c->influx_ca);
            scfg.interval_s = c->influx_interval > 0 ? c->influx_interval : 10;
            cfg_gen++;
            pthread_mutex_unlock(&smu);
            if (ok) s = ST_NOTHREAD;
            else err = "PGPLEX_INFLUX_* value too long, metrics disabled";
        }
    }
    if (s == ST_NOTHREAD) {
        pthread_t t;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&at, 256 * 1024);
        if ((rc = pthread_create(&t, &at, sender_main, NULL)) == 0) s = ST_ON;
        else {
            err = "cannot start the metrics thread";
            s = ST_OFF;
        }
        pthread_attr_destroy(&at);
    }
    atomic_store(&state, s);
    pthread_mutex_unlock(&start_mu);
    /* logged outside start_mu: the logger's fork handler may run before ours and hold its lock */
    if (err) PGLOG(PGL_ERROR, "metrics", "%s%s%s", err, rc ? ": " : "", rc ? strerror(rc) : "");
    return s == ST_ON;
}

static inline int active(void)
{
    int s = atomic_load_explicit(&state, memory_order_acquire);
    if (s == ST_ON) return 1;
    if (s == ST_OFF) return 0;
    return ensure_started();
}

void pgx_metrics_start(void) { (void)active(); }

/* ---- hot path ---- */

static struct shard *my_shard(void)
{
    uint64_t x = (uint64_t)(uintptr_t)pthread_self() * 0x9E3779B97F4A7C15ull;
    return &shards[x >> 60];      /* top 4 bits: NSHARD == 16 */
}

void pgx_metric_stmt(const char *db, const char *verb, const char *route, uint64_t us, int64_t rows,
                     const char *sqlstate)
{
    if (!active()) return;
    key k;
    key_make(&k, db, verb, route, sqlstate);
    unsigned b = us ? 64 - (unsigned)__builtin_clzll(us) : 0;
    if (b >= PGX_HBUCKETS) b = PGX_HBUCKETS - 1;
    struct shard *s = my_shard();
    pthread_mutex_lock(&s->mu);
    agg *a = slot(s->t, SHARD_CAP, &k);
    if (a) {
        if (!a->count || us < a->us_min) a->us_min = us;
        if (us > a->us_max) a->us_max = us;
        a->count++;
        a->errors += sqlstate != NULL;
        a->rows += rows > 0 ? (uint64_t)rows : 0;
        a->us_sum += us;
        a->hist[b]++;
    }
    pthread_mutex_unlock(&s->mu);
    if (!a) atomic_fetch_add_explicit(&n_overflow, 1, RLX);
}

void pgx_metric_translate(const char *db, int ok, uint64_t us)
{
    if (!active()) return;
    struct dbstat *d = &dbs[dbi(db)];
    atomic_fetch_add_explicit(ok ? &d->tr_ok : &d->tr_fail, 1, RLX);
    atomic_fetch_add_explicit(&d->tr_us_sum, us, RLX);
    amax(&d->tr_us_max, us);
}

void pgx_metric_retyped(const char *db)
{
    if (active()) atomic_fetch_add_explicit(&dbs[dbi(db)].retyped, 1, RLX);
}

void pgx_metric_conn(const char *db, const char *kind)
{
    if (!active() || !kind) return;
    for (int i = 0; i < NCONN; i++)
        if (!strcmp(kind, conn_kinds[i])) atomic_fetch_add_explicit(&dbs[dbi(db)].conn[i], 1, RLX);
}

void pgx_metric_lock_wait(const char *db, uint64_t us, int busy)
{
    if (!active()) return;
    struct dbstat *d = &dbs[dbi(db)];
    atomic_fetch_add_explicit(&d->lk_waits, 1, RLX);
    if (busy) atomic_fetch_add_explicit(&d->lk_busy, 1, RLX);
    atomic_fetch_add_explicit(&d->lk_us_sum, us, RLX);
    amax(&d->lk_us_max, us);
}

void pgx_metric_blob_bytes(const char *db, int64_t sent, int64_t received)
{
    if (!active()) return;
    struct dbstat *d = &dbs[dbi(db)];
    if (sent > 0) atomic_fetch_add_explicit(&d->blob_sent, (uint64_t)sent, RLX);
    if (received > 0) atomic_fetch_add_explicit(&d->blob_recv, (uint64_t)received, RLX);
}

void pgx_metric_gauge_conns(int delta) { if (active()) atomic_fetch_add_explicit(&g_conns, delta, RLX); }
void pgx_metric_gauge_txns(int delta) { if (active()) atomic_fetch_add_explicit(&g_txns, delta, RLX); }

/* ---- report ---- */

uint64_t pgx_hist_pct(const uint32_t *h, uint64_t count, uint64_t min, uint64_t max, double p)
{
    if (!count) return 0;
    double want = p * (double)count;
    uint64_t rank = (uint64_t)want;
    if ((double)rank < want) rank++;
    if (rank < 1) rank = 1;
    uint64_t cum = 0, v = max;
    for (int b = 0; b < PGX_HBUCKETS; b++) {
        if (cum + h[b] < rank) { cum += h[b]; continue; }
        uint64_t lo = b ? 1ull << (b - 1) : 0, hi = b == PGX_HBUCKETS - 1 ? max : b ? (1ull << b) - 1 : 0;
        if (hi < lo) hi = lo;
        v = lo + (uint64_t)((double)(hi - lo) * (double)(rank - cum) / (double)h[b]);
        break;
    }
    return v < min ? min : v > max ? max : v;
}

void pgx_lp_escape(jbuf *b, const char *s)
{
    for (; *s; s++) {
        if (*s == ',' || *s == '=' || *s == ' ' || *s == '\\') jb_putc(b, '\\');
        jb_putc(b, (unsigned char)*s < 0x20 || *s == 0x7f ? '_' : *s);
    }
}

static void lp_tag(jbuf *b, const char *k, const char *v)
{
    if (!v || !*v) return;     /* line protocol has no empty tag values */
    jb_putc(b, ',');
    jb_puts(b, k);
    jb_putc(b, '=');
    pgx_lp_escape(b, v);
}

/* Tag keys are written in sorted order (db < host < proc < route < sqlstate < verb), as InfluxDB prefers. */
static void lp_head(jbuf *b, const char *meas, const char *db)
{
    jb_puts(b, meas);
    lp_tag(b, "db", db);
    lp_tag(b, "host", host_name);
    lp_tag(b, "proc", proc_name);
}

static void lp_field(jbuf *b, int *n, const char *k, int64_t v)
{
    jb_printf(b, "%c%s=%" PRId64 "i", (*n)++ ? ',' : ' ', k, v);
}

static void lp_end(jbuf *b, uint64_t ts) { jb_printf(b, " %" PRIu64 "\n", ts); }

#define TAKE(x) ((int64_t)atomic_exchange_explicit(&(x), 0, RLX))

void pgx_metrics_build(jbuf *out, uint64_t ts)
{
    static agg tmp[SHARD_CAP], by_stmt[MERGE_CAP], by_err[MERGE_CAP];
    static uint64_t log_w, log_d;
    pthread_mutex_lock(&rmu);
    memset(by_stmt, 0, sizeof by_stmt);
    memset(by_err, 0, sizeof by_err);
    for (int i = 0; i < NSHARD; i++) {
        pthread_mutex_lock(&shards[i].mu);
        memcpy(tmp, shards[i].t, sizeof tmp);
        memset(shards[i].t, 0, sizeof shards[i].t);
        pthread_mutex_unlock(&shards[i].mu);
        for (int j = 0; j < SHARD_CAP; j++) {
            agg *e = &tmp[j];
            if (!e->k.db[0]) continue;
            key k = e->k;
            memset(k.state, 0, sizeof k.state);
            agg *a = slot(by_stmt, MERGE_CAP, &k);
            if (a) agg_merge(a, e);
            else atomic_fetch_add_explicit(&n_overflow, e->count, RLX);
            if (!e->k.state[0]) continue;
            memset(&k, 0, sizeof k);
            memcpy(k.db, e->k.db, sizeof k.db);
            memcpy(k.state, e->k.state, sizeof k.state);
            if ((a = slot(by_err, MERGE_CAP, &k))) a->count += e->count;
        }
    }
    for (int i = 0; i < MERGE_CAP; i++) {
        agg *a = &by_stmt[i];
        if (!a->count) continue;
        int n = 0;
        lp_head(out, "pgplex_stmt", a->k.db);
        lp_tag(out, "route", a->k.route);
        lp_tag(out, "verb", a->k.verb);
        lp_field(out, &n, "count", (int64_t)a->count);
        lp_field(out, &n, "errors", (int64_t)a->errors);
        lp_field(out, &n, "rows", (int64_t)a->rows);
        lp_field(out, &n, "us_sum", (int64_t)a->us_sum);
        lp_field(out, &n, "us_max", (int64_t)a->us_max);
        lp_field(out, &n, "us_p50", (int64_t)pgx_hist_pct(a->hist, a->count, a->us_min, a->us_max, 0.50));
        lp_field(out, &n, "us_p95", (int64_t)pgx_hist_pct(a->hist, a->count, a->us_min, a->us_max, 0.95));
        lp_field(out, &n, "us_p99", (int64_t)pgx_hist_pct(a->hist, a->count, a->us_min, a->us_max, 0.99));
        lp_end(out, ts);
    }
    for (int i = 0; i < MERGE_CAP; i++) {
        agg *a = &by_err[i];
        if (!a->count) continue;
        int n = 0;
        lp_head(out, "pgplex_errors", a->k.db);
        lp_tag(out, "sqlstate", a->k.state);
        lp_field(out, &n, "count", (int64_t)a->count);
        lp_end(out, ts);
    }
    for (int i = 0; i < NDB; i++) {
        struct dbstat *d = &dbs[i];
        int64_t ok = TAKE(d->tr_ok), fail = TAKE(d->tr_fail), rt = TAKE(d->retyped);
        int64_t sum = TAKE(d->tr_us_sum), max = TAKE(d->tr_us_max);
        int n = 0;
        if (ok || fail || rt) {
            lp_head(out, "pgplex_translate", db_names[i]);
            lp_field(out, &n, "ok", ok);
            lp_field(out, &n, "failed", fail);
            lp_field(out, &n, "retyped", rt);
            lp_field(out, &n, "us_sum", sum);
            lp_field(out, &n, "us_max", max);
            lp_end(out, ts);
        }
        int64_t c[NCONN], any = 0;
        for (int j = 0; j < NCONN; j++) any |= c[j] = TAKE(d->conn[j]);
        if (any) {
            lp_head(out, "pgplex_conn", db_names[i]);
            n = 0;
            for (int j = 0; j < NCONN; j++) lp_field(out, &n, conn_kinds[j], c[j]);
            lp_end(out, ts);
        }
        int64_t w = TAKE(d->lk_waits), busy = TAKE(d->lk_busy);
        sum = TAKE(d->lk_us_sum), max = TAKE(d->lk_us_max);
        if (w) {
            lp_head(out, "pgplex_lock", db_names[i]);
            n = 0;
            lp_field(out, &n, "waits", w);
            lp_field(out, &n, "busy", busy);
            lp_field(out, &n, "us_sum", sum);
            lp_field(out, &n, "us_max", max);
            lp_end(out, ts);
        }
        int64_t bs = TAKE(d->blob_sent), br = TAKE(d->blob_recv);
        if (bs || br) {
            lp_head(out, "pgplex_blob", db_names[i]);
            n = 0;
            lp_field(out, &n, "sent", bs);
            lp_field(out, &n, "received", br);
            lp_end(out, ts);
        }
    }
    int n = 0;
    lp_head(out, "pgplex_gauges", NULL);
    lp_field(out, &n, "conns", atomic_load(&g_conns));
    lp_field(out, &n, "txns", atomic_load(&g_txns));
    lp_end(out, ts);
    /* per-interval deltas of the logger's running totals */
    uint64_t lw = pgplex_log_written(), ld = pgplex_log_dropped();
    lp_head(out, "pgplex_log", NULL);
    n = 0;
    lp_field(out, &n, "written", (int64_t)(lw - log_w));
    lp_field(out, &n, "dropped", (int64_t)(ld - log_d));
    lp_end(out, ts);
    log_w = lw;
    log_d = ld;
    int64_t ov = TAKE(n_overflow), dr = (int64_t)atomic_load(&n_dropped);
    if (ov || dr) {
        lp_head(out, "pgplex_metrics", NULL);
        n = 0;
        lp_field(out, &n, "overflow", ov);
        lp_field(out, &n, "dropped_intervals", dr);
        lp_end(out, ts);
    }
    pthread_mutex_unlock(&rmu);
}

/* ---- sender ---- */

static char *pend[PENDING_MAX];
static size_t pend_len[PENDING_MAX];

static void pend_pop(void)
{
    free(pend[0]);
    memmove(pend, pend + 1, sizeof pend[0] * (size_t)--pend_n);
    memmove(pend_len, pend_len + 1, sizeof pend_len[0] * (size_t)pend_n);
}

/* Returns 0 when everything pending was delivered (or rejected for good). */
static int send_pending(const pgx_influx_cfg *c)
{
    while (pend_n) {
        int st = pgx_influx_write(c, pend[0], pend_len[0]);
        if (st >= 200 && st < 300) {
            atomic_fetch_add(&n_sent, 1);
            pend_pop();
            continue;
        }
        atomic_fetch_add(&n_failed, 1);
        if (st >= 400 && st < 500 && st != 429) {
            /* the server will never accept this body: retrying only blocks newer data */
            atomic_fetch_add(&n_dropped, 1);
            pend_pop();
            continue;
        }
        return -1;
    }
    return 0;
}

static void *sender_main(void *arg)
{
    (void)arg;
    pgx_influx_cfg c = {0};
    unsigned gen;
    uint64_t next = 0, retry_at = 0, backoff = 0;
    pthread_mutex_lock(&smu);
    gen = cfg_gen - 1;
    pthread_mutex_unlock(&smu);
    for (;;) {
        pthread_mutex_lock(&smu);
        for (;;) {
            uint64_t now = now_ns(CLOCK_MONOTONIC);
            if (flush_req != flush_done || (next && now >= next)) break;
            if (!next) next = now + (uint64_t)(scfg.interval_s > 0 ? scfg.interval_s : 10) * 1000000000u;
            struct timespec dl = {(time_t)(next / 1000000000u), (long)(next % 1000000000u)};
            pthread_cond_timedwait(&scv, &smu, &dl);
        }
        uint64_t req = flush_req;
        int changed = gen != cfg_gen;
        if (changed) {
            gen = cfg_gen;
            c = scfg;
        }
        pthread_mutex_unlock(&smu);

        uint64_t now = now_ns(CLOCK_MONOTONIC);
        next = now + (uint64_t)(c.interval_s > 0 ? c.interval_s : 10) * 1000000000u;
        if (changed) {
            pgx_influx_reset(0);
            while (pend_n) pend_pop();
            retry_at = backoff = 0;
        }
        if (c.url[0]) {
            jbuf b;
            jb_init(&b);
            pgx_metrics_build(&b, now_ns(CLOCK_REALTIME));
            if (pend_n == PENDING_MAX) {
                pend_pop();
                if (!atomic_fetch_add(&n_dropped, 1)) PGLOG(PGL_WARN, "metrics", "InfluxDB unreachable, dropping old intervals");
            }
            if (!b.oom) {
                pend_len[pend_n] = b.len;
                pend[pend_n++] = jb_take(&b);
            }
            jb_free(&b);
            if (req != flush_done || now >= retry_at) {
                if (send_pending(&c) == 0) backoff = 0;
                else {
                    uint64_t iv = (uint64_t)(c.interval_s > 0 ? c.interval_s : 10) * 1000000000u;
                    backoff = backoff ? backoff * 2 : iv;
                    if (backoff > 300 * 1000000000ull) backoff = 300 * 1000000000ull;
                    retry_at = now + backoff;
                }
            }
        }
        pthread_mutex_lock(&smu);
        flush_done = req;
        pthread_cond_broadcast(&sdone);
        pthread_mutex_unlock(&smu);
    }
    return NULL;
}

void pgx_metrics_flush(int timeout_ms)
{
    if (atomic_load(&state) != ST_ON) return;
    uint64_t dl_ns = now_ns(CLOCK_MONOTONIC) + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0) * 1000000u;
    struct timespec dl = {(time_t)(dl_ns / 1000000000u), (long)(dl_ns % 1000000000u)};
    pthread_mutex_lock(&smu);
    uint64_t my = ++flush_req;
    pthread_cond_signal(&scv);
    while (flush_done < my)
        if (pthread_cond_timedwait(&sdone, &smu, &dl) == ETIMEDOUT) break;
    pthread_mutex_unlock(&smu);
}

void pgx_metrics_configure_for_test(const pgx_influx_cfg *c, const char *host, const char *proc)
{
    pthread_once(&once, do_once);
    if (host) snprintf(host_name, sizeof host_name, "%s", host);
    if (proc) snprintf(proc_name, sizeof proc_name, "%s", proc);
    pthread_mutex_lock(&start_mu);
    pthread_mutex_lock(&smu);
    int on = c && c->url[0];
    if (on) scfg = *c;
    else scfg.url[0] = 0;
    cfg_gen++;
    pthread_mutex_unlock(&smu);
    int s = atomic_load(&state);
    if (!on) atomic_store(&state, s == ST_ON ? ST_ON : ST_OFF);   /* a running sender stays, idle */
    else if (s != ST_ON) atomic_store(&state, ST_NOTHREAD);
    pthread_mutex_unlock(&start_mu);
    if (on) (void)active();
}

void pgx_metrics_get_stats(pgx_metrics_stats *s)
{
    s->sent = atomic_load(&n_sent);
    s->failed = atomic_load(&n_failed);
    s->dropped = atomic_load(&n_dropped);
}
