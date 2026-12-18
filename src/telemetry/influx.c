/* InfluxDB v2 write client: HTTP/1.1 POST over TCP or TLS (mbedTLS), one keep-alive connection.
 * Only the metrics sender thread (and a fork child before it restarts) calls into this file, so its
 * state needs no locking.
 * SPDX-License-Identifier: LGPL-3.0-only */
#include "telemetry/metrics_internal.h"
#include "common/log.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>

#define CONNECT_TIMEOUT_MS 5000
#define IO_TIMEOUT_MS 10000

typedef struct { int tls; char host[256], port[8], path[512]; } url_parts;

static struct {
    int fd, tls, ssl_ready;
    char host[256], port[8];
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_x509_crt ca;
} cn = {.fd = -1};
static mbedtls_ctr_drbg_context drbg;
static int drbg_ready, psa_ready, failing;

/* First failure after a success is a warning, repeats only debug: the sender retries every interval. */
#define FAIL_LOG(...) do { int lvl_ = failing++ ? PGL_DEBUG : PGL_WARN; PGLOG(lvl_, "metrics", __VA_ARGS__); } while (0)

static int parse_url(const char *url, url_parts *u)
{
    memset(u, 0, sizeof *u);
    if (!strncmp(url, "https://", 8)) { u->tls = 1; url += 8; }
    else if (!strncmp(url, "http://", 7)) url += 7;
    else return 0;
    size_t alen = strcspn(url, "/?#");
    const char *end = url + alen, *pend;
    if (memchr(url, '@', alen)) return 0;    /* userinfo would leak into logs and Host */
    if (*url == '[') {
        pend = memchr(url, ']', alen);
        if (!pend) return 0;
        snprintf(u->host, sizeof u->host, "%.*s", (int)(pend - url - 1), url + 1);
        pend++;
    } else {
        pend = memchr(url, ':', alen);
        if (!pend) pend = end;
        snprintf(u->host, sizeof u->host, "%.*s", (int)(pend - url), url);
    }
    if (pend < end && *pend == ':') snprintf(u->port, sizeof u->port, "%.*s", (int)(end - pend - 1), pend + 1);
    else if (pend == end) snprintf(u->port, sizeof u->port, "%s", u->tls ? "443" : "80");
    else return 0;
    size_t plen = strcspn(end, "?#");
    while (plen && end[plen - 1] == '/') plen--;
    if (plen >= sizeof u->path) return 0;
    memcpy(u->path, end, plen);
    for (const char *p = u->host; *p; p++)
        if ((unsigned char)*p <= ' ') return 0;
    for (const char *p = u->path; *p; p++)
        if ((unsigned char)*p <= ' ') return 0;
    return u->host[0] && u->port[0] && strspn(u->port, "0123456789") == strlen(u->port);
}

static void urlenc(jbuf *b, const char *s)
{
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr("-_.~", c))
            jb_putc(b, (char)c);
        else
            jb_printf(b, "%%%02X", c);
    }
}

static int wait_fd(int fd, short ev, int ms)
{
    struct pollfd p = {fd, ev, 0};
    int r;
    do r = poll(&p, 1, ms); while (r < 0 && errno == EINTR);
    return r;
}

static int tcp_connect(const char *host, const char *port)
{
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_socktype = SOCK_STREAM;
    int fd = -1, rc = getaddrinfo(host, port, &hints, &res);
    if (rc) {
        FAIL_LOG("cannot resolve InfluxDB host %s: %s", host, gai_strerror(rc));
        return -1;
    }
    for (struct addrinfo *a = res; a && fd < 0; a = a->ai_next) {
        fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK, a->ai_protocol);
        if (fd < 0) continue;
        int r = connect(fd, a->ai_addr, a->ai_addrlen), err = 0;
        socklen_t el = sizeof err;
        if (r != 0 && errno == EINPROGRESS)
            r = wait_fd(fd, POLLOUT, CONNECT_TIMEOUT_MS) == 1 && getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && !err
                    ? 0 : -1;
        if (r != 0) { close(fd); fd = -1; continue; }
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
        struct timeval tv = {IO_TIMEOUT_MS / 1000, 0};
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    }
    freeaddrinfo(res);
    if (fd < 0) FAIL_LOG("cannot connect to InfluxDB at %s port %s", host, port);
    return fd;
}

