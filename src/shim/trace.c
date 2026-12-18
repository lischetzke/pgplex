/* SPDX-License-Identifier: LGPL-3.0-only */
#include "shim/trace.h"
#include "common/config.h"
#include "common/jbuf.h"
#include "common/log.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    int type;            /* SQLITE_INTEGER, SQLITE_FLOAT, SQLITE_TEXT, SQLITE_BLOB, SQLITE_NULL, 0 = unset */
    int64_t i;
    double d;
    char *p;             /* text (NUL-terminated) or first bytes of a blob */
    int64_t n;           /* text/blob length */
} tparam;

typedef struct tstmt {
    struct tstmt *next;
    sqlite3_stmt *s;
    int nparam;
    tparam *params;
    int running;
    uint64_t t0;
    int64_t rows;
} tstmt;

#define STRIPES 64
static struct { pthread_mutex_t mu; tstmt *head; } tab[STRIPES];
static pthread_once_t tab_once = PTHREAD_ONCE_INIT;

static void tab_init(void)
{
    for (int i = 0; i < STRIPES; i++) pthread_mutex_init(&tab[i].mu, NULL);
}

static unsigned stripe(const void *p) { return (unsigned)(((uintptr_t)p >> 4) * 2654435761u) % STRIPES; }

int pgx_trace_enabled(void)
{
    return pgplex_log_on(PGL_TRACE) && pgplex_cfg()->trace_sqlite;
}

/* Error logs carry only the start of the SQL (it can contain inlined values); full text at trace level. */
int pgx_sql_log_len(int n)
{
    int max = pgx_trace_enabled() ? 1 << 20 : 300;
    return n < 0 || n > max ? max : n;
}

const char *pgx_db_basename(sqlite3 *db)
{
    const char *f = db ? sqlite3_db_filename(db, "main") : NULL;
    if (!f || !*f) return ":memory:";
    const char *b = strrchr(f, '/');
    return b ? b + 1 : f;
}

/* Returns the entry with its stripe locked, creating it when create != 0. */
static tstmt *lookup(sqlite3_stmt *s, int create, unsigned *st)
{
    pthread_once(&tab_once, tab_init);
    *st = stripe(s);
    pthread_mutex_lock(&tab[*st].mu);
    for (tstmt *t = tab[*st].head; t; t = t->next)
        if (t->s == s) return t;
    if (!create) return NULL;
    tstmt *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->s = s;
    t->nparam = sqlite3_bind_parameter_count(s);
    if (t->nparam > 0) t->params = calloc((size_t)t->nparam, sizeof(tparam));
    t->next = tab[*st].head;
    tab[*st].head = t;
    return t;
}

static void unlock(unsigned st) { pthread_mutex_unlock(&tab[st].mu); }

static void free_params(tstmt *t)
{
    for (int i = 0; i < t->nparam && t->params; i++) {
        free(t->params[i].p);
        memset(&t->params[i], 0, sizeof(tparam));
    }
}

void pgx_trace_prepared(sqlite3_stmt *s)
{
    if (!s || !pgx_trace_enabled()) return;
    unsigned st;
    if (lookup(s, 1, &st)) unlock(st);
    else unlock(st);
}

void pgx_trace_bind(sqlite3_stmt *s, int idx, int type, int64_t i, double d, const void *p, int64_t n)
{
    if (!s || !pgx_trace_enabled()) return;
    unsigned st;
    tstmt *t = lookup(s, 1, &st);
    if (t && idx >= 1 && idx <= t->nparam && t->params) {
        tparam *tp = &t->params[idx - 1];
        free(tp->p);
        memset(tp, 0, sizeof *tp);
        tp->type = type;
        tp->i = i;
        tp->d = d;
        tp->n = n;
        if (p && (type == SQLITE_TEXT || type == SQLITE_BLOB)) {
            int64_t keep = type == SQLITE_BLOB ? (n > 64 ? 64 : n) : n;
            if (keep < 0) keep = (int64_t)strlen(p);
            if (type == SQLITE_TEXT) tp->n = keep;
            tp->p = malloc((size_t)keep + 1);
            if (tp->p) { memcpy(tp->p, p, (size_t)keep); tp->p[keep] = 0; }
        }
    }
    unlock(st);
}

void pgx_trace_clear_bindings(sqlite3_stmt *s)
{
    if (!s || !pgx_trace_enabled()) return;
    unsigned st;
    tstmt *t = lookup(s, 0, &st);
    if (t) free_params(t);
    unlock(st);
}

