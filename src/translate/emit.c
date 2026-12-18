/* PostgreSQL emission of expressions, SELECT, INSERT, UPDATE and DELETE (DESIGN.md, Translator).
 * SPDX-License-Identifier: LGPL-3.0-only */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "translate/tr.h"

/* PostgreSQL operator precedence, low to high */
enum { L_OR = 1, L_AND, L_NOT, L_IS, L_CMP, L_LIKE, L_OTHER, L_ADD, L_MUL, L_COLLATE, L_UNARY, L_ATOM };
/* targets besides T_*: arithmetic operand, strict integer (bit operations) */
enum { W_NUM = 50, W_INTS };
#define W_BIG 0x100   /* argument of an overloaded sqlite_* function: integer literals as bigint */

#define OUT (&c->out)
static void P(tctx *c, const char *s) { jb_puts(OUT, s); }

void emit_ident(jbuf *b, const char *name)
{
    size_t n = strlen(name);
    char shortname[64];
    if (n > 63) {
        /* PG truncates names to 63 bytes, which would merge distinct SQLite names: keep them apart */
        unsigned h = 2166136261u;
        for (size_t i = 0; i < n; i++) h = (h ^ (unsigned char)name[i]) * 16777619u;
        size_t k = 54;
        while (k > 0 && ((unsigned char)name[k] & 0xC0) == 0x80) k--;   /* whole UTF-8 characters */
        memcpy(shortname, name, k);
        snprintf(shortname + k, sizeof shortname - k, "_%08x", h);
        name = shortname;
    }
    jb_putc(b, '"');
    for (const char *z = name; *z; z++) {
        if (*z == '"') jb_putc(b, '"');
        jb_putc(b, *z);
    }
    jb_putc(b, '"');
}

void emit_strlit(jbuf *b, const char *s)
{
    jb_putc(b, '\'');
    for (const char *z = s; *z; z++) {
        if (*z == '\'') jb_putc(b, '\'');
        jb_putc(b, *z);
    }
    jb_putc(b, '\'');
}

static void I(tctx *c, const char *name) { emit_ident(OUT, name); }

static void wrap(tctx *c, size_t st)
{
    jb_putc(OUT, ')');
    if (c->out.oom) return;
    char *p = c->out.p;
    size_t len = c->out.len;
    memmove(p + st + 1, p + st, len - 1 - st);
    p[st] = '(';
    jb_putc(OUT, ')');
}

static int E(tctx *c, expr *e, int want);
static void EX(tctx *c, expr *e, int want, int min)
{
    size_t st = c->out.len;
    if (E(c, e, want) < min) wrap(c, st);
}

static void emit_select(tctx *c, select *s, const int *tgt);
static void emit_order(tctx *c, ordterm *o, int n, int top);
static void emit_window(tctx *c, window *w);

void tr_collation(tctx *c, const char *coll)
{
    if (ci_eq(coll, "nocase")) P(c, " COLLATE pgplex.nocase");
    else if (ci_eq(coll, "binary") || ci_eq(coll, "rtrim")) P(c, " COLLATE \"C\"");
    else if (ci_eq(coll, "icu_root")) P(c, " COLLATE pgplex.icu_root");
    else if (ci_eq(coll, "naturalsort")) P(c, " COLLATE pgplex.naturalsort");
    else terr(c, "unsupported: collation %s", coll);
}

void tr_table_name(tctx *c, const char *db, const char *name)
{
    if (db && ci_eq(db, "temp")) P(c, "pg_temp.");
    I(c, name);
}

static void emit_param(tctx *c, int idx)
{
    if (c->npmap == c->cappmap) {
        int cap = c->cappmap ? c->cappmap * 2 : 16;
        int *n = ar_alloc(c->a, sizeof(int) * (size_t)cap);
        if (c->npmap) memcpy(n, c->pmap, sizeof(int) * (size_t)c->npmap);
        c->pmap = n; c->cappmap = cap;
    }
    c->pmap[c->npmap++] = idx;
    jb_printf(OUT, "$%d", c->npmap);
}

static int is_nonzero_lit(expr *e)
{
    if (e->kind == E_UNOP && (e->op == TK_MINUS || e->op == TK_PLUS)) e = e->a;
    if (e->kind == E_INT || e->kind == E_FLOAT) {
        for (int i = 0; i < e->n; i++)
            if (e->z[i] >= '1' && e->z[i] <= '9') return 1;
            else if (e->z[i] == 'e' || e->z[i] == 'E') break;
        if (e->n > 2 && (e->z[1] == 'x' || e->z[1] == 'X')) for (int i = 2; i < e->n; i++) if (e->z[i] != '0') return 1;
    }
    return 0;
}

static void emit_number(tctx *c, const char *z, int n, int isfloat)
{
    if (!isfloat && n > 2 && z[0] == '0' && (z[1] == 'x' || z[1] == 'X')) {
        unsigned long long v = 0;
        for (int i = 2; i < n; i++) {
            int ch = z[i], d = ch <= '9' ? ch - '0' : (ch | 32) - 'a' + 10;
            if (ch == '_') continue;   /* digit separator */
            v = v * 16 + (unsigned)d;
        }
        jb_printf(OUT, "%lld", (long long)v);   /* SQLite: hex literals are 64-bit two's complement */
        return;
    }
    for (int i = 0; i < n; i++) if (z[i] != '_') jb_putc(OUT, z[i]);
}

/* ---- functions ---- */
static int fn_is(const expr *e, const char *n) { return ci_eq(e->z, n); }

static void arglist(tctx *c, expr *e, int from, int want)
{
    for (int i = from; i < e->nlist; i++) {
        if (i > from) P(c, ", ");
        EX(c, e->list[i], want, 0);
    }
}

/* argument of an "any"-overloaded sqlite_* function */
static void anyarg(tctx *c, expr *a) { EX(c, a, T_ANY | W_BIG, 0); }

static void unified_args(tctx *c, expr *e, int from, int ty)
{
    for (int i = from; i < e->nlist; i++) {
        if (i > from) P(c, ", ");
        EX(c, e->list[i], ty == T_STRLIT ? T_ANY : ty, 0);
    }
}

static void emit_over(tctx *c, expr *e)
{
    if (e->filter) {
        P(c, " FILTER (WHERE ");
        int sv = c->no_anyvalue; c->no_anyvalue = 1;
        EX(c, e->filter, T_BOOL, 0);
        c->no_anyvalue = sv;
        P(c, ")");
    }
    if (e->over) {
        P(c, " OVER ");
        emit_window(c, e->over);
    }
}

