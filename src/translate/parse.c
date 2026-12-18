/* Recursive-descent parser for SQLite's SQL dialect, producing the AST in tr.h.
 * SPDX-License-Identifier: LGPL-3.0-only */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "translate/tr.h"

void parser_init(parser *p, arena *a, const char *sql, const char *end)
{
    memset(p, 0, sizeof *p);
    p->a = a; p->sql = sql; p->end = end; p->tokend = sql;
}

void perr(parser *p, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(p->err, sizeof p->err, fmt, ap);
    va_end(ap);
    longjmp(p->jb, 1);
}

/* ---- token stream (lazy) ---- */
static token *tk(parser *p, int ahead)
{
    int want = p->pos + ahead;
    while (p->ntok <= want) {
        token t = { TK_EOF, 0, p->end, 0 };
        for (;;) {
            int ty, n = sql_token(p->tokend, p->end, &ty);
            if (n == 0) { t.z = p->end; break; }
            const char *z = p->tokend;
            p->tokend += n;
            if (ty < 0) continue;
            t.type = ty; t.z = z; t.n = n;
            if (ty == TK_ID) t.kw = kw_lookup(z, n);
            break;
        }
        if (p->ntok == p->captok) {
            int cap = p->captok ? p->captok * 2 : 64;
            token *nt = ar_alloc(p->a, sizeof(token) * (size_t)cap);
            if (p->ntok) memcpy(nt, p->toks, sizeof(token) * (size_t)p->ntok);
            p->toks = nt; p->captok = cap;
        }
        p->toks[p->ntok++] = t;
        if (t.type == TK_EOF) {
            while (p->ntok <= want) {   /* pad with EOF */
                if (p->ntok == p->captok) break;
                p->toks[p->ntok++] = t;
            }
            if (p->ntok <= want) continue;
        }
    }
    return &p->toks[want];
}
#define CUR (tk(p, 0))
static token *adv(parser *p) { token *t = tk(p, 0); if (t->type != TK_EOF) p->pos++; return t; }
static int is_kw(parser *p, int ahead, int kw) { token *t = tk(p, ahead); return t->type == TK_ID && t->kw == kw; }
static int accept_kw(parser *p, int kw) { if (is_kw(p, 0, kw)) { p->pos++; return 1; } return 0; }
static int accept(parser *p, int type) { if (CUR->type == type) { p->pos++; return 1; } return 0; }

static void synerr(parser *p) __attribute__((noreturn));
static void synerr(parser *p)
{
    token *t = CUR;
    if (t->type == TK_EOF) perr(p, "incomplete input");
    if (t->type == TK_ILLEGAL) perr(p, "unrecognized token: \"%.*s\"", t->n > 60 ? 60 : t->n, t->z);
    perr(p, "near \"%.*s\": syntax error", t->n > 60 ? 60 : t->n, t->z);
}
static void expect_kw(parser *p, int kw) { if (!accept_kw(p, kw)) synerr(p); }
static void expect(parser *p, int type) { if (!accept(p, type)) synerr(p); }
static const char *prev_end(parser *p) { token *t = &p->toks[p->pos - 1]; return t->z + t->n; }

char *unquote(arena *a, const char *z, int n)
{
    if (n >= 2 && (z[0] == '"' || z[0] == '\'' || z[0] == '`' || z[0] == '[')) {
        char q = z[0] == '[' ? ']' : z[0];
        char *r = ar_alloc(a, (size_t)n), *o = r;
        for (int i = 1; i < n - 1; i++) {
            *o++ = z[i];
            if (z[i] == q && q != ']' && i + 1 < n - 1 && z[i + 1] == q) i++;
        }
        *o = 0;
        return r;
    }
    return ar_strndup(a, z, (size_t)n);
}

/* identifier usable as a name: ID (incl. fallback keywords) or quoted; strict: no STRING/JOIN_KW */
static int is_id_tok(token *t, int strict)
{
    if (t->type == TK_QID) return 1;
    if (t->type == TK_ID) {
        if (!t->kw) return 1;
        int f = kw_fallback(t->kw);
        if (f == 1) return 1;
        if (f == 2 && !strict) return 1;
        return 0;
    }
    if (t->type == TK_STRING && !strict) return 1;
    return 0;
}
static const char *name_tok(parser *p, int strict)
{
    token *t = CUR;
    if (!is_id_tok(t, strict)) synerr(p);
    p->pos++;
    return unquote(p->a, t->z, t->n);
}
static const char *nm(parser *p) { return name_tok(p, 0); }

static expr *mk(parser *p, int kind)
{
    expr *e = ar_alloc(p->a, sizeof *e);
    e->kind = kind;
    e->colidx = -3;
    e->fn = -1;
    e->pos = CUR->z;
    return e;
}

static select *parse_select(parser *p);
static expr *parse_expr(parser *p);
static expr *parse_binary(parser *p, int minprec);
static stmt *parse_cmd(parser *p);
static void parse_window_spec(parser *p, window *w);

static int starts_select(parser *p, int ahead)
{
    return is_kw(p, ahead, K_SELECT) || is_kw(p, ahead, K_VALUES) || is_kw(p, ahead, K_WITH);
}

/* ---- parameters ---- */
static int param_index(parser *p, token *t)
{
    if (t->z[0] == '?') {
        if (t->n == 1) return ++p->nvar;
        long v = 0;   /* tokens are not NUL-terminated: never read past t->n */
        for (int i = 1; i < t->n && v <= 32766; i++) v = v * 10 + (t->z[i] - '0');
        if (v < 1 || v > 32766) perr(p, "variable number must be between ?1 and ?32766");
        if (v > p->nvar) p->nvar = (int)v;
        return (int)v;
    }
    for (int i = 0; i < p->nvnames; i++)
        if ((int)strlen(p->vnames[i]) == t->n && !memcmp(p->vnames[i], t->z, (size_t)t->n)) return p->vidx[i];
    if (p->nvnames == p->capvnames) {
        int cap = p->capvnames ? p->capvnames * 2 : 16;
        const char **nv = ar_alloc(p->a, sizeof(char *) * (size_t)cap);
        int *ni = ar_alloc(p->a, sizeof(int) * (size_t)cap);
        if (p->nvnames) { memcpy(nv, p->vnames, sizeof(char *) * (size_t)p->nvnames); memcpy(ni, p->vidx, sizeof(int) * (size_t)p->nvnames); }
        p->vnames = nv; p->vidx = ni; p->capvnames = cap;
    }
    p->vnames[p->nvnames] = ar_strndup(p->a, t->z, (size_t)t->n);
    p->vidx[p->nvnames++] = ++p->nvar;
    return p->nvar;
}

/* ---- expressions ---- */
static expr **expr_list(parser *p, int *n)
{
    vec v = { 0 };
    do vec_push(p->a, &v, parse_expr(p)); while (accept(p, TK_COMMA));
    *n = v.n;
    return (expr **)v.v;
}

static ordterm *order_list(parser *p, int *n)
{
    vec v = { 0 };
    do {
        ordterm *o = ar_alloc(p->a, sizeof *o);
        o->e = parse_expr(p);
        if (accept_kw(p, K_DESC)) o->desc = 1; else accept_kw(p, K_ASC);
        if (accept_kw(p, K_NULLS)) {
            if (accept_kw(p, K_FIRST)) o->nulls = 1;
            else { expect_kw(p, K_LAST); o->nulls = 2; }
        }
        vec_push(p->a, &v, o);
    } while (accept(p, TK_COMMA));
    ordterm *r = ar_alloc(p->a, sizeof(ordterm) * (size_t)(v.n ? v.n : 1));
    for (int i = 0; i < v.n; i++) r[i] = *(ordterm *)v.v[i];
    *n = v.n;
    return r;
}

