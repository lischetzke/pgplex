/* SPDX-License-Identifier: LGPL-3.0-only */
#include "test.h"
#include "telemetry/metrics.h"
#include "telemetry/metrics_internal.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <stdint.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/pk.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>

#define TS 1700000000000000000ull
#define HEAD "host=h\\ 1,proc=Plex\\ Media\\ Server"

static mbedtls_ctr_drbg_context rng;

static int has_line(const char *text, const char *line)
{
    const char *p = text;
    size_t n = strlen(line);
    while ((p = strstr(p, line))) {
        if ((p == text || p[-1] == '\n') && p[n] == '\n') return 1;
        p += n;
    }
    fprintf(stderr, "missing line: %s\n", line);
    return 0;
}

static void build(jbuf *b)
{
    jb_reset(b);
    pgx_metrics_build(b, TS);
}

static pgx_influx_cfg cfg(const char *url, const char *ca)
{
    pgx_influx_cfg c = {0};
    snprintf(c.url, sizeof c.url, "%s", url);
    snprintf(c.org, sizeof c.org, "my org&x");
    snprintf(c.bucket, sizeof c.bucket, "b/1");
    snprintf(c.token, sizeof c.token, "tok123");
    snprintf(c.ca, sizeof c.ca, "%s", ca ? ca : "");
    c.interval_s = 3600;
    return c;
}

static void test_escape_and_pct(void)
{
    jbuf b;
    jb_init(&b);
    pgx_lp_escape(&b, "a,b=c d\\e\nf");
    CHECK_STR(b.p, "a\\,b\\=c\\ d\\\\e_f");
    jb_free(&b);

    uint32_t h[PGX_HBUCKETS] = {0};
    CHECK(pgx_hist_pct(h, 0, 0, 0, 0.5) == 0);
    h[11] = 100;                                   /* 100 x 1500us: bucket [1024, 2047] */
    CHECK(pgx_hist_pct(h, 100, 1500, 1500, 0.5) == 1500);
    h[11] = 50; h[4] = 50;                         /* 50 x [8,15] and 50 x [1024,2047] */
    uint64_t p50 = pgx_hist_pct(h, 100, 8, 2000, 0.5), p99 = pgx_hist_pct(h, 100, 8, 2000, 0.99);
    CHECK(p50 >= 8 && p50 <= 15);
    CHECK(p99 >= 1024 && p99 <= 2000);
    h[0] = 1; h[4] = 0; h[11] = 0;
    CHECK(pgx_hist_pct(h, 1, 0, 0, 0.99) == 0);
}