static int emit_func(tctx *c, expr *e, int want)
{
    if (e->fn == FN_JSON) {
        static const char *ok[] = { "json_extract", "json_valid", "json_type", "json_array_length" };
        for (size_t i = 0; i < sizeof ok / sizeof ok[0]; i++)
            if (fn_is(e, ok[i])) {
                P(c, "sqlite_"); P(c, ok[i]); P(c, "(");
                arglist(c, e, 0, T_TEXT);
                P(c, ")");
                return L_ATOM;
            }
        terr(c, "unsupported: function %s()", e->z);
    }
    if (e->fn < 0) terr(c, "unsupported: function %s()", e->z);
    const fdef *f = &fdefs[e->fn];
    if (f->flags & 4) terr(c, "unsupported: function %s()", e->z);
    int nargs = e->nlist;
    if (f->args == FA_SPECIAL) {
        if (fn_is(e, "coalesce") || fn_is(e, "ifnull")) {
            if (nargs < 2) terr(c, "wrong number of arguments to function %s()", e->z);
            int ty = want == T_BOOL && e->ty == T_BOOL ? T_BOOL : e->ty;
            P(c, "COALESCE(");
            unified_args(c, e, 0, ty);
            P(c, ")");
            return L_ATOM;
        }
        if (fn_is(e, "iif") || fn_is(e, "if")) {
            if (nargs < 2) terr(c, "wrong number of arguments to function %s()", e->z);
            P(c, "CASE");
            int i = 0;
            for (; i + 1 < nargs; i += 2) {
                P(c, " WHEN ");
                EX(c, e->list[i], T_BOOL, 0);
                P(c, " THEN ");
                EX(c, e->list[i + 1], e->ty == T_STRLIT ? T_ANY : e->ty, 0);
            }
            if (i < nargs) { P(c, " ELSE "); EX(c, e->list[i], e->ty == T_STRLIT ? T_ANY : e->ty, 0); }
            P(c, " END");
            return L_ATOM;
        }
        if (fn_is(e, "max") || fn_is(e, "min")) {
            if (nargs == 1) {
                P(c, fn_is(e, "max") ? "max(" : "min(");
                c->agg_depth++;
                if (e->distinct) P(c, "DISTINCT ");
                EX(c, e->list[0], e->list[0]->ty == T_BOOL ? T_INT : T_ANY, 0);
                c->agg_depth--;
                P(c, ")");
                emit_over(c, e);
                return L_ATOM;
            }
            if (nargs < 1) terr(c, "wrong number of arguments to function %s()", e->z);
            P(c, fn_is(e, "max") ? "sqlite_max(" : "sqlite_min(");
            unified_args(c, e, 0, e->ty);
            P(c, ")");
            return L_ATOM;
        }
        if (fn_is(e, "nullif")) {
            if (nargs != 2) terr(c, "wrong number of arguments to function nullif()");
            int t[2] = { utype(e->list[0]), utype(e->list[1]) };
            int u = unify_types(t, 2);
            P(c, "NULLIF(");
            unified_args(c, e, 0, u);
            P(c, ")");
            return L_ATOM;
        }
        if (fn_is(e, "likelihood") || fn_is(e, "likely") || fn_is(e, "unlikely")) {
            if (nargs < 1) terr(c, "wrong number of arguments to function %s()", e->z);
            return E(c, e->list[0], want);
        }
        if (fn_is(e, "instr")) {
            if (nargs != 2) terr(c, "wrong number of arguments to function instr()");
            int blob = e->list[0]->ty == T_BLOB && e->list[1]->ty == T_BLOB;
            P(c, "sqlite_instr(");
            arglist(c, e, 0, blob ? T_ANY : T_TEXT);
            P(c, ")");
            return L_ATOM;
        }
        if (fn_is(e, "substr") || fn_is(e, "substring")) {
            if (nargs < 2 || nargs > 3) terr(c, "wrong number of arguments to function %s()", e->z);
            P(c, "sqlite_substr(");
            anyarg(c, e->list[0]);
            P(c, ", ");
            arglist(c, e, 1, T_INT | W_BIG);
            P(c, ")");
            return L_ATOM;
        }
        if (fn_is(e, "round")) {
            if (nargs < 1 || nargs > 2) terr(c, "wrong number of arguments to function round()");
            P(c, "sqlite_round(");
            expr *a = e->list[0];
            EX(c, a, a->ty == T_INT ? (T_INT | W_BIG) : (T_REAL | W_BIG), 0);
            if (nargs == 2) { P(c, ", "); EX(c, e->list[1], T_INT | W_BIG, 0); }
            P(c, ")");
            return L_ATOM;
        }
        if (fn_is(e, "total")) {
            if (nargs != 1) terr(c, "wrong number of arguments to function total()");
            P(c, "sqlite_total(");
            c->agg_depth++;
            if (e->distinct) P(c, "DISTINCT ");
            expr *a = e->list[0];
            EX(c, a, (a->ty == T_INT || a->ty == T_BOOL) ? (T_INT | W_BIG) : (T_REAL | W_BIG), 0);
            c->agg_depth--;
            P(c, ")");
            emit_over(c, e);
            return L_ATOM;
        }
        if (fn_is(e, "zeroblob")) {
            if (nargs != 1) terr(c, "wrong number of arguments to function zeroblob()");
            P(c, "decode(repeat('00', (");
            EX(c, e->list[0], T_INT, 0);
            P(c, ")::integer), 'hex')");
            return L_ATOM;
        }
        terr(c, "unsupported: function %s()", e->z);
    }
    if (e->over && !(f->flags & 3)) terr(c, "unsupported: %s() as a window function", e->z);
    if ((f->flags & 2) && !e->over) terr(c, "misuse of window function %s()", e->z);
    int agg = (f->flags & 1) != 0;
    P(c, f->pg);
    P(c, "(");
    if (agg) c->agg_depth++;
    if (e->star) P(c, "*");
    else if (e->distinct) P(c, "DISTINCT ");
    switch (f->args) {
    case FA_RAW: case FA_VAL: case FA_LAG: arglist(c, e, 0, T_ANY); break;
    case FA_NUM: arglist(c, e, 0, W_NUM); break;
    case FA_REAL: arglist(c, e, 0, T_REAL | W_BIG); break;
    case FA_INT: arglist(c, e, 0, T_INT | W_BIG); break;
    case FA_TEXT: arglist(c, e, 0, T_TEXT); break;
    case FA_ANYFN:
        for (int i = 0; i < nargs; i++) { if (i) P(c, ", "); anyarg(c, e->list[i]); }
        break;
    case FA_GCONCAT:
        if (nargs < 1 || nargs > 2) terr(c, "wrong number of arguments to function %s()", e->z);
        anyarg(c, e->list[0]);
        if (nargs == 2) { P(c, ", "); EX(c, e->list[1], T_TEXT, 0); }
        break;
    case FA_DATE: {
        int i = 0;
        if (fn_is(e, "strftime")) {
            if (!nargs) terr(c, "wrong number of arguments to function strftime()");
            EX(c, e->list[0], T_TEXT, 0);
            i = 1;
        }
        if (i < nargs) { if (i) P(c, ", "); anyarg(c, e->list[i]); i++; }
        for (; i < nargs; i++) { P(c, ", "); EX(c, e->list[i], T_TEXT, 0); }
        break;
    }
    }
    if (e->naorder) { P(c, " ORDER BY "); emit_order(c, e->aorder, e->naorder, 0); }
    if (agg) c->agg_depth--;
    P(c, ")");
    emit_over(c, e);
    return L_ATOM;
}

/* ---- columns ---- */
static int emit_col(tctx *c, expr *e)
{
    srcitem *s = e->src;
    int wrapav = e->ungrouped && !c->agg_depth && !c->no_anyvalue;
    if (wrapav) P(c, "sqlite_any_value(");
    if (!s) {
        if (e->tbl && !c->noqual) { I(c, e->tbl); P(c, "."); }
        I(c, e->z);
    } else if (s->kind == SRC_PSEUDO && (ci_eq(s->qname, "new") || ci_eq(s->qname, "old"))) {
        P(c, ci_eq(s->qname, "new") ? "NEW." : "OLD.");
        I(c, e->colname);
    } else {
        if (!c->noqual) { I(c, s->qname); P(c, "."); }
        I(c, e->colname);
    }
    if (wrapav) P(c, ")");
    return L_ATOM;
}

/* ---- operators ---- */
static int numeric(int t) { return t == T_INT || t == T_REAL; }

/* SQLite affinity: only columns and CASTs have one (COLLATE keeps it) */
static int has_affinity(const expr *e)
{
    while (e->kind == E_COLLATE || e->kind == E_ALIAS) e = e->a;
    return (e->kind == E_COL && e->src) || e->kind == E_CAST;
}

/* operand targets for a comparison of a and b (SQLite affinity rules, PG type checks) */
static void cmp_targets(expr *a, expr *b, int *ta, int *tb)
{
    int sa = a->ty, sb = b->ty;
    *ta = *tb = T_ANY;
    if (sa == T_BOOL && sb != T_BOOL && sb != T_UNK && sb != T_NULL && sb != T_ANY) *ta = T_INT;
    if (sb == T_BOOL && sa != T_BOOL && sa != T_UNK && sa != T_NULL && sa != T_ANY) *tb = T_INT;
    if (b->kind == E_BOOLLIT && sa != T_BOOL) *tb = T_INT;
    if (a->kind == E_BOOLLIT && sb != T_BOOL) *ta = T_INT;
    /* TEXT column vs a number without affinity: SQLite compares as text, else numerically */
    if (sa == T_TEXT && (numeric(sb) || sb == T_BOOL)) { if (has_affinity(a) && !has_affinity(b)) *tb = T_TEXT; else *ta = W_NUM; }
    if (sb == T_TEXT && (numeric(sa) || sa == T_BOOL)) { if (has_affinity(b) && !has_affinity(a)) *ta = T_TEXT; else *tb = W_NUM; }
    if (sa == T_STRLIT && !a->numlit && (numeric(sb) || sb == T_BOOL)) *tb = T_TEXT;
    if (sb == T_STRLIT && !b->numlit && (numeric(sa) || sa == T_BOOL)) *ta = T_TEXT;
}

