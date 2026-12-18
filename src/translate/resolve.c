/* Name resolution and type inference over the AST (before emission).
 * SPDX-License-Identifier: LGPL-3.0-only */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "translate/tr.h"

void terr(tctx *c, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->err, sizeof c->err, fmt, ap);
    va_end(ap);
    longjmp(*c->jb, 1);
}

/* ---- function table ---- */
#define F_AGG 1
#define F_WIN 2
#define F_NOPG 4
const fdef fdefs[] = {
    { "abs", "abs", FA_NUM, R_ARG1, 0 },
    { "acos", "acos", FA_REAL, T_REAL, 0 }, { "asin", "asin", FA_REAL, T_REAL, 0 }, { "atan", "atan", FA_REAL, T_REAL, 0 },
    { "atan2", "atan2", FA_REAL, T_REAL, 0 }, { "avg", "avg", FA_NUM, T_REAL, F_AGG },
    { "ceil", "ceil", FA_REAL, T_REAL, 0 }, { "ceiling", "ceil", FA_REAL, T_REAL, 0 },
    { "changes", NULL, 0, T_INT, F_NOPG }, { "char", "sqlite_char", FA_INT, T_TEXT, 0 },
    { "coalesce", NULL, FA_SPECIAL, R_UNIFY, 0 }, { "concat", "concat", FA_VAL, T_TEXT, 0 },
    { "concat_ws", "sqlite_concat_ws", FA_TEXT, T_TEXT, 0 }, { "cos", "cos", FA_REAL, T_REAL, 0 },
    { "cosh", "cosh", FA_REAL, T_REAL, 0 }, { "count", "count", FA_RAW, T_INT, F_AGG },
    { "cume_dist", "cume_dist", 0, T_REAL, F_WIN }, { "date", "sqlite_date", FA_DATE, T_TEXT, 0 },
    { "datetime", "sqlite_datetime", FA_DATE, T_TEXT, 0 }, { "degrees", "degrees", FA_REAL, T_REAL, 0 },
    { "dense_rank", "dense_rank", 0, T_INT, F_WIN }, { "editdist3", "sqlite_editdist3", FA_TEXT, T_INT, 0 },
    { "exp", "exp", FA_REAL, T_REAL, 0 }, { "first_value", "first_value", FA_VAL, R_ARG1, F_WIN },
    { "floor", "floor", FA_REAL, T_REAL, 0 }, { "format", "sqlite_format", FA_TEXT, T_TEXT, 0 },
    { "fts3_tokenizer", NULL, 0, T_ANY, F_NOPG }, { "glob", "sqlite_glob", FA_TEXT, T_BOOL, 0 },
    { "group_concat", "sqlite_group_concat", FA_GCONCAT, T_TEXT, F_AGG }, { "hex", "sqlite_hex", FA_ANYFN, T_TEXT, 0 },
    { "icu_load_collation", NULL, 0, T_ANY, F_NOPG }, { "if", NULL, FA_SPECIAL, R_UNIFY, 0 },
    { "ifnull", NULL, FA_SPECIAL, R_UNIFY, 0 }, { "iif", NULL, FA_SPECIAL, R_UNIFY, 0 },
    { "instr", "sqlite_instr", FA_SPECIAL, T_INT, 0 }, { "julianday", "sqlite_julianday", FA_DATE, T_REAL, 0 },
    { "lag", "lag", FA_LAG, R_ARG1, F_WIN }, { "last_insert_rowid", NULL, 0, T_INT, F_NOPG },
    { "last_value", "last_value", FA_VAL, R_ARG1, F_WIN }, { "lead", "lead", FA_LAG, R_ARG1, F_WIN },
    { "length", "sqlite_length", FA_ANYFN, T_INT, 0 }, { "levenshtein", "sqlite_levenshtein", FA_TEXT, T_INT, 0 },
    { "like", "sqlite_like", FA_TEXT, T_BOOL, 0 }, { "likelihood", NULL, FA_SPECIAL, R_ARG1, 0 },
    { "likely", NULL, FA_SPECIAL, R_ARG1, 0 }, { "ln", "ln", FA_REAL, T_REAL, 0 },
    { "load_extension", NULL, 0, T_ANY, F_NOPG }, { "log", "log", FA_REAL, T_REAL, 0 },
    { "log10", "log", FA_REAL, T_REAL, 0 }, { "lower", "lower", FA_TEXT, T_TEXT, 0 },
    { "ltrim", "ltrim", FA_TEXT, T_TEXT, 0 }, { "matchinfo", NULL, 0, T_ANY, F_NOPG },
    { "max", NULL, FA_SPECIAL, R_UNIFY, 0 }, { "min", NULL, FA_SPECIAL, R_UNIFY, 0 },
    { "nth_value", "nth_value", FA_LAG, R_ARG1, F_WIN }, { "ntile", "ntile", FA_RAW, T_INT, F_WIN },
    { "nullif", NULL, FA_SPECIAL, R_ARG1, 0 }, { "octet_length", "octet_length", FA_TEXT, T_INT, 0 },
    { "offsets", NULL, 0, T_ANY, F_NOPG }, { "percent_rank", "percent_rank", 0, T_REAL, F_WIN },
    { "pi", "pi", 0, T_REAL, 0 }, { "pow", "power", FA_REAL, T_REAL, 0 }, { "power", "power", FA_REAL, T_REAL, 0 },
    { "printf", "sqlite_printf", FA_TEXT, T_TEXT, 0 }, { "quote", NULL, 0, T_TEXT, F_NOPG },
    { "radians", "radians", FA_REAL, T_REAL, 0 }, { "random", "sqlite_random", 0, T_INT, 0 },
    { "randomblob", "sqlite_randomblob", FA_INT, T_BLOB, 0 }, { "rank", "rank", 0, T_INT, F_WIN },
    { "replace", "replace", FA_TEXT, T_TEXT, 0 }, { "round", "sqlite_round", FA_SPECIAL, T_REAL, 0 },
    { "row_number", "row_number", 0, T_INT, F_WIN }, { "rtrim", "rtrim", FA_TEXT, T_TEXT, 0 },
    { "sin", "sin", FA_REAL, T_REAL, 0 }, { "sinh", "sinh", FA_REAL, T_REAL, 0 },
    { "snippet", NULL, 0, T_ANY, F_NOPG }, { "soundex", NULL, 0, T_TEXT, F_NOPG },
    { "spellfix1_editdist", "sqlite_editdist3", FA_TEXT, T_INT, 0 }, { "sqrt", "sqrt", FA_REAL, T_REAL, 0 },
    { "strftime", "sqlite_strftime", FA_DATE, T_TEXT, 0 }, { "string_agg", "sqlite_group_concat", FA_GCONCAT, T_TEXT, F_AGG },
    { "substr", "sqlite_substr", FA_SPECIAL, T_TEXT, 0 }, { "substring", "sqlite_substr", FA_SPECIAL, T_TEXT, 0 },
    { "sum", "sum", FA_NUM, R_ARG1, F_AGG }, { "tan", "tan", FA_REAL, T_REAL, 0 }, { "tanh", "tanh", FA_REAL, T_REAL, 0 },
    { "time", "sqlite_time", FA_DATE, T_TEXT, 0 }, { "total", "sqlite_total", FA_SPECIAL, T_REAL, F_AGG },
    { "total_changes", NULL, 0, T_INT, F_NOPG }, { "trim", "btrim", FA_TEXT, T_TEXT, 0 },
    { "trunc", "trunc", FA_REAL, T_REAL, 0 }, { "typeof", "sqlite_typeof", FA_ANYFN, T_TEXT, 0 },
    { "unhex", "sqlite_unhex", FA_TEXT, T_BLOB, 0 }, { "unicode", "sqlite_unicode", FA_TEXT, T_INT, 0 },
    { "unixepoch", "sqlite_unixepoch", FA_DATE, T_INT, 0 }, { "unlikely", NULL, FA_SPECIAL, R_ARG1, 0 },
    { "upper", "upper", FA_TEXT, T_TEXT, 0 }, { "zeroblob", NULL, FA_SPECIAL, T_BLOB, 0 },
};
const int nfdefs = (int)(sizeof fdefs / sizeof fdefs[0]);

