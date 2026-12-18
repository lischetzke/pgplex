/* PRAGMA integrity_check / quick_check for routed databases: answered from PostgreSQL.
 * "ok" only when every check passes; each finding is one row, like SQLite.
 * SPDX-License-Identifier: LGPL-3.0-only */
#include "pg/internal.h"
#include "common/jbuf.h"
#include "common/log.h"

#include <stdlib.h>
#include <string.h>

typedef struct { char **v; int n, cap; } rowlist;

static void add(rowlist *l, char *s)
{
    if (!s) return;
    if (l->n == l->cap) {
        int nc = l->cap ? l->cap * 2 : 8;
        char **nv = realloc(l->v, (size_t)nc * sizeof *nv);
        if (!nv) { free(s); return; }
        l->v = nv;
        l->cap = nc;
    }
    l->v[l->n++] = s;
}

static char *fmt(const char *f, const char *a, const char *b, const char *c)
{
    jbuf j;
    jb_init(&j);
    jb_printf(&j, f, a ? a : "", b ? b : "", c ? c : "");
    return jb_take(&j);
}

/* Each query returns one text column per finding. */
static const char *CHECKS[] = {
    /* indexes left invalid by a failed CREATE INDEX CONCURRENTLY or a crash */
    "SELECT 'invalid index ' || c.relname FROM pg_index i JOIN pg_class c ON c.oid = i.indexrelid "
    "JOIN pg_namespace n ON n.oid = c.relnamespace WHERE n.nspname = $1 AND NOT i.indisvalid",
    /* constraints never validated */
    "SELECT 'constraint not validated: ' || conname FROM pg_constraint k JOIN pg_namespace n ON n.oid = k.connamespace "
    "WHERE n.nspname = $1 AND NOT k.convalidated",
    /* identity sequences that would hand out ids already in use */
    NULL,
};

int pgx_integrity_check(pgx_conn *c, int quick, char ***rows, int *nrows)
{
    rowlist l = {0};
    int rc = pgx_ensure_pg(c);
    if (rc) return rc;

    /* the shadow file itself */
    sqlite3_stmt *st = NULL;
    if (pgplex_real_sqlite3_prepare_v2(c->shadow, quick ? "PRAGMA quick_check" : "PRAGMA integrity_check", -1, &st,
                                       NULL) == SQLITE_OK) {
        while (pgplex_real_sqlite3_step(st) == SQLITE_ROW) {
            const char *v = (const char *)pgplex_real_sqlite3_column_text(st, 0);
            if (v && strcmp(v, "ok")) add(&l, fmt("shadow file: %s", v, NULL, NULL));
        }
        pgplex_real_sqlite3_finalize(st);
    }

    const char *p[1] = {c->schema};
    for (int i = 0; CHECKS[i]; i++) {
        PGresult *r = PQexecParams(c->pg, CHECKS[i], 1, NULL, p, NULL, NULL, 0);
        if (PQresultStatus(r) != PGRES_TUPLES_OK) {
            add(&l, fmt("check failed: %s", PQresultErrorMessage(r), NULL, NULL));
        } else {
            for (int k = 0; k < PQntuples(r); k++) add(&l, strdup(PQgetvalue(r, k, 0)));
        }
        PQclear(r);
    }

    if (!quick) {
        /* sequence behind max(id): the next INSERT would fail with a duplicate key */
        PGresult *r = PQexecParams(c->pg,
            "SELECT a.attrelid::regclass::text, a.attname, pg_get_serial_sequence(a.attrelid::regclass::text, a.attname) "
            "FROM pg_attribute a JOIN pg_class t ON t.oid = a.attrelid JOIN pg_namespace n ON n.oid = t.relnamespace "
            "WHERE n.nspname = $1 AND a.attidentity <> '' AND t.relkind = 'r'", 1, NULL, p, NULL, NULL, 0);
        if (PQresultStatus(r) == PGRES_TUPLES_OK) {
            for (int k = 0; k < PQntuples(r); k++) {
                const char *tab = PQgetvalue(r, k, 0), *col = PQgetvalue(r, k, 1), *seq = PQgetvalue(r, k, 2);
                /* FTS4 docids always come from the owning row (Plex's triggers), never the sequence */
                if (!strcmp(col, "docid")) continue;
                char *colq = PQescapeIdentifier(c->pg, col, strlen(col));
                jbuf q;
                jb_init(&q);
                jb_printf(&q, "SELECT (SELECT max(%s) FROM %s) > COALESCE((SELECT CASE WHEN is_called THEN last_value "
                              "ELSE last_value - 1 END FROM %s), 0)", colq, tab, seq);
                PQfreemem(colq);
                PGresult *r2 = PQexec(c->pg, q.p);
                jb_free(&q);
                if (PQresultStatus(r2) == PGRES_TUPLES_OK && PQntuples(r2) == 1 && PQgetvalue(r2, 0, 0)[0] == 't')
                    add(&l, fmt("sequence of %s.%s is behind max(%s)", tab, col, col));
                PQclear(r2);
            }
        } else {
            add(&l, fmt("check failed: %s", PQresultErrorMessage(r), NULL, NULL));
        }
        PQclear(r);
    }

    if (l.n == 0) add(&l, strdup("ok"));
    else PGLOG(PGL_ERROR, "integrity", "%s: %d integrity finding(s), first: %s", c->dbtag, l.n, l.v[0]);
    *rows = l.v;
    *nrows = l.n;
    return SQLITE_OK;
}