static const char *coll_clause(int coll)
{
    return coll == 1 ? " COLLATE pgplex.nocase" : " COLLATE \"C\"";
}

/* text operands with different implicit collations: SQLite uses the left one, PG would refuse */
static int coll_fix(expr *a, expr *b)
{
    return a->ty == T_TEXT && b->ty == T_TEXT && a->coll != b->coll && a->coll != 2 && b->coll != 2;
}

static int emit_cmp(tctx *c, expr *a, expr *b, const char *op, int lvl)
{
    int ta, tb;
    cmp_targets(a, b, &ta, &tb);
    size_t st = c->out.len;
    int l = E(c, a, ta);
    if (coll_fix(a, b)) {
        if (l < L_COLLATE) wrap(c, st);
        P(c, coll_clause(a->coll));
    } else if (l < lvl + 1) wrap(c, st);
    P(c, op);
    EX(c, b, tb, lvl + 1);
    return lvl;
}

static int emit_arith(tctx *c, expr *e)
{
    const char *op = NULL;
    int lvl = L_ADD;
    switch (e->op) {
    case TK_PLUS: op = " + "; break;
    case TK_MINUS: op = " - "; break;
    case TK_STAR: op = " * "; lvl = L_MUL; break;
    case TK_SLASH: case TK_REM: {
        int rem = e->op == TK_REM;
        int ints = e->a->ty == T_INT && (e->b->ty == T_INT || e->b->kind == E_INT);
        if (is_nonzero_lit(e->b) && (!rem || ints)) { op = rem ? " % " : " / "; lvl = L_MUL; break; }
        /* SQLite: x/0 is NULL; PG would raise */
        P(c, rem ? "sqlite_mod(" : "sqlite_div(");
        int ta = e->a->ty, tb = e->b->ty;
        int fa = ta == T_UNK ? (tb == T_REAL || tb == T_TEXT ? T_REAL : T_INT) : (ta == T_INT || ta == T_BOOL) ? T_INT : W_NUM;
        int fb = tb == T_UNK ? (ta == T_REAL || ta == T_TEXT ? T_REAL : T_INT) : (tb == T_INT || tb == T_BOOL) ? T_INT : W_NUM;
        if (rem) { if (fa == W_NUM) fa = T_REAL; if (fb == W_NUM) fb = T_REAL; }
        EX(c, e->a, fa | W_BIG, 0);
        P(c, ", ");
        EX(c, e->b, fb | W_BIG, 0);
        P(c, ")");
        return L_ATOM;
    }
    case TK_CONCAT:
        EX(c, e->a, T_TEXT, L_OTHER);
        P(c, " || ");
        EX(c, e->b, T_TEXT, L_OTHER + 1);
        return L_OTHER;
    case TK_PTR: case TK_PTR2:
        P(c, e->op == TK_PTR ? "sqlite_json_arrow(" : "sqlite_json_arrow2(");
        EX(c, e->a, T_TEXT, 0);
        P(c, ", ");
        EX(c, e->b, T_TEXT, 0);
        P(c, ")");
        return L_ATOM;
    case TK_BITAND: case TK_BITOR: case TK_LSHIFT: case TK_RSHIFT: {
        const char *o = e->op == TK_BITAND ? " & " : e->op == TK_BITOR ? " | " : e->op == TK_LSHIFT ? " << " : " >> ";
        EX(c, e->a, W_INTS, L_OTHER);
        P(c, o);
        if (e->op == TK_LSHIFT || e->op == TK_RSHIFT) { P(c, "("); EX(c, e->b, W_INTS, 0); P(c, ")::integer"); }
        else EX(c, e->b, W_INTS, L_OTHER + 1);
        return L_OTHER;
    }
    case TK_EQ: return emit_cmp(c, e->a, e->b, " = ", L_CMP);
    case TK_NE: return emit_cmp(c, e->a, e->b, " <> ", L_CMP);
    case TK_LT: return emit_cmp(c, e->a, e->b, " < ", L_CMP);
    case TK_LE: return emit_cmp(c, e->a, e->b, " <= ", L_CMP);
    case TK_GT: return emit_cmp(c, e->a, e->b, " > ", L_CMP);
    case TK_GE: return emit_cmp(c, e->a, e->b, " >= ", L_CMP);
    }
    EX(c, e->a, W_NUM, lvl);
    P(c, op);
    EX(c, e->b, W_NUM, lvl + 1);
    return lvl;
}

static void fts_doc(tctx *c, expr *l)
{
    srcitem *s = l->src;
    if (l->colidx == -2) {
        P(c, "concat_ws(' '");
        for (int i = 0; i < s->ncols; i++) {
            P(c, ", ");
            if (!c->noqual) { I(c, s->qname); P(c, "."); }
            I(c, s->cols[i]);
        }
        P(c, ")");
    } else emit_col(c, l);
}

static int emit_like(tctx *c, expr *e)
{
    expr *l = e->a;
    switch (e->op) {
    case K_LIKE: {
        if (l->kind == E_COLLATE && l->coll == 1) l = l->a;
        int fix = l->coll == 1 || e->b->coll == 1;
        size_t st = c->out.len;
        int lv = E(c, l, T_TEXT);
        if (fix) { if (lv < L_COLLATE) wrap(c, st); P(c, " COLLATE \"C\""); }
        else if (lv < L_LIKE + 1) wrap(c, st);
        P(c, e->not_ ? " NOT ILIKE " : " ILIKE ");
        EX(c, e->b, T_TEXT, L_LIKE + 1);
        P(c, " ESCAPE ");
        if (e->c) EX(c, e->c, T_TEXT, L_LIKE + 1);
        else P(c, "''");
        return L_LIKE;
    }
    case K_GLOB:
        if (e->not_) P(c, "NOT ");
        P(c, "sqlite_glob(");
        EX(c, e->b, T_TEXT, 0);
        P(c, ", ");
        EX(c, l, T_TEXT, 0);
        P(c, ")");
        return e->not_ ? L_NOT : L_ATOM;
    case K_REGEXP:
        EX(c, l, T_TEXT, L_OTHER);
        P(c, e->not_ ? " !~ " : " ~ ");
        EX(c, e->b, T_TEXT, L_OTHER + 1);
        return L_OTHER;
    default: /* MATCH */
        if (!l->src || !l->src->t || l->src->t->pub.kind != PGX_TABLE_FTS4 || l->colidx == -1)
            terr(c, "unsupported: MATCH on something other than an fts4 table");
        if (e->not_) P(c, "NOT ");
        P(c, "sqlite_fts_match(");
        fts_doc(c, l);
        P(c, ", ");
        EX(c, e->b, T_TEXT, 0);
        P(c, ")");
        return e->not_ ? L_NOT : L_ATOM;
    }
}