static void emit(tstmt *t, int rc, const char *how)
{
    sqlite3 *db = sqlite3_db_handle(t->s);
    const pgplex_config *c = pgplex_cfg();
    jbuf b;
    jb_init(&b);
    jb_kv_str(&b, "db", pgx_db_basename(db));
    jb_kv_str(&b, "sql", sqlite3_sql(t->s));
    if (t->nparam > 0) {
        jb_key(&b, "params");
        jb_putc(&b, '[');
        for (int i = 0; i < t->nparam; i++) {
            tparam *p = t->params ? &t->params[i] : NULL;
            if (i) jb_putc(&b, ',');
            if (!p || !p->type) { jb_puts(&b, "{\"t\":\"unset\"}"); continue; }
            switch (p->type) {
            case SQLITE_INTEGER: jb_printf(&b, "{\"t\":\"int\",\"v\":%lld}", (long long)p->i); break;
            case SQLITE_FLOAT: jb_puts(&b, "{\"t\":\"float\""); jb_kv_dbl(&b, "v", p->d); jb_putc(&b, '}'); break;
            case SQLITE_NULL: jb_puts(&b, "{\"t\":\"null\"}"); break;
            case SQLITE_TEXT:
                jb_puts(&b, "{\"t\":\"text\"");
                if (c->log_binds) jb_kv_str(&b, "v", p->p ? p->p : "");
                else jb_kv_int(&b, "len", p->n);
                jb_putc(&b, '}');
                break;
            default:
                jb_printf(&b, "{\"t\":\"blob\",\"len\":%lld", (long long)p->n);
                if (c->log_binds && p->p) { jb_key(&b, "head"); jb_putc(&b, '"'); jb_hex(&b, p->p, (size_t)(p->n > 64 ? 64 : p->n)); jb_putc(&b, '"'); }
                jb_putc(&b, '}');
            }
        }
        jb_putc(&b, ']');
    }
    jb_kv_int(&b, "rc", rc);
    jb_kv_str(&b, "end", how);
    jb_kv_int(&b, "rows", t->rows);
    jb_kv_int(&b, "us", (int64_t)(pgplex_now_us() - t->t0));
    if (rc != SQLITE_OK && rc != SQLITE_DONE && rc != SQLITE_ROW) jb_kv_str(&b, "err", sqlite3_errmsg(db));
    pgplex_log_event(rc == SQLITE_DONE || rc == SQLITE_OK || rc == SQLITE_ROW ? PGL_TRACE : PGL_WARN, "sqlite", "stmt",
                     NULL, b.p);
    jb_free(&b);
}

void pgx_trace_step(sqlite3_stmt *s, int rc)
{
    if (!s || !pgx_trace_enabled()) return;
    unsigned st;
    tstmt *t = lookup(s, 1, &st);
    if (t) {
        if (!t->running) { t->running = 1; t->t0 = pgplex_now_us(); t->rows = 0; }
        if (rc == SQLITE_ROW) t->rows++;
        else { emit(t, rc, "step"); t->running = 0; }
    }
    unlock(st);
}

void pgx_trace_reset(sqlite3_stmt *s, int finalize)
{
    if (!s) return;
    unsigned st;
    pthread_once(&tab_once, tab_init);
    st = stripe(s);
    pthread_mutex_lock(&tab[st].mu);
    tstmt **pp = &tab[st].head, *t = NULL;
    while (*pp && (*pp)->s != s) pp = &(*pp)->next;
    t = *pp;
    if (t) {
        if (t->running) { emit(t, SQLITE_OK, finalize ? "finalize" : "reset"); t->running = 0; }
        if (finalize) {
            *pp = t->next;
            free_params(t);
            free(t->params);
            free(t);
        }
    }
    pthread_mutex_unlock(&tab[st].mu);
}

void pgx_trace_exec(sqlite3 *db, const char *sql, int rc, uint64_t us)
{
    if (!pgx_trace_enabled() && rc == SQLITE_OK) return;
    jbuf b;
    jb_init(&b);
    jb_kv_str(&b, "db", pgx_db_basename(db));
    jb_key(&b, "sql");
    jb_json_str(&b, sql, sql ? (long)strnlen(sql, (size_t)pgx_sql_log_len(-1)) : 0);
    jb_kv_int(&b, "rc", rc);
    jb_kv_int(&b, "us", (int64_t)us);
    if (rc != SQLITE_OK) jb_kv_str(&b, "err", sqlite3_errmsg(db));
    pgplex_log_event(rc == SQLITE_OK ? PGL_TRACE : PGL_WARN, "sqlite", "exec", NULL, b.p);
    jb_free(&b);
}

void pgx_trace_reg(sqlite3 *db, const char *kind, const char *name, int nargs, int rc)
{
    if (!pgplex_log_on(PGL_DEBUG)) return;
    jbuf b;
    jb_init(&b);
    jb_kv_str(&b, "db", pgx_db_basename(db));
    jb_kv_str(&b, "kind", kind);
    jb_kv_str(&b, "name", name);
    jb_kv_int(&b, "nargs", nargs);
    jb_kv_int(&b, "rc", rc);
    pgplex_log_event(PGL_DEBUG, "sqlite", "register", NULL, b.p);
    jb_free(&b);
}

void pgx_trace_open(const char *path, int flags, sqlite3 *db, int rc)
{
    if (!pgplex_log_on(PGL_DEBUG)) return;
    jbuf b;
    jb_init(&b);
    jb_kv_str(&b, "path", path ? path : "");
    jb_kv_int(&b, "flags", flags);
    jb_kv_int(&b, "rc", rc);
    pgplex_log_event(rc == SQLITE_OK ? PGL_DEBUG : PGL_WARN, "sqlite", "open", NULL, b.p);
    jb_free(&b);
}
