/* pgx_translate: parse, resolve, route and emit one statement.
 * SPDX-License-Identifier: LGPL-3.0-only */
#include <stdlib.h>
#include <string.h>
#include "translate/tr.h"

static char *xstrdup(const char *s)
{
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *r = malloc(n);
    if (r) memcpy(r, s, n);
    return r;
}

static char *lower_dup(const char *s)
{
    char *r = xstrdup(s);
    for (char *z = r; z && *z; z++) if (*z >= 'A' && *z <= 'Z') *z += 32;
    return r;
}

/* fts4 special commands: INSERT INTO t(t) VALUES('optimize') only touch SQLite's index */
static int fts_command(const stmt *st)
{
    const tbl *t = st->ttbl;
    return t && t->pub.kind == PGX_TABLE_FTS4 && st->nicols == 1 && ci_eq(st->icols[0], t->pub.name);
}

static void route_dml(tctx *c, stmt *st, pgx_translation *out)
{
    tr_resolve(c, st, NULL);
    if (st->type == S_SELECT) {
        out->route = c->touches_pg ? (c->touches_local ? PGX_ROUTE_MIXED : PGX_ROUTE_PG) : PGX_ROUTE_LOCAL;
        return;
    }
    out->table = xstrdup(st->ttbl ? st->ttbl->pub.name : st->target->name);
    int target_local = !st->ttbl ? ((st->target->db && ci_eq(st->target->db, "temp")) || !strncmp(st->target->name, "sqlite_", 7))
                                 : st->ttbl->pub.kind == PGX_TABLE_LOCAL;
    if (fts_command(st)) return;   /* LOCAL */
    if (target_local) {
        if (c->touches_pg) out->route = PGX_ROUTE_MIXED;
        return;
    }
    if (c->touches_local) terr(c, "unsupported: statement writes PostgreSQL table %s and reads local tables", out->table);
    out->route = PGX_ROUTE_PG;
    out->is_write = 1;
}

static const pgx_translate_opts default_opts = { 0 };