static int emit_in(tctx *c, expr *e)
{
    expr *a = e->a;
    if (!e->sel && !e->intab && e->nlist == 0) {
        P(c, e->not_ ? "TRUE" : "FALSE");
        return L_ATOM;
    }
    if (e->sel) {
        int ta = T_ANY;
        int st0 = e->sel->ncols > 0 && e->sel->coltypes ? e->sel->coltypes[0] : T_ANY;
        if (a->ty == T_BOOL && st0 != T_BOOL) ta = st0 == T_TEXT ? T_TEXT : T_INT;
        else if (a->ty == T_TEXT && numeric(st0)) ta = W_NUM;
        else if (numeric(a->ty) && st0 == T_TEXT) ta = T_TEXT;
        else if (a->ty == T_UNK && st0 != T_ANY) ta = st0 == T_BOOL ? T_ANY : st0;
        EX(c, a, ta, L_LIKE + 1);
        P(c, e->not_ ? " NOT IN (" : " IN (");
        emit_select(c, e->sel, NULL);
        P(c, ")");
        return L_LIKE;
    }
    if (e->intab) {
        EX(c, a, T_ANY, L_LIKE + 1);
        P(c, e->not_ ? " NOT IN (SELECT " : " IN (SELECT ");
        const tbl *t = schema_tbl(c->s, e->intab->name);
        if (t && t->pub.ncols) I(c, t->cols[0].name); else P(c, "*");
        P(c, " FROM ");
        tr_table_name(c, e->intab->db, t ? t->pub.name : e->intab->name);
        P(c, ")");
        return L_LIKE;
    }
    int *t = ar_alloc(c->a, sizeof(int) * (size_t)(e->nlist + 1));
    t[0] = utype(a);
    for (int i = 0; i < e->nlist; i++) t[i + 1] = utype(e->list[i]);
    int u = unify_types(t, e->nlist + 1);
    if (u == T_STRLIT || u == T_BOOL) u = T_ANY;
    if (a->ty == T_UNK && u == T_ANY) u = T_TEXT;
    size_t st = c->out.len;
    int l = E(c, a, u);
    int fix = 0;
    for (int i = 0; i < e->nlist; i++) if (coll_fix(a, e->list[i])) fix = 1;
    if (fix) { if (l < L_COLLATE) wrap(c, st); P(c, coll_clause(a->coll)); }
    else if (l < L_LIKE + 1) wrap(c, st);
    P(c, e->not_ ? " NOT IN (" : " IN (");
    for (int i = 0; i < e->nlist; i++) {
        if (i) P(c, ", ");
        EX(c, e->list[i], u, 0);
    }
    P(c, ")");
    return L_LIKE;
}

static int emit_case(tctx *c, expr *e, int want)
{
    int rt = e->ty == T_STRLIT ? T_ANY : e->ty;
    if (want == T_BOOL && e->ty == T_BOOL) rt = T_BOOL;
    int bt = T_ANY;
    if (e->a) {
        int n = 0, *t = ar_alloc(c->a, sizeof(int) * (size_t)(e->nlist / 2 + 2));
        t[n++] = utype(e->a);
        for (int i = 0; i < e->nlist; i += 2) t[n++] = utype(e->list[i]);
        bt = unify_types(t, n);
        if (bt == T_STRLIT || bt == T_BOOL) bt = T_ANY;
    }
    P(c, "CASE");
    if (e->a) { P(c, " "); EX(c, e->a, bt, 0); }
    for (int i = 0; i + 1 < e->nlist; i += 2) {
        P(c, " WHEN ");
        EX(c, e->list[i], e->a ? bt : T_BOOL, 0);
        P(c, " THEN ");
        EX(c, e->list[i + 1], rt, 0);
    }
    if (e->c) { P(c, " ELSE "); EX(c, e->c, rt, 0); }
    P(c, " END");
    return L_ATOM;
}

static int emit_cast(tctx *c, expr *e)
{
    int s = e->a->ty;
    const char *fn = NULL;
    switch (pgx_affinity(e->z)) {
    case 'i':
        if (s == T_INT) return E(c, e->a, T_ANY);
        if (s == T_BOOL) { P(c, "("); EX(c, e->a, T_ANY, 0); P(c, ")::integer"); return L_ATOM; }
        fn = "sqlite_cast_int(";
        break;
    case 'r':
        if (s == T_REAL) return E(c, e->a, T_ANY);
        if (s == T_INT) { P(c, "("); EX(c, e->a, T_ANY, 0); P(c, ")::double precision"); return L_ATOM; }
        fn = "sqlite_cast_real(";
        break;
    case 't':
        if (s == T_TEXT) return E(c, e->a, T_ANY);
        /* PG's float8/bytea text output differs from SQLite's (1.0 -> '1', blobs -> '\x..') */
        P(c, s == T_REAL || s == T_BLOB ? "sqlite_text(" : "(");
        EX(c, e->a, s == T_BOOL ? T_INT : T_ANY, 0);
        P(c, s == T_REAL || s == T_BLOB ? ")" : ")::text");
        return L_ATOM;
    case 'b':
        if (s == T_BLOB) return E(c, e->a, T_ANY);
        fn = "sqlite_cast_blob(";
        break;
    default:
        if (s == T_INT || s == T_REAL) return E(c, e->a, T_ANY);
        fn = "sqlite_cast_numeric(";
    }
    P(c, fn);
    EX(c, e->a, (s == T_BOOL ? T_INT : T_ANY) | W_BIG, 0);
    P(c, ")");
    return L_ATOM;
}

/* emits e in its own form; want is only a context hint (bool literal form, bigint literals) */
static int raw(tctx *c, expr *e, int want, int big)
{
    switch (e->kind) {
    case E_INT:
        if (e->ty == T_REAL) { emit_number(c, e->z, e->n, 1); P(c, "::double precision"); return L_ATOM; }
        if (big) { emit_number(c, e->z, e->n, 0); P(c, "::bigint"); return L_ATOM; }
        emit_number(c, e->z, e->n, 0);
        return L_ATOM;
    case E_FLOAT:
        emit_number(c, e->z, e->n, 1);
        P(c, "::double precision");
        return L_ATOM;
    case E_STR: jb_putn(OUT, e->z, (size_t)e->n); return L_ATOM;
    case E_BLOB:
        P(c, "'\\x");
        jb_putn(OUT, e->z + 2, (size_t)(e->n - 3));
        P(c, "'::bytea");
        return L_ATOM;
    case E_NULL: P(c, "NULL"); return L_ATOM;
    case E_BOOLLIT:
        if (want == T_BOOL) P(c, e->op ? "TRUE" : "FALSE");
        else P(c, e->op ? "1" : "0");
        return L_ATOM;
    case E_CTIME:
        P(c, e->op == K_CURRENT_DATE ? "sqlite_date('now')" : e->op == K_CURRENT_TIME ? "sqlite_time('now')" : "sqlite_datetime('now')");
        return L_ATOM;
    case E_PARAM: emit_param(c, e->param); return L_ATOM;
    case E_COL: return emit_col(c, e);
    case E_ALIAS: return E(c, e->a, want | big);
    case E_FUNC: return emit_func(c, e, want);
    case E_UNOP:
        if (e->op == TK_PLUS) return E(c, e->a, want | big);
        if (e->op == TK_BITNOT) { P(c, "~"); EX(c, e->a, W_INTS, L_UNARY); return L_UNARY; }
        P(c, "-");
        EX(c, e->a, W_NUM | big, L_UNARY + (e->a->kind == E_UNOP));
        return L_UNARY;
    case E_BINOP: return emit_arith(c, e);
    case E_AND: case E_OR: {
        int l = e->kind == E_AND ? L_AND : L_OR;
        EX(c, e->a, T_BOOL, l);
        P(c, e->kind == E_AND ? " AND " : " OR ");
        EX(c, e->b, T_BOOL, l);
        return l;
    }
    case E_NOT:
        P(c, "NOT ");
        EX(c, e->a, T_BOOL, L_NOT);
        return L_NOT;
    case E_LIKE: return emit_like(c, e);
    case E_BETWEEN: {
        int ta, tb, tc, dummy;
        cmp_targets(e->a, e->b, &ta, &tb);
        cmp_targets(e->a, e->c, &dummy, &tc);
        if (ta == T_ANY) ta = dummy;
        EX(c, e->a, ta, L_OTHER);
        P(c, e->not_ ? " NOT BETWEEN " : " BETWEEN ");
        EX(c, e->b, tb, L_OTHER);
        P(c, " AND ");
        EX(c, e->c, tc, L_OTHER);
        return L_LIKE;
    }
    case E_IN: return emit_in(c, e);
    case E_IS: {
        expr *a = e->a, *b = e->b;
        if (a->kind == E_NULL && b->kind != E_NULL) { expr *t = a; a = b; b = t; }
        if (b->kind == E_NULL) {
            EX(c, a, a->ty == T_UNK ? T_TEXT | W_BIG : T_ANY, L_IS + 1);
            P(c, e->not_ ? " IS NOT NULL" : " IS NULL");
            return L_IS;
        }
        if (b->kind == E_BOOLLIT) {
            EX(c, a, T_BOOL, L_IS + 1);
            P(c, e->not_ ? " IS NOT " : " IS ");
            P(c, b->op ? "TRUE" : "FALSE");
            return L_IS;
        }
        return emit_cmp(c, a, b, e->not_ ? " IS DISTINCT FROM " : " IS NOT DISTINCT FROM ", L_IS);
    }
    case E_ISNULL:
        EX(c, e->a, e->a->ty == T_UNK ? T_TEXT | W_BIG : T_ANY, L_IS + 1);
        P(c, e->not_ ? " IS NOT NULL" : " IS NULL");
        return L_IS;
    case E_CASE: return emit_case(c, e, want);
    case E_CAST: return emit_cast(c, e);
    case E_COLLATE: {
        int t = e->a->ty;
        if (t == T_INT || t == T_REAL || t == T_BLOB || t == T_BOOL || t == T_NULL) return E(c, e->a, want | big);
        EX(c, e->a, t == T_UNK ? T_TEXT | W_BIG : T_ANY, L_COLLATE);
        tr_collation(c, e->z);
        return L_COLLATE;
    }
    case E_EXISTS:
        P(c, "EXISTS (");
        emit_select(c, e->sel, NULL);
        P(c, ")");
        return L_ATOM;
    case E_SUBQ:
        P(c, "(");
        emit_select(c, e->sel, NULL);
        P(c, ")");
        return L_ATOM;
    case E_VECTOR:
        P(c, "(");
        arglist(c, e, 0, T_ANY);
        P(c, ")");
        return L_ATOM;
    case E_RAISE:
        terr(c, "unsupported: RAISE() outside a trigger");
    }
    terr(c, "internal: expression kind %d", e->kind);
}