static int fn_lookup(const char *name)
{
    int lo = 0, hi = nfdefs - 1;
    char lname[40];
    size_t n = strlen(name);
    if (n >= sizeof lname) return -1;
    for (size_t i = 0; i <= n; i++) lname[i] = (char)(name[i] >= 'A' && name[i] <= 'Z' ? name[i] + 32 : name[i]);
    while (lo <= hi) {
        int mid = (lo + hi) / 2, r = strcmp(fdefs[mid].name, lname);
        if (!r) return mid;
        if (r < 0) lo = mid + 1; else hi = mid - 1;
    }
    if (!strncmp(lname, "json", 4)) return FN_JSON;
    return -1;
}

/* ---- types ---- */
int unify_types(const int *t, int n)
{
    int has[16] = { 0 }, strnum = 1, strint = 1;
    for (int i = 0; i < n; i++) {
        int x = t[i];
        if (x == T_STRLIT_INT) { has[T_STRLIT] = 1; continue; }
        if (x == T_STRLIT_REAL) { has[T_STRLIT] = 1; strint = 0; continue; }
        if (x == T_STRLIT) { has[T_STRLIT] = 1; strnum = 0; strint = 0; continue; }
        if (x == T_BOOLLIT) { has[T_BOOL] = 1; continue; }
        if (x >= 0 && x < 16) has[x] = 1;
    }
    int num = has[T_INT] || has[T_REAL];
    if (has[T_BOOL] && !num && !has[T_TEXT] && !has[T_BLOB] && !has[T_STRLIT]) return T_BOOL;
    if (has[T_TEXT] || (has[T_STRLIT] && !strnum && (num || has[T_BOOL]))) return T_TEXT;
    if (has[T_BLOB] && !num && !has[T_BOOL]) return T_BLOB;
    if (has[T_REAL] || ((has[T_INT] || has[T_BOOL]) && has[T_STRLIT] && !strint)) return T_REAL;
    if (has[T_INT] || has[T_BOOL]) return T_INT;
    if (has[T_STRLIT]) return T_STRLIT;
    return T_ANY;
}

/* type as seen by unify(): string literals split by what they look like */
int utype(const expr *e)
{
    if (e->kind == E_ALIAS) return utype(e->a);
    if (e->ty == T_STRLIT) return e->numlit == 1 ? T_STRLIT_INT : e->numlit == 2 ? T_STRLIT_REAL : T_STRLIT;
    if (e->kind == E_BOOLLIT) return T_BOOLLIT;
    return e->ty;
}

static int numlit_kind(const char *z, int n)
{
    /* z is a quoted SQL string literal */
    int i = 1, end = n - 1, digits = 0, real = 0;
    while (i < end && z[i] == ' ') i++;
    if (i < end && (z[i] == '+' || z[i] == '-')) i++;
    while (i < end && z[i] >= '0' && z[i] <= '9') { i++; digits++; }
    if (i < end && z[i] == '.') { real = 1; i++; while (i < end && z[i] >= '0' && z[i] <= '9') { i++; digits++; } }
    if (digits && i < end && (z[i] == 'e' || z[i] == 'E')) {
        real = 1; i++;
        if (i < end && (z[i] == '+' || z[i] == '-')) i++;
        int ed = 0;
        while (i < end && z[i] >= '0' && z[i] <= '9') { i++; ed++; }
        if (!ed) return 0;
    }
    while (i < end && z[i] == ' ') i++;
    if (!digits || i != end) return 0;
    return real ? 2 : 1;
}

/* ---- scopes ---- */
static scope *new_scope(tctx *c, scope *up)
{
    scope *s = ar_alloc(c->a, sizeof *s);
    s->up = up;
    return s;
}

static void add_item(tctx *c, scope *s, srcitem *it)
{
    srcitem **n = ar_alloc(c->a, sizeof(srcitem *) * (size_t)(s->n + 1));
    if (s->n) memcpy(n, s->items, sizeof(srcitem *) * (size_t)s->n);
    n[s->n++] = it;
    s->items = n;
}

