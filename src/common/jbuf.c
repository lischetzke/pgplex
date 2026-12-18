/* SPDX-License-Identifier: LGPL-3.0-only */
#include "common/jbuf.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

void jb_init(jbuf *b) { b->p = NULL; b->len = b->cap = 0; b->oom = 0; }
void jb_free(jbuf *b) { free(b->p); jb_init(b); }
void jb_reset(jbuf *b) { b->len = 0; if (b->p) b->p[0] = 0; b->oom = 0; }

static int grow(jbuf *b, size_t extra)
{
    if (b->oom) return 0;
    if (b->len + extra + 1 <= b->cap) return 1;
    size_t nc = b->cap ? b->cap * 2 : 256;
    while (nc < b->len + extra + 1) nc *= 2;
    char *np = realloc(b->p, nc);
    if (!np) { b->oom = 1; return 0; }
    b->p = np; b->cap = nc;
    return 1;
}

char *jb_take(jbuf *b)
{
    if (!b->p && !grow(b, 0)) return NULL;
    b->p[b->len] = 0;
    char *r = b->p;
    jb_init(b);
    return r;
}

void jb_putn(jbuf *b, const char *s, size_t n)
{
    if (!grow(b, n)) return;
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = 0;
}
void jb_putc(jbuf *b, char c) { jb_putn(b, &c, 1); }
void jb_puts(jbuf *b, const char *s) { jb_putn(b, s, strlen(s)); }

void jb_vprintf(jbuf *b, const char *fmt, va_list ap)
{
    va_list cp;
    va_copy(cp, ap);
    int n = vsnprintf(NULL, 0, fmt, cp);
    va_end(cp);
    if (n < 0 || !grow(b, (size_t)n)) return;
    vsnprintf(b->p + b->len, (size_t)n + 1, fmt, ap);
    b->len += (size_t)n;
}

void jb_printf(jbuf *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    jb_vprintf(b, fmt, ap);
    va_end(ap);
}

/* Length of a valid UTF-8 sequence starting at s (max n bytes), 0 if invalid. */
static size_t utf8_len(const unsigned char *s, size_t n)
{
    if (s[0] < 0x80) return 1;
    size_t need = (s[0] & 0xE0) == 0xC0 ? 2 : (s[0] & 0xF0) == 0xE0 ? 3 : (s[0] & 0xF8) == 0xF0 ? 4 : 0;
    if (!need || need > n) return 0;
    for (size_t i = 1; i < need; i++)
        if ((s[i] & 0xC0) != 0x80) return 0;
    return need;
}

void jb_json_str(jbuf *b, const char *s, long n)
{
    static const char hex[] = "0123456789abcdef";
    if (!s) { jb_puts(b, "null"); return; }
    size_t len = n < 0 ? strlen(s) : (size_t)n;
    const unsigned char *u = (const unsigned char *)s;
    jb_putc(b, '"');
    for (size_t i = 0; i < len;) {
        unsigned char c = u[i];
        if (c == '"' || c == '\\') { char e[2] = {'\\', (char)c}; jb_putn(b, e, 2); i++; }
        else if (c == '\n') { jb_putn(b, "\\n", 2); i++; }
        else if (c == '\r') { jb_putn(b, "\\r", 2); i++; }
        else if (c == '\t') { jb_putn(b, "\\t", 2); i++; }
        else if (c < 0x20 || c == 0x7f) {
            char e[6] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 15]};
            jb_putn(b, e, 6); i++;
        } else if (c < 0x80) { jb_putc(b, (char)c); i++; }
        else {
            size_t l = utf8_len(u + i, len - i);
            if (l) { jb_putn(b, (const char *)u + i, l); i += l; }
            else { char e[6] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 15]}; jb_putn(b, e, 6); i++; }
        }
    }
    jb_putc(b, '"');
}

void jb_key(jbuf *b, const char *key)
{
    if (b->len && b->p[b->len - 1] != '{' && b->p[b->len - 1] != '[') jb_putc(b, ',');
    jb_json_str(b, key, -1);
    jb_putc(b, ':');
}
void jb_kv_str(jbuf *b, const char *key, const char *val) { jb_key(b, key); jb_json_str(b, val, -1); }
void jb_kv_int(jbuf *b, const char *key, int64_t val) { jb_key(b, key); jb_printf(b, "%lld", (long long)val); }
void jb_kv_dbl(jbuf *b, const char *key, double val)
{
    jb_key(b, key);
    if (isfinite(val)) jb_printf(b, "%.17g", val);
    else jb_puts(b, "null");
}

void jb_hex(jbuf *b, const void *data, size_t n)
{
    static const char hex[] = "0123456789abcdef";
    const unsigned char *d = data;
    if (!grow(b, n * 2)) return;
    for (size_t i = 0; i < n; i++) {
        b->p[b->len++] = hex[d[i] >> 4];
        b->p[b->len++] = hex[d[i] & 15];
    }
    b->p[b->len] = 0;
}