static int E(tctx *c, expr *e, int want)
{
    int big = want & W_BIG;
    want &= ~W_BIG;
    int s = e->ty;
    if (e->kind == E_ALIAS || (e->kind == E_UNOP && e->op == TK_PLUS)) return E(c, e->a, want | big);
    if (want == T_BOOL) {
        if (s == T_BOOL) return raw(c, e, T_BOOL, 0);
        if (e->kind == E_INT) { P(c, is_nonzero_lit(e) ? "TRUE" : "FALSE"); return L_ATOM; }
        if (e->kind == E_NULL) { P(c, "NULL"); return L_ATOM; }
        P(c, "sqlite_truthy(");
        raw(c, e, T_ANY, 0);
        P(c, ")");
        return L_ATOM;
    }
    if (want == T_ANY || s == T_ANY || s == T_NULL) return raw(c, e, want, big);
    if (s == T_BOOL) {
        if (e->kind == E_BOOLLIT) {
            if (want == T_TEXT) P(c, e->op ? "'1'" : "'0'");
            else P(c, e->op ? (big ? "1::bigint" : "1") : (big ? "0::bigint" : "0"));
            return L_ATOM;
        }
        P(c, "(");
        raw(c, e, T_BOOL, 0);
        P(c, want == T_TEXT ? ")::integer::text" : big ? ")::integer::bigint" : ")::integer");
        return L_ATOM;
    }
    if (s == T_UNK) {
        if (!big) return raw(c, e, want, 0);
        raw(c, e, want, 0);
        P(c, want == T_INT || want == W_INTS ? "::bigint" : want == T_TEXT ? "::text" : want == T_BLOB ? "::bytea" : "::double precision");
        return L_ATOM;
    }
    const char *fn = NULL;
    switch (want) {
    case T_INT: if (s == T_TEXT || s == T_BLOB) fn = "sqlite_cast_int("; break;
    case W_INTS: if (s == T_TEXT || s == T_BLOB || s == T_REAL || (s == T_STRLIT && e->numlit != 1)) fn = "sqlite_cast_int("; break;
    case T_REAL: if (s == T_TEXT || s == T_BLOB) fn = "sqlite_cast_real("; break;
    case W_NUM:
        if (s == T_TEXT || s == T_BLOB) fn = "sqlite_cast_numeric(";
        else if (s == T_STRLIT) {
            if (!e->numlit) { fn = "sqlite_cast_numeric("; break; }
            int i = 1, n = e->n - 1;
            while (i < n && e->z[i] == ' ') i++;
            while (n > i && e->z[n - 1] == ' ') n--;
            int neg = e->z[i] == '-';
            if (neg) P(c, "(");
            jb_putn(OUT, e->z + i, (size_t)(n - i));
            if (e->numlit == 2) P(c, "::double precision");
            if (neg) P(c, ")");
            return L_ATOM;
        }
        break;
    case T_TEXT:
        if (s == T_INT || s == T_REAL) {
            if (e->kind == E_INT && e->ty == T_INT) { P(c, "'"); emit_number(c, e->z, e->n, 0); P(c, "'"); return L_ATOM; }
            P(c, s == T_REAL ? "sqlite_text(" : "(");
            raw(c, e, T_ANY, 0);
            P(c, s == T_REAL ? ")" : ")::text");
            return L_ATOM;
        }
        break;
    case T_BLOB: if (s == T_TEXT || s == T_STRLIT || s == T_INT || s == T_REAL) fn = "sqlite_cast_blob("; break;
    }
    if (fn) {
        P(c, fn);
        raw(c, e, T_ANY, s == T_INT || s == T_STRLIT);
        P(c, ")");
        return L_ATOM;
    }
    return raw(c, e, want, big);
}

void tr_expr(tctx *c, expr *e, int want) { EX(c, e, want, 0); }
int tr_is_nonzero_lit(expr *e) { return is_nonzero_lit(e); }

/* ---- SELECT ---- */
static void emit_order(tctx *c, ordterm *o, int n, int top)
{
    for (int i = 0; i < n; i++) {
        if (i) P(c, ", ");
        expr *e = o[i].e;
        expr *b = e->kind == E_COLLATE ? e->a : e;
        if (top && b->kind == E_ALIAS && b == e) I(c, e->z);
        else if (top && b->kind == E_ALIAS && e->kind == E_COLLATE) { I(c, b->z); tr_collation(c, e->z); }
        else if (top && (e->kind == E_STR || e->kind == E_FLOAT || e->kind == E_NULL || e->kind == E_BLOB)) P(c, "NULL::text");
        else EX(c, e, T_ANY, 0);
        if (o[i].desc) P(c, " DESC");
        int nf = o[i].nulls ? o[i].nulls == 1 : !o[i].desc;
        P(c, nf ? " NULLS FIRST" : " NULLS LAST");
    }
}

static void emit_window(tctx *c, window *w)
{
    if (w->name && !w->npart && !w->norder && !w->has_frame) { I(c, w->name); return; }
    P(c, "(");
    int sp = 0;
    if (w->name) { I(c, w->name); sp = 1; }
    if (w->npart) {
        if (sp) P(c, " ");
        P(c, "PARTITION BY ");
        for (int i = 0; i < w->npart; i++) { if (i) P(c, ", "); EX(c, w->part[i], T_ANY, 0); }
        sp = 1;
    }
    if (w->norder) { if (sp) P(c, " "); P(c, "ORDER BY "); emit_order(c, w->order, w->norder, 0); sp = 1; }
    if (w->has_frame) {
        if (sp) P(c, " ");
        P(c, w->f_type == K_ROWS ? "ROWS " : w->f_type == K_RANGE ? "RANGE " : "GROUPS ");
        static const char *bk[] = { "", "UNBOUNDED PRECEDING", " PRECEDING", "CURRENT ROW", " FOLLOWING", "UNBOUNDED FOLLOWING" };
        if (w->f_end_kind) P(c, "BETWEEN ");
        if (w->f_start) EX(c, w->f_start, T_ANY, L_ATOM);
        P(c, bk[w->f_start_kind]);
        if (w->f_end_kind) {
            P(c, " AND ");
            if (w->f_end) EX(c, w->f_end, T_ANY, L_ATOM);
            P(c, bk[w->f_end_kind]);
        }
        static const char *ex[] = { "", " EXCLUDE NO OTHERS", " EXCLUDE CURRENT ROW", " EXCLUDE GROUP", " EXCLUDE TIES" };
        P(c, ex[w->f_exclude]);
    }
    P(c, ")");
}

