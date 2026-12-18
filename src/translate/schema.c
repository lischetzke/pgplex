/* Schema model built from sqlite_master rows.
 * SPDX-License-Identifier: LGPL-3.0-only */
#include <stdlib.h>
#include <string.h>
#include "translate/tr.h"

static int lc(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

int ci_eq(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && lc((unsigned char)*a) == lc((unsigned char)*b)) { a++; b++; }
    return *a == 0 && *b == 0;
}

int ci_eqn(const char *a, const char *b, int n)
{
    for (int i = 0; i < n; i++) {
        if (lc((unsigned char)a[i]) != lc((unsigned char)b[i])) return 0;
        if (!a[i]) return 1;
    }
    return 1;
}

static int ci_cmp(const char *a, const char *b)
{
    while (*a && lc((unsigned char)*a) == lc((unsigned char)*b)) { a++; b++; }
    return lc((unsigned char)*a) - lc((unsigned char)*b);
}

static int ci_contains(const char *h, const char *n)
{
    size_t ln = strlen(n);
    for (; *h; h++) if (ci_eqn(h, n, (int)ln) && strlen(h) >= ln) return 1;
    return 0;
}

int is_rowid_name(const char *n) { return ci_eq(n, "rowid") || ci_eq(n, "_rowid_") || ci_eq(n, "oid"); }

char pgx_affinity(const char *t)
{
    if (!t || !*t) return 'b';
    if (ci_contains(t, "int")) return 'i';
    if (ci_contains(t, "char") || ci_contains(t, "clob") || ci_contains(t, "text")) return 't';
    if (ci_contains(t, "blob")) return 'b';
    if (ci_contains(t, "real") || ci_contains(t, "floa") || ci_contains(t, "doub")) return 'r';
    return 'n';
}

/* NUMERIC-affinity columns that hold non-integer numbers (DESIGN.md: decided per column, default
 * text). Plex 1.43.5 has none besides the boolean/datetime/timestamp words handled below. */
static const struct { const char *table, *column; } numeric_cols[] = { { NULL, NULL } };

const char *pg_type_col(const char *decltype, const char *table, const char *col, int *ty)
{
    switch (pgx_affinity(decltype)) {
    case 'i': *ty = T_INT; return "bigint";
    case 't': *ty = T_TEXT; return "text";
    case 'r': *ty = T_REAL; return "double precision";
    case 'b': if (decltype && *decltype) { *ty = T_BLOB; return "bytea"; } break;
    }
    /* NUMERIC affinity or no type */
    char w[16];
    int n = 0;
    for (const char *z = decltype ? decltype : ""; *z && n < 15 && *z != '(' && *z != ' '; z++) w[n++] = (char)lc((unsigned char)*z);
    w[n] = 0;
    if (!strcmp(w, "boolean") || !strcmp(w, "bool") || !strcmp(w, "datetime") || !strcmp(w, "timestamp")) { *ty = T_INT; return "bigint"; }
    if (table && col)
        for (size_t i = 0; numeric_cols[i].table; i++)
            if (ci_eq(numeric_cols[i].table, table) && ci_eq(numeric_cols[i].column, col)) { *ty = T_REAL; return "double precision"; }
    *ty = T_TEXT;
    return "text";
}

const char *pg_type_for(const char *decltype, int *ty) { return pg_type_col(decltype, NULL, NULL, ty); }

int col_index(const tbl *t, const char *name)
{
    for (int i = 0; i < t->pub.ncols; i++)
        if (ci_eq(t->cols[i].name, name)) return i;
    return -1;
}

static int coll_code(const char *c)
{
    if (!c || ci_eq(c, "binary") || ci_eq(c, "rtrim")) return 0;
    if (ci_eq(c, "nocase")) return 1;
    return 2;
}

static void add_uniq(arena *a, tbl *t, const char **cols, int n)
{
    for (int k = 0; k < t->nuniq; k++) {   /* PRIMARY KEY(x) on an IPK would come twice */
        int same = t->uniq[k].ncols == n;
        for (int j = 0; same && j < n; j++) same = ci_eq(t->uniq[k].cols[j], cols[j]);
        if (same) return;
    }
    uniqset *u = ar_alloc(a, sizeof(uniqset) * (size_t)(t->nuniq + 1));
    if (t->nuniq) memcpy(u, t->uniq, sizeof(uniqset) * (size_t)t->nuniq);
    u[t->nuniq].cols = cols; u[t->nuniq].ncols = n;
    t->uniq = u; t->nuniq++;
}

static const char *lower_dup(arena *a, const char *s)
{
    char *r = ar_strdup(a, s);
    for (char *z = r; *z; z++) *z = (char)lc((unsigned char)*z);
    return r;
}