static const char *type_token(parser *p)
{
    token *first = CUR;
    int any = 0;
    while (CUR->type == TK_STRING || (is_id_tok(CUR, 1) && !is_kw(p, 0, K_GENERATED))) { p->pos++; any = 1; }
    if (!any) return "";
    if (accept(p, TK_LP)) {
        int depth = 1;
        while (depth > 0) {
            token *t = adv(p);
            if (t->type == TK_EOF) synerr(p);
            if (t->type == TK_LP) depth++;
            else if (t->type == TK_RP) depth--;
        }
    }
    return ar_strndup(p->a, first->z, (size_t)(prev_end(p) - first->z));
}

static srcitem *parse_intab(parser *p)
{
    srcitem *s = ar_alloc(p->a, sizeof *s);
    s->namepos = CUR->z;
    s->name = nm(p);
    if (accept(p, TK_DOT)) { s->db = s->name; s->name = nm(p); }
    if (accept(p, TK_LP)) {
        s->isfunc = 1;
        if (!accept(p, TK_RP)) { s->fargs = expr_list(p, &s->nfargs); expect(p, TK_RP); }
    }
    return s;
}

static expr *parse_function(parser *p, token *name)
{
    expr *e = mk(p, E_FUNC);
    e->pos = name->z;
    e->z = unquote(p->a, name->z, name->n);
    e->n = (int)strlen(e->z);
    expect(p, TK_LP);
    if (accept(p, TK_STAR)) e->star = 1;
    else if (CUR->type != TK_RP) {
        if (accept_kw(p, K_DISTINCT)) e->distinct = 1; else accept_kw(p, K_ALL);
        e->list = expr_list(p, &e->nlist);
        if (accept_kw(p, K_ORDER)) { expect_kw(p, K_BY); e->aorder = order_list(p, &e->naorder); }
    }
    expect(p, TK_RP);
    if (is_kw(p, 0, K_FILTER) && tk(p, 1)->type == TK_LP) {
        p->pos += 2;
        expect_kw(p, K_WHERE);
        e->filter = parse_expr(p);
        expect(p, TK_RP);
    }
    if (is_kw(p, 0, K_OVER) && (tk(p, 1)->type == TK_LP || is_id_tok(tk(p, 1), 1))) {
        p->pos++;
        e->over = ar_alloc(p->a, sizeof(window));
        if (accept(p, TK_LP)) { parse_window_spec(p, e->over); expect(p, TK_RP); }
        else e->over->name = nm(p);
    }
    return e;
}

static int frame_bound(parser *p, expr **ex)
{
    if (accept_kw(p, K_UNBOUNDED)) {
        if (accept_kw(p, K_PRECEDING)) return 1;
        expect_kw(p, K_FOLLOWING); return 5;
    }
    if (accept_kw(p, K_CURRENT)) { expect_kw(p, K_ROW); return 3; }
    *ex = parse_binary(p, 5);
    if (accept_kw(p, K_PRECEDING)) return 2;
    expect_kw(p, K_FOLLOWING); return 4;
}

static void parse_window_spec(parser *p, window *w)
{
    if (is_id_tok(CUR, 1) && !is_kw(p, 0, K_PARTITION) && !is_kw(p, 0, K_ORDER) && !is_kw(p, 0, K_RANGE) &&
        !is_kw(p, 0, K_ROWS) && !is_kw(p, 0, K_GROUPS))
        w->name = nm(p);
    if (accept_kw(p, K_PARTITION)) { expect_kw(p, K_BY); w->part = expr_list(p, &w->npart); }
    if (accept_kw(p, K_ORDER)) { expect_kw(p, K_BY); w->order = order_list(p, &w->norder); }
    if (is_kw(p, 0, K_RANGE) || is_kw(p, 0, K_ROWS) || is_kw(p, 0, K_GROUPS)) {
        w->has_frame = 1;
        w->f_type = adv(p)->kw;
        if (accept_kw(p, K_BETWEEN)) {
            w->f_start_kind = frame_bound(p, &w->f_start);
            expect_kw(p, K_AND);
            w->f_end_kind = frame_bound(p, &w->f_end);
        } else w->f_start_kind = frame_bound(p, &w->f_start);
        if (accept_kw(p, K_EXCLUDE)) {
            if (accept_kw(p, K_NO)) { expect_kw(p, K_OTHERS); w->f_exclude = 1; }
            else if (accept_kw(p, K_CURRENT)) { expect_kw(p, K_ROW); w->f_exclude = 2; }
            else if (accept_kw(p, K_GROUP)) w->f_exclude = 3;
            else { expect_kw(p, K_TIES); w->f_exclude = 4; }
        }
    }
}

static expr *parse_primary(parser *p)
{
    token *t = CUR;
    expr *e;
    switch (t->type) {
    case TK_INTEGER: case TK_FLOAT:
        e = mk(p, t->type == TK_INTEGER ? E_INT : E_FLOAT);
        e->z = t->z; e->n = t->n; p->pos++;
        return e;
    case TK_BLOB:
        e = mk(p, E_BLOB); e->z = t->z; e->n = t->n; p->pos++;
        return e;
    case TK_VARIABLE:
        e = mk(p, E_PARAM); e->z = t->z; e->n = t->n; e->param = param_index(p, t); p->pos++;
        return e;
    case TK_STRING:
        if (tk(p, 1)->type == TK_DOT) break;
        e = mk(p, E_STR); e->z = t->z; e->n = t->n; p->pos++;
        return e;
    case TK_LP:
        p->pos++;
        if (starts_select(p, 0)) {
            e = mk(p, E_SUBQ);
            e->sel = parse_select(p);
            expect(p, TK_RP);
            return e;
        }
        {
            int n;
            expr **l = expr_list(p, &n);
            expect(p, TK_RP);
            if (n == 1) return l[0];
            e = mk(p, E_VECTOR); e->list = l; e->nlist = n;
            return e;
        }
    case TK_ID:
        switch (t->kw) {
        case K_NULL: e = mk(p, E_NULL); p->pos++; return e;
        case K_CURRENT_DATE: case K_CURRENT_TIME: case K_CURRENT_TIMESTAMP:
            e = mk(p, E_CTIME); e->op = t->kw; p->pos++; return e;
        case K_CAST:
            if (tk(p, 1)->type != TK_LP) break;
            p->pos += 2;
            e = mk(p, E_CAST);
            e->a = parse_expr(p);
            expect_kw(p, K_AS);
            e->z = type_token(p);
            e->n = (int)strlen(e->z);
            expect(p, TK_RP);
            return e;
        case K_CASE:
            p->pos++;
            e = mk(p, E_CASE);
            if (!is_kw(p, 0, K_WHEN)) e->a = parse_expr(p);
            {
                vec v = { 0 };
                while (accept_kw(p, K_WHEN)) {
                    vec_push(p->a, &v, parse_expr(p));
                    expect_kw(p, K_THEN);
                    vec_push(p->a, &v, parse_expr(p));
                }
                if (!v.n) synerr(p);
                e->list = (expr **)v.v; e->nlist = v.n;
            }
            if (accept_kw(p, K_ELSE)) e->c = parse_expr(p);
            expect_kw(p, K_END);
            return e;
        case K_EXISTS:
            p->pos++;
            e = mk(p, E_EXISTS);
            expect(p, TK_LP);
            e->sel = parse_select(p);
            expect(p, TK_RP);
            return e;
        case K_RAISE:
            if (tk(p, 1)->type != TK_LP) break;
            p->pos += 2;
            e = mk(p, E_RAISE);
            if (accept_kw(p, K_IGNORE)) e->op = OR_IGNORE;
            else {
                if (accept_kw(p, K_ROLLBACK)) e->op = OR_ROLLBACK;
                else if (accept_kw(p, K_ABORT)) e->op = OR_ABORT;
                else { expect_kw(p, K_FAIL); e->op = OR_FAIL; }
                expect(p, TK_COMMA);
                e->a = parse_expr(p);
            }
            expect(p, TK_RP);
            return e;
        }
        break;
    default:
        break;
    }
    /* identifier, qualified name or function call */
    if (!is_id_tok(t, 0) && !is_kw(p, 0, K_INDEXED)) synerr(p);
    if (tk(p, 1)->type == TK_LP && t->type != TK_STRING) { p->pos++; return parse_function(p, t); }
    e = mk(p, E_COL);
    p->pos++;
    const char *n1 = unquote(p->a, t->z, t->n);
    e->quoted = t->z[0] == '"';
    if (accept(p, TK_DOT)) {
        token *t2 = CUR;
        const char *n2 = nm(p);
        e->quoted = t2->z[0] == '"';
        if (accept(p, TK_DOT)) {
            token *t3 = CUR;
            e->db = n1; e->tbl = n2; e->z = nm(p);
            e->quoted = t3->z[0] == '"';
        } else { e->tbl = n1; e->z = n2; }
    } else e->z = n1;
    e->n = (int)strlen(e->z);
    return e;
}