static void emit_src(tctx *c, srcitem *it)
{
    switch (it->kind) {
    case SRC_SUB:
        P(c, "(");
        emit_select(c, it->sub, NULL);
        P(c, ") AS ");
        I(c, it->qname);
        return;
    case SRC_FUNC:
        if (it->local) terr(c, "unsupported: table-valued function %s()", it->name);
        P(c, "json_array_elements_text((");
        EX(c, it->fargs[0], T_TEXT, 0);
        P(c, ")::json) AS ");
        I(c, it->qname);
        P(c, "(\"value\")");
        return;
    case SRC_CTE:
        I(c, it->cte->name);
        break;
    default:
        tr_table_name(c, it->db, it->t ? it->t->pub.name : it->name);
    }
    if (it->alias) { P(c, " AS "); I(c, it->alias); }
}

static void emit_using(tctx *c, core *co, int k)
{
    srcitem *it = co->from[k];
    if (it->nusing) {
        P(c, " USING (");
        for (int u = 0; u < it->nusing; u++) { if (u) P(c, ", "); I(c, it->usingc[u]); }
        P(c, ")");
        return;
    }
    /* NATURAL: the columns both sides have */
    int n = 0;
    for (int j = 0; j < it->ncols; j++) {
        int found = 0;
        for (int p = 0; p < k && !found; p++)
            for (int q = 0; q < co->from[p]->ncols; q++)
                if (co->from[p]->cols[q] && ci_eq(co->from[p]->cols[q], it->cols[j])) { found = 1; break; }
        if (!found) continue;
        P(c, n ? ", " : " USING (");
        I(c, it->cols[j]);
        n++;
    }
    if (n) P(c, ")");
    else P(c, " ON TRUE");
}

static void emit_from(tctx *c, core *co, vec *later)
{
    for (int k = 0; k < co->nfrom; k++) {
        srcitem *it = co->from[k];
        if (k) {
            int has_cond = it->on || it->nusing || it->natural;
            switch (it->jointype) {
            case JT_LEFT: P(c, " LEFT JOIN "); break;
            case JT_RIGHT: P(c, " RIGHT JOIN "); break;
            case JT_FULL: P(c, " FULL JOIN "); break;
            default: P(c, has_cond ? " JOIN " : " CROSS JOIN ");
            }
        }
        emit_src(c, it);
        if (!k) continue;
        if (it->nusing || it->natural) emit_using(c, co, k);
        else if (it->on) {
            if (it->on_later) { P(c, " ON TRUE"); vec_push(c->a, later, it->on); }
            else {
                P(c, " ON ");
                int sv = c->no_anyvalue; c->no_anyvalue = 1;
                EX(c, it->on, T_BOOL, 0);
                c->no_anyvalue = sv;
            }
        } else if (it->jointype == JT_LEFT || it->jointype == JT_RIGHT || it->jointype == JT_FULL) P(c, " ON TRUE");
    }
}

static void emit_values(tctx *c, core *co, const int *tgt)
{
    P(c, "VALUES ");
    for (int r = 0; r < co->nrows; r++) {
        P(c, r ? ", (" : "(");
        for (int i = 0; i < co->nvcols; i++) {
            if (i) P(c, ", ");
            int t = tgt ? tgt[i] : T_ANY;
            EX(c, co->values[r][i], t == T_STRLIT ? T_ANY : t, 0);
        }
        P(c, ")");
    }
}

static void emit_core(tctx *c, core *co, select *s, const int *tgt, int big)
{
    if (co->values) {
        int *t = (int *)tgt;
        if (!t && co->nrows > 1 && co->outtypes) t = co->outtypes;
        emit_values(c, co, t);
        return;
    }
    P(c, "SELECT ");
    if (co->distinct && !co->drop_distinct && !co->distinct_rewrite) P(c, "DISTINCT ");
    int ncols = 0;
    for (int i = 0; i < co->ncols; i++) {
        rescol *r = &co->cols[i];
        if (r->star && !co->star_expand) {
            if (ncols++) P(c, ", ");
            if (r->star == 2) {
                int any = 0;
                for (int k = 0; k < co->nfrom; k++) if (ci_eq(co->from[k]->qname, r->star_tbl)) { I(c, co->from[k]->qname); any = 1; break; }
                if (!any) I(c, r->star_tbl);
                P(c, ".*");
            } else P(c, "*");
            continue;
        }
        for (int j = 0; j < co->nx; j++) {
            rescol *x = &co->xcols[j];
            if (x->origin != i) continue;
            if (ncols++) P(c, ", ");
            if (!x->e) {   /* unknown table: its '*' as written */
                I(c, x->star_tbl);
                P(c, ".*");
                continue;
            }
            int t = tgt && j < (s ? s->ncols : co->nx) ? tgt[j] : T_ANY;
            size_t st = c->out.len;
            EX(c, x->e, (t == T_STRLIT ? T_ANY : t) | big, 0);
            if (x->alias) { P(c, " AS "); I(c, x->alias); }
            else {
                /* a bare column keeps its name when wrapped (any_value, casts): outer queries use it */
                expr *b = x->e;
                while (b->kind == E_ALIAS) b = b->a;
                if (b->kind == E_COL && b->colname) {
                    jbuf q;
                    jb_init(&q);
                    emit_ident(&q, b->colname);
                    size_t len = c->out.len - st;
                    if (q.p && (len < q.len || memcmp(c->out.p + c->out.len - q.len, q.p, q.len))) { P(c, " AS "); jb_puts(OUT, q.p); }
                    jb_free(&q);
                }
            }
        }
    }
    vec later = { 0 };
    if (co->nfrom) { P(c, " FROM "); emit_from(c, co, &later); }
    int sv = c->no_anyvalue;
    c->no_anyvalue = 1;
    if (co->where || later.n) {
        P(c, " WHERE ");
        int n = 0;
        for (int i = 0; i < later.n; i++) { if (n++) P(c, " AND "); EX(c, later.v[i], T_BOOL, L_AND); }
        if (co->where) { if (n++) P(c, " AND "); EX(c, co->where, T_BOOL, n > 1 ? L_AND : 0); }
    }
    if (co->distinct_rewrite) {
        P(c, " GROUP BY ");
        for (int i = 0; i < co->nx; i++) jb_printf(OUT, i ? ", %d" : "%d", i + 1);
    } else if (co->ngroup) {
        P(c, " GROUP BY ");
        for (int i = 0; i < co->ngroup; i++) {
            if (i) P(c, ", ");
            expr *g = co->group[i];
            if (g->kind == E_STR || g->kind == E_FLOAT || g->kind == E_NULL || g->kind == E_BLOB) P(c, "NULL::text");
            else EX(c, g, T_ANY, 0);
        }
    }
    c->no_anyvalue = sv;
    if (co->having) { P(c, " HAVING "); EX(c, co->having, T_BOOL, 0); }
    if (co->nwindows) {
        P(c, " WINDOW ");
        for (int i = 0; i < co->nwindows; i++) {
            if (i) P(c, ", ");
            I(c, co->windows[i]->defname);
            P(c, " AS ");
            window w = *co->windows[i];
            if (w.name && !w.npart && !w.norder && !w.has_frame) { P(c, "("); I(c, w.name); P(c, ")"); }
            else emit_window(c, &w);
        }
    }
}

static void emit_with(tctx *c, with *w)
{
    P(c, w->recursive ? "WITH RECURSIVE " : "WITH ");
    for (int i = 0; i < w->n; i++) {
        cte *ct = &w->ctes[i];
        if (i) P(c, ", ");
        I(c, ct->name);
        if (ct->ncols) {
            P(c, "(");
            for (int k = 0; k < ct->ncols; k++) { if (k) P(c, ", "); I(c, ct->cols[k]); }
            P(c, ")");
        }
        P(c, ct->mat == 1 ? " AS MATERIALIZED (" : ct->mat == 2 ? " AS NOT MATERIALIZED (" : " AS (");
        emit_select(c, ct->sel, NULL);
        P(c, ")");
    }
    P(c, " ");
}

static int is_neg_lit(expr *e)
{
    return e->kind == E_UNOP && e->op == TK_MINUS && (e->a->kind == E_INT || e->a->kind == E_FLOAT);
}