void tr_touch_table(tctx *c, const char *name, int local)
{
    if (local) { c->touches_local = 1; return; }
    c->touches_pg = 1;
    for (int i = 0; i < c->pgtabs.n; i++) if (ci_eq(c->pgtabs.v[i], name)) return;
    vec_push(c->a, &c->pgtabs, (void *)name);
}

static void set_table_cols(tctx *c, srcitem *it, const tbl *t)
{
    it->t = t;
    it->known = !t->is_view;
    it->ncols = t->pub.ncols;
    it->cols = ar_alloc(c->a, sizeof(char *) * (size_t)(it->ncols + 1));
    it->ctypes = ar_alloc(c->a, sizeof(int) * (size_t)(it->ncols + 1));
    it->ccoll = ar_alloc(c->a, (size_t)it->ncols + 1);
    for (int i = 0; i < it->ncols; i++) {
        it->cols[i] = t->cols[i].name;
        it->ctypes[i] = t->ty[i];
        it->ccoll[i] = t->coll[i];
    }
    it->fts_content = t->pub.kind == PGX_TABLE_FTS4 && t->content;
}

static cte *find_cte(scope *s, const char *name)
{
    for (; s; s = s->up)
        if (s->w)
            for (int i = 0; i < s->w->n; i++)
                if (ci_eq(s->w->ctes[i].name, name)) return &s->w->ctes[i];
    return NULL;
}

void res_select(tctx *c, select *s, scope *up, cte *self);

static void res_cte(tctx *c, cte *ct, scope *ws, int recursive)
{
    if (ct->done || ct->resolving) return;
    ct->resolving = 1;
    res_select(c, ct->sel, ws, ct);
    ct->resolving = 0;
    ct->done = 1;
}

/* resolves a FROM item (not its ON clause) */
void res_src(tctx *c, srcitem *it, scope *up, scope *ws)
{
    if (it->sub) {
        it->kind = SRC_SUB;
        res_select(c, it->sub, up, NULL);
        it->known = 1;
        it->ncols = it->sub->ncols;
        it->cols = it->sub->colnames;
        it->ctypes = it->sub->coltypes;
        it->ccoll = it->sub->colcoll;
        if (!it->alias) {
            char buf[32];
            snprintf(buf, sizeof buf, "pgplex_s%d", ++c->nsub);
            it->qname = ar_strdup(c->a, buf);
        } else it->qname = it->alias;
        return;
    }
    if (it->isfunc) {
        it->kind = SRC_FUNC;
        for (int i = 0; i < it->nfargs; i++) res_expr(c, it->fargs[i], up);
        it->qname = it->alias ? it->alias : it->name;
        if (ci_eq(it->name, "json_each") && !it->db && it->nfargs == 1) {
            static const char *jcols[] = { "value" };
            static int jtypes[] = { T_TEXT };
            it->known = 1; it->ncols = 1; it->cols = jcols; it->ctypes = jtypes;
            it->ccoll = ar_alloc(c->a, 1);
        } else it->local = 1;   /* eponymous virtual tables (pragma_*, json_tree, ...) stay in SQLite */
        if (it->local) tr_touch_table(c, it->name, 1);
        return;
    }
    cte *ct = it->db ? NULL : find_cte(ws ? ws : up, it->name);
    if (ct) {
        it->kind = SRC_CTE;
        it->cte = ct;
        if (!ct->resolving) res_cte(c, ct, ct->scope, ct->recursive);
        it->known = ct->ncolsout >= 0 && ct->outnames != NULL;
        it->ncols = ct->ncolsout;
        it->cols = ct->outnames;
        it->ctypes = ct->outtypes;
        it->ccoll = ct->outcoll;
        it->qname = it->alias ? it->alias : ct->name;
        return;
    }
    it->kind = SRC_TABLE;
    const tbl *t = schema_tbl(c->s, it->name);
    int temp = it->db && ci_eq(it->db, "temp");
    if (t && !(temp && !t->temp)) {
        set_table_cols(c, it, t);
        it->local = t->pub.kind == PGX_TABLE_LOCAL;
        it->qname = it->alias ? it->alias : t->pub.name;
        tr_touch_table(c, t->pub.name, it->local);
    } else {
        it->local = temp || !strncmp(it->name, "sqlite_", 7) || ci_eq(it->name, "sqlite_master") ||
                    ci_eq(it->name, "sqlite_schema");
        it->qname = it->alias ? it->alias : it->name;
        tr_touch_table(c, it->name, it->local);
    }
}

/* ---- column lookup ---- */
static int item_rowid(const srcitem *it, const char **colname)
{
    if (it->kind == SRC_PSEUDO || it->kind == SRC_TABLE) {
        if (!it->t || it->t->is_view || !it->t->pub.rowid_col) return 0;
        *colname = it->t->pub.rowid_col;
        return 1;
    }
    return 0;
}

static int bind_in_item(tctx *c, expr *e, srcitem *it, int explicit_q)
{
    const char *name = e->z;
    if (it->known) {
        for (int i = 0; i < it->ncols; i++)
            if (it->cols[i] && ci_eq(it->cols[i], name)) {
                e->src = it; e->colidx = i; e->colname = it->cols[i];
                e->ty = it->ctypes ? it->ctypes[i] : T_ANY;
                e->coll = it->ccoll ? it->ccoll[i] : 0;
                return 1;
            }
    }
    const char *rc;
    if (is_rowid_name(name) && item_rowid(it, &rc)) {
        e->src = it; e->colidx = -1; e->colname = rc; e->ty = T_INT;
        return 1;
    }
    if (it->t && it->t->pub.kind == PGX_TABLE_FTS4) {
        if (ci_eq(name, "docid")) { e->src = it; e->colidx = -1; e->colname = "docid"; e->ty = T_INT; return 1; }
        if (ci_eq(name, it->t->pub.name) || (explicit_q && ci_eq(name, it->qname))) {
            e->src = it; e->colidx = -2; e->colname = it->t->pub.name; e->ty = T_TEXT; return 1;
        }
    }
    if (!it->known) {
        e->src = it; e->colidx = -3; e->colname = name; e->ty = T_ANY;
        return 1;
    }
    (void)c;
    return 0;
}

