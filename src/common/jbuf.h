/* pgplex - small growable string buffer with JSON helpers.
 * SPDX-License-Identifier: LGPL-3.0-only */
#ifndef PGPLEX_JBUF_H
#define PGPLEX_JBUF_H
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>

typedef struct {
    char  *p;
    size_t len, cap;
    int    oom;          /* sticky: an allocation failed, content is truncated */
} jbuf;

void jb_init(jbuf *b);
void jb_free(jbuf *b);
void jb_reset(jbuf *b);
char *jb_take(jbuf *b);                  /* caller owns result (NUL-terminated), buffer is reset */
void jb_putc(jbuf *b, char c);
void jb_puts(jbuf *b, const char *s);
void jb_putn(jbuf *b, const char *s, size_t n);
void jb_printf(jbuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void jb_vprintf(jbuf *b, const char *fmt, va_list ap);
/* JSON string literal incl. quotes; n<0 means strlen. Invalid UTF-8 bytes become \u00XX. */
void jb_json_str(jbuf *b, const char *s, long n);
/* ,"key": prefix helpers for building "k":v lists (comma added when buffer is non-empty). */
void jb_key(jbuf *b, const char *key);
void jb_kv_str(jbuf *b, const char *key, const char *val);
void jb_kv_int(jbuf *b, const char *key, int64_t val);
void jb_kv_dbl(jbuf *b, const char *key, double val);
void jb_hex(jbuf *b, const void *data, size_t n);

#endif