static void emit_limit(tctx *c, expr *limit, expr *offset)
{
    /* SQLite: a negative LIMIT means no limit, a negative OFFSET means 0; PG rejects both */
    if (limit) {
        P(c, " LIMIT ");
        if (is_neg_lit(limit)) P(c, "ALL");
        else if (limit->kind == E_INT) EX(c, limit, T_INT, 0);
        else { P(c, "NULLIF(GREATEST("); EX(c, limit, T_INT | W_BIG, 0); P(c, ", -1::bigint), -1)"); }
    }
    if (offset && !is_neg_lit(offset)) {
        P(c, " OFFSET ");
        if (offset->kind == E_INT) EX(c, offset, T_INT, 0);
        else { P(c, "GREATEST("); EX(c, offset, T_INT | W_BIG, 0); P(c, ", 0::bigint)"); }
    }
}

/* tgt: per result column target type (INSERT ... SELECT), or NULL */
static void emit_select(tctx *c, select *s, const int *tgt)
{
    if (s->with) emit_with(c, s->with);
    const int *t = tgt;
    if (!t && s->ncores > 1 && s->ncols > 0) t = s->coltypes;
    int big = s->is_recursive_cte_body ? W_BIG : 0;
    for (int k = 0; k < s->ncores; k++) {
        if (k) {
            switch (s->ops[k - 1]) {
            case CO_UNION: P(c, " UNION "); break;
            case CO_UNION_ALL: P(c, " UNION ALL "); break;
            case CO_INTERSECT: P(c, " INTERSECT "); break;
            default: P(c, " EXCEPT ");
            }
        }
        emit_core(c, s->cores[k], s, t, big);
    }
    if (s->norder) {
        core *co = s->cores[0];
        P(c, " ORDER BY ");
        if (s->ncores == 1 && co->distinct_rewrite) {
            for (int i = 0; i < s->norder; i++) {
                ordterm o = s->order[i];
                if (i) P(c, ", ");
                if (o.matched) emit_order(c, &o, 1, 1);
                else {
                    expr *e = o.e, *b = e->kind == E_COLLATE ? e->a : e;
                    P(c, "sqlite_any_value(");
                    EX(c, b, T_ANY, 0);
                    P(c, ")");
                    if (b != e) tr_collation(c, e->z);
                    if (o.desc) P(c, " DESC");
                    int nf = o.nulls ? o.nulls == 1 : !o.desc;
                    P(c, nf ? " NULLS FIRST" : " NULLS LAST");
                }
            }
        } else emit_order(c, s->order, s->norder, 1);
    }
    emit_limit(c, s->limit, s->offset);
}

void tr_emit_select(tctx *c, select *s) { emit_select(c, s, NULL); }

/* ---- DML ---- */
static int col_target(const tbl *t, int ci) { return ci >= 0 ? t->ty[ci] : T_INT; }

/* target column for an INSERT/UPDATE column name: index, -1 rowid, -2 unknown */
static int target_col(const tbl *t, const char *name, const char **pgname)
{
    int ci = col_index(t, name);
    if (ci >= 0) { *pgname = t->cols[ci].name; return ci; }
    if (is_rowid_name(name) || (t->pub.kind == PGX_TABLE_FTS4 && ci_eq(name, "docid"))) {
        if (!t->pub.rowid_col) return -2;
        *pgname = t->pub.rowid_col;
        int ri = col_index(t, t->pub.rowid_col);
        return ri >= 0 ? ri : -1;
    }
    return -2;
}

/* Resolution of SELECT/INSERT/UPDATE/DELETE; records touched tables for routing. */
void tr_resolve(tctx *c, stmt *st, scope *outer)
{
    if (st->type == S_SELECT) { res_select(c, st->sel, outer, NULL); return; }
    scope *up = st->with ? res_with(c, st->with, outer) : outer;
    st->wscope = up;
    const tbl *t = schema_tbl(c->s, st->target->name);
    int temp = st->target->db && ci_eq(st->target->db, "temp");
    if (t && temp && !t->temp) t = NULL;
    int local = t ? t->pub.kind == PGX_TABLE_LOCAL : temp || !strncmp(st->target->name, "sqlite_", 7);
    tr_touch_table(c, t ? t->pub.name : st->target->name, local);
    st->ttbl = t;
    if (st->sel) res_select(c, st->sel, up, NULL);
    for (int r = 0; r < st->nrows; r++) for (int i = 0; i < st->nvcols; i++) res_expr(c, st->values[r][i], up);
    if (!t) return;
    srcitem *it = table_item_for(c, t, st->target->alias);
    it->db = st->target->db;
    scope *ts = scope_with(c, up, &it, 1, NULL);
    st->sc_target = ts;
    scope *sc = ts;
    if (st->type == S_UPDATE && st->nfrom) {
        srcitem **items = ar_alloc(c->a, sizeof(srcitem *) * (size_t)(st->nfrom + 1));
        items[0] = it;
        for (int i = 0; i < st->nfrom; i++) {
            res_src(c, st->from[i], up, up);
            st->from[i]->pos = i + 1;
            items[i + 1] = st->from[i];
        }
        sc = scope_with(c, up, items, st->nfrom + 1, NULL);
        for (int i = 0; i < st->nfrom; i++) if (st->from[i]->on) res_expr(c, st->from[i]->on, sc);
    }
    st->sc_full = sc;
    for (int i = 0; i < st->nset; i++) if (st->setvals[i]) res_expr(c, st->setvals[i], sc);
    res_expr(c, st->where, sc);
    for (int k = 0; k < st->nupserts; k++) {
        upsert *u = st->upserts[k];
        srcitem *items[2] = { it, pseudo_item(c, t, "excluded") };
        scope *us = scope_with(c, up, items, 2, NULL);
        if (u->target_where) res_expr(c, u->target_where, ts);
        for (int i = 0; i < u->nset; i++) if (u->setvals[i]) res_expr(c, u->setvals[i], us);
        res_expr(c, u->where, us);
    }
    for (int i = 0; i < st->nret; i++) if (!st->ret[i].star) res_expr(c, st->ret[i].e, ts);
}

static void emit_returning(tctx *c, stmt *st, const tbl *t, int *rowid_out)
{
    int n = 0;
    if (st->nret) {
        P(c, " RETURNING ");
        for (int i = 0; i < st->nret; i++) {
            rescol *r = &st->ret[i];
            if (r->star) {
                for (int k = 0; k < t->pub.ncols; k++) {
                    if (n++) P(c, ", ");
                    I(c, t->cols[k].name);
                }
                continue;
            }
            if (n++) P(c, ", ");
            EX(c, r->e, T_ANY, 0);
            if (r->alias) { P(c, " AS "); I(c, r->alias); }
        }
    }
    if (rowid_out && t->pub.rowid_col && !t->is_view && !t->content && !t->without_rowid) {
        P(c, n ? ", " : " RETURNING ");
        I(c, t->pub.rowid_col);
        *rowid_out = n;
    }
}

static void emit_set(tctx *c, const tbl *t, const char **cols, int *multi, expr **vals, int n)
{
    int first = 1;
    for (int i = 0; i < n; i++) {
        int m = multi ? multi[i] : 1;
        if (m == 0) continue;
        if (m > 1) {
            if (!first) P(c, ", ");
            first = 0;
            P(c, "(");
            for (int k = 0; k < m; k++) {
                const char *pg = cols[i + k];
                if (target_col(t, cols[i + k], &pg) == -2) terr(c, "no such column: %s", cols[i + k]);
                if (k) P(c, ", ");
                I(c, pg);
            }
            P(c, ") = ");
            EX(c, vals[i], T_ANY, 0);
            continue;
        }
        int dup = 0;   /* SQLite: the last assignment of a column wins, PG refuses duplicates */
        for (int k = i + 1; k < n; k++) if ((!multi || multi[k] == 1) && ci_eq(cols[k], cols[i])) dup = 1;
        if (dup) continue;
        const char *pg = cols[i];
        int ci = target_col(t, cols[i], &pg);
        if (ci == -2) terr(c, "no such column: %s", cols[i]);
        if (t->pub.rowid_col && ci_eq(pg, t->pub.rowid_col)) c->sets_rowid = 1;
        if (!first) P(c, ", ");
        first = 0;
        I(c, pg);
        P(c, " = ");
        EX(c, vals[i], col_target(t, ci), 0);
    }
}

static const tbl *dml_target(tctx *c, stmt *st)
{
    const tbl *t = st->ttbl;
    if (!t) terr(c, "no such table: %s", st->target->name);
    if (t->is_view && !t->content) terr(c, "cannot modify %s because it is a view", t->pub.name);
    return t;
}