/* sqlite_master.sql text: "CREATE <kind> " + the source from the object name to the end. */
const char *master_sql(arena *a, const stmt *st)
{
    const char *kind = "TABLE";
    switch (st->type) {
    case S_CREATE_INDEX: kind = st->unique ? "UNIQUE INDEX" : "INDEX"; break;
    case S_CREATE_VIEW: kind = "VIEW"; break;
    case S_CREATE_TRIGGER: kind = "TRIGGER"; break;
    case S_CREATE_VTAB: kind = "VIRTUAL TABLE"; break;
    }
    size_t n = (size_t)(st->end - st->namepos);
    char *r = ar_alloc(a, strlen(kind) + n + 9);
    strcpy(r, "CREATE ");
    strcat(r, kind);
    strcat(r, " ");
    strncat(r, st->namepos, n);
    return r;
}

tbl *tbl_from_stmt(arena *a, const stmt *st)
{
    tbl *t = ar_alloc(a, sizeof *t);
    t->pub.name = ar_strdup(a, st->name);
    t->ipk = -1;
    t->temp = st->temp;
    t->sql = master_sql(a, st);
    if (st->type == S_CREATE_VIEW) {
        t->is_view = 1;
        t->pub.kind = PGX_TABLE_ORDINARY;
        return t;
    }
    if (st->type == S_CREATE_VTAB) {
        t->module = lower_dup(a, st->module);
        int fts = !strcmp(t->module, "fts3") || !strcmp(t->module, "fts4");
        int rtree = !strcmp(t->module, "rtree") || !strcmp(t->module, "rtree_i32");
        t->pub.kind = fts ? PGX_TABLE_FTS4 : rtree ? PGX_TABLE_RTREE : PGX_TABLE_LOCAL;
        t->cols = ar_alloc(a, sizeof(pgx_column) * (size_t)(st->nmargs + 1));
        t->ty = ar_alloc(a, sizeof(int) * (size_t)(st->nmargs + 1));
        t->coll = ar_alloc(a, (size_t)st->nmargs + 1);
        int n = 0;
        for (int i = 0; i < st->nmargs && t->pub.kind != PGX_TABLE_LOCAL; i++) {
            const char *arg = st->margs[i];
            /* fts options are key=value; columns are a name optionally followed by a type */
            int toklen, ty, depth = 0, eq = 0;
            for (const char *z = arg; *z; z += toklen) {
                toklen = sql_token(z, z + strlen(z), &ty);
                if (!toklen) break;
                if (ty == TK_LP) depth++;
                if (ty == TK_RP) depth--;
                if (ty == TK_EQ && depth == 0) eq = 1;
            }
            if (fts && eq) {
                const char *v = strchr(arg, '=');
                int klen = (int)(v - arg);
                while (klen > 0 && (arg[klen - 1] == ' ' || arg[klen - 1] == '\t')) klen--;
                if (ci_eqn(arg, "content", klen) && klen == 7) {
                    v++;
                    while (*v == ' ') v++;
                    int vl, vty;
                    vl = sql_token(v, v + strlen(v), &vty);
                    const char *ct = unquote(a, v, vl);
                    if (*ct) t->content = ct;
                }
                continue;
            }
            int first, fty = 0;
            const char *z = arg;
            for (;;) { first = sql_token(z, z + strlen(z), &fty); if (fty != -1 || !first) break; z += first; }
            if (!first) continue;
            const char *cname = unquote(a, z, first);
            int aux = 0;
            if (rtree && cname[0] == '+') { aux = 1; cname++; }
            const char *rest = z + first;
            while (*rest == ' ') rest++;
            pgx_column *c = &t->cols[n];
            c->name = cname;
            c->decltype = ar_strdup(a, rest);
            if (fts) { c->pg_type = "text"; t->ty[n] = T_TEXT; }
            else if (n == 0) { c->pg_type = "bigint"; t->ty[n] = T_INT; c->pk = 1; t->ipk = 0; }
            else if (aux) c->pg_type = pg_type_col(c->decltype, st->name, cname, &t->ty[n]);
            else { c->pg_type = "double precision"; t->ty[n] = T_REAL; }
            n++;
        }
        t->pub.ncols = n;
        t->pub.cols = t->cols;
        if (fts) t->pub.rowid_col = "docid";
        else if (rtree && n) t->pub.rowid_col = t->cols[0].name;
        else t->pub.rowid_col = "rowid";
        return t;
    }
    /* ordinary table */
    t->pub.kind = PGX_TABLE_ORDINARY;
    int n = st->ncoldefs;
    t->cols = ar_alloc(a, sizeof(pgx_column) * (size_t)(n + 1));
    t->ty = ar_alloc(a, sizeof(int) * (size_t)(n + 1));
    t->coll = ar_alloc(a, (size_t)n + 1);
    t->without_rowid = st->without_rowid;
    t->pub.ncols = n;   /* col_index() below needs it */
    t->pub.cols = t->cols;
    int pkpos = 0;
    for (int i = 0; i < n; i++) {
        coldef *d = st->coldefs[i];
        pgx_column *c = &t->cols[i];
        c->name = ar_strdup(a, d->name);
        c->decltype = ar_strdup(a, d->type);
        c->pg_type = pg_type_col(d->type, st->name, d->name, &t->ty[i]);
        c->notnull = d->notnull;
        t->coll[i] = (char)coll_code(d->coll);
        if (d->pk) {
            c->pk = ++pkpos;
            if (ci_eq(d->type, "integer") && !d->pk_desc && !st->without_rowid) t->ipk = i;
        }
        if (d->unique) {
            const char **u = ar_alloc(a, sizeof(char *));
            u[0] = c->name;
            add_uniq(a, t, u, 1);
        }
    }
    for (int k = 0; k < st->ntcons; k++) {
        tcons *tc = st->tcons[k];
        if (tc->kind != TC_PK && tc->kind != TC_UNIQUE) continue;
        const char **u = ar_alloc(a, sizeof(char *) * (size_t)(tc->ncols + 1));
        int nu = 0;
        for (int j = 0; j < tc->ncols; j++) {
            if (!tc->cols[j].name) continue;
            int ci = col_index(t, tc->cols[j].name);
            if (ci < 0) continue;
            u[nu++] = t->cols[ci].name;
            if (tc->kind == TC_PK) t->cols[ci].pk = j + 1;
        }
        if (tc->kind == TC_PK && tc->ncols == 1 && nu == 1 && !st->without_rowid) {
            int ci = col_index(t, u[0]);
            if (ci_eq(t->cols[ci].decltype, "integer")) t->ipk = ci;
        }
        if (nu) add_uniq(a, t, u, nu);
    }
    for (int i = 0; i < n; i++) if (t->cols[i].pk && t->ipk != i) {
        /* composite / non-integer primary key */
        int has = 0;
        for (int k = 0; k < t->nuniq; k++) if (t->uniq[k].ncols >= 1 && ci_eq(t->uniq[k].cols[0], t->cols[i].name)) has = 1;
        if (!has && pkpos == 1) {
            const char **u = ar_alloc(a, sizeof(char *));
            u[0] = t->cols[i].name;
            add_uniq(a, t, u, 1);
        }
    }
    if (t->ipk >= 0) {
        const char **u = ar_alloc(a, sizeof(char *));
        u[0] = t->cols[t->ipk].name;
        add_uniq(a, t, u, 1);
        t->pub.rowid_col = t->cols[t->ipk].name;
    } else if (!st->without_rowid) {
        t->pub.rowid_col = "_rowid";
        t->pub.has_hidden_rowid = 1;
    }
    t->pub.ncols = n;
    t->pub.cols = t->cols;
    if (!strncmp(t->pub.name, "sqlite_", 7)) t->pub.kind = PGX_TABLE_LOCAL;
    return t;
}