static int qual_match(const srcitem *it, const expr *e)
{
    if (it->kind == SRC_PSEUDO) return ci_eq(e->tbl, it->qname) && !e->db;
    if (!ci_eq(e->tbl, it->qname)) return 0;
    if (e->db && it->alias) return 0;
    return 1;
}

static void lookup_col(tctx *c, expr *e, scope *sc)
{
    for (scope *s = sc; s; s = s->up) {
        if (e->tbl) {
            for (int i = 0; i < s->n; i++)
                if (qual_match(s->items[i], e)) {
                    if (bind_in_item(c, e, s->items[i], 1)) { e->owner = s->co; return; }
                    /* fts table name as column of an aliased fts table */
                    e->src = s->items[i]; e->colidx = -3; e->colname = e->z; e->ty = T_ANY; e->owner = s->co;
                    return;
                }
            continue;
        }
        srcitem *unknown = NULL;
        for (int i = 0; i < s->n; i++) {
            srcitem *it = s->items[i];
            if (!it->known) { if (!unknown && it->kind != SRC_PSEUDO) unknown = it; continue; }
            if (it->kind == SRC_PSEUDO) continue;   /* new.x / old.x need the qualifier */
            if (bind_in_item(c, e, it, 0)) { e->owner = s->co; return; }
        }
        if (unknown) { bind_in_item(c, e, unknown, 0); e->owner = s->co; return; }
        if (s->alias_ok && s->co) {
            core *co = s->co;
            for (int i = 0; i < co->nx; i++)
                if (co->xcols[i].alias && ci_eq(co->xcols[i].alias, e->z) && co->xcols[i].e) {
                    e->kind = E_ALIAS;
                    e->z = co->xcols[i].alias;
                    e->a = co->xcols[i].e;
                    e->ty = e->a->ty; e->coll = e->a->coll;
                    return;
                }
        }
    }
    if (e->quoted && !e->tbl) {   /* SQLite's double-quoted string fallback */
        jbuf b;
        jb_init(&b);
        emit_strlit(&b, e->z);
        e->kind = E_STR; e->z = ar_strdup(c->a, b.p); e->n = (int)b.len;
        jb_free(&b);
        e->ty = T_STRLIT; e->numlit = numlit_kind(e->z, e->n);
        return;
    }
    if (!e->tbl && (ci_eq(e->z, "true") || ci_eq(e->z, "false"))) {
        e->kind = E_BOOLLIT; e->op = ci_eq(e->z, "true"); e->ty = T_BOOL;
        return;
    }
    e->ty = T_ANY;   /* unknown name: emitted as written */
}

/* ---- expressions ---- */
static int case_type(tctx *c, expr *e)
{
    int n = 0, *t = ar_alloc(c->a, sizeof(int) * (size_t)(e->nlist / 2 + 2));
    for (int i = 1; i < e->nlist; i += 2) t[n++] = utype(e->list[i]);
    if (e->c) t[n++] = utype(e->c);
    return unify_types(t, n);
}

static int list_unify(tctx *c, expr **l, int n, int from)
{
    int *t = ar_alloc(c->a, sizeof(int) * (size_t)(n + 1)), k = 0;
    for (int i = from; i < n; i++) t[k++] = utype(l[i]);
    return unify_types(t, k);
}

static int cast_type(const char *ty)
{
    switch (pgx_affinity(ty)) {
    case 'i': return T_INT;
    case 't': return T_TEXT;
    case 'r': return T_REAL;
    case 'b': return T_BLOB;
    default: return T_REAL;
    }
}

static void res_window(tctx *c, window *w, scope *sc)
{
    if (!w) return;
    for (int i = 0; i < w->npart; i++) res_expr(c, w->part[i], sc);
    for (int i = 0; i < w->norder; i++) res_expr(c, w->order[i].e, sc);
    if (w->f_start) res_expr(c, w->f_start, sc);
    if (w->f_end) res_expr(c, w->f_end, sc);
}

static void res_expr1(tctx *c, expr *e, scope *sc);
void res_expr(tctx *c, expr *e, scope *sc)
{
    if (!e || e->resolved) return;
    if (++c->depth > TR_MAX_DEPTH) terr(c, "Expression tree is too large (maximum depth %d)", TR_MAX_DEPTH);
    res_expr1(c, e, sc);
    c->depth--;
}