static int uniq_covered(const tbl *t, const uniqset *u, const char **cols, int n)
{
    for (int k = 0; k < u->ncols; k++) {
        int found = 0;
        for (int i = 0; i < n && !found; i++) {
            if (ci_eq(cols[i], u->cols[k])) found = 1;
            else if (t->ipk >= 0 && ci_eq(u->cols[k], t->cols[t->ipk].name) && is_rowid_name(cols[i])) found = 1;
        }
        if (!found) return 0;
    }
    return 1;
}

static void emit_insert(tctx *c, stmt *st, int *rowid_out)
{
    const tbl *t = dml_target(c, st);
    int n = st->nicols;
    const char **cols = st->icols;
    if (!n && !st->default_values) {   /* PG gets an explicit list: the hidden _rowid must not take a value */
        n = t->pub.ncols;
        cols = ar_alloc(c->a, sizeof(char *) * (size_t)(n + 1));
        for (int i = 0; i < n; i++) cols[i] = t->cols[i].name;
    }
    int *tgt = ar_alloc(c->a, sizeof(int) * (size_t)(n + 1));
    const char **pgc = ar_alloc(c->a, sizeof(char *) * (size_t)(n + 1));
    for (int i = 0; i < n; i++) {
        pgc[i] = cols[i];
        int ci = target_col(t, cols[i], &pgc[i]);
        if (ci == -2) terr(c, "table %s has no column named %s", t->pub.name, cols[i]);
        tgt[i] = col_target(t, ci);
        if (t->pub.rowid_col && ci_eq(pgc[i], t->pub.rowid_col)) c->sets_rowid = 1;
    }
    if (st->nrows && st->nvcols != n) terr(c, "%d values for %d columns", st->nvcols, n);
    if (st->sel && st->sel->ncols >= 0 && st->sel->ncols != n) terr(c, "%d values for %d columns", st->sel->ncols, n);
    /* OR REPLACE: the unique keys the new row can hit */
    const uniqset *key = NULL;
    int nkeys = 0;
    if (st->orconf == OR_REPLACE && !st->nupserts) {
        for (int k = 0; k < t->nuniq; k++) {
            if (!uniq_covered(t, &t->uniq[k], cols, n)) continue;
            int dupkey = 0;
            for (int j = 0; j < k; j++)
                if (t->uniq[j].ncols == t->uniq[k].ncols && uniq_covered(t, &t->uniq[j], t->uniq[k].cols, t->uniq[k].ncols)) dupkey = 1;
            if (dupkey) continue;
            if (!key) key = &t->uniq[k];
            nkeys++;
        }
    }
    /* a single statement cannot replace rows on two keys: a DELETE in a CTE is not visible to the
     * INSERT's unique check, so PG would report the conflict SQLite resolves */
    if (nkeys > 1) terr(c, "unsupported: INSERT OR REPLACE that can conflict on several unique keys");
    if (st->with) emit_with(c, st->with);
    P(c, "INSERT INTO ");
    tr_table_name(c, st->target->db, t->pub.name);
    if (st->target->alias) { P(c, " AS "); I(c, st->target->alias); }
    if (st->default_values) P(c, " DEFAULT VALUES");
    else {
        P(c, " (");
        for (int i = 0; i < n; i++) { if (i) P(c, ", "); I(c, pgc[i]); }
        P(c, ") ");
        if (st->sel) emit_select(c, st->sel, tgt);
        else {
            P(c, "VALUES ");
            for (int r = 0; r < st->nrows; r++) {
                P(c, r ? ", (" : "(");
                for (int i = 0; i < n; i++) {
                    if (i) P(c, ", ");
                    EX(c, st->values[r][i], tgt[i], 0);
                }
                P(c, ")");
            }
        }
    }
    if (st->nupserts) {
        if (st->nupserts > 1) terr(c, "unsupported: more than one ON CONFLICT clause");
        upsert *u = st->upserts[0];
        P(c, " ON CONFLICT");
        if (u->ntarget) {
            P(c, " (");
            for (int i = 0; i < u->ntarget; i++) {
                if (i) P(c, ", ");
                const char *pg = u->target[i].name;
                if (!pg || target_col(t, pg, &pg) == -2) terr(c, "unsupported: ON CONFLICT target that is not a column");
                I(c, pg);
                if (u->target[i].coll) tr_collation(c, u->target[i].coll);
            }
            P(c, ")");
            if (u->target_where) {
                P(c, " WHERE ");
                int sv = c->noqual; c->noqual = 1;
                EX(c, u->target_where, T_BOOL, 0);
                c->noqual = sv;
            }
        }
        if (u->donothing) P(c, " DO NOTHING");
        else {
            if (!u->ntarget) terr(c, "unsupported: ON CONFLICT DO UPDATE without a conflict target");
            P(c, " DO UPDATE SET ");
            emit_set(c, t, u->setcols, u->setmulti, u->setvals, u->nset);
            if (u->where) { P(c, " WHERE "); EX(c, u->where, T_BOOL, 0); }
        }
    } else if (st->orconf == OR_IGNORE) P(c, " ON CONFLICT DO NOTHING");
    else if (nkeys == 1) {
        /* REPLACE = delete + insert: every other column takes the new row's value (or its default) */
        P(c, " ON CONFLICT (");
        for (int j = 0; j < key->ncols; j++) { if (j) P(c, ", "); I(c, key->cols[j]); }
        P(c, ")");
        int m = 0;
        for (int k = 0; k < t->pub.ncols; k++) {
            int inkey = 0;
            for (int j = 0; j < key->ncols; j++) if (ci_eq(key->cols[j], t->cols[k].name)) inkey = 1;
            if (inkey) continue;
            P(c, m++ ? ", " : " DO UPDATE SET ");
            I(c, t->cols[k].name);
            P(c, " = EXCLUDED.");
            I(c, t->cols[k].name);
        }
        if (!m) P(c, " DO NOTHING");
    }
    emit_returning(c, st, t, c->in_trigger ? NULL : rowid_out);
}

static void emit_where(tctx *c, expr *where, vec *later)
{
    if (!where && !later->n) return;
    P(c, " WHERE ");
    int n = 0;
    for (int i = 0; i < later->n; i++) { if (n++) P(c, " AND "); EX(c, later->v[i], T_BOOL, L_AND); }
    if (where) { if (n++) P(c, " AND "); EX(c, where, T_BOOL, n > 1 ? L_AND : 0); }
}

static void emit_update(tctx *c, stmt *st)
{
    const tbl *t = dml_target(c, st);
    if (st->norder || st->limit) terr(c, "unsupported: UPDATE with ORDER BY/LIMIT");
    if (st->with) emit_with(c, st->with);
    P(c, "UPDATE ");
    tr_table_name(c, st->target->db, t->pub.name);
    if (st->target->alias) { P(c, " AS "); I(c, st->target->alias); }
    P(c, " SET ");
    emit_set(c, t, st->setcols, st->setmulti, st->setvals, st->nset);
    vec later = { 0 };
    if (st->nfrom) {
        core fc = { 0 };
        fc.from = st->from; fc.nfrom = st->nfrom;
        P(c, " FROM ");
        emit_from(c, &fc, &later);
    }
    emit_where(c, st->where, &later);
    emit_returning(c, st, t, NULL);
}

static void emit_delete(tctx *c, stmt *st)
{
    const tbl *t = dml_target(c, st);
    if (st->norder || st->limit) terr(c, "unsupported: DELETE with ORDER BY/LIMIT");
    if (st->with) emit_with(c, st->with);
    P(c, "DELETE FROM ");
    tr_table_name(c, st->target->db, t->pub.name);
    if (st->target->alias) { P(c, " AS "); I(c, st->target->alias); }
    vec later = { 0 };
    emit_where(c, st->where, &later);
    emit_returning(c, st, t, NULL);
}

int tr_emit(tctx *c, stmt *st)
{
    int rowid = -1;
    switch (st->type) {
    case S_SELECT: emit_select(c, st->sel, NULL); break;
    case S_INSERT: emit_insert(c, st, &rowid); break;
    case S_UPDATE: emit_update(c, st); break;
    case S_DELETE: emit_delete(c, st); break;
    }
    return rowid;
}
