/* Arena allocator, keyword table and the SQLite tokenizer.
 * SPDX-License-Identifier: LGPL-3.0-only */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "translate/tr.h"

/* ---- arena ---- */
struct ablock { ablock *next; size_t used, cap; max_align_t data[]; };

void *ar_alloc(arena *a, size_t n)
{
    n = (n + 15) & ~(size_t)15;
    ablock *b = a->head;
    if (!b || b->cap - b->used < n) {
        size_t cap = n > 16384 ? n : 16384;
        b = malloc(sizeof(ablock) + cap);
        if (!b) abort();   /* out of memory in a translation: nothing sensible to do */
        b->next = a->head; b->used = 0; b->cap = cap;
        a->head = b;
    }
    void *p = (char *)b->data + b->used;
    b->used += n;
    memset(p, 0, n);
    return p;
}

char *ar_strndup(arena *a, const char *s, size_t n)
{
    char *p = ar_alloc(a, n + 1);
    memcpy(p, s, n);
    p[n] = 0;
    return p;
}

char *ar_strdup(arena *a, const char *s) { return ar_strndup(a, s, strlen(s)); }

void ar_free(arena *a)
{
    while (a->head) { ablock *n = a->head->next; free(a->head); a->head = n; }
}

void vec_push(arena *a, vec *v, void *p)
{
    if (v->n == v->cap) {
        int cap = v->cap ? v->cap * 2 : 8;
        void **nv = ar_alloc(a, sizeof(void *) * (size_t)cap);
        if (v->n) memcpy(nv, v->v, sizeof(void *) * (size_t)v->n);
        v->v = nv; v->cap = cap;
    }
    v->v[v->n++] = p;
}

/* ---- keywords ---- */
static const struct { const char *name; int flags; } kwtab[] = {
    { "", 0 },
#define X(k, f) { #k, f },
    KEYWORDS(X)
#undef X
};

int kw_fallback(int kw) { return kw > 0 && kw < K__COUNT ? kwtab[kw].flags : 0; }

static int upc(int c) { return c >= 'a' && c <= 'z' ? c - 32 : c; }

int kw_lookup(const char *z, int n)
{
    if (n < 2 || n > 17) return 0;
    char u[18];
    for (int i = 0; i < n; i++) u[i] = (char)upc((unsigned char)z[i]);
    int lo = 1, hi = K__COUNT - 1;   /* the table is in strcmp order */
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        int r = strncmp(kwtab[mid].name, u, (size_t)n);
        if (r == 0) r = kwtab[mid].name[n] ? 1 : 0;
        if (r == 0) return mid;
        if (r < 0) lo = mid + 1; else hi = mid - 1;
    }
    return 0;
}