pgx_schema *pgx_schema_new(void)
{
    pgx_schema *s = calloc(1, sizeof *s);
    return s;
}

void pgx_schema_free(pgx_schema *s)
{
    if (!s) return;
    ar_free(&s->a);
    free(s->tabs);
    free(s->objs);
    free(s);
}

static char *dup_err(const char *m) { char *r = malloc(strlen(m) + 1); if (r) strcpy(r, m); return r; }

static int grow(void **arr, int *cap, int n, size_t el)
{
    if (n < *cap) return 0;
    int nc = *cap ? *cap * 2 : 64;
    void *na = realloc(*arr, el * (size_t)nc);
    if (!na) return -1;
    *arr = na; *cap = nc;
    return 0;
}

int pgx_schema_add(pgx_schema *s, const char *type, const char *name, const char *tbl_name, const char *sql, char **err)
{
    if (err) *err = NULL;
    if (!sql || !*sql) return 0;
    arena tmp = { 0 };   /* the AST is thrown away; tbl_from_stmt copies what it keeps */
    parser p;
    parser_init(&p, &tmp, sql, sql + strlen(sql));
    if (setjmp(p.jb)) {
        if (err) *err = dup_err(p.err);
        ar_free(&tmp);
        return -1;
    }
    stmt *st = parse_stmt(&p, NULL);
    int rc = 0;
    const char *msg = NULL;
    if ((st->type == S_CREATE_TABLE && !st->sel) || st->type == S_CREATE_VTAB || st->type == S_CREATE_VIEW) {
        tbl *t = tbl_from_stmt(&s->a, st);
        if (name && *name) t->pub.name = ar_strdup(&s->a, name);
        if (grow((void **)&s->tabs, &s->captabs, s->ntabs, sizeof(tbl *))) msg = "out of memory";
        else { s->tabs[s->ntabs++] = t; s->finished = 0; }
    } else if (st->type == S_CREATE_INDEX || st->type == S_CREATE_TRIGGER) {
        sobj *o = ar_alloc(&s->a, sizeof *o);
        o->type = st->type;
        o->name = ar_strdup(&s->a, name && *name ? name : st->name);
        o->tbl_name = ar_strdup(&s->a, tbl_name && *tbl_name ? tbl_name : st->tblname);
        o->sql = ar_strdup(&s->a, sql);
        if (grow((void **)&s->objs, &s->capobjs, s->nobjs, sizeof(sobj *))) msg = "out of memory";
        else s->objs[s->nobjs++] = o;
        if (!msg && st->type == S_CREATE_INDEX && st->unique && !st->iwhere) {
            /* attached to its table in pgx_schema_finish (rows arrive in any order) */
            o->ucols = ar_alloc(&s->a, sizeof(char *) * (size_t)(st->nicols2 + 1));
            for (int i = 0; i < st->nicols2; i++) {
                if (!st->icols2[i].name) { o->nucols = 0; break; }
                o->ucols[o->nucols++] = ar_strdup(&s->a, st->icols2[i].name);
            }
        }
    } else msg = st->type == S_CREATE_TABLE ? "unsupported: CREATE TABLE AS in the schema"
                                            : "unsupported: sqlite_master row that is not CREATE TABLE/INDEX/VIEW/TRIGGER";
    (void)type;
    ar_free(&tmp);
    if (msg) { if (err) *err = dup_err(msg); rc = -1; }
    return rc;
}