static expr *parse_unary1(parser *p);
static expr *parse_unary(parser *p)
{
    if (++p->depth > TR_MAX_DEPTH) perr(p, "Expression tree is too large (maximum depth %d)", TR_MAX_DEPTH);
    expr *e = parse_unary1(p);
    p->depth--;
    return e;
}

static expr *parse_unary1(parser *p)
{
    token *t = CUR;
    if (t->type == TK_MINUS || t->type == TK_PLUS || t->type == TK_BITNOT) {
        p->pos++;
        expr *e = mk(p, E_UNOP);
        e->pos = t->z;
        e->op = t->type;
        e->a = parse_unary(p);
        return e;
    }
    if (t->type == TK_ID && t->kw == K_NOT) {
        p->pos++;
        expr *e = mk(p, E_NOT);
        e->a = parse_binary(p, 3);
        return e;
    }
    return parse_primary(p);
}

static expr *bin(parser *p, int kind, int op, expr *a, expr *b)
{
    expr *e = mk(p, kind);
    e->op = op; e->a = a; e->b = b; e->pos = a->pos;
    return e;
}

static expr *parse_in_rhs(parser *p, expr *left, int not_)
{
    expr *e = mk(p, E_IN);
    e->a = left; e->not_ = not_; e->pos = left->pos;
    if (accept(p, TK_LP)) {
        if (starts_select(p, 0)) e->sel = parse_select(p);
        else if (CUR->type != TK_RP) e->list = expr_list(p, &e->nlist);
        expect(p, TK_RP);
    } else e->intab = parse_intab(p);
    return e;
}

static int binprec(token *t)
{
    switch (t->type) {
    case TK_EQ: case TK_NE: return 4;
    case TK_LT: case TK_LE: case TK_GT: case TK_GE: return 5;
    case TK_BITAND: case TK_BITOR: case TK_LSHIFT: case TK_RSHIFT: return 7;
    case TK_PLUS: case TK_MINUS: return 8;
    case TK_STAR: case TK_SLASH: case TK_REM: return 9;
    case TK_CONCAT: case TK_PTR: case TK_PTR2: return 10;
    case TK_ID:
        switch (t->kw) {
        case K_OR: return 1;
        case K_AND: return 2;
        case K_IS: case K_ISNULL: case K_NOTNULL: case K_NOT: case K_IN: case K_BETWEEN:
        case K_LIKE: case K_GLOB: case K_REGEXP: case K_MATCH: return 4;
        case K_COLLATE: return 11;
        }
    }
    return 0;
}

static expr *parse_binary(parser *p, int minprec)
{
    expr *left = parse_unary(p);
    for (;;) {
        token *t = CUR;
        int prec = binprec(t);
        if (!prec || prec < minprec) break;
        if (t->type != TK_ID) {
            p->pos++;
            left = bin(p, E_BINOP, t->type, left, parse_binary(p, prec + 1));
            continue;
        }
        int kw = t->kw, not_ = 0;
        if (kw == K_NOT) {
            token *n = tk(p, 1);
            if (n->type != TK_ID) break;
            if (n->kw == K_NULL) { p->pos += 2; expr *e = mk(p, E_ISNULL); e->a = left; e->not_ = 1; e->pos = left->pos; left = e; continue; }
            if (n->kw != K_LIKE && n->kw != K_GLOB && n->kw != K_REGEXP && n->kw != K_MATCH && n->kw != K_BETWEEN && n->kw != K_IN) break;
            p->pos++; not_ = 1; kw = n->kw;
        }
        p->pos++;
        switch (kw) {
        case K_OR: left = bin(p, E_OR, 0, left, parse_binary(p, 2)); break;
        case K_AND: left = bin(p, E_AND, 0, left, parse_binary(p, 3)); break;
        case K_ISNULL: case K_NOTNULL: {
            expr *e = mk(p, E_ISNULL); e->a = left; e->not_ = kw == K_NOTNULL; e->pos = left->pos; left = e; break;
        }
        case K_IS: {
            int isnot = accept_kw(p, K_NOT);
            if (accept_kw(p, K_DISTINCT)) { expect_kw(p, K_FROM); isnot = !isnot; }
            left = bin(p, E_IS, 0, left, parse_binary(p, 5));
            left->not_ = isnot;
            break;
        }
        case K_LIKE: case K_GLOB: case K_REGEXP: case K_MATCH: {
            expr *e = bin(p, E_LIKE, kw, left, parse_binary(p, 5));
            e->not_ = not_;
            if (accept_kw(p, K_ESCAPE)) e->c = parse_binary(p, 7);
            left = e;
            break;
        }
        case K_BETWEEN: {
            expr *e = mk(p, E_BETWEEN);
            e->a = left; e->not_ = not_; e->pos = left->pos;
            e->b = parse_binary(p, 5);
            expect_kw(p, K_AND);
            e->c = parse_binary(p, 5);
            left = e;
            break;
        }
        case K_IN: left = parse_in_rhs(p, left, not_); break;
        case K_COLLATE: {
            expr *e = mk(p, E_COLLATE);
            e->a = left; e->pos = left->pos;
            token *c = CUR;
            if (c->type != TK_STRING && !is_id_tok(c, 1)) synerr(p);
            p->pos++;
            e->z = unquote(p->a, c->z, c->n); e->n = (int)strlen(e->z);
            left = e;
            break;
        }
        }
    }
    return left;
}

static expr *parse_expr(parser *p) { return parse_binary(p, 1); }

/* ---- SELECT ---- */
static int bare_alias_ok(parser *p)
{
    token *t = CUR;
    if (t->type == TK_STRING || t->type == TK_QID) return 1;
    if (t->type != TK_ID) return 0;
    if (!t->kw) return 1;
    if (kw_fallback(t->kw) != 1) return 0;
    if (t->kw == K_WINDOW && is_id_tok(tk(p, 1), 1) && is_kw(p, 2, K_AS)) return 0;
    return 1;
}

static const char *opt_alias(parser *p)
{
    if (accept_kw(p, K_AS)) return nm(p);
    if (bare_alias_ok(p)) return nm(p);
    return NULL;
}