static void test_aggregation(void)
{
    jbuf b;
    jb_init(&b);
    build(&b);                                      /* start from an empty interval */
    pgx_metric_stmt("library", "select", "pg", 100, 1, NULL);
    pgx_metric_stmt("library", "select", "pg", 200, 2, NULL);
    pgx_metric_stmt("library", "select", "pg", 300, 3, NULL);
    pgx_metric_stmt("library", "select", "pg", 400, -1, "23505");
    pgx_metric_stmt("blobs", "x y,z=w", "local", 5, 0, NULL);
    pgx_metric_translate("blobs", 1, 10);
    pgx_metric_translate("blobs", 0, 30);
    pgx_metric_retyped("blobs");
    pgx_metric_conn("library", "connect");
    pgx_metric_conn("library", "connect");
    pgx_metric_conn("library", "close");
    pgx_metric_conn("library", "bogus");
    pgx_metric_lock_wait("library", 50, 0);
    pgx_metric_lock_wait("library", 70, 1);
    pgx_metric_blob_bytes("blobs", 100, 50);
    pgx_metric_gauge_conns(2);
    pgx_metric_gauge_conns(-1);
    pgx_metric_gauge_txns(1);
    build(&b);
    CHECK(has_line(b.p, "pgplex_stmt,db=library," HEAD ",route=pg,verb=select count=4i,errors=1i,rows=6i,"
                        "us_sum=1000i,us_max=400i,us_p50=255i,us_p95=400i,us_p99=400i 1700000000000000000"));
    CHECK(has_line(b.p, "pgplex_stmt,db=blobs," HEAD ",route=local,verb=x\\ y\\,z\\=w count=1i,errors=0i,rows=0i,"
                        "us_sum=5i,us_max=5i,us_p50=5i,us_p95=5i,us_p99=5i 1700000000000000000"));
    CHECK(has_line(b.p, "pgplex_errors,db=library," HEAD ",sqlstate=23505 count=1i 1700000000000000000"));
    CHECK(has_line(b.p, "pgplex_translate,db=blobs," HEAD " ok=1i,failed=1i,retyped=1i,us_sum=40i,us_max=30i "
                        "1700000000000000000"));
    CHECK(has_line(b.p, "pgplex_conn,db=library," HEAD " connect=2i,connect_fail=0i,reconnect=0i,close=1i "
                        "1700000000000000000"));
    CHECK(has_line(b.p, "pgplex_lock,db=library," HEAD " waits=2i,busy=1i,us_sum=120i,us_max=70i 1700000000000000000"));
    CHECK(has_line(b.p, "pgplex_blob,db=blobs," HEAD " sent=100i,received=50i 1700000000000000000"));
    CHECK(has_line(b.p, "pgplex_gauges," HEAD " conns=1i,txns=1i 1700000000000000000"));
    CHECK(strstr(b.p, "\npgplex_log," HEAD " written=") != NULL);
    CHECK(strstr(b.p, "pgplex_translate,db=library") == NULL);

    build(&b);                                      /* counters were reset, gauges were not */
    CHECK(strstr(b.p, "pgplex_stmt") == NULL);
    CHECK(strstr(b.p, "pgplex_conn") == NULL);
    CHECK(has_line(b.p, "pgplex_gauges," HEAD " conns=1i,txns=1i 1700000000000000000"));
    pgx_metric_gauge_conns(-1);
    pgx_metric_gauge_txns(-1);
    jb_free(&b);
}

static void *hammer(void *arg)
{
    (void)arg;
    for (int i = 0; i < 20000; i++) pgx_metric_stmt("library", "update", "pg", (uint64_t)i, 1, NULL);
    return NULL;
}

static void test_threads(void)
{
    jbuf b;
    jb_init(&b);
    build(&b);
    pthread_t t[8];
    for (int i = 0; i < 8; i++) pthread_create(&t[i], NULL, hammer, NULL);
    for (int i = 0; i < 8; i++) pthread_join(t[i], NULL);
    build(&b);
    CHECK(strstr(b.p, "verb=update count=160000i,errors=0i,rows=160000i,us_sum=1599920000i,us_max=19999i,") != NULL);
    jb_free(&b);
}

/* Many distinct keys across many stripes: every call is either in a pgplex_stmt count or in overflow. */
static void *distinct_keys(void *arg)
{
    char verb[12];
    for (int j = 0; j < 128; j++) {
        snprintf(verb, sizeof verb, "v%d_%d", (int)(intptr_t)arg, j);
        pgx_metric_stmt("library", verb, "pg", 1, 0, NULL);
    }
    return NULL;
}

static void test_overflow_accounting(void)
{
    jbuf b;
    jb_init(&b);
    build(&b);
    pthread_t t[64];
    for (int i = 0; i < 64; i++) pthread_create(&t[i], NULL, distinct_keys, (void *)(intptr_t)i);
    for (int i = 0; i < 64; i++) pthread_join(t[i], NULL);
    build(&b);
    long long total = 0;
    for (const char *p = b.p; (p = strstr(p, ",verb=v")); p++) total += atoll(strstr(p, " count=") + 7);
    const char *ov = strstr(b.p, "pgplex_metrics,");
    if (ov) total += atoll(strstr(ov, " overflow=") + 10);
    CHECK(total == 64 * 128);
    jb_free(&b);
}

/* ---- capturing HTTP(S) server ---- */