static void res_expr1(tctx *c, expr *e, scope *sc)
{
    e->resolved = 1;
    switch (e->kind) {
    case E_INT: e->ty = T_INT; {
            /* integers beyond 64 bits are REAL in SQLite */
            int digits = 0;
            for (int i = 0; i < e->n; i++) if (e->z[i] >= '0' && e->z[i] <= '9') digits++;
            if (e->n > 2 && (e->z[1] == 'x' || e->z[1] == 'X')) break;
            if (digits > 19 || (digits == 19 && strncmp(e->z, "9223372036854775807", 19) > 0)) e->ty = T_REAL;
        }
        break;
    case E_FLOAT: e->ty = T_REAL; break;
    case E_STR: e->ty = T_STRLIT; e->numlit = numlit_kind(e->z, e->n); break;
    case E_BLOB: e->ty = T_BLOB; break;
    case E_NULL: e->ty = T_NULL; break;
    case E_BOOLLIT: e->ty = T_BOOL; break;
    case E_CTIME: e->ty = T_TEXT; break;
    case E_PARAM: e->ty = T_UNK; break;
    case E_COL: lookup_col(c, e, sc); break;
    case E_ALIAS: break;
    case E_FUNC: {
        for (int i = 0; i < e->nlist; i++) res_expr(c, e->list[i], sc);
        if (e->filter) res_expr(c, e->filter, sc);
        for (int i = 0; i < e->naorder; i++) res_expr(c, e->aorder[i].e, sc);
        res_window(c, e->over, sc);
        e->fn = fn_lookup(e->z);
        if (e->fn == FN_JSON) {
            e->ty = (ci_eq(e->z, "json_valid") || ci_eq(e->z, "json_array_length")) ? T_INT : T_TEXT;
            break;
        }
        if (e->fn < 0) { e->ty = T_ANY; break; }
        const fdef *f = &fdefs[e->fn];
        int agg = (f->flags & F_AGG) != 0;
        if ((ci_eq(e->z, "max") || ci_eq(e->z, "min")) && e->nlist == 1) agg = 1;
        e->is_agg = agg && !e->over;
        if (f->rty == R_ARG1) e->ty = e->nlist ? (e->list[0]->ty == T_STRLIT ? T_TEXT : e->list[0]->ty) : T_ANY;
        else if (f->rty == R_UNIFY) {
            int from = (ci_eq(e->z, "iif") || ci_eq(e->z, "if")) ? 1 : 0;
            int u = list_unify(c, e->list, e->nlist, from);
            e->ty = u == T_STRLIT ? T_TEXT : u;
        } else e->ty = f->rty;
        if ((ci_eq(e->z, "substr") || ci_eq(e->z, "substring")) && e->nlist && e->list[0]->ty == T_BLOB) e->ty = T_BLOB;
        if (ci_eq(e->z, "sum") && e->nlist && e->list[0]->ty != T_REAL) e->ty = T_INT;
        if (ci_eq(e->z, "abs") && e->nlist && e->list[0]->ty != T_INT && e->list[0]->ty != T_REAL) e->ty = T_REAL;
        if (e->ty == T_BOOL && (ci_eq(e->z, "likelihood") || ci_eq(e->z, "likely") || ci_eq(e->z, "unlikely"))) e->ty = T_BOOL;
        break;
    }
    case E_UNOP:
        res_expr(c, e->a, sc);
        if (e->op == TK_BITNOT) e->ty = T_INT;
        else if (e->op == TK_PLUS) { e->ty = e->a->ty; e->numlit = e->a->numlit; e->coll = e->a->coll; }
        else e->ty = e->a->ty == T_INT ? T_INT : (e->a->ty == T_UNK || e->a->ty == T_ANY || e->a->ty == T_NULL) ? e->a->ty : T_REAL;
        if (e->op == TK_MINUS && e->a->ty == T_STRLIT && e->a->numlit == 1) e->ty = T_INT;
        break;
    case E_BINOP:
        res_expr(c, e->a, sc); res_expr(c, e->b, sc);
        switch (e->op) {
        case TK_EQ: case TK_NE: case TK_LT: case TK_LE: case TK_GT: case TK_GE: e->ty = T_BOOL; break;
        case TK_CONCAT: case TK_PTR: case TK_PTR2: e->ty = T_TEXT; break;
        case TK_BITAND: case TK_BITOR: case TK_LSHIFT: case TK_RSHIFT: e->ty = T_INT; break;
        default: {
            int ta = e->a->ty, tb = e->b->ty;
            if (ta == T_REAL || tb == T_REAL || ta == T_TEXT || tb == T_TEXT) e->ty = T_REAL;
            else if (ta == T_ANY || tb == T_ANY) e->ty = T_ANY;
            else e->ty = T_INT;
        }
        }
        break;
    case E_AND: case E_OR:
        res_expr(c, e->a, sc); res_expr(c, e->b, sc);
        e->ty = T_BOOL;
        break;
    case E_NOT: res_expr(c, e->a, sc); e->ty = T_BOOL; break;
    case E_LIKE: case E_IS: case E_BETWEEN:
        res_expr(c, e->a, sc); res_expr(c, e->b, sc); res_expr(c, e->c, sc);
        e->ty = T_BOOL;
        break;
    case E_ISNULL: res_expr(c, e->a, sc); e->ty = T_BOOL; break;
    case E_IN:
        res_expr(c, e->a, sc);
        for (int i = 0; i < e->nlist; i++) res_expr(c, e->list[i], sc);
        if (e->sel) res_select(c, e->sel, sc, NULL);
        if (e->intab) res_src(c, e->intab, sc, NULL);
        e->ty = T_BOOL;
        break;
    case E_CASE:
        res_expr(c, e->a, sc);
        for (int i = 0; i < e->nlist; i++) res_expr(c, e->list[i], sc);
        res_expr(c, e->c, sc);
        e->ty = case_type(c, e);
        if (e->ty == T_STRLIT) e->ty = T_TEXT;
        break;
    case E_CAST: res_expr(c, e->a, sc); e->ty = cast_type(e->z); break;
    case E_COLLATE: res_expr(c, e->a, sc); e->ty = e->a->ty; e->coll = ci_eq(e->z, "nocase") ? 1 : ci_eq(e->z, "binary") || ci_eq(e->z, "rtrim") ? 0 : 2; break;
    case E_EXISTS: res_select(c, e->sel, sc, NULL); e->ty = T_BOOL; break;
    case E_SUBQ:
        res_select(c, e->sel, sc, NULL);
        e->ty = e->sel->ncols > 0 && e->sel->coltypes ? e->sel->coltypes[0] : T_ANY;
        if (e->ty == T_STRLIT) e->ty = T_TEXT;
        break;
    case E_VECTOR:
        for (int i = 0; i < e->nlist; i++) res_expr(c, e->list[i], sc);
        e->ty = T_ANY;
        break;
    case E_RAISE: res_expr(c, e->a, sc); e->ty = T_NULL; break;
    }
}

/* ---- aggregate analysis ---- */
static expr *unalias(expr *e) { while (e && e->kind == E_ALIAS) e = e->a; return e; }