static rescol *result_cols(parser *p, int *n)
{
    vec v = { 0 };
    do {
        rescol *r = ar_alloc(p->a, sizeof *r);
        if (accept(p, TK_STAR)) r->star = 1;
        else if (is_id_tok(CUR, 0) && tk(p, 1)->type == TK_DOT && tk(p, 2)->type == TK_STAR) {
            r->star = 2;
            r->star_tbl = nm(p);
            p->pos += 2;
        } else {
            r->e = parse_expr(p);
            r->alias = opt_alias(p);
        }
        vec_push(p->a, &v, r);
    } while (accept(p, TK_COMMA));
    rescol *rr = ar_alloc(p->a, sizeof(rescol) * (size_t)v.n);
    for (int i = 0; i < v.n; i++) rr[i] = *(rescol *)v.v[i];
    *n = v.n;
    return rr;
}

static void from_list(parser *p, vec *v, int first_jt);

static srcitem *table_item1(parser *p, int jt, vec *v);
static srcitem *table_item(parser *p, int jt, vec *v)
{
    if (++p->depth > TR_MAX_DEPTH) perr(p, "Expression tree is too large (maximum depth %d)", TR_MAX_DEPTH);
    srcitem *s = table_item1(p, jt, v);
    p->depth--;
    return s;
}

static srcitem *table_item1(parser *p, int jt, vec *v)
{
    srcitem *s = ar_alloc(p->a, sizeof *s);
    s->jointype = jt;
    s->namepos = CUR->z;
    if (accept(p, TK_LP)) {
        if (starts_select(p, 0)) {
            s->sub = parse_select(p);
            expect(p, TK_RP);
            s->alias = opt_alias(p);
        } else {
            /* parenthesized join: flattened into the outer list */
            int before = v->n;
            from_list(p, v, jt);
            expect(p, TK_RP);
            if (v->n == before) synerr(p);
            if (opt_alias(p)) perr(p, "unsupported: alias on a parenthesized join");
            return NULL;
        }
    } else {
        s->name = nm(p);
        if (accept(p, TK_DOT)) { s->db = s->name; s->name = nm(p); }
        if (accept(p, TK_LP)) {
            s->isfunc = 1;
            if (!accept(p, TK_RP)) { s->fargs = expr_list(p, &s->nfargs); expect(p, TK_RP); }
        }
        s->alias = opt_alias(p);
        if (accept_kw(p, K_INDEXED)) { expect_kw(p, K_BY); nm(p); }
        else if (is_kw(p, 0, K_NOT) && is_kw(p, 1, K_INDEXED)) p->pos += 2;
    }
    return s;
}

static int join_op(parser *p, int *natural)
{
    *natural = 0;
    if (accept(p, TK_COMMA)) return JT_COMMA;
    if (accept_kw(p, K_JOIN)) return JT_INNER;
    if (CUR->type != TK_ID || kw_fallback(CUR->kw) != 2) return 0;
    int jt = JT_INNER;
    if (accept_kw(p, K_NATURAL)) *natural = 1;
    if (accept_kw(p, K_LEFT)) jt = JT_LEFT;
    else if (accept_kw(p, K_RIGHT)) jt = JT_RIGHT;
    else if (accept_kw(p, K_FULL)) jt = JT_FULL;
    else if (accept_kw(p, K_INNER)) jt = JT_INNER;
    else if (accept_kw(p, K_CROSS)) jt = JT_CROSS;
    if (jt == JT_LEFT || jt == JT_RIGHT || jt == JT_FULL) accept_kw(p, K_OUTER);
    expect_kw(p, K_JOIN);
    return jt;
}

static void from_list(parser *p, vec *v, int first_jt)
{
    int jt = first_jt, natural = 0;
    for (;;) {
        int before = v->n;
        srcitem *s = table_item(p, jt, v);
        if (s) { s->natural = natural; vec_push(p->a, v, s); }
        else if (natural) ((srcitem *)v->v[before])->natural = 1;
        if (!s) s = v->v[before];   /* ON after a parenthesized join: attached to its first item */
        if (v->n > 1 && s != v->v[0]) {
            if (accept_kw(p, K_ON)) s->on = parse_expr(p);
            else if (accept_kw(p, K_USING)) {
                expect(p, TK_LP);
                vec u = { 0 };
                do vec_push(p->a, &u, (void *)nm(p)); while (accept(p, TK_COMMA));
                expect(p, TK_RP);
                s->usingc = (const char **)u.v; s->nusing = u.n;
            }
        }
        jt = join_op(p, &natural);
        if (!jt) break;
    }
}

static core *parse_core(parser *p)
{
    core *c = ar_alloc(p->a, sizeof *c);
    if (accept_kw(p, K_VALUES)) {
        vec rows = { 0 };
        do {
            expect(p, TK_LP);
            int n;
            expr **r = expr_list(p, &n);
            expect(p, TK_RP);
            if (rows.n && n != c->nvcols) perr(p, "all VALUES must have the same number of terms");
            c->nvcols = n;
            vec_push(p->a, &rows, r);
        } while (accept(p, TK_COMMA));
        c->values = (expr ***)rows.v; c->nrows = rows.n;
        return c;
    }
    expect_kw(p, K_SELECT);
    if (accept_kw(p, K_DISTINCT)) c->distinct = 1; else accept_kw(p, K_ALL);
    c->cols = result_cols(p, &c->ncols);
    if (accept_kw(p, K_FROM)) {
        vec v = { 0 };
        from_list(p, &v, JT_FIRST);
        c->from = (srcitem **)v.v; c->nfrom = v.n;
    }
    if (accept_kw(p, K_WHERE)) c->where = parse_expr(p);
    if (accept_kw(p, K_GROUP)) {
        expect_kw(p, K_BY);
        c->group = expr_list(p, &c->ngroup);
        if (accept_kw(p, K_HAVING)) c->having = parse_expr(p);
    } else if (accept_kw(p, K_HAVING)) c->having = parse_expr(p);
    if (is_kw(p, 0, K_WINDOW) && is_id_tok(tk(p, 1), 1) && is_kw(p, 2, K_AS)) {
        p->pos++;
        vec v = { 0 };
        do {
            window *w = ar_alloc(p->a, sizeof *w);
            w->defname = nm(p);
            expect_kw(p, K_AS);
            expect(p, TK_LP);
            parse_window_spec(p, w);
            expect(p, TK_RP);
            vec_push(p->a, &v, w);
        } while (accept(p, TK_COMMA));
        c->windows = (window **)v.v; c->nwindows = v.n;
    }
    return c;
}

static with *parse_with(parser *p)
{
    with *w = ar_alloc(p->a, sizeof *w);
    expect_kw(p, K_WITH);
    if (accept_kw(p, K_RECURSIVE)) w->recursive = 1;
    vec v = { 0 };
    do {
        cte *c = ar_alloc(p->a, sizeof *c);
        c->name = nm(p);
        if (accept(p, TK_LP)) {
            vec cols = { 0 };
            do vec_push(p->a, &cols, (void *)nm(p)); while (accept(p, TK_COMMA));
            expect(p, TK_RP);
            c->cols = (const char **)cols.v; c->ncols = cols.n;
        }
        expect_kw(p, K_AS);
        if (accept_kw(p, K_MATERIALIZED)) c->mat = 1;
        else if (is_kw(p, 0, K_NOT) && is_kw(p, 1, K_MATERIALIZED)) { p->pos += 2; c->mat = 2; }
        expect(p, TK_LP);
        c->sel = parse_select(p);
        expect(p, TK_RP);
        vec_push(p->a, &v, c);
    } while (accept(p, TK_COMMA));
    w->n = v.n;
    w->ctes = ar_alloc(p->a, sizeof(cte) * (size_t)v.n);
    for (int i = 0; i < v.n; i++) w->ctes[i] = *(cte *)v.v[i];
    return w;
}