typedef struct {
    int lfd, port, fail_first, tls_max;           /* tls_max 0: plain HTTP */
    mbedtls_x509_crt *crt;
    mbedtls_pk_context *key;
    atomic_int stop;
    int conns, reqs, hs_fail, tls_ver;
    const char *raw;                              /* answer bytes instead of 204, raw_len long */
    size_t raw_len;
    char req[4][8192];
    pthread_t th;
} srv;

typedef struct { srv *s; int fd; mbedtls_ssl_context *ssl; } sconn;

/* mbedtls_net_send uses write(): SIGPIPE when the client hangs up first */
static int srv_send(void *ctx, const unsigned char *p, size_t n)
{
    ssize_t w = send(((mbedtls_net_context *)ctx)->fd, p, n, MSG_NOSIGNAL);
    return w < 0 ? MBEDTLS_ERR_NET_SEND_FAILED : (int)w;
}

/* Waits for data while watching s->stop; then reads. */
static int srv_read(sconn *c, char *p, size_t n)
{
    for (;;) {
        if (c->ssl && mbedtls_ssl_get_bytes_avail(c->ssl)) break;
        struct pollfd pf = {c->fd, POLLIN, 0};
        if (poll(&pf, 1, 50) > 0) break;
        if (atomic_load(&c->s->stop)) return -1;
    }
    if (!c->ssl) return (int)recv(c->fd, p, n, 0);
    int r;
    while ((r = mbedtls_ssl_read(c->ssl, (unsigned char *)p, n)) == MBEDTLS_ERR_SSL_WANT_READ) {}
    return r;
}

static int srv_write(sconn *c, const char *p)
{
    if (!c->ssl) return (int)send(c->fd, p, strlen(p), MSG_NOSIGNAL);
    return mbedtls_ssl_write(c->ssl, (const unsigned char *)p, strlen(p));
}

static void serve_conn(sconn *c)
{
    srv *s = c->s;
    for (;;) {
        char buf[8192] = "";
        size_t have = 0;
        char *eoh;
        long clen = 0;
        while (!(eoh = strstr(buf, "\r\n\r\n")) || have < (size_t)(eoh + 4 - buf) + (size_t)clen) {
            if (have >= sizeof buf - 1) return;
            int r = srv_read(c, buf + have, sizeof buf - 1 - have);
            if (r <= 0) return;
            have += (size_t)r;
            buf[have] = 0;
            char *cl = strstr(buf, "Content-Length: ");
            if (cl) clen = atol(cl + 16);
        }
        if (s->reqs < 4) memcpy(s->req[s->reqs], buf, have + 1);
        s->reqs++;
        if (s->raw) {
            if (send(c->fd, s->raw, s->raw_len, MSG_NOSIGNAL) < 0) return;
        } else if (s->fail_first > 0) {
            s->fail_first--;
            srv_write(c, "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 5\r\n\r\nbusy\n");
        } else {
            srv_write(c, "HTTP/1.1 204 No Content\r\n\r\n");
        }
    }
}

static void *srv_main(void *arg)
{
    srv *s = arg;
    while (!atomic_load(&s->stop)) {
        struct pollfd pf = {s->lfd, POLLIN, 0};
        if (poll(&pf, 1, 50) <= 0) continue;
        int fd = accept(s->lfd, NULL, NULL);
        if (fd < 0) continue;
        s->conns++;
        sconn c = {s, fd, NULL};
        if (s->tls_max) {
            mbedtls_ssl_config conf;
            mbedtls_ssl_context ssl;
            mbedtls_net_context net = {fd};
            mbedtls_ssl_config_init(&conf);
            mbedtls_ssl_init(&ssl);
            mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_SERVER, MBEDTLS_SSL_TRANSPORT_STREAM,
                                        MBEDTLS_SSL_PRESET_DEFAULT);
            mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &rng);
            mbedtls_ssl_conf_own_cert(&conf, s->crt, s->key);
            mbedtls_ssl_conf_max_tls_version(&conf, s->tls_max);
            mbedtls_ssl_setup(&ssl, &conf);
            mbedtls_ssl_set_bio(&ssl, &net, srv_send, mbedtls_net_recv, NULL);
            int rc;
            while ((rc = mbedtls_ssl_handshake(&ssl)) == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {}
            if (rc == 0) {
                s->tls_ver = mbedtls_ssl_get_version_number(&ssl);
                c.ssl = &ssl;
                serve_conn(&c);
            } else {
                s->hs_fail++;
            }
            mbedtls_ssl_free(&ssl);
            mbedtls_ssl_config_free(&conf);
        } else {
            serve_conn(&c);
        }
        close(fd);
    }
    return NULL;
}