static int tabcmp(const void *a, const void *b)
{
    return ci_cmp((*(tbl *const *)a)->pub.name, (*(tbl *const *)b)->pub.name);
}

int pgx_schema_finish(pgx_schema *s, char **err)
{
    if (err) *err = NULL;
    qsort(s->tabs, (size_t)s->ntabs, sizeof(tbl *), tabcmp);
    s->finished = 1;
    for (int i = 0; i < s->ntabs; i++) {
        tbl *t = s->tabs[i];
        if (!strncmp(t->pub.name, "sqlite_", 7)) t->pub.kind = PGX_TABLE_LOCAL;
        /* shadow tables of virtual tables */
        static const char *sfx[] = { "_content", "_segments", "_segdir", "_docsize", "_stat", "_node", "_parent",
                                     "_rowid", "_vocab", NULL };
        for (int j = 0; j < s->ntabs; j++) {
            tbl *v = s->tabs[j];
            size_t ln = strlen(v->pub.name);
            if (v == t || !v->module || strlen(t->pub.name) <= ln || !ci_eqn(t->pub.name, v->pub.name, (int)ln)) continue;
            for (int k = 0; sfx[k]; k++) if (ci_eq(t->pub.name + ln, sfx[k])) t->pub.kind = PGX_TABLE_LOCAL;
        }
    }
    for (int i = 0; i < s->nobjs; i++) {
        sobj *o = s->objs[i];
        tbl *t = o->nucols ? (tbl *)schema_tbl(s, o->tbl_name) : NULL;
        if (t && !o->attached) { add_uniq(&s->a, t, o->ucols, o->nucols); o->attached = 1; }
    }
    return 0;
}

const tbl *schema_tbl(const pgx_schema *s, const char *name)
{
    if (!s || !name) return NULL;
    if (s->finished) {
        int lo = 0, hi = s->ntabs - 1;
        while (lo <= hi) {
            int mid = (lo + hi) / 2;
            int r = ci_cmp(s->tabs[mid]->pub.name, name);
            if (!r) return s->tabs[mid];
            if (r < 0) lo = mid + 1; else hi = mid - 1;
        }
        return NULL;
    }
    for (int i = 0; i < s->ntabs; i++) if (ci_eq(s->tabs[i]->pub.name, name)) return s->tabs[i];
    return NULL;
}

const sobj *schema_obj(const pgx_schema *s, const char *name)
{
    if (!s) return NULL;
    for (int i = 0; i < s->nobjs; i++) if (ci_eq(s->objs[i]->name, name)) return s->objs[i];
    return NULL;
}

const pgx_table *pgx_schema_table(const pgx_schema *s, const char *name)
{
    const tbl *t = schema_tbl(s, name);
    return t ? &t->pub : NULL;
}

int pgx_schema_ntables(const pgx_schema *s) { return s ? s->ntabs : 0; }

const pgx_table *pgx_schema_table_at(const pgx_schema *s, int i)
{
    return s && i >= 0 && i < s->ntabs ? &s->tabs[i]->pub : NULL;
}