int pgx_translate(const pgx_schema *s, const char *sql, int nbytes, const pgx_translate_opts *opts,
                  pgx_translation *out, const char **tail, char **err)
{
    memset(out, 0, sizeof *out);
    out->rowid_col = -1;
    out->kind = PGX_K_OTHER;
    out->route = PGX_ROUTE_LOCAL;
    if (err) *err = NULL;
    size_t n = nbytes < 0 ? strlen(sql) : (size_t)nbytes;
    if (tail) *tail = sql + n;
    /* all state lives on the heap so that it is intact after longjmp */
    arena *a = calloc(1, sizeof *a);
    if (!a) { if (err) *err = xstrdup("out of memory"); return -1; }
    parser *p = ar_alloc(a, sizeof *p);
    tctx *c = ar_alloc(a, sizeof *c);
    parser_init(p, a, sql, sql + n);
    c->a = a;
    c->s = s;
    c->opts = opts ? opts : &default_opts;
    c->p = p;
    c->jb = &p->jb;
    jb_init(&c->out);
    if (setjmp(p->jb)) {
        if (err) *err = xstrdup(c->err[0] ? c->err : p->err);
        jb_free(&c->out);
        pgx_translation_free(out);
        memset(out, 0, sizeof *out);
        out->rowid_col = -1;
        ar_free(a);
        free(a);
        return -1;
    }
    const char *tl = sql + n;
    stmt *st = parse_stmt(p, &tl);
    if (tail) *tail = tl;
    out->n_sqlite_params = p->nvar;
    int emit = 0;
    switch (st->type) {
    case S_EMPTY: break;
    case S_EXPLAIN: out->kind = PGX_K_EXPLAIN; break;
    case S_PRAGMA:
        out->kind = PGX_K_PRAGMA;
        out->pragma = lower_dup(st->pragma);
        out->pragma_arg = xstrdup(st->pragma_arg);
        break;
    case S_ATTACH: out->kind = PGX_K_ATTACH; break;
    case S_DETACH: out->kind = PGX_K_DETACH; break;
    case S_BEGIN:
        out->kind = PGX_K_BEGIN; out->route = PGX_ROUTE_BOTH; out->begin_mode = st->begin_mode;
        jb_puts(&c->out, "BEGIN");
        break;
    case S_COMMIT: out->kind = PGX_K_COMMIT; out->route = PGX_ROUTE_BOTH; jb_puts(&c->out, "COMMIT"); break;
    case S_ROLLBACK: case S_SAVEPOINT: case S_RELEASE:
        out->route = PGX_ROUTE_BOTH;
        if (st->type == S_ROLLBACK && !st->savepoint) { out->kind = PGX_K_ROLLBACK; jb_puts(&c->out, "ROLLBACK"); break; }
        out->kind = st->type == S_SAVEPOINT ? PGX_K_SAVEPOINT : st->type == S_RELEASE ? PGX_K_RELEASE : PGX_K_ROLLBACK_TO;
        out->savepoint = lower_dup(st->savepoint);
        jb_puts(&c->out, st->type == S_SAVEPOINT ? "SAVEPOINT " : st->type == S_RELEASE ? "RELEASE SAVEPOINT " : "ROLLBACK TO SAVEPOINT ");
        emit_ident(&c->out, out->savepoint);
        break;
    case S_VACUUM: out->kind = PGX_K_VACUUM; out->route = PGX_ROUTE_BOTH; jb_puts(&c->out, "VACUUM"); break;
    case S_ANALYZE: case S_REINDEX: {
        out->kind = st->type == S_ANALYZE ? PGX_K_ANALYZE : PGX_K_REINDEX;
        const tbl *t = st->name ? schema_tbl(s, st->name) : NULL;
        const sobj *o = st->name && !t ? schema_obj(s, st->name) : NULL;
        if (o) t = schema_tbl(s, o->tbl_name);
        if (st->name && (!t || t->pub.kind == PGX_TABLE_LOCAL || t->is_view)) break;   /* collation names, local objects */
        if (!st->name && st->type == S_REINDEX) break;
        out->route = PGX_ROUTE_BOTH;
        jb_puts(&c->out, st->type == S_ANALYZE ? "ANALYZE" : o ? "REINDEX INDEX " : "REINDEX TABLE ");
        if (st->type == S_ANALYZE && t) jb_puts(&c->out, " ");
        if (t || o) emit_ident(&c->out, o && st->type == S_REINDEX ? o->name : t->pub.name);
        break;
    }
    case S_SELECT: case S_INSERT: case S_UPDATE: case S_DELETE:
        out->kind = st->type == S_SELECT ? PGX_K_SELECT : st->type == S_INSERT ? PGX_K_INSERT
                  : st->type == S_UPDATE ? PGX_K_UPDATE : PGX_K_DELETE;
        route_dml(c, st, out);
        if (out->route == PGX_ROUTE_PG) {
            out->rowid_col = tr_emit(c, st);
            out->sets_rowid = c->sets_rowid;
        }
        emit = 1;
        break;
    default:   /* DDL */
        out->kind = PGX_K_DDL;
        out->table = xstrdup(st->name);
        tr_ddl(c, st);
        if (c->npmap) terr(c, "unsupported: parameters in DDL");
        if (c->out.len) { out->route = PGX_ROUTE_BOTH; out->is_write = 1; }
        emit = 1;
        break;
    }
    (void)emit;
    if (c->out.oom) terr(c, "out of memory");
    if (out->route == PGX_ROUTE_PG || out->route == PGX_ROUTE_BOTH) out->pg_sql = jb_take(&c->out);
    jb_free(&c->out);
    if (out->route != PGX_ROUTE_LOCAL && c->pgtabs.n) {
        out->pg_tables = calloc((size_t)c->pgtabs.n + 1, sizeof(char *));
        for (int i = 0; out->pg_tables && i < c->pgtabs.n; i++) out->pg_tables[i] = xstrdup(c->pgtabs.v[i]);
    }
    if (out->route == PGX_ROUTE_PG && c->npmap) {
        out->n_pg_params = c->npmap;
        out->param_map = malloc(sizeof(int) * (size_t)c->npmap);
        if (out->param_map) memcpy(out->param_map, c->pmap, sizeof(int) * (size_t)c->npmap);
    }
    ar_free(a);
    free(a);
    return 0;
}

void pgx_translation_free(pgx_translation *t)
{
    if (!t) return;
    free(t->pg_sql);
    free(t->param_map);
    free(t->table);
    if (t->pg_tables) for (char **p = t->pg_tables; *p; p++) free(*p);
    free(t->pg_tables);
    free(t->savepoint);
    free(t->pragma);
    free(t->pragma_arg);
    memset(t, 0, sizeof *t);
    t->rowid_col = -1;
}