static void srv_start(srv *s)
{
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t al = sizeof a;
    s->lfd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(s->lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    CHECK(bind(s->lfd, (struct sockaddr *)&a, sizeof a) == 0 && listen(s->lfd, 8) == 0);
    getsockname(s->lfd, (struct sockaddr *)&a, &al);
    s->port = ntohs(a.sin_port);
    pthread_create(&s->th, NULL, srv_main, s);
}

static void srv_stop(srv *s)
{
    atomic_store(&s->stop, 1);
    pthread_join(s->th, NULL);
    close(s->lfd);
}

static void test_http(void)
{
    static srv s;
    memset(&s, 0, sizeof s);
    s.fail_first = 1;
    srv_start(&s);
    char url[128];
    snprintf(url, sizeof url, "http://127.0.0.1:%d/prefix/", s.port);
    pgx_influx_cfg c = cfg(url, NULL);
    pgx_metrics_configure_for_test(&c, NULL, NULL);
    pgx_metrics_stats st0, st1;
    pgx_metrics_get_stats(&st0);

    pgx_metric_stmt("library", "select", "pg", 42, 7, NULL);
    pgx_metrics_flush(5000);                       /* answered 503: kept for the next attempt */
    pgx_metrics_get_stats(&st1);
    CHECK(st1.failed == st0.failed + 1 && st1.sent == st0.sent);
    pgx_metric_stmt("library", "delete", "pg", 43, 1, NULL);
    pgx_metrics_flush(5000);                       /* sends both intervals on the same connection */
    srv_stop(&s);
    pgx_metrics_get_stats(&st1);
    CHECK(st1.sent == st0.sent + 2);
    CHECK(s.conns == 1);
    CHECK(s.reqs == 3);

    const char *r = s.req[0];
    CHECK(!strncmp(r, "POST /prefix/api/v2/write?org=my%20org%26x&bucket=b%2F1&precision=ns HTTP/1.1\r\n", 79));
    char host[64];
    snprintf(host, sizeof host, "\r\nHost: 127.0.0.1:%d\r\n", s.port);
    CHECK(strstr(r, host) != NULL);
    CHECK(strstr(r, "\r\nAuthorization: Token tok123\r\n") != NULL);
    CHECK(strstr(r, "\r\nContent-Type: text/plain; charset=utf-8\r\n") != NULL);
    const char *body = strstr(r, "\r\n\r\n") + 4;
    CHECK((long)strlen(body) == atol(strstr(r, "Content-Length: ") + 16));
    CHECK(!strncmp(body, "pgplex_stmt,db=library,", 23));
    CHECK(strstr(body, ",route=pg,verb=select count=1i,errors=0i,rows=7i,us_sum=42i,") != NULL);
    CHECK(strcmp(s.req[1], s.req[0]) == 0);        /* the retry is the same body */
    CHECK(strstr(s.req[2], "verb=delete count=1i") != NULL);
    CHECK(strstr(s.req[2], "verb=select") == NULL);
}

/* The child of a fork reports only its own data, through its own sender thread and connection. */
static void test_fork(void)
{
    static srv s;
    memset(&s, 0, sizeof s);
    srv_start(&s);
    char url[128];
    snprintf(url, sizeof url, "http://127.0.0.1:%d", s.port);
    pgx_influx_cfg c = cfg(url, NULL);
    pgx_metrics_configure_for_test(&c, NULL, NULL);
    pgx_metric_stmt("library", "parent", "pg", 1, 1, NULL);
    pid_t pid = fork();
    if (pid == 0) {
        pgx_metric_stmt("library", "child", "pg", 1, 1, NULL);
        pgx_metrics_flush(5000);
        pgx_metrics_stats st;
        pgx_metrics_get_stats(&st);
        _exit(st.sent == 1 ? 0 : 1);
    }
    int ws = -1;
    waitpid(pid, &ws, 0);
    CHECK(WIFEXITED(ws) && WEXITSTATUS(ws) == 0);
    pgx_metrics_flush(5000);
    srv_stop(&s);
    CHECK(s.conns == 2 && s.reqs == 2);
    CHECK(strstr(s.req[0], "verb=child") && !strstr(s.req[0], "verb=parent"));
    CHECK(strstr(s.req[1], "verb=parent") && !strstr(s.req[1], "verb=child"));
}

/* A NUL byte in the response head must not crash the header parser. */
static void test_bad_response(void)
{
    static srv s;
    static const char resp[] = "HTTP/1.1 204 No\0Content\r\nX-A: 1\r\n\r\n";
    memset(&s, 0, sizeof s);
    s.raw = resp;
    s.raw_len = sizeof resp - 1;
    srv_start(&s);
    char url[128];
    snprintf(url, sizeof url, "http://127.0.0.1:%d", s.port);
    pgx_influx_cfg c = cfg(url, NULL);
    pgx_metrics_configure_for_test(&c, NULL, NULL);
    pgx_metrics_stats st0, st1;
    pgx_metrics_get_stats(&st0);
    pgx_metrics_flush(5000);
    srv_stop(&s);
    pgx_metrics_get_stats(&st1);
    CHECK(s.reqs >= 1);
    CHECK(st1.sent == st0.sent && st1.failed == st0.failed + 1);
}

/* A 4xx other than 429 can never succeed: the interval is dropped, not resent. */
static void test_rejected(void)
{
    static srv s;
    static const char resp[] = "HTTP/1.1 400 Bad Request\r\nContent-Length: 3\r\n\r\nbad";
    memset(&s, 0, sizeof s);
    s.raw = resp;
    s.raw_len = sizeof resp - 1;
    srv_start(&s);
    char url[128];
    snprintf(url, sizeof url, "http://127.0.0.1:%d", s.port);
    pgx_influx_cfg c = cfg(url, NULL);
    pgx_metrics_configure_for_test(&c, NULL, NULL);
    pgx_metrics_stats st0, st1;
    pgx_metrics_get_stats(&st0);
    pgx_metric_stmt("library", "first", "pg", 1, 1, NULL);
    pgx_metrics_flush(5000);
    pgx_metrics_get_stats(&st1);
    CHECK(st1.dropped == st0.dropped + 1 && st1.failed == st0.failed + 1);
    pgx_metrics_flush(5000);
    srv_stop(&s);
    CHECK(s.conns == 1 && s.reqs == 2);
    CHECK(strstr(s.req[0], "verb=first") && !strstr(s.req[1], "verb=first"));
}

/* The forked child must not close a descriptor number it reused after the fork, even if the
 * parent's InfluxDB connection had that number. */
static void test_fork_fd(void)
{
    static srv s;
    memset(&s, 0, sizeof s);
    srv_start(&s);
    char url[128];
    snprintf(url, sizeof url, "http://127.0.0.1:%d", s.port);
    pgx_influx_cfg c = cfg(url, NULL);
    pgx_metrics_configure_for_test(&c, NULL, NULL);
    pgx_metrics_flush(5000);                       /* parent now holds a keep-alive connection */
    int conn_fd = -1;
    for (int fd = 3; fd < 1024 && conn_fd < 0; fd++) {
        struct sockaddr_in a;
        socklen_t al = sizeof a;
        if (getpeername(fd, (struct sockaddr *)&a, &al) == 0 && a.sin_family == AF_INET && ntohs(a.sin_port) == s.port)
            conn_fd = fd;
    }
    CHECK(conn_fd >= 0);
    pid_t pid = fork();
    if (pid == 0) {
        int f = open("/dev/null", O_RDONLY);
        if (f < 0 || conn_fd < 0) _exit(2);
        if (dup2(f, conn_fd) != conn_fd) _exit(3);      /* the child's own file, same number */
        pgx_metric_stmt("library", "child", "pg", 1, 1, NULL);
        pgx_metrics_flush(1000);                   /* starts the child's sender */
        struct stat sb;
        _exit(fstat(conn_fd, &sb) == 0 && S_ISCHR(sb.st_mode) ? 0 : 1);   /* still /dev/null */
    }
    int ws = -1;
    waitpid(pid, &ws, 0);
    CHECK(WIFEXITED(ws) && WEXITSTATUS(ws) == 0);
    srv_stop(&s);
}

/* ---- TLS ---- */

static void mkkey(mbedtls_pk_context *k)
{
    mbedtls_pk_init(k);
    mbedtls_pk_setup(k, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY));
    CHECK(mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(*k), mbedtls_ctr_drbg_random, &rng) == 0);
}