int exprs_equal(expr *a, expr *b)
{
    a = unalias(a); b = unalias(b);
    if (a == b) return 1;
    if (!a || !b || a->kind != b->kind) return 0;
    switch (a->kind) {
    case E_COL:
        if (a->src || b->src) return a->src == b->src && a->colidx == b->colidx && ci_eq(a->colname, b->colname);
        return ci_eq(a->z, b->z) && ((!a->tbl && !b->tbl) || ci_eq(a->tbl, b->tbl));
    case E_INT: case E_FLOAT: case E_STR: case E_BLOB:
        return a->n == b->n && !memcmp(a->z, b->z, (size_t)a->n);
    case E_NULL: return 1;
    case E_BOOLLIT: case E_CTIME: return a->op == b->op;
    case E_PARAM: return a->param == b->param;
    case E_SUBQ: case E_EXISTS: case E_RAISE: return 0;
    case E_FUNC:
        if (!ci_eq(a->z, b->z) || a->distinct != b->distinct || a->star != b->star || a->over || b->over || a->filter || b->filter) return 0;
        break;
    case E_CAST: case E_COLLATE:
        if (!ci_eq(a->z, b->z)) return 0;
        break;
    case E_IN:
        if (a->sel || b->sel || a->intab || b->intab) return 0;
        break;
    }
    if (a->op != b->op || a->not_ != b->not_ || a->nlist != b->nlist) return 0;
    if (!!a->a != !!b->a || !!a->b != !!b->b || !!a->c != !!b->c) return 0;
    if (a->a && !exprs_equal(a->a, b->a)) return 0;
    if (a->b && !exprs_equal(a->b, b->b)) return 0;
    if (a->c && !exprs_equal(a->c, b->c)) return 0;
    for (int i = 0; i < a->nlist; i++) if (!exprs_equal(a->list[i], b->list[i])) return 0;
    return 1;
}

static int has_agg(expr *e)
{
    if (!e) return 0;
    switch (e->kind) {
    case E_SUBQ: case E_EXISTS: return 0;
    case E_ALIAS: return has_agg(e->a);
    case E_FUNC: if (e->is_agg) return 1; break;
    case E_IN: if (has_agg(e->a)) return 1; for (int i = 0; i < e->nlist; i++) if (has_agg(e->list[i])) return 1; return 0;
    }
    if (has_agg(e->a) || has_agg(e->b) || has_agg(e->c)) return 1;
    for (int i = 0; i < e->nlist; i++) if (has_agg(e->list[i])) return 1;
    return 0;
}

static int in_group(core *co, expr *e)
{
    for (int i = 0; i < co->ngroup; i++) if (exprs_equal(co->gexpr[i], e)) return 1;
    return 0;
}

static int pk_grouped(core *co, srcitem *it)
{
    const tbl *t = it->t;
    if (!t || it->kind != SRC_TABLE || t->is_view) return 0;
    int npk = 0;
    for (int i = 0; i < t->pub.ncols; i++) {
        if (!t->cols[i].pk && t->ipk != i) continue;
        npk++;
        int found = 0;
        for (int g = 0; g < co->ngroup && !found; g++) {
            expr *ge = unalias(co->gexpr[g]);
            if (ge && ge->kind == E_COL && ge->src == it && (ge->colidx == i || (ge->colidx == -1 && t->ipk == i))) found = 1;
        }
        if (!found) return 0;
    }
    return npk > 0;
}

static void mark_select(core *co, select *s);

static void mark_ungrouped(core *co, expr *e)
{
    if (!e) return;
    if (e->kind != E_ALIAS && in_group(co, e)) return;
    switch (e->kind) {
    case E_COL:
        if (e->owner == co && e->src && !pk_grouped(co, e->src)) e->ungrouped = 1;
        return;
    case E_ALIAS: mark_ungrouped(co, e->a); return;
    case E_FUNC:
        if (e->is_agg) return;
        break;
    case E_SUBQ: case E_EXISTS: mark_select(co, e->sel); return;
    case E_IN: if (e->sel) mark_select(co, e->sel); break;
    }
    mark_ungrouped(co, e->a); mark_ungrouped(co, e->b); mark_ungrouped(co, e->c);
    for (int i = 0; i < e->nlist; i++) mark_ungrouped(co, e->list[i]);
}

static void mark_select(core *co, select *s)
{
    if (!s) return;
    for (int k = 0; k < s->ncores; k++) {
        core *x = s->cores[k];
        for (int i = 0; i < x->nx; i++) mark_ungrouped(co, x->xcols[i].e);
        mark_ungrouped(co, x->where);
        mark_ungrouped(co, x->having);
        for (int i = 0; i < x->ngroup; i++) mark_ungrouped(co, x->group[i]);
        for (int i = 0; i < x->nfrom; i++) { mark_ungrouped(co, x->from[i]->on); if (x->from[i]->sub) mark_select(co, x->from[i]->sub); }
    }
    for (int i = 0; i < s->norder; i++) mark_ungrouped(co, s->order[i].e);
}

/* ---- SELECT ---- */
static int needs_expand(const srcitem *it)
{
    return it->t && (it->t->pub.has_hidden_rowid || it->t->pub.kind == PGX_TABLE_FTS4);
}

static int using_dup(core *co, int item, const char *col)
{
    /* right side columns of USING / NATURAL joins are not repeated by '*' */
    srcitem *it = co->from[item];
    if (item == 0) return 0;
    for (int u = 0; u < it->nusing; u++) if (ci_eq(it->usingc[u], col)) return 1;
    if (it->natural)
        for (int j = 0; j < item; j++) {
            srcitem *o = co->from[j];
            for (int k = 0; k < o->ncols; k++) if (o->cols[k] && ci_eq(o->cols[k], col)) return 1;
        }
    return 0;
}

static void push_x(tctx *c, vec *v, expr *e, const char *alias, int star, srcitem *it, int origin)
{
    rescol *r = ar_alloc(c->a, sizeof *r);
    r->e = e; r->alias = alias; r->star = star; r->star_tbl = it ? it->qname : NULL; r->origin = origin;
    vec_push(c->a, v, r);
}