static select *parse_select1(parser *p);
static select *parse_select(parser *p)
{
    if (++p->depth > TR_MAX_DEPTH) perr(p, "Expression tree is too large (maximum depth %d)", TR_MAX_DEPTH);
    select *s = parse_select1(p);
    p->depth--;
    return s;
}

static select *parse_select1(parser *p)
{
    select *s = ar_alloc(p->a, sizeof *s);
    if (is_kw(p, 0, K_WITH)) s->with = parse_with(p);
    vec cores = { 0 }, ops = { 0 };
    vec_push(p->a, &cores, parse_core(p));
    for (;;) {
        int op = 0;
        if (accept_kw(p, K_UNION)) op = accept_kw(p, K_ALL) ? CO_UNION_ALL : CO_UNION;
        else if (accept_kw(p, K_INTERSECT)) op = CO_INTERSECT;
        else if (accept_kw(p, K_EXCEPT)) op = CO_EXCEPT;
        if (!op) break;
        vec_push(p->a, &ops, (void *)(intptr_t)op);
        vec_push(p->a, &cores, parse_core(p));
    }
    s->ncores = cores.n;
    s->cores = (core **)cores.v;
    if (ops.n) {
        s->ops = ar_alloc(p->a, sizeof(int) * (size_t)ops.n);
        for (int i = 0; i < ops.n; i++) s->ops[i] = (int)(intptr_t)ops.v[i];
    }
    if (accept_kw(p, K_ORDER)) { expect_kw(p, K_BY); s->order = order_list(p, &s->norder); }
    if (accept_kw(p, K_LIMIT)) {
        s->limit = parse_expr(p);
        if (accept_kw(p, K_OFFSET)) s->offset = parse_expr(p);
        else if (accept(p, TK_COMMA)) { s->offset = s->limit; s->limit = parse_expr(p); }
    }
    return s;
}

/* ---- DML ---- */
static int conflict_alg(parser *p)
{
    if (accept_kw(p, K_ROLLBACK)) return OR_ROLLBACK;
    if (accept_kw(p, K_ABORT)) return OR_ABORT;
    if (accept_kw(p, K_FAIL)) return OR_FAIL;
    if (accept_kw(p, K_IGNORE)) return OR_IGNORE;
    if (accept_kw(p, K_REPLACE)) return OR_REPLACE;
    synerr(p);
}

static srcitem *xfullname(parser *p)
{
    srcitem *s = ar_alloc(p->a, sizeof *s);
    s->namepos = CUR->z;
    s->name = nm(p);
    if (accept(p, TK_DOT)) { s->db = s->name; s->name = nm(p); }
    if (accept_kw(p, K_AS)) s->alias = nm(p);
    return s;
}

static void set_list(parser *p, const char ***cols, int **multi, expr ***vals, int *n)
{
    vec c = { 0 }, m = { 0 }, v = { 0 };
    do {
        if (accept(p, TK_LP)) {
            int first = c.n;
            do { vec_push(p->a, &c, (void *)nm(p)); vec_push(p->a, &m, (void *)0); } while (accept(p, TK_COMMA));
            expect(p, TK_RP);
            m.v[first] = (void *)(intptr_t)(c.n - first);
            expect(p, TK_EQ);
            expr *e = parse_expr(p);
            for (int i = first; i < c.n; i++) vec_push(p->a, &v, i == first ? e : NULL);
        } else {
            vec_push(p->a, &c, (void *)nm(p));
            vec_push(p->a, &m, (void *)(intptr_t)1);
            expect(p, TK_EQ);
            vec_push(p->a, &v, parse_expr(p));
        }
    } while (accept(p, TK_COMMA));
    *cols = (const char **)c.v; *vals = (expr **)v.v; *n = c.n;
    *multi = ar_alloc(p->a, sizeof(int) * (size_t)(c.n ? c.n : 1));
    for (int i = 0; i < c.n; i++) (*multi)[i] = (int)(intptr_t)m.v[i];
}

static idxcol *idx_cols(parser *p, int *n)
{
    vec v = { 0 };
    expect(p, TK_LP);
    do {
        idxcol *c = ar_alloc(p->a, sizeof *c);
        expr *e = parse_expr(p);
        if (e->kind == E_COLLATE) { c->coll = e->z; e = e->a; }
        if ((e->kind == E_COL && !e->tbl) || e->kind == E_STR)
            c->name = e->kind == E_COL ? e->z : unquote(p->a, e->z, e->n);
        c->e = e;
        if (accept_kw(p, K_DESC)) c->desc = 1; else accept_kw(p, K_ASC);
        vec_push(p->a, &v, c);
    } while (accept(p, TK_COMMA));
    expect(p, TK_RP);
    idxcol *r = ar_alloc(p->a, sizeof(idxcol) * (size_t)v.n);
    for (int i = 0; i < v.n; i++) r[i] = *(idxcol *)v.v[i];
    *n = v.n;
    return r;
}

static void returning(parser *p, stmt *st)
{
    if (accept_kw(p, K_RETURNING)) st->ret = result_cols(p, &st->nret);
}

static stmt *new_stmt(parser *p, int type)
{
    stmt *st = ar_alloc(p->a, sizeof *st);
    st->type = type;
    return st;
}

static stmt *parse_insert(parser *p, with *w)
{
    stmt *st = new_stmt(p, S_INSERT);
    st->with = w;
    if (accept_kw(p, K_REPLACE)) { st->orconf = OR_REPLACE; st->is_replace = 1; }
    else {
        expect_kw(p, K_INSERT);
        if (accept_kw(p, K_OR)) st->orconf = conflict_alg(p);
    }
    expect_kw(p, K_INTO);
    st->target = xfullname(p);
    if (CUR->type == TK_LP && !starts_select(p, 1)) {
        p->pos++;
        vec v = { 0 };
        do vec_push(p->a, &v, (void *)nm(p)); while (accept(p, TK_COMMA));
        expect(p, TK_RP);
        st->icols = (const char **)v.v; st->nicols = v.n;
    }
    if (accept_kw(p, K_DEFAULT)) { expect_kw(p, K_VALUES); st->default_values = 1; }
    else {
        select *s = parse_select(p);
        if (s->ncores == 1 && s->cores[0]->values && !s->with && !s->norder && !s->limit) {
            st->values = s->cores[0]->values; st->nrows = s->cores[0]->nrows; st->nvcols = s->cores[0]->nvcols;
        } else st->sel = s;
    }
    vec ups = { 0 };
    while (is_kw(p, 0, K_ON) && is_kw(p, 1, K_CONFLICT)) {
        p->pos += 2;
        upsert *u = ar_alloc(p->a, sizeof *u);
        if (CUR->type == TK_LP) {
            u->target = idx_cols(p, &u->ntarget);
            if (accept_kw(p, K_WHERE)) u->target_where = parse_expr(p);
        }
        expect_kw(p, K_DO);
        if (accept_kw(p, K_NOTHING)) u->donothing = 1;
        else {
            expect_kw(p, K_UPDATE);
            expect_kw(p, K_SET);
            set_list(p, &u->setcols, &u->setmulti, &u->setvals, &u->nset);
            if (accept_kw(p, K_WHERE)) u->where = parse_expr(p);
        }
        vec_push(p->a, &ups, u);
    }
    st->upserts = (upsert **)ups.v; st->nupserts = ups.n;
    returning(p, st);
    return st;
}

static void opt_indexed(parser *p)
{
    if (accept_kw(p, K_INDEXED)) { expect_kw(p, K_BY); nm(p); }
    else if (is_kw(p, 0, K_NOT) && is_kw(p, 1, K_INDEXED)) p->pos += 2;
}

