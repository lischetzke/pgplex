/* SPDX-License-Identifier: LGPL-3.0-only */
#include "common/log.h"
#include "common/config.h"
#include "common/jbuf.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

volatile int pgplex_log_level = -1;

typedef struct rec {
    struct rec *next;
    int level;
    char event[40];
    size_t len;
    char line[];             /* JSON object, no trailing newline */
} rec;

#define QUEUE_MAX_BYTES (32L * 1024 * 1024)

static pthread_mutex_t qmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t qcv = PTHREAD_COND_INITIALIZER;     /* new records */
static pthread_cond_t qidle = PTHREAD_COND_INITIALIZER;   /* queue drained */
static rec *qhead, *qtail;
static long qbytes;
static int writer_busy;
static pid_t writer_pid;                                  /* pid that owns the running writer */
static _Atomic uint64_t n_dropped, n_written;
static pthread_once_t init_once = PTHREAD_ONCE_INIT;
static char proc_name[64] = "?";
static char host_name[128] = "-";

/* ---- sinks (only touched by the writer thread) ---- */
enum { SINK_NONE, SINK_FILE, SINK_UDP, SINK_TCP };
static int sink_kind, sink_fd = -1;
static char sink_host[256], sink_port[16];
static uint64_t sink_retry_at_us, sink_backoff_us, file_checked_at_us;

uint64_t pgplex_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void read_proc_name(void)
{
    int fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    char buf[512];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return;
    buf[n] = 0;
    const char *base = strrchr(buf, '/');
    base = base ? base + 1 : buf;
    snprintf(proc_name, sizeof proc_name, "%s", base);
}

static void atfork_prepare(void) { pthread_mutex_lock(&qmu); }
static void atfork_parent(void) { pthread_mutex_unlock(&qmu); }
static void atfork_child(void)
{
    /* The writer thread does not exist in the child: start over lazily. */
    pthread_mutex_init(&qmu, NULL);
    pthread_cond_init(&qcv, NULL);
    pthread_cond_init(&qidle, NULL);
    qhead = qtail = NULL;       /* parent still owns and writes these records */
    qbytes = 0;
    writer_busy = 0;
    writer_pid = 0;
    if (sink_fd >= 0) close(sink_fd);
    sink_fd = -1;
    sink_kind = SINK_NONE;
}

static void flush_at_exit(void) { pgplex_log_flush(500); }

static void do_init(void)
{
    const pgplex_config *c = pgplex_cfg();
    read_proc_name();
    gethostname(host_name, sizeof host_name - 1);
    pthread_atfork(atfork_prepare, atfork_parent, atfork_child);
    atexit(flush_at_exit);
    pgplex_log_level = c->log_level;
}

int pgplex_log_on(int level)
{
    if (pgplex_log_level < 0) pthread_once(&init_once, do_init);
    return level <= pgplex_log_level;
}

uint64_t pgplex_log_dropped(void) { return atomic_load(&n_dropped); }
uint64_t pgplex_log_written(void) { return atomic_load(&n_written); }

static void iso_time(char *out, size_t n)
{
    struct timespec ts;
    struct tm tm;
    clock_gettime(CLOCK_REALTIME, &ts);
    gmtime_r(&ts.tv_sec, &tm);
    snprintf(out, n, "%04d-%02d-%02dT%02d:%02d:%02d.%06ldZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000);
}

/* ---- writer ---- */

static void mkdirs_for(const char *path)
{
    char tmp[1024];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, 0700);
            *p = '/';
        }
    }
}

static void file_open(void)
{
    const char *path = pgplex_cfg()->log_file;
    if (!path || !*path) return;
    mkdirs_for(path);
    sink_fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
    file_checked_at_us = pgplex_now_us();
}

static void file_rotate_if_needed(void)
{
    const pgplex_config *c = pgplex_cfg();
    struct stat fs, ps;
    if (sink_fd < 0 || fstat(sink_fd, &fs) != 0) return;
    uint64_t now = pgplex_now_us();
    /* Another process may have rotated the file: follow the path every few seconds. */
    if (now - file_checked_at_us > 5000000u) {
        file_checked_at_us = now;
        if (stat(c->log_file, &ps) != 0 || ps.st_ino != fs.st_ino || ps.st_dev != fs.st_dev) {
            close(sink_fd);
            file_open();
            return;
        }
    }
    if (fs.st_size < c->log_max_bytes) return;
    char from[1100], to[1100];
    for (int i = c->log_keep - 1; i >= 1; i--) {
        snprintf(from, sizeof from, "%s.%d", c->log_file, i);
        snprintf(to, sizeof to, "%s.%d", c->log_file, i + 1);
        rename(from, to);
    }
    if (c->log_keep > 0) {
        snprintf(to, sizeof to, "%s.1", c->log_file);
        rename(c->log_file, to);
    } else {
        unlink(c->log_file);
    }
    close(sink_fd);
    file_open();
}