static void expand_cols(tctx *c, core *co, scope *sc)
{
    vec v = { 0 };
    for (int i = 0; i < co->ncols; i++) {
        rescol *r = &co->cols[i];
        if (!r->star) {
            res_expr(c, r->e, sc);
            push_x(c, &v, r->e, r->alias, 0, NULL, i);
            continue;
        }
        int any = 0;
        for (int k = 0; k < co->nfrom; k++) {
            srcitem *it = co->from[k];
            if (r->star == 2 && !ci_eq(r->star_tbl, it->qname)) continue;
            any = 1;
            if (!it->known) { co->star_unknown = 1; push_x(c, &v, NULL, NULL, r->star, it, i); continue; }
            if (needs_expand(it)) co->star_expand = 1;
            for (int j = 0; j < it->ncols; j++) {
                if (r->star == 1 && using_dup(co, k, it->cols[j])) continue;
                expr *e = ar_alloc(c->a, sizeof *e);
                e->kind = E_COL; e->z = it->cols[j]; e->n = (int)strlen(e->z);
                e->tbl = it->qname; e->resolved = 1;
                e->src = it; e->colidx = j; e->colname = it->cols[j];
                e->ty = it->ctypes ? it->ctypes[j] : T_ANY; e->coll = it->ccoll ? it->ccoll[j] : 0;
                e->owner = co;
                push_x(c, &v, e, NULL, r->star, it, i);
            }
        }
        if (!any && r->star == 2) terr(c, "no such table: %s", r->star_tbl);
    }
    co->nx = v.n;
    co->xcols = ar_alloc(c->a, sizeof(rescol) * (size_t)(v.n + 1));
    for (int i = 0; i < v.n; i++) co->xcols[i] = *(rescol *)v.v[i];
    co->ncolsout = co->star_unknown ? -1 : v.n;
    if (co->ncolsout >= 0) {
        co->outnames = ar_alloc(c->a, sizeof(char *) * (size_t)(v.n + 1));
        co->outtypes = ar_alloc(c->a, sizeof(int) * (size_t)(v.n + 1));
        co->outcoll = ar_alloc(c->a, (size_t)v.n + 1);
        for (int i = 0; i < v.n; i++) {
            rescol *x = &co->xcols[i];
            expr *e = unalias(x->e);
            co->outnames[i] = x->alias ? x->alias : (e && e->kind == E_COL) ? e->z : "";
            co->outtypes[i] = x->e ? (x->e->ty == T_STRLIT ? T_TEXT : x->e->ty) : T_ANY;
            co->outcoll[i] = x->e ? (char)x->e->coll : 0;
        }
    }
}

static int later_ref(expr *e, scope *sc, int pos)
{
    if (!e) return 0;
    if (e->kind == E_COL && e->src && e->src->pos > pos) {
        for (int i = 0; i < sc->n; i++) if (sc->items[i] == e->src) return 1;
    }
    if (e->kind == E_SUBQ || e->kind == E_EXISTS) return 0;
    if (later_ref(e->a, sc, pos) || later_ref(e->b, sc, pos) || later_ref(e->c, sc, pos)) return 1;
    for (int i = 0; i < e->nlist; i++) if (later_ref(e->list[i], sc, pos)) return 1;
    return 0;
}

static void res_core(tctx *c, core *co, select *s, scope *up, int single)
{
    scope *sc = new_scope(c, up);
    sc->co = co;
    co->sc = sc;
    if (co->values) {
        for (int r = 0; r < co->nrows; r++)
            for (int i = 0; i < co->nvcols; i++) res_expr(c, co->values[r][i], up);
        co->ncolsout = co->nvcols;
        co->outnames = ar_alloc(c->a, sizeof(char *) * (size_t)(co->nvcols + 1));
        co->outtypes = ar_alloc(c->a, sizeof(int) * (size_t)(co->nvcols + 1));
        co->outcoll = ar_alloc(c->a, (size_t)co->nvcols + 1);
        int *t = ar_alloc(c->a, sizeof(int) * (size_t)(co->nrows + 1));
        for (int i = 0; i < co->nvcols; i++) {
            char buf[24];
            snprintf(buf, sizeof buf, "column%d", i + 1);
            co->outnames[i] = ar_strdup(c->a, buf);
            for (int r = 0; r < co->nrows; r++) t[r] = utype(co->values[r][i]);
            int u = unify_types(t, co->nrows);
            co->outtypes[i] = u == T_STRLIT ? T_TEXT : u;
        }
        return;
    }
    for (int i = 0; i < co->nfrom; i++) {
        srcitem *it = co->from[i];
        res_src(c, it, up, up);
        it->pos = i;
        add_item(c, sc, it);
    }
    for (int i = 0; i < co->nfrom; i++) {
        srcitem *it = co->from[i];
        if (!it->on) continue;
        res_expr(c, it->on, sc);
        if ((it->jointype == JT_INNER || it->jointype == JT_COMMA || it->jointype == JT_CROSS) && later_ref(it->on, sc, i))
            it->on_later = 1;
    }
    expand_cols(c, co, sc);
    sc->alias_ok = 1;
    res_expr(c, co->where, sc);
    co->gexpr = ar_alloc(c->a, sizeof(expr *) * (size_t)(co->ngroup + 1));
    for (int i = 0; i < co->ngroup; i++) {
        expr *g = co->group[i];
        res_expr(c, g, sc);
        co->gexpr[i] = g;
        if (g->kind == E_INT) {
            long k = 0;   /* bounded: the token is not NUL-terminated */
            for (int j = 0; j < g->n && k <= co->nx && g->z[j] >= '0' && g->z[j] <= '9'; j++) k = k * 10 + (g->z[j] - '0');
            if (k >= 1 && k <= co->nx && co->xcols[k - 1].e) co->gexpr[i] = co->xcols[k - 1].e;
        }
    }
    res_expr(c, co->having, sc);
    for (int i = 0; i < co->nwindows; i++) res_window(c, co->windows[i], sc);
    if (single && s) {
        for (int i = 0; i < s->norder; i++) {
            expr *e = s->order[i].e;
            if (e->kind == E_COL && !e->tbl)
                for (int k = 0; k < co->nx; k++)
                    if (co->xcols[k].alias && ci_eq(co->xcols[k].alias, e->z) && co->xcols[k].e) {
                        e->kind = E_ALIAS; e->z = co->xcols[k].alias; e->a = co->xcols[k].e;
                        e->ty = e->a->ty; e->coll = e->a->coll; e->resolved = 1;
                        break;
                    }
            res_expr(c, e, sc);
        }
    }
    int agg = co->ngroup > 0 || has_agg(co->having);
    for (int i = 0; i < co->nx && !agg; i++) agg = has_agg(co->xcols[i].e);
    if (single && s) for (int i = 0; i < s->norder && !agg; i++) agg = has_agg(s->order[i].e);
    co->agg = agg;
    if (single && s && co->distinct && s->norder) {
        int all = 1;
        for (int i = 0; i < s->norder; i++) {
            expr *e = s->order[i].e;
            int ok = e->kind == E_INT || e->kind == E_ALIAS;
            for (int k = 0; k < co->nx && !ok; k++) if (co->xcols[k].e && exprs_equal(co->xcols[k].e, e)) ok = 1;
            s->order[i].matched = ok;
            if (!ok) all = 0;
        }
        if (!all) {
            if (co->ngroup) {
                int cover = 1;
                for (int k = 0; k < co->nx; k++) if (!co->xcols[k].e || !in_group(co, co->xcols[k].e)) cover = 0;
                if (cover) co->drop_distinct = 1;
            } else if (!agg) {
                if (co->star_unknown) terr(c, "unsupported: SELECT DISTINCT * over a table of unknown columns with ORDER BY");
                co->distinct_rewrite = 1;
            } else co->drop_distinct = 1;
        }
    }
    if (agg && !co->distinct_rewrite) {
        for (int i = 0; i < co->nx; i++) mark_ungrouped(co, co->xcols[i].e);
        mark_ungrouped(co, co->having);
        if (single && s) for (int i = 0; i < s->norder; i++) mark_ungrouped(co, s->order[i].e);
    }
}