static void order_limit(parser *p, stmt *st)
{
    if (accept_kw(p, K_ORDER)) { expect_kw(p, K_BY); st->order = order_list(p, &st->norder); }
    if (accept_kw(p, K_LIMIT)) {
        st->limit = parse_expr(p);
        if (accept_kw(p, K_OFFSET)) st->offset = parse_expr(p);
        else if (accept(p, TK_COMMA)) { st->offset = st->limit; st->limit = parse_expr(p); }
    }
}

static stmt *parse_update(parser *p, with *w)
{
    stmt *st = new_stmt(p, S_UPDATE);
    st->with = w;
    expect_kw(p, K_UPDATE);
    if (accept_kw(p, K_OR)) st->orconf = conflict_alg(p);
    st->target = xfullname(p);
    opt_indexed(p);
    expect_kw(p, K_SET);
    set_list(p, &st->setcols, &st->setmulti, &st->setvals, &st->nset);
    if (accept_kw(p, K_FROM)) {
        vec v = { 0 };
        from_list(p, &v, JT_FIRST);
        st->from = (srcitem **)v.v; st->nfrom = v.n;
    }
    if (accept_kw(p, K_WHERE)) st->where = parse_expr(p);
    returning(p, st);
    order_limit(p, st);
    return st;
}

static stmt *parse_delete(parser *p, with *w)
{
    stmt *st = new_stmt(p, S_DELETE);
    st->with = w;
    expect_kw(p, K_DELETE);
    expect_kw(p, K_FROM);
    st->target = xfullname(p);
    opt_indexed(p);
    if (accept_kw(p, K_WHERE)) st->where = parse_expr(p);
    returning(p, st);
    order_limit(p, st);
    return st;
}

/* ---- DDL ---- */
static void qualified_name(parser *p, stmt *st)
{
    st->namepos = CUR->z;
    st->name = nm(p);
    if (accept(p, TK_DOT)) { st->db = st->name; st->namepos = CUR->z; st->name = nm(p); }
}

static void if_not_exists(parser *p, stmt *st)
{
    if (is_kw(p, 0, K_IF)) { p->pos++; expect_kw(p, K_NOT); expect_kw(p, K_EXISTS); st->ifne = 1; }
}

static const char *acat(arena *a, const char *x, const char *y)
{
    size_t n = strlen(x);
    char *r = ar_alloc(a, n + strlen(y) + 1);
    memcpy(r, x, n);
    strcpy(r + n, y);
    return r;
}

static fkey *fk_clause(parser *p)
{
    fkey *f = ar_alloc(p->a, sizeof *f);
    f->table = nm(p);
    if (accept(p, TK_LP)) {
        vec v = { 0 };
        do vec_push(p->a, &v, (void *)nm(p)); while (accept(p, TK_COMMA));
        expect(p, TK_RP);
        f->cols = (const char **)v.v; f->ncols = v.n;
    }
    const char *b = "";   /* arena, not a jbuf: a syntax error longjmps out of here */
    for (;;) {
        if (accept_kw(p, K_ON)) {
            int del = accept_kw(p, K_DELETE);
            if (!del) expect_kw(p, K_UPDATE);
            b = acat(p->a, b, del ? " ON DELETE" : " ON UPDATE");
            if (accept_kw(p, K_SET)) { if (accept_kw(p, K_NULL)) b = acat(p->a, b, " SET NULL"); else { expect_kw(p, K_DEFAULT); b = acat(p->a, b, " SET DEFAULT"); } }
            else if (accept_kw(p, K_CASCADE)) b = acat(p->a, b, " CASCADE");
            else if (accept_kw(p, K_RESTRICT)) b = acat(p->a, b, " RESTRICT");
            else { expect_kw(p, K_NO); expect_kw(p, K_ACTION); b = acat(p->a, b, " NO ACTION"); }
        } else if (accept_kw(p, K_MATCH)) nm(p);
        else if (is_kw(p, 0, K_DEFERRABLE) || (is_kw(p, 0, K_NOT) && is_kw(p, 1, K_DEFERRABLE))) {
            if (accept_kw(p, K_NOT)) b = acat(p->a, b, " NOT");
            p->pos++;
            b = acat(p->a, b, " DEFERRABLE");
            if (accept_kw(p, K_INITIALLY)) {
                if (accept_kw(p, K_DEFERRED)) b = acat(p->a, b, " INITIALLY DEFERRED");
                else { expect_kw(p, K_IMMEDIATE); b = acat(p->a, b, " INITIALLY IMMEDIATE"); }
            }
        } else break;
    }
    f->actions = b;
    return f;
}

static void opt_conflict(parser *p)
{
    if (is_kw(p, 0, K_ON) && is_kw(p, 1, K_CONFLICT)) { p->pos += 2; conflict_alg(p); }
}

static coldef *parse_coldef(parser *p)
{
    coldef *c = ar_alloc(p->a, sizeof *c);
    c->start = CUR->z;
    c->name = nm(p);
    c->type = type_token(p);
    vec checks = { 0 };
    for (;;) {
        if (accept_kw(p, K_CONSTRAINT)) { nm(p); continue; }
        if (accept_kw(p, K_PRIMARY)) {
            expect_kw(p, K_KEY);
            c->pk = 1;
            if (accept_kw(p, K_DESC)) c->pk_desc = 1; else accept_kw(p, K_ASC);
            opt_conflict(p);
            if (accept_kw(p, K_AUTOINCREMENT)) c->autoinc = 1;
        } else if (is_kw(p, 0, K_NOT) && is_kw(p, 1, K_NULL)) { p->pos += 2; c->notnull = 1; opt_conflict(p); }
        else if (accept_kw(p, K_NULL)) opt_conflict(p);
        else if (accept_kw(p, K_UNIQUE)) { c->unique = 1; opt_conflict(p); }
        else if (accept_kw(p, K_CHECK)) { expect(p, TK_LP); vec_push(p->a, &checks, parse_expr(p)); expect(p, TK_RP); }
        else if (accept_kw(p, K_DEFAULT)) {
            token *t = CUR;
            if (t->type == TK_LP) { p->pos++; c->dflt = parse_expr(p); expect(p, TK_RP); }
            else if (t->type == TK_PLUS || t->type == TK_MINUS) c->dflt = parse_unary(p);
            else if (t->type == TK_ID && t->kw != K_NULL && t->kw != K_CURRENT_DATE && t->kw != K_CURRENT_TIME &&
                     t->kw != K_CURRENT_TIMESTAMP && is_id_tok(t, 0)) {
                /* DEFAULT bare-word: SQLite stores it as a string (TRUE/FALSE are integers) */
                p->pos++;
                expr *e = mk(p, E_STR);
                char *w = unquote(p->a, t->z, t->n);
                if (ci_eq(w, "true") || ci_eq(w, "false")) { e->kind = E_BOOLLIT; e->op = ci_eq(w, "true"); }
                else {
                    jbuf b; jb_init(&b); emit_strlit(&b, w);
                    e->z = ar_strdup(p->a, b.p); e->n = (int)b.len; jb_free(&b);
                }
                c->dflt = e;
            } else c->dflt = parse_primary(p);
        } else if (accept_kw(p, K_COLLATE)) {
            token *t = CUR;
            if (t->type != TK_STRING && !is_id_tok(t, 1)) synerr(p);
            p->pos++;
            c->coll = unquote(p->a, t->z, t->n);
        } else if (accept_kw(p, K_REFERENCES)) c->fk = fk_clause(p);
        else if (is_kw(p, 0, K_GENERATED) || is_kw(p, 0, K_AS)) {
            if (accept_kw(p, K_GENERATED)) expect_kw(p, K_ALWAYS);
            expect_kw(p, K_AS);
            expect(p, TK_LP);
            c->gen = parse_expr(p);
            expect(p, TK_RP);
            if (is_id_tok(CUR, 1)) {
                const char *w = nm(p);
                if (ci_eq(w, "stored")) c->gen_stored = 1;
                else if (!ci_eq(w, "virtual")) synerr(p);
            }
        } else if (is_kw(p, 0, K_DEFERRABLE) || (is_kw(p, 0, K_NOT) && is_kw(p, 1, K_DEFERRABLE))) {
            accept_kw(p, K_NOT); p->pos++;
            if (accept_kw(p, K_INITIALLY)) { if (!accept_kw(p, K_DEFERRED)) expect_kw(p, K_IMMEDIATE); }
        } else break;
    }
    c->checks = (expr **)checks.v; c->nchecks = checks.n;
    c->end = prev_end(p);
    return c;
}