static int parse_syslog_url(const char *url)
{
    const char *rest;
    if (!strncmp(url, "udp://", 6)) { sink_kind = SINK_UDP; rest = url + 6; }
    else if (!strncmp(url, "tcp://", 6)) { sink_kind = SINK_TCP; rest = url + 6; }
    else return 0;
    const char *colon = strrchr(rest, ':');
    if (!colon || colon == rest) return 0;
    snprintf(sink_host, sizeof sink_host, "%.*s", (int)(colon - rest), rest);
    snprintf(sink_port, sizeof sink_port, "%s", colon + 1);
    return 1;
}

static void net_connect(void)
{
    uint64_t now = pgplex_now_us();
    if (now < sink_retry_at_us) return;
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_socktype = sink_kind == SINK_TCP ? SOCK_STREAM : SOCK_DGRAM;
    int fd = -1;
    if (getaddrinfo(sink_host, sink_port, &hints, &res) == 0) {
        for (struct addrinfo *a = res; a && fd < 0; a = a->ai_next) {
            fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK, a->ai_protocol);
            if (fd < 0) continue;
            int r = connect(fd, a->ai_addr, a->ai_addrlen);
            if (r != 0 && errno == EINPROGRESS) {
                struct pollfd p = {fd, POLLOUT, 0};
                int err = 0;
                socklen_t el = sizeof err;
                r = (poll(&p, 1, 2000) == 1 && getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && !err) ? 0 : -1;
            }
            if (r != 0) { close(fd); fd = -1; continue; }
            int fl = fcntl(fd, F_GETFL);
            fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
            struct timeval tv = {2, 0};
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        }
        freeaddrinfo(res);
    }
    if (fd < 0) {
        sink_backoff_us = sink_backoff_us ? sink_backoff_us * 2 : 1000000u;
        if (sink_backoff_us > 30000000u) sink_backoff_us = 30000000u;
        sink_retry_at_us = now + sink_backoff_us;
        return;
    }
    sink_backoff_us = 0;
    sink_fd = fd;
}

static int send_all(int fd, const char *p, size_t n)
{
    while (n) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static int write_all(int fd, const char *p, size_t n)
{
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static int severity(int level) { return level == PGL_ERROR ? 3 : level == PGL_WARN ? 4 : level == PGL_INFO ? 6 : 7; }

/* Returns 0 if the batch was handed to the sink, -1 if the sink is unavailable (records are dropped). */
static int write_batch(rec *batch)
{
    if (sink_kind == SINK_NONE) {
        const char *url = pgplex_cfg()->syslog_url;
        if (!(url && *url && parse_syslog_url(url))) sink_kind = SINK_FILE;
    }
    if (sink_fd < 0) {
        if (sink_kind == SINK_FILE) file_open();
        else net_connect();
    }
    if (sink_fd < 0) return -1;

    jbuf b;
    jb_init(&b);
    for (rec *r = batch; r; r = r->next) {
        if (sink_kind == SINK_FILE) {
            jb_putn(&b, r->line, r->len);
            jb_putc(&b, '\n');
            continue;
        }
        char ts[40];
        iso_time(ts, sizeof ts);
        jb_printf(&b, "<%d>1 %s %s pgplex %d %s - ", 16 * 8 + severity(r->level), ts, host_name, (int)getpid(),
                  r->event[0] ? r->event : "-");
        jb_putn(&b, r->line, r->len);
        jb_putc(&b, '\n');
        if (sink_kind == SINK_UDP) {
            /* one datagram per record; Logstash reassembles nothing, so keep it below 64 KiB */
            size_t n = b.len > 65000 ? 65000 : b.len;
            send(sink_fd, b.p, n, MSG_NOSIGNAL);
            jb_reset(&b);
        }
    }
    int rc = 0;
    if (b.len) {
        if (sink_kind == SINK_FILE) {
            file_rotate_if_needed();
            /* Plex Media Server and its scanners share the file: lock so their batches never interleave */
            if (sink_fd < 0) rc = -1;
            else {
                flock(sink_fd, LOCK_EX);
                rc = write_all(sink_fd, b.p, b.len);
                flock(sink_fd, LOCK_UN);
            }
        } else if (send_all(sink_fd, b.p, b.len) != 0) {
            close(sink_fd);
            sink_fd = -1;
            rc = -1;
        }
    }
    jb_free(&b);
    return rc;
}

static void *writer_main(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&qmu);
        while (!qhead) {
            writer_busy = 0;
            pthread_cond_broadcast(&qidle);
            pthread_cond_wait(&qcv, &qmu);
        }
        rec *batch = qhead;
        qhead = qtail = NULL;
        qbytes = 0;
        writer_busy = 1;
        pthread_mutex_unlock(&qmu);

        int n = 0;
        for (rec *r = batch; r; r = r->next) n++;
        if (write_batch(batch) == 0) atomic_fetch_add(&n_written, (uint64_t)n);
        else atomic_fetch_add(&n_dropped, (uint64_t)n);
        while (batch) {
            rec *nx = batch->next;
            free(batch);
            batch = nx;
        }
    }
    return NULL;
}