static void mkcert(mbedtls_x509_crt *out, char *pem, size_t n, const char *subj, mbedtls_pk_context *subj_key,
                   const char *issuer, mbedtls_pk_context *iss_key, int ca, unsigned char serial)
{
    mbedtls_x509write_cert w;
    mbedtls_x509write_crt_init(&w);
    mbedtls_x509write_crt_set_version(&w, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&w, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_subject_key(&w, subj_key);
    mbedtls_x509write_crt_set_issuer_key(&w, iss_key);
    CHECK(mbedtls_x509write_crt_set_subject_name(&w, subj) == 0);
    CHECK(mbedtls_x509write_crt_set_issuer_name(&w, issuer) == 0);
    mbedtls_x509write_crt_set_serial_raw(&w, &serial, 1);
    mbedtls_x509write_crt_set_validity(&w, "20200101000000", "20491231235959");
    mbedtls_x509write_crt_set_basic_constraints(&w, ca, -1);
    CHECK(mbedtls_x509write_crt_pem(&w, (unsigned char *)pem, n, mbedtls_ctr_drbg_random, &rng) == 0);
    mbedtls_x509write_crt_free(&w);
    mbedtls_x509_crt_init(out);
    CHECK(mbedtls_x509_crt_parse(out, (const unsigned char *)pem, strlen(pem) + 1) == 0);
}

/* Runs one TLS server with crt and flushes a report at https://localhost:<port>; returns requests seen. */
static int tls_round(mbedtls_x509_crt *crt, mbedtls_pk_context *key, int tls_max, const char *ca_file, int *ver,
                     int *hs_fail)
{
    static srv s;
    memset(&s, 0, sizeof s);
    s.crt = crt;
    s.key = key;
    s.tls_max = tls_max;
    srv_start(&s);
    char url[128];
    snprintf(url, sizeof url, "https://localhost:%d", s.port);
    pgx_influx_cfg c = cfg(url, ca_file);
    pgx_metrics_configure_for_test(&c, NULL, NULL);
    pgx_metrics_flush(10000);
    if (s.reqs) {
        pgx_metrics_flush(10000);                  /* second report on the same TLS connection */
        CHECK(s.conns == 1 && s.reqs == 2);
    }
    srv_stop(&s);
    *ver = s.tls_ver;
    *hs_fail = s.hs_fail;
    if (s.reqs) {
        CHECK(!strncmp(s.req[0], "POST /api/v2/write?org=my%20org%26x&bucket=b%2F1&precision=ns HTTP/1.1\r\n", 72));
        char host[64];
        snprintf(host, sizeof host, "\r\nHost: localhost:%d\r\n", s.port);
        CHECK(strstr(s.req[0], host) != NULL);
        CHECK(strstr(s.req[0], "\npgplex_gauges,") != NULL);
    }
    return s.reqs;
}

static void test_tls(void)
{
    static char pem_ca[4096], pem_ca2[4096], pem[4096];
    mbedtls_pk_context kca, kca2, ksrv;
    mbedtls_x509_crt ca, ca2, ok, wrong_host, wrong_ca;
    mkkey(&kca);
    mkkey(&kca2);
    mkkey(&ksrv);
    mkcert(&ca, pem_ca, sizeof pem_ca, "CN=pgplex test CA", &kca, "CN=pgplex test CA", &kca, 1, 1);
    mkcert(&ca2, pem_ca2, sizeof pem_ca2, "CN=pgplex other CA", &kca2, "CN=pgplex other CA", &kca2, 1, 2);
    mkcert(&ok, pem, sizeof pem, "CN=localhost", &ksrv, "CN=pgplex test CA", &kca, 0, 3);
    mkcert(&wrong_host, pem, sizeof pem, "CN=otherhost", &ksrv, "CN=pgplex test CA", &kca, 0, 4);
    mkcert(&wrong_ca, pem, sizeof pem, "CN=localhost", &ksrv, "CN=pgplex other CA", &kca2, 0, 5);

    char ca_file[64];
    snprintf(ca_file, sizeof ca_file, "/tmp/pgplex_metrics_ca_%d.pem", (int)getpid());
    FILE *f = fopen(ca_file, "w");
    CHECK(f != NULL);
    if (!f) return;
    fputs(pem_ca, f);
    fclose(f);

    int ver, hs_fail;
    pgx_metrics_stats st0, st1;
    pgx_metrics_get_stats(&st0);
    CHECK(tls_round(&ok, &ksrv, MBEDTLS_SSL_VERSION_TLS1_3, ca_file, &ver, &hs_fail) == 2);
    CHECK(ver == MBEDTLS_SSL_VERSION_TLS1_3);
    CHECK(tls_round(&ok, &ksrv, MBEDTLS_SSL_VERSION_TLS1_2, ca_file, &ver, &hs_fail) == 2);
    CHECK(ver == MBEDTLS_SSL_VERSION_TLS1_2);
    pgx_metrics_get_stats(&st1);
    CHECK(st1.sent == st0.sent + 4);

    /* certificate for another name, then one from a CA the client does not trust: no request may leave */
    CHECK(tls_round(&wrong_host, &ksrv, MBEDTLS_SSL_VERSION_TLS1_3, ca_file, &ver, &hs_fail) == 0);
    CHECK(hs_fail == 1);
    CHECK(tls_round(&wrong_ca, &ksrv, MBEDTLS_SSL_VERSION_TLS1_3, ca_file, &ver, &hs_fail) == 0);
    CHECK(hs_fail == 1);
    CHECK(tls_round(&wrong_ca, &ksrv, MBEDTLS_SSL_VERSION_TLS1_2, ca_file, &ver, &hs_fail) == 0);
    CHECK(hs_fail == 1);
    pgx_metrics_get_stats(&st0);
    CHECK(st0.sent == st1.sent && st0.failed == st1.failed + 3);

    unlink(ca_file);
    mbedtls_x509_crt_free(&ca);
    mbedtls_x509_crt_free(&ca2);
    mbedtls_x509_crt_free(&ok);
    mbedtls_x509_crt_free(&wrong_host);
    mbedtls_x509_crt_free(&wrong_ca);
    mbedtls_pk_free(&kca);
    mbedtls_pk_free(&kca2);
    mbedtls_pk_free(&ksrv);
}

int main(void)
{
    mbedtls_entropy_context ent;
    mbedtls_entropy_init(&ent);
    mbedtls_ctr_drbg_init(&rng);
    CHECK(mbedtls_ctr_drbg_seed(&rng, mbedtls_entropy_func, &ent, NULL, 0) == 0);
    CHECK(psa_crypto_init() == PSA_SUCCESS);

    /* nothing listens on port 9 of loopback: the sender only runs when a test flushes */
    pgx_influx_cfg c = cfg("http://127.0.0.1:9", NULL);
    pgx_metrics_configure_for_test(&c, "h 1", "Plex Media Server");
    test_escape_and_pct();
    test_aggregation();
    test_threads();
    test_overflow_accounting();
    test_http();
    test_fork();
    test_fork_fd();
    test_bad_response();
    test_rejected();
    test_tls();
    pgx_metrics_configure_for_test(NULL, NULL, NULL);
    TEST_DONE();
}