static tcons *parse_tcons(parser *p)
{
    tcons *t = ar_alloc(p->a, sizeof *t);
    if (accept_kw(p, K_CONSTRAINT)) nm(p);
    if (accept_kw(p, K_PRIMARY)) {
        expect_kw(p, K_KEY);
        t->kind = TC_PK;
        t->cols = idx_cols(p, &t->ncols);
        accept_kw(p, K_AUTOINCREMENT);
        opt_conflict(p);
    } else if (accept_kw(p, K_UNIQUE)) {
        t->kind = TC_UNIQUE;
        t->cols = idx_cols(p, &t->ncols);
        opt_conflict(p);
    } else if (accept_kw(p, K_CHECK)) {
        t->kind = TC_CHECK;
        expect(p, TK_LP); t->check = parse_expr(p); expect(p, TK_RP);
        opt_conflict(p);
    } else if (accept_kw(p, K_FOREIGN)) {
        expect_kw(p, K_KEY);
        t->kind = TC_FK;
        t->cols = idx_cols(p, &t->ncols);
        expect_kw(p, K_REFERENCES);
        t->fk = fk_clause(p);
    } else return NULL;
    return t;
}

static int is_tcons_start(parser *p)
{
    return is_kw(p, 0, K_CONSTRAINT) || is_kw(p, 0, K_PRIMARY) || is_kw(p, 0, K_UNIQUE) || is_kw(p, 0, K_CHECK) ||
           is_kw(p, 0, K_FOREIGN);
}

static stmt *parse_create_table(parser *p, stmt *st)
{
    st->type = S_CREATE_TABLE;
    if_not_exists(p, st);
    qualified_name(p, st);
    if (accept_kw(p, K_AS)) { st->sel = parse_select(p); return st; }
    expect(p, TK_LP);
    vec cols = { 0 }, cons = { 0 };
    for (;;) {
        if (is_tcons_start(p) && cols.n) {
            tcons *t = parse_tcons(p);
            if (!t) synerr(p);
            vec_push(p->a, &cons, t);
            accept(p, TK_COMMA);   /* SQLite allows constraints without separating commas */
            if (CUR->type == TK_RP) break;
            continue;
        }
        vec_push(p->a, &cols, parse_coldef(p));
        if (!accept(p, TK_COMMA)) break;
    }
    expect(p, TK_RP);
    while (is_id_tok(CUR, 1)) {
        const char *w = nm(p);
        if (ci_eq(w, "without")) { const char *r = nm(p); if (!ci_eq(r, "rowid")) synerr(p); st->without_rowid = 1; }
        else if (!ci_eq(w, "strict")) synerr(p);
        if (!accept(p, TK_COMMA)) break;
    }
    st->coldefs = (coldef **)cols.v; st->ncoldefs = cols.n;
    st->tcons = (tcons **)cons.v; st->ntcons = cons.n;
    return st;
}

static stmt *parse_create(parser *p)
{
    stmt *st = new_stmt(p, 0);
    expect_kw(p, K_CREATE);
    if (accept_kw(p, K_TEMP) || accept_kw(p, K_TEMPORARY)) st->temp = 1;
    if (accept_kw(p, K_TABLE)) return parse_create_table(p, st);
    if (accept_kw(p, K_VIRTUAL)) {
        expect_kw(p, K_TABLE);
        st->type = S_CREATE_VTAB;
        if_not_exists(p, st);
        qualified_name(p, st);
        expect_kw(p, K_USING);
        st->module = nm(p);
        vec args = { 0 };
        if (accept(p, TK_LP)) {
            const char *as = NULL;
            int depth = 0;
            for (;;) {
                token *t = CUR;
                if (t->type == TK_EOF) synerr(p);
                if (depth == 0 && (t->type == TK_COMMA || t->type == TK_RP)) {
                    if (as) vec_push(p->a, &args, ar_strndup(p->a, as, (size_t)(prev_end(p) - as)));
                    as = NULL;
                    p->pos++;
                    if (t->type == TK_RP) break;
                    continue;
                }
                if (!as) as = t->z;
                if (t->type == TK_LP) depth++;
                else if (t->type == TK_RP) depth--;
                p->pos++;
            }
        }
        st->margs = (const char **)args.v; st->nmargs = args.n;
        return st;
    }
    if (accept_kw(p, K_UNIQUE)) { st->unique = 1; expect_kw(p, K_INDEX); }
    else if (!accept_kw(p, K_INDEX)) {
        if (accept_kw(p, K_VIEW)) {
            st->type = S_CREATE_VIEW;
            if_not_exists(p, st);
            qualified_name(p, st);
            if (accept(p, TK_LP)) {
                vec v = { 0 };
                do vec_push(p->a, &v, (void *)nm(p)); while (accept(p, TK_COMMA));
                expect(p, TK_RP);
                st->vcols = (const char **)v.v; st->nvcols2 = v.n;
            }
            expect_kw(p, K_AS);
            st->sel = parse_select(p);
            return st;
        }
        expect_kw(p, K_TRIGGER);
        st->type = S_CREATE_TRIGGER;
        if_not_exists(p, st);
        qualified_name(p, st);
        if (accept_kw(p, K_BEFORE)) st->trig_time = 0;
        else if (accept_kw(p, K_AFTER)) st->trig_time = 1;
        else if (accept_kw(p, K_INSTEAD)) { expect_kw(p, K_OF); st->trig_time = 2; }
        if (accept_kw(p, K_DELETE)) st->trig_event = K_DELETE;
        else if (accept_kw(p, K_INSERT)) st->trig_event = K_INSERT;
        else {
            expect_kw(p, K_UPDATE);
            st->trig_event = K_UPDATE;
            if (accept_kw(p, K_OF)) {
                vec v = { 0 };
                do vec_push(p->a, &v, (void *)nm(p)); while (accept(p, TK_COMMA));
                st->trig_cols = (const char **)v.v; st->ntrig_cols = v.n;
            }
        }
        expect_kw(p, K_ON);
        st->tblname = nm(p);
        if (accept(p, TK_DOT)) st->tblname = nm(p);
        if (accept_kw(p, K_FOR)) { expect_kw(p, K_EACH); expect_kw(p, K_ROW); }
        if (accept_kw(p, K_WHEN)) st->trig_when = parse_expr(p);
        expect_kw(p, K_BEGIN);
        vec body = { 0 };
        while (!is_kw(p, 0, K_END)) {
            stmt *b = parse_cmd(p);
            if (b->type != S_INSERT && b->type != S_UPDATE && b->type != S_DELETE && b->type != S_SELECT) synerr(p);
            vec_push(p->a, &body, b);
            expect(p, TK_SEMI);
        }
        p->pos++;
        st->body = (stmt **)body.v; st->nbody = body.n;
        return st;
    }
    st->type = S_CREATE_INDEX;
    if_not_exists(p, st);
    qualified_name(p, st);
    expect_kw(p, K_ON);
    st->tblname = nm(p);
    st->icols2 = idx_cols(p, &st->nicols2);
    if (accept_kw(p, K_WHERE)) st->iwhere = parse_expr(p);
    return st;
}