/* Caller holds qmu. */
static void ensure_writer(void)
{
    pid_t me = getpid();
    if (writer_pid == me) return;
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 256 * 1024);
    if (pthread_create(&t, &at, writer_main, NULL) == 0) writer_pid = me;
    pthread_attr_destroy(&at);
}

static void enqueue(int level, const char *event, const char *line, size_t len)
{
    if (level == PGL_ERROR) {
        /* errors are mirrored to stderr so they also land in `docker logs` */
        char head[] = "pgplex: ";
        if (write(2, head, sizeof head - 1) >= 0 && write(2, line, len) >= 0) (void)!write(2, "\n", 1);
    }
    rec *r = malloc(sizeof(rec) + len + 1);
    if (!r) { atomic_fetch_add(&n_dropped, 1); return; }
    r->next = NULL;
    r->level = level;
    snprintf(r->event, sizeof r->event, "%s", event ? event : "");
    r->len = len;
    memcpy(r->line, line, len);
    r->line[len] = 0;

    pthread_mutex_lock(&qmu);
    if (qbytes + (long)len > QUEUE_MAX_BYTES) {
        pthread_mutex_unlock(&qmu);
        free(r);
        atomic_fetch_add(&n_dropped, 1);
        return;
    }
    if (qtail) qtail->next = r; else qhead = r;
    qtail = r;
    qbytes += (long)len;
    ensure_writer();
    pthread_cond_signal(&qcv);
    pthread_mutex_unlock(&qmu);
}

static const char *level_name(int l)
{
    static const char *n[] = {"error", "warn", "info", "debug", "trace"};
    return l >= 0 && l <= 4 ? n[l] : "info";
}

void pgplex_log_event(int level, const char *comp, const char *event, const char *msg, const char *fields)
{
    if (!pgplex_log_on(level)) return;
    char ts[40];
    iso_time(ts, sizeof ts);
    jbuf b;
    jb_init(&b);
    jb_putc(&b, '{');
    jb_kv_str(&b, "ts", ts);
    jb_kv_str(&b, "lvl", level_name(level));
    jb_kv_int(&b, "pid", getpid());
    jb_kv_int(&b, "tid", (int64_t)syscall(SYS_gettid));
    jb_kv_str(&b, "proc", proc_name);
    jb_kv_str(&b, "comp", comp ? comp : "-");
    if (event) jb_kv_str(&b, "event", event);
    if (msg) jb_kv_str(&b, "msg", msg);
    if (fields && *fields) {
        jb_putc(&b, ',');
        jb_puts(&b, fields);
    }
    jb_putc(&b, '}');
    if (!b.oom) enqueue(level, event, b.p, b.len);
    else atomic_fetch_add(&n_dropped, 1);
    jb_free(&b);
}

void pgplex_logf(int level, const char *comp, const char *fmt, ...)
{
    if (!pgplex_log_on(level)) return;
    jbuf m;
    jb_init(&m);
    va_list ap;
    va_start(ap, fmt);
    jb_vprintf(&m, fmt, ap);
    va_end(ap);
    pgplex_log_event(level, comp, NULL, m.p ? m.p : "", NULL);
    jb_free(&m);
}

void pgplex_log_flush(int timeout_ms)
{
    struct timespec dl;
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_sec += timeout_ms / 1000;
    dl.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (dl.tv_nsec >= 1000000000L) { dl.tv_sec++; dl.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&qmu);
    while ((qhead || writer_busy) && writer_pid == getpid())
        if (pthread_cond_timedwait(&qidle, &qmu, &dl) == ETIMEDOUT) break;
    pthread_mutex_unlock(&qmu);
}