static int bio_send(void *ctx, const unsigned char *b, size_t n)
{
    ssize_t w;
    do w = send(*(int *)ctx, b, n, MSG_NOSIGNAL); while (w < 0 && errno == EINTR);
    return w < 0 ? MBEDTLS_ERR_NET_SEND_FAILED : (int)w;
}

/* poll instead of mbedtls_net_recv_timeout: select() breaks on fds >= FD_SETSIZE, and Plex has many fds */
static int bio_recv(void *ctx, unsigned char *b, size_t n, uint32_t ms)
{
    int fd = *(int *)ctx;
    int r = wait_fd(fd, POLLIN, (int)ms);
    if (r == 0) return MBEDTLS_ERR_SSL_TIMEOUT;
    if (r < 0) return MBEDTLS_ERR_NET_RECV_FAILED;
    ssize_t g;
    do g = recv(fd, b, n, 0); while (g < 0 && errno == EINTR);
    return g < 0 ? MBEDTLS_ERR_NET_RECV_FAILED : (int)g;
}

static int getrandom_entropy(void *ctx, unsigned char *out, size_t len)
{
    (void)ctx;
    while (len) {
        ssize_t r = getrandom(out, len, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return MBEDTLS_ERR_CTR_DRBG_ENTROPY_SOURCE_FAILED;
        out += r;
        len -= (size_t)r;
    }
    return 0;
}

static void conn_close(int notify)
{
    if (cn.ssl_ready) {
        if (notify) mbedtls_ssl_close_notify(&cn.ssl);
        mbedtls_ssl_free(&cn.ssl);
        mbedtls_ssl_config_free(&cn.conf);
        mbedtls_x509_crt_free(&cn.ca);
        cn.ssl_ready = 0;
    }
    if (cn.fd >= 0) close(cn.fd);
    cn.fd = -1;
}

void pgx_influx_reset(int after_fork)
{
    if (!after_fork) {
        conn_close(1);
        return;
    }
    /* The parent's thread may have been inside mbedTLS at fork time: forget its objects without
     * touching them (leaks a few KiB once per forked child), and never reuse its RNG state. */
    if (cn.fd >= 0) close(cn.fd);
    memset(&cn, 0, sizeof cn);
    cn.fd = -1;
    memset(&drbg, 0, sizeof drbg);
    drbg_ready = 0;
    if (psa_ready) mbedtls_psa_crypto_free();
    psa_ready = 0;
}

static void tls_err(const char *what, const char *host, int rc)
{
    char e[160];
    mbedtls_strerror(rc, e, sizeof e);
    FAIL_LOG("%s with InfluxDB host %s failed: %s", what, host, e);
}

static int conn_open(const url_parts *u, const char *ca)
{
    int fd = tcp_connect(u->host, u->port);
    if (fd < 0) return -1;
    cn.fd = fd;
    cn.tls = u->tls;
    snprintf(cn.host, sizeof cn.host, "%s", u->host);
    snprintf(cn.port, sizeof cn.port, "%s", u->port);
    if (!u->tls) return 0;

    int rc;
    if (!psa_ready) {
        /* TLS 1.3 in mbedTLS 3.6 runs on PSA even without MBEDTLS_USE_PSA_CRYPTO */
        if (psa_crypto_init() != PSA_SUCCESS) { FAIL_LOG("psa_crypto_init failed"); goto fail; }
        psa_ready = 1;
    }
    if (!drbg_ready) {
        mbedtls_ctr_drbg_init(&drbg);
        if ((rc = mbedtls_ctr_drbg_seed(&drbg, getrandom_entropy, NULL, (const unsigned char *)"pgplex-metrics", 14))) {
            tls_err("DRBG seed", u->host, rc);
            mbedtls_ctr_drbg_free(&drbg);
            goto fail;
        }
        drbg_ready = 1;
    }
    mbedtls_x509_crt_init(&cn.ca);
    mbedtls_ssl_config_init(&cn.conf);
    mbedtls_ssl_init(&cn.ssl);
    cn.ssl_ready = 1;
    if ((rc = mbedtls_x509_crt_parse_file(&cn.ca, ca)) < 0) {
        char e[160];
        mbedtls_strerror(rc, e, sizeof e);
        FAIL_LOG("cannot load CA bundle %s: %s", ca, e);
        goto fail;
    }
    if ((rc = mbedtls_ssl_config_defaults(&cn.conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                          MBEDTLS_SSL_PRESET_DEFAULT))) {
        tls_err("TLS setup", u->host, rc);
        goto fail;
    }
    mbedtls_ssl_conf_authmode(&cn.conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&cn.conf, &cn.ca, NULL);
    mbedtls_ssl_conf_rng(&cn.conf, mbedtls_ctr_drbg_random, &drbg);
    mbedtls_ssl_conf_min_tls_version(&cn.conf, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_read_timeout(&cn.conf, IO_TIMEOUT_MS);
    if ((rc = mbedtls_ssl_setup(&cn.ssl, &cn.conf)) || (rc = mbedtls_ssl_set_hostname(&cn.ssl, u->host))) {
        tls_err("TLS setup", u->host, rc);
        goto fail;
    }
    mbedtls_ssl_set_bio(&cn.ssl, &cn.fd, bio_send, NULL, bio_recv);
    while ((rc = mbedtls_ssl_handshake(&cn.ssl)) == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {}
    if (rc) {
        uint32_t flags = mbedtls_ssl_get_verify_result(&cn.ssl);
        if (flags && flags != (uint32_t)-1) {
            char v[256];
            mbedtls_x509_crt_verify_info(v, sizeof v, "", flags);
            v[strcspn(v, "\n")] = 0;
            FAIL_LOG("InfluxDB certificate of %s rejected: %s", u->host, v);
        } else {
            tls_err("TLS handshake", u->host, rc);
        }
        goto fail;
    }
    return 0;
fail:
    conn_close(0);
    return -1;
}

static int io_write(const char *p, size_t n)
{
    while (n) {
        int w;
        if (cn.tls) {
            w = mbedtls_ssl_write(&cn.ssl, (const unsigned char *)p, n);
            if (w == MBEDTLS_ERR_SSL_WANT_READ || w == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        } else {
            w = bio_send(&cn.fd, (const unsigned char *)p, n);
        }
        if (w <= 0) return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

/* > 0 bytes, 0 on orderly close, < 0 on error or timeout */
static int io_read(char *p, size_t n)
{
    if (!cn.tls) return bio_recv(&cn.fd, (unsigned char *)p, n, IO_TIMEOUT_MS);
    for (;;) {
        int r = mbedtls_ssl_read(&cn.ssl, (unsigned char *)p, n);
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE ||
            r == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET)
            continue;
        return r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY ? 0 : r;
    }
}

/* Reads one response; returns the status or -1. *keep = 0 when the connection cannot be reused. */
static int read_response(int *keep)
{
    char buf[4096];
    size_t have = 0;
    const char *eoh;
    while (!(eoh = memmem(buf, have, "\r\n\r\n", 4))) {
        if (have >= sizeof buf - 1) return -1;
        int r = io_read(buf + have, sizeof buf - 1 - have);
        if (r <= 0) return -1;
        have += (size_t)r;
    }
    buf[have] = 0;
    /* the header scan below uses str* functions, which stop at a NUL */
    if (have < 12 || strncmp(buf, "HTTP/1.", 7) || memchr(buf, 0, (size_t)(eoh - buf))) return -1;
    int status = atoi(buf + 9);
    *keep = buf[7] == '1';
    long long clen = -1;
    for (const char *l = strstr(buf, "\r\n") + 2; l < eoh; l = strstr(l, "\r\n") + 2) {
        if (!strncasecmp(l, "content-length:", 15)) clen = strtoll(l + 15, NULL, 10);
        else if (!strncasecmp(l, "connection:", 11) && strncasecmp(l + 11 + strspn(l + 11, " \t"), "close", 5) == 0)
            *keep = 0;
        else if (!strncasecmp(l, "transfer-encoding:", 18)) *keep = 0;   /* body length unknown to us */
    }
    const char *body = eoh + 4;
    size_t got = have - (size_t)(body - buf);
    if (clen < 0) {
        if (status != 204 && status != 304) *keep = 0;
    } else {
        /* drain the body so the next request starts at a response boundary */
        long long left = clen - (long long)got;
        char sink[1024];
        while (left > 0) {
            int r = io_read(sink, left < (long long)sizeof sink ? (size_t)left : sizeof sink);
            if (r <= 0) { *keep = 0; break; }
            left -= r;
        }
    }
    if (status < 200 || status >= 300) {
        size_t n = got < 200 ? got : 200;
        if (clen >= 0 && (long long)n > clen) n = (size_t)clen;
        FAIL_LOG("InfluxDB write to %s answered HTTP %d: %.*s", cn.host, status, (int)n, body);
    }
    return status;
}

int pgx_influx_write(const pgx_influx_cfg *c, const char *body, size_t len)
{
    url_parts u;
    if (!parse_url(c->url, &u)) {
        FAIL_LOG("PGPLEX_INFLUX_URL is not a valid http(s)://host[:port][/path] URL");
        return -1;
    }
    if (strpbrk(c->token, "\r\n")) {
        FAIL_LOG("PGPLEX_INFLUX_TOKEN contains a line break");
        return -1;
    }
    if (cn.fd >= 0 && (cn.tls != u.tls || strcmp(cn.host, u.host) || strcmp(cn.port, u.port))) conn_close(1);

    jbuf h;
    jb_init(&h);
    jb_printf(&h, "POST %s/api/v2/write?org=", u.path);
    urlenc(&h, c->org);
    jb_puts(&h, "&bucket=");
    urlenc(&h, c->bucket);
    int v6 = strchr(u.host, ':') != NULL;
    int dflt = !strcmp(u.port, u.tls ? "443" : "80");
    jb_printf(&h, "&precision=ns HTTP/1.1\r\nHost: %s%s%s%s%s\r\n", v6 ? "[" : "", u.host, v6 ? "]" : "",
              dflt ? "" : ":", dflt ? "" : u.port);
    if (c->token[0]) jb_printf(&h, "Authorization: Token %s\r\n", c->token);
    jb_printf(&h, "Content-Type: text/plain; charset=utf-8\r\nContent-Length: %zu\r\n"
                  "User-Agent: pgplex/%s\r\n\r\n", len, PGPLEX_VERSION);

    int status = -1;
    for (int attempt = 0; attempt < 2 && !h.oom; attempt++) {
        int reused = cn.fd >= 0, keep = 1;
        if (!reused && conn_open(&u, c->ca) != 0) break;
        status = io_write(h.p, h.len) == 0 && io_write(body, len) == 0 ? read_response(&keep) : -1;
        if (status >= 0) {
            if (!keep) conn_close(1);
            break;
        }
        conn_close(0);
        /* An idle keep-alive connection may have been closed by the server: retry once on a new one.
         * A duplicate write is harmless, points with the same series and timestamp overwrite. */
        if (reused) continue;
        FAIL_LOG("no HTTP response from InfluxDB host %s", u.host);
        break;
    }
    if (h.p) explicit_bzero(h.p, h.len);    /* holds the token */
    jb_free(&h);
    if (status >= 200 && status < 300) {
        if (failing) PGLOG(PGL_INFO, "metrics", "InfluxDB writes to %s work again", u.host);
        failing = 0;
    }
    return status;
}