static stmt *parse_alter(parser *p)
{
    stmt *st = new_stmt(p, S_ALTER);
    expect_kw(p, K_ALTER);
    expect_kw(p, K_TABLE);
    qualified_name(p, st);
    st->tblname = st->name;
    if (accept_kw(p, K_RENAME)) {
        if (accept_kw(p, K_TO)) { st->alter_kind = AL_RENAME; st->newname = nm(p); }
        else {
            accept_kw(p, K_COLUMN);
            st->alter_kind = AL_RENAME_COL;
            st->colname = nm(p);
            expect_kw(p, K_TO);
            st->newname = nm(p);
        }
    } else if (accept_kw(p, K_ADD)) {
        accept_kw(p, K_COLUMN);
        st->alter_kind = AL_ADD;
        st->addcol = parse_coldef(p);
    } else {
        expect_kw(p, K_DROP);
        accept_kw(p, K_COLUMN);
        st->alter_kind = AL_DROP_COL;
        st->colname = nm(p);
    }
    return st;
}

static const char *raw_value(parser *p)
{
    token *t = CUR;
    if (t->type == TK_PLUS || t->type == TK_MINUS) {
        p->pos++;
        token *n = CUR;
        p->pos++;
        return ar_strndup(p->a, t->z, (size_t)(n->z + n->n - t->z));
    }
    if (t->type == TK_EOF || t->type == TK_SEMI || t->type == TK_RP) synerr(p);
    p->pos++;
    return unquote(p->a, t->z, t->n);
}

static stmt *parse_cmd(parser *p)
{
    token *t = CUR;
    if (t->type != TK_ID) synerr(p);
    stmt *st;
    switch (t->kw) {
    case K_WITH: {
        with *w = parse_with(p);
        if (is_kw(p, 0, K_INSERT) || is_kw(p, 0, K_REPLACE)) return parse_insert(p, w);
        if (is_kw(p, 0, K_UPDATE)) return parse_update(p, w);
        if (is_kw(p, 0, K_DELETE)) return parse_delete(p, w);
        st = new_stmt(p, S_SELECT);
        select *s = parse_select(p);
        s->with = w;
        st->sel = s;
        return st;
    }
    case K_SELECT: case K_VALUES:
        st = new_stmt(p, S_SELECT);
        st->sel = parse_select(p);
        return st;
    case K_INSERT: case K_REPLACE: return parse_insert(p, NULL);
    case K_UPDATE: return parse_update(p, NULL);
    case K_DELETE: return parse_delete(p, NULL);
    case K_CREATE: return parse_create(p);
    case K_ALTER: return parse_alter(p);
    case K_DROP:
        p->pos++;
        st = new_stmt(p, S_DROP);
        if (accept_kw(p, K_TABLE)) st->drop_kind = S_CREATE_TABLE;
        else if (accept_kw(p, K_INDEX)) st->drop_kind = S_CREATE_INDEX;
        else if (accept_kw(p, K_VIEW)) st->drop_kind = S_CREATE_VIEW;
        else { expect_kw(p, K_TRIGGER); st->drop_kind = S_CREATE_TRIGGER; }
        if (is_kw(p, 0, K_IF)) { p->pos++; expect_kw(p, K_EXISTS); st->ifexists = 1; }
        qualified_name(p, st);
        return st;
    case K_BEGIN:
        p->pos++;
        st = new_stmt(p, S_BEGIN);
        if (accept_kw(p, K_DEFERRED)) st->begin_mode = 0;
        else if (accept_kw(p, K_IMMEDIATE)) st->begin_mode = 1;
        else if (accept_kw(p, K_EXCLUSIVE)) st->begin_mode = 2;
        if (accept_kw(p, K_TRANSACTION) && is_id_tok(CUR, 1)) nm(p);
        return st;
    case K_COMMIT: case K_END:
        p->pos++;
        st = new_stmt(p, S_COMMIT);
        if (accept_kw(p, K_TRANSACTION) && is_id_tok(CUR, 1)) nm(p);
        return st;
    case K_ROLLBACK:
        p->pos++;
        st = new_stmt(p, S_ROLLBACK);
        if (accept_kw(p, K_TRANSACTION) && is_id_tok(CUR, 1) && !is_kw(p, 0, K_TO)) nm(p);
        if (accept_kw(p, K_TO)) { accept_kw(p, K_SAVEPOINT); st->savepoint = nm(p); }
        return st;
    case K_SAVEPOINT:
        p->pos++;
        st = new_stmt(p, S_SAVEPOINT);
        st->savepoint = nm(p);
        return st;
    case K_RELEASE:
        p->pos++;
        st = new_stmt(p, S_RELEASE);
        accept_kw(p, K_SAVEPOINT);
        st->savepoint = nm(p);
        return st;
    case K_PRAGMA:
        p->pos++;
        st = new_stmt(p, S_PRAGMA);
        st->pragma = nm(p);
        if (accept(p, TK_DOT)) { st->db = st->pragma; st->pragma = nm(p); }
        if (accept(p, TK_EQ)) st->pragma_arg = raw_value(p);
        else if (accept(p, TK_LP)) { st->pragma_arg = raw_value(p); expect(p, TK_RP); }
        return st;
    case K_VACUUM:
        p->pos++;
        st = new_stmt(p, S_VACUUM);
        if (is_id_tok(CUR, 1) && !is_kw(p, 0, K_INTO)) st->name = nm(p);
        if (accept_kw(p, K_INTO)) { st->where = parse_expr(p); }
        return st;
    case K_ANALYZE: case K_REINDEX:
        p->pos++;
        st = new_stmt(p, t->kw == K_ANALYZE ? S_ANALYZE : S_REINDEX);
        if (is_id_tok(CUR, 0)) qualified_name(p, st);
        return st;
    case K_ATTACH:
        p->pos++;
        st = new_stmt(p, S_ATTACH);
        accept_kw(p, K_DATABASE);
        parse_expr(p);
        expect_kw(p, K_AS);
        parse_expr(p);
        if (accept_kw(p, K_KEY)) parse_expr(p);
        return st;
    case K_DETACH:
        p->pos++;
        st = new_stmt(p, S_DETACH);
        accept_kw(p, K_DATABASE);
        parse_expr(p);
        return st;
    }
    synerr(p);
}

stmt *parse_stmt(parser *p, const char **tailp)
{
    while (CUR->type == TK_SEMI) p->pos++;
    stmt *st;
    const char *start = CUR->z;
    if (CUR->type == TK_EOF) {
        st = new_stmt(p, S_EMPTY);
        st->start = st->end = p->end;
        if (tailp) *tailp = p->end;
        return st;
    }
    if (is_kw(p, 0, K_EXPLAIN)) {
        p->pos++;
        if (accept_kw(p, K_QUERY)) expect_kw(p, K_PLAN);
        st = new_stmt(p, S_EXPLAIN);
        st->inner = parse_cmd(p);
    } else st = parse_cmd(p);
    st->start = start;
    st->end = prev_end(p);
    if (CUR->type == TK_SEMI) {
        token *t = CUR;
        if (tailp) *tailp = t->z + 1;
    } else if (CUR->type == TK_EOF) {
        if (tailp) *tailp = p->end;
    } else synerr(p);
    st->nparams_max = p->nvar;
    return st;
}