scope *res_with(tctx *c, with *w, scope *up)
{
    scope *ws = new_scope(c, up);
    ws->w = w;
    for (int i = 0; i < w->n; i++) {
        cte *ct = &w->ctes[i];
        ct->scope = ws;
        ct->recursive = w->recursive;
    }
    for (int i = 0; i < w->n; i++) res_cte(c, &w->ctes[i], ws, w->recursive);
    return ws;
}

static void res_select1(tctx *c, select *s, scope *up, cte *self);
void res_select(tctx *c, select *s, scope *up, cte *self)
{
    if (++c->depth > TR_MAX_DEPTH) terr(c, "Expression tree is too large (maximum depth %d)", TR_MAX_DEPTH);
    res_select1(c, s, up, self);
    c->depth--;
}

static void res_select1(tctx *c, select *s, scope *up, cte *self)
{
    scope *ws = s->with ? res_with(c, s->with, up) : up;
    for (int k = 0; k < s->ncores; k++) {
        res_core(c, s->cores[k], s, ws, s->ncores == 1);
        if (k == 0 && self && !self->ncolsout_set) {
            core *c0 = s->cores[0];
            self->ncolsout = c0->ncolsout;
            if (self->ncols) {
                self->outnames = self->cols;
                self->ncolsout = self->ncols;
            } else self->outnames = c0->outnames;
            self->outtypes = c0->outtypes;
            self->outcoll = c0->outcoll;
            self->ncolsout_set = 1;
            s->is_recursive_cte_body = self->recursive && s->ncores > 1;
        }
    }
    core *c0 = s->cores[0];
    s->ncols = c0->ncolsout;
    s->colnames = c0->outnames;
    s->colcoll = c0->outcoll;
    if (s->ncols >= 0) {
        s->coltypes = ar_alloc(c->a, sizeof(int) * (size_t)(s->ncols + 1));
        int *t = ar_alloc(c->a, sizeof(int) * (size_t)(s->ncores + 1));
        for (int i = 0; i < s->ncols; i++) {
            int n = 0;
            for (int k = 0; k < s->ncores; k++) {
                core *x = s->cores[k];
                if (x->ncolsout > i) {
                    if (x->values) {
                        int *vt = ar_alloc(c->a, sizeof(int) * (size_t)(x->nrows + 1));
                        for (int r = 0; r < x->nrows; r++) vt[r] = utype(x->values[r][i]);
                        t[n++] = unify_types(vt, x->nrows);
                    } else t[n++] = x->xcols[i].e ? utype(x->xcols[i].e) : T_ANY;
                }
            }
            int u = unify_types(t, n);
            s->coltypes[i] = u == T_STRLIT ? T_TEXT : u;
        }
        if (self && self->ncolsout_set) self->outtypes = s->coltypes;
    }
    if (s->ncores > 1)
        for (int i = 0; i < s->norder; i++) {
            /* compound ORDER BY names the result columns of the first SELECT */
            expr *e = s->order[i].e, *b = e->kind == E_COLLATE ? e->a : e;
            if (b->kind == E_COL && !b->tbl && s->ncols > 0)
                for (int k = 0; k < s->ncols; k++)
                    if (s->colnames[k] && ci_eq(s->colnames[k], b->z) && c0->xcols && c0->xcols[k].e) {
                        b->kind = E_ALIAS; b->z = s->colnames[k]; b->a = c0->xcols[k].e;
                        b->ty = b->a->ty; b->coll = b->a->coll; b->resolved = 1;
                        break;
                    }
            res_expr(c, e, NULL);
        }
    res_expr(c, s->limit, up);
    res_expr(c, s->offset, up);
}

/* scope with a single table (CHECK constraints, index expressions) */
scope *single_scope(tctx *c, srcitem *it)
{
    scope *s = new_scope(c, NULL);
    add_item(c, s, it);
    return s;
}

srcitem *table_item_for(tctx *c, const tbl *t, const char *alias)
{
    srcitem *it = ar_alloc(c->a, sizeof *it);
    it->kind = SRC_TABLE;
    it->name = t->pub.name;
    it->alias = alias;
    set_table_cols(c, it, t);
    it->qname = alias ? alias : t->pub.name;
    it->local = t->pub.kind == PGX_TABLE_LOCAL;
    return it;
}

srcitem *pseudo_item(tctx *c, const tbl *t, const char *name)
{
    srcitem *it = table_item_for(c, t, NULL);
    it->kind = SRC_PSEUDO;
    it->qname = name;
    return it;
}

scope *scope_with(tctx *c, scope *up, srcitem **items, int n, core *co)
{
    scope *s = new_scope(c, up);
    for (int i = 0; i < n; i++) add_item(c, s, items[i]);
    s->co = co;
    return s;
}