/* ---- tokenizer (mirrors sqlite3GetToken) ---- */
static int idchar(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '$' || c >= 0x80; }
static int digit(int c) { return c >= '0' && c <= '9'; }
static int xdigit(int c) { return digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
static int space(int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r'; }

int sql_token(const char *z0, const char *end, int *type)
{
    const unsigned char *z = (const unsigned char *)z0, *e = (const unsigned char *)end;
    if (z >= e) { *type = TK_EOF; return 0; }
#define AT(i) (z + (i) < e ? z[i] : 0)
    int c = z[0], i;
    if (space(c)) {
        for (i = 1; space(AT(i)); i++) {}
        *type = -1; return i;
    }
    switch (c) {
    case '-':
        if (AT(1) == '-') { for (i = 2; z + i < e && z[i] != '\n'; i++) {} *type = -1; return i; }
        if (AT(1) == '>') { if (AT(2) == '>') { *type = TK_PTR2; return 3; } *type = TK_PTR; return 2; }
        *type = TK_MINUS; return 1;
    case '(': *type = TK_LP; return 1;
    case ')': *type = TK_RP; return 1;
    case ';': *type = TK_SEMI; return 1;
    case '+': *type = TK_PLUS; return 1;
    case '*': *type = TK_STAR; return 1;
    case '%': *type = TK_REM; return 1;
    case ',': *type = TK_COMMA; return 1;
    case '&': *type = TK_BITAND; return 1;
    case '~': *type = TK_BITNOT; return 1;
    case '/':
        if (AT(1) != '*') { *type = TK_SLASH; return 1; }
        for (i = 3; z + i < e && !(z[i - 1] == '*' && z[i] == '/'); i++) {}
        if (z + i < e) i++;
        *type = -1; return i > (int)(e - z) ? (int)(e - z) : i;
    case '=': *type = TK_EQ; return AT(1) == '=' ? 2 : 1;
    case '<':
        if (AT(1) == '=') { *type = TK_LE; return 2; }
        if (AT(1) == '>') { *type = TK_NE; return 2; }
        if (AT(1) == '<') { *type = TK_LSHIFT; return 2; }
        *type = TK_LT; return 1;
    case '>':
        if (AT(1) == '=') { *type = TK_GE; return 2; }
        if (AT(1) == '>') { *type = TK_RSHIFT; return 2; }
        *type = TK_GT; return 1;
    case '!':
        if (AT(1) != '=') { *type = TK_ILLEGAL; return 1; }
        *type = TK_NE; return 2;
    case '|':
        if (AT(1) != '|') { *type = TK_BITOR; return 1; }
        *type = TK_CONCAT; return 2;
    case '`': case '\'': case '"': {
        int q = c;
        for (i = 1; z + i < e; i++) {
            if (z[i] == q) { if (AT(i + 1) == q) i++; else break; }
        }
        if (z + i >= e) { *type = TK_ILLEGAL; return i; }
        *type = q == '\'' ? TK_STRING : TK_QID;
        return i + 1;
    }
    case '.':
        if (!digit(AT(1))) { *type = TK_DOT; return 1; }
        /* fall through: number like .5 */
        /* FALLTHRU */
    case '0': case '1': case '2': case '3': case '4': case '5': case '6': case '7': case '8': case '9': {
        *type = TK_INTEGER;
        if (c == '0' && (AT(1) == 'x' || AT(1) == 'X') && xdigit(AT(2))) {
            for (i = 3; xdigit(AT(i)) || (AT(i) == '_' && xdigit(AT(i + 1))); i++) {}
        } else {
            for (i = 0; digit(AT(i)) || (AT(i) == '_' && i > 0 && digit(AT(i + 1))); i++) {}
            if (AT(i) == '.') {
                i++;
                while (digit(AT(i)) || (AT(i) == '_' && digit(AT(i + 1)))) i++;
                *type = TK_FLOAT;
            }
            if ((AT(i) == 'e' || AT(i) == 'E') &&
                (digit(AT(i + 1)) || ((AT(i + 1) == '+' || AT(i + 1) == '-') && digit(AT(i + 2))))) {
                i += 2;
                while (digit(AT(i))) i++;
                *type = TK_FLOAT;
            }
        }
        while (idchar(AT(i))) { *type = TK_ILLEGAL; i++; }
        return i;
    }
    case '[':
        for (i = 1; z + i < e && z[i] != ']'; i++) {}
        if (z + i >= e) { *type = TK_ILLEGAL; return i; }
        *type = TK_QID; return i + 1;
    case '?':
        for (i = 1; digit(AT(i)); i++) {}
        *type = TK_VARIABLE; return i;
    case '$': case '@': case ':': case '#': {
        int n = 0;
        for (i = 1; z + i < e; i++) {
            if (idchar(z[i])) n++;
            else if (c == '$' && z[i] == ':' && AT(i + 1) == ':') { i++; }
            else break;
        }
        *type = n ? TK_VARIABLE : TK_ILLEGAL;
        return i;
    }
    case 'x': case 'X':
        if (AT(1) == '\'') {
            *type = TK_BLOB;
            for (i = 2; xdigit(AT(i)); i++) {}
            if (AT(i) != '\'' || i % 2) {
                *type = TK_ILLEGAL;
                while (z + i < e && z[i] != '\'') i++;
            }
            if (z + i < e) i++;
            return i;
        }
        /* FALLTHRU */
    default:
        if (!idchar(c) || digit(c) || c == '$') { *type = TK_ILLEGAL; return 1; }
        for (i = 1; idchar(AT(i)); i++) {}
        *type = TK_ID;
        return i;
    }
#undef AT
}
