/* Moving rows between SQLite and PostgreSQL, and content hashes to prove nothing changed.
 * SPDX-License-Identifier: LGPL-3.0-only */
#include "migrate/migrate.h"
#include "common/jbuf.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define BYTEAOID 17

enum { T_INT, T_REAL, T_TEXT, T_BLOB };

static int ptype(const char *pg_type)
{
    if (!pg_type) return T_TEXT;
    if (!strncasecmp(pg_type, "bigint", 6) || !strncasecmp(pg_type, "integer", 7)) return T_INT;
    if (!strncasecmp(pg_type, "double", 6) || !strncasecmp(pg_type, "real", 4)) return T_REAL;
    if (!strncasecmp(pg_type, "bytea", 5)) return T_BLOB;
    return T_TEXT;
}

int mig_table_copied(const pgx_schema *s, const pgx_table *t)
{
    if (mig_vtab_shadow(s, t->name, NULL)) return 0;
    return t->kind == PGX_TABLE_ORDINARY || t->kind == PGX_TABLE_RTREE || t->kind == PGX_TABLE_FTS4;
}

/* ---- canonical values (shared by copy and hash, so both sides agree) ---- */

typedef struct {
    int isnull;
    int type;          /* T_* of the PG column */
    int64_t i;
    double d;
    const unsigned char *p;
    size_t n;
} cval;

static int64_t issues;

static void issue(const char *table, const char *col, int64_t rowid, const char *what)
{
    issues++;
    if (issues <= 50) mig_log("  %s %s.%s (rowid %lld): %s", g_opt.coerce ? "coerced" : "BAD VALUE", table, col,
                              (long long)rowid, what);
}

static int text_to_int(const char *s, size_t n, int64_t *out)
{
    if (!n || n > 40) return 0;
    char buf[48];
    memcpy(buf, s, n);
    buf[n] = 0;
    /* Plex's boolean spelling (DEFAULT 't'); the translator maps those defaults to 1/0 too */
    if (!strcasecmp(buf, "t") || !strcasecmp(buf, "true")) { *out = 1; return 1; }
    if (!strcasecmp(buf, "f") || !strcasecmp(buf, "false")) { *out = 0; return 1; }
    char *end;
    errno = 0;
    long long v = strtoll(buf, &end, 10);
    if (!errno && end != buf && !*end) { *out = v; return 1; }
    double d = strtod(buf, &end);
    if (end != buf && !*end && isfinite(d) && d == floor(d) && fabs(d) < 9.2e18) { *out = (int64_t)d; return 1; }
    return 0;
}

static int text_to_real(const char *s, size_t n, double *out)
{
    if (!n || n > 400) return 0;
    char buf[408];
    memcpy(buf, s, n);
    buf[n] = 0;
    char *end;
    double d = strtod(buf, &end);
    if (end == buf || *end) return 0;
    *out = d;
    return 1;
}

/* SQLite value -> value of the PG column type. Returns 0 when the value cannot be represented
 * (then *v is NULL if --coerce, and the caller fails otherwise). */
static int from_sqlite(sqlite3_stmt *st, int col, int type, cval *v)
{
    memset(v, 0, sizeof *v);
    v->type = type;
    int st_type = pgplex_real_sqlite3_column_type(st, col);
    if (st_type == SQLITE_NULL) { v->isnull = 1; return 1; }
    switch (type) {
    case T_INT:
        if (st_type == SQLITE_INTEGER) { v->i = pgplex_real_sqlite3_column_int64(st, col); return 1; }
        if (st_type == SQLITE_FLOAT) {
            double d = pgplex_real_sqlite3_column_double(st, col);
            if (isfinite(d) && d == floor(d) && fabs(d) < 9.2e18) { v->i = (int64_t)d; return 1; }
            v->i = (int64_t)llround(d);
            return 0;
        } else {
            const char *t = (const char *)pgplex_real_sqlite3_column_text(st, col);
            if (text_to_int(t, (size_t)pgplex_real_sqlite3_column_bytes(st, col), &v->i)) return 1;
            v->isnull = 1;
            return 0;
        }
    case T_REAL:
        if (st_type == SQLITE_INTEGER || st_type == SQLITE_FLOAT) { v->d = pgplex_real_sqlite3_column_double(st, col); return 1; }
        {
            const char *t = (const char *)pgplex_real_sqlite3_column_text(st, col);
            if (text_to_real(t, (size_t)pgplex_real_sqlite3_column_bytes(st, col), &v->d)) return 1;
            v->isnull = 1;
            return 0;
        }
    case T_BLOB:
        v->p = st_type == SQLITE_BLOB ? pgplex_real_sqlite3_column_blob(st, col)
                                      : (const unsigned char *)pgplex_real_sqlite3_column_text(st, col);
        v->n = (size_t)pgplex_real_sqlite3_column_bytes(st, col);
        if (!v->p) v->p = (const unsigned char *)"";
        return 1;
    default:
        /* SQLite's own text conversion of numbers, as Plex would read them back */
        v->p = pgplex_real_sqlite3_column_text(st, col);
        v->n = (size_t)pgplex_real_sqlite3_column_bytes(st, col);
        if (!v->p) v->p = (const unsigned char *)"";
        if (memchr(v->p, 0, v->n)) { v->n = strlen((const char *)v->p); return 0; }   /* PG text cannot hold NUL */
        return 1;
    }
}

/* PG text-format value -> canonical value */
static void from_pg(PGresult *r, int row, int col, int type, cval *v, unsigned char **freeme)
{
    memset(v, 0, sizeof *v);
    v->type = type;
    if (PQgetisnull(r, row, col)) { v->isnull = 1; return; }
    const char *s = PQgetvalue(r, row, col);
    switch (type) {
    case T_INT: v->i = strtoll(s, NULL, 10); break;
    case T_REAL: v->d = strtod(s, NULL); break;
    case T_BLOB: {
        size_t n = 0;
        *freeme = PQunescapeBytea((const unsigned char *)s, &n);
        v->p = *freeme ? *freeme : (const unsigned char *)"";
        v->n = n;
        break;
    }
    default:
        v->p = (const unsigned char *)s;
        v->n = (size_t)PQgetlength(r, row, col);
    }
}

static void put_canon(jbuf *b, const cval *v)
{
    if (v->isnull) { jb_putc(b, '\x1e'); return; }
    switch (v->type) {
    case T_INT: jb_printf(b, "i%lld", (long long)v->i); break;
    case T_REAL: jb_printf(b, "r%.17g", v->d); break;
    case T_BLOB: jb_putc(b, 'b'); jb_putn(b, (const char *)v->p, v->n); break;
    default: jb_putc(b, 't'); jb_putn(b, (const char *)v->p, v->n);
    }
    jb_putc(b, '\x1f');
}

static uint64_t fnv(const char *p, size_t n)
{
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) { h ^= (unsigned char)p[i]; h *= 1099511628211ULL; }
    return h;
}

/* COPY text format */
static void put_copy(jbuf *b, const cval *v)
{
    static const char hex[] = "0123456789abcdef";
    if (v->isnull) { jb_puts(b, "\\N"); return; }
    switch (v->type) {
    case T_INT: jb_printf(b, "%lld", (long long)v->i); break;
    case T_REAL:
        if (isnan(v->d)) jb_puts(b, "NaN");
        else if (isinf(v->d)) jb_puts(b, v->d > 0 ? "Infinity" : "-Infinity");
        else jb_printf(b, "%.17g", v->d);
        break;
    case T_BLOB:
        jb_puts(b, "\\\\x");
        for (size_t i = 0; i < v->n; i++) { jb_putc(b, hex[v->p[i] >> 4]); jb_putc(b, hex[v->p[i] & 15]); }
        break;
    default:
        for (size_t i = 0; i < v->n; i++) {
            unsigned char c = v->p[i];
            if (c == '\\') jb_puts(b, "\\\\");
            else if (c == '\t') jb_puts(b, "\\t");
            else if (c == '\n') jb_puts(b, "\\n");
            else if (c == '\r') jb_puts(b, "\\r");
            else jb_putc(b, (char)c);
        }
    }
}

/* ---- column lists ---- */

static int has_column(sqlite3 *db, const char *table, const char *col)
{
    /* not sqlite3_table_column_metadata: it crashes on a virtual table that is not connected yet (rtree) */
    sqlite3_stmt *st = NULL;
    int found = 0;
    if (pgplex_real_sqlite3_prepare_v2(db, "SELECT 1 FROM pragma_table_info(?1) WHERE name = ?2 COLLATE NOCASE", -1, &st,
                                       NULL) == SQLITE_OK) {
        pgplex_real_sqlite3_bind_text(st, 1, table, -1, SQLITE_STATIC);
        pgplex_real_sqlite3_bind_text(st, 2, col, -1, SQLITE_STATIC);
        found = pgplex_real_sqlite3_step(st) == SQLITE_ROW;
    }
    pgplex_real_sqlite3_finalize(st);
    return found;
}

/* SQLite SELECT that yields the rowid first, then the PG columns in order. FTS4 tables are read
 * from their %_content table, which needs no tokenizer. A column the file lacks reads as NULL. */
static char *sqlite_select(sqlite3 *db, const pgx_table *t)
{
    jbuf b;
    jb_init(&b);
    int fts = t->kind == PGX_TABLE_FTS4;
    char *src = fts ? sqlite3_mprintf("%s_content", t->name) : sqlite3_mprintf("%s", t->name);
    jb_puts(&b, fts ? "SELECT docid" : "SELECT rowid");
    for (int i = 0; i < t->ncols; i++) {
        char *col = fts ? sqlite3_mprintf("c%d%s", i, t->cols[i].name) : sqlite3_mprintf("%s", t->cols[i].name);
        char *q = has_column(db, src, col) ? sqlite3_mprintf(", \"%w\"", col) : sqlite3_mprintf(", NULL");
        jb_puts(&b, q);
        sqlite3_free(q);
        sqlite3_free(col);
    }
    char *q = sqlite3_mprintf(" FROM \"%w\" ORDER BY 1", src);
    jb_puts(&b, q);
    sqlite3_free(q);
    sqlite3_free(src);
    return jb_take(&b);
}

/* PG column list matching sqlite_select(): the rowid column only when it is not one of cols */
static int rowid_is_col(const pgx_table *t)
{
    for (int i = 0; i < t->ncols; i++)
        if (t->rowid_col && !strcasecmp(t->cols[i].name, t->rowid_col)) return i;
    return -1;
}

static char *pg_collist(PGconn *pg, const pgx_table *t, int with_rowid)
{
    jbuf b;
    jb_init(&b);
    if (with_rowid && t->rowid_col) {
        char *id = PQescapeIdentifier(pg, t->rowid_col, strlen(t->rowid_col));
        jb_puts(&b, id);
        PQfreemem(id);
    }
    for (int i = 0; i < t->ncols; i++) {
        if (b.len) jb_puts(&b, ", ");
        char *id = PQescapeIdentifier(pg, t->cols[i].name, strlen(t->cols[i].name));
        jb_puts(&b, id);
        PQfreemem(id);
    }
    return jb_take(&b);
}

static char *qualified(PGconn *pg, const char *schema, const char *table)
{
    char *s = PQescapeIdentifier(pg, schema, strlen(schema)), *t = PQescapeIdentifier(pg, table, strlen(table));
    jbuf b;
    jb_init(&b);
    jb_printf(&b, "%s.%s", s, t);
    PQfreemem(s);
    PQfreemem(t);
    return jb_take(&b);
}

/* ---- SQLite -> PG ---- */

int64_t mig_copy_sqlite_to_pg(sqlite3 *src, PGconn *pg, const char *schema, const pgx_table *t)
{
    int ric = rowid_is_col(t);
    int with_rowid = ric < 0;   /* hidden _rowid / fts docid get the SQLite rowid */
    char *cols = pg_collist(pg, t, with_rowid);
    char *qn = qualified(pg, schema, t->name);
    jbuf b;
    jb_init(&b);
    jb_printf(&b, "COPY %s (%s) FROM STDIN", qn, cols);
    free(cols);
    PGresult *r = PQexec(pg, b.p);
    if (PQresultStatus(r) != PGRES_COPY_IN) mig_die("%s: %s", b.p, PQresultErrorMessage(r));
    PQclear(r);

    char *q = sqlite_select(src, t);
    sqlite3_stmt *st = NULL;
    if (pgplex_real_sqlite3_prepare_v2(src, q, -1, &st, NULL)) mig_die("%s: %s", q, pgplex_real_sqlite3_errmsg(src));
    free(q);
    int64_t rows = 0, bad_before = issues;
    jb_reset(&b);
    while (pgplex_real_sqlite3_step(st) == SQLITE_ROW) {
        int64_t rowid = pgplex_real_sqlite3_column_int64(st, 0);
        if (with_rowid) jb_printf(&b, "%lld", (long long)rowid);
        for (int i = 0; i < t->ncols; i++) {
            cval v;
            if (!from_sqlite(st, i + 1, ptype(t->cols[i].pg_type), &v)) issue(t->name, t->cols[i].name, rowid, "does not fit the column type");
            if (b.len && (with_rowid || i > 0)) jb_putc(&b, '\t');
            put_copy(&b, &v);
        }
        jb_putc(&b, '\n');
        rows++;
        if (b.len > (1 << 20)) {
            if (PQputCopyData(pg, b.p, (int)b.len) != 1) mig_die("COPY %s: %s", t->name, PQerrorMessage(pg));
            jb_reset(&b);
        }
    }
    pgplex_real_sqlite3_finalize(st);
    if (b.len && PQputCopyData(pg, b.p, (int)b.len) != 1) mig_die("COPY %s: %s", t->name, PQerrorMessage(pg));
    if (issues > bad_before && !g_opt.coerce) {
        PQputCopyEnd(pg, "values do not fit");
        while ((r = PQgetResult(pg))) PQclear(r);
        mig_die("%lld value(s) in %s do not fit their PostgreSQL column type; rerun with --coerce to convert them "
                "(non-numbers in number columns become NULL, fractions are rounded)", (long long)(issues - bad_before), t->name);
    }
    if (PQputCopyEnd(pg, NULL) != 1) mig_die("COPY %s: %s", t->name, PQerrorMessage(pg));
    while ((r = PQgetResult(pg))) {
        if (PQresultStatus(r) != PGRES_COMMAND_OK) mig_die("COPY %s: %s", t->name, PQresultErrorMessage(r));
        PQclear(r);
    }
    jb_free(&b);
    free(qn);
    return rows;
}

/* ---- PG -> SQLite ---- */

int64_t mig_copy_pg_to_sqlite(PGconn *pg, const char *schema, sqlite3 *dst, const pgx_table *t)
{
    int ric = rowid_is_col(t);
    int with_rowid = ric < 0;
    char *cols = pg_collist(pg, t, with_rowid);
    char *qn = qualified(pg, schema, t->name);
    jbuf b;
    jb_init(&b);
    char *rid = PQescapeIdentifier(pg, t->rowid_col ? t->rowid_col : t->cols[0].name,
                                   strlen(t->rowid_col ? t->rowid_col : t->cols[0].name));
    jb_printf(&b, "DECLARE c NO SCROLL CURSOR FOR SELECT %s FROM %s ORDER BY %s", cols, qn, rid);
    PQfreemem(rid);
    free(cols);
    free(qn);
    mig_pg_exec(pg, "BEGIN READ ONLY");
    mig_pg_exec(pg, b.p);

    jb_reset(&b);
    /* FTS4 rows go into the %_content table; the index is rebuilt afterwards with Plex's tokenizer */
    int fts = t->kind == PGX_TABLE_FTS4;
    char *q = fts ? sqlite3_mprintf("INSERT INTO \"%w_content\" (", t->name) : sqlite3_mprintf("INSERT INTO \"%w\" (", t->name);
    jb_puts(&b, q);
    sqlite3_free(q);
    if (with_rowid) jb_puts(&b, fts ? "docid" : "rowid");
    for (int i = 0; i < t->ncols; i++) {
        q = fts ? sqlite3_mprintf("%s\"c%d%w\"", (with_rowid || i) ? ", " : "", i, t->cols[i].name)
                : sqlite3_mprintf("%s\"%w\"", (with_rowid || i) ? ", " : "", t->cols[i].name);
        jb_puts(&b, q);
        sqlite3_free(q);
    }
    jb_puts(&b, ") VALUES (");
    int nparam = t->ncols + with_rowid;
    for (int i = 0; i < nparam; i++) jb_puts(&b, i ? ", ?" : "?");
    jb_putc(&b, ')');
    sqlite3_stmt *ins = NULL;
    if (pgplex_real_sqlite3_prepare_v2(dst, b.p, -1, &ins, NULL)) mig_die("%s: %s", b.p, pgplex_real_sqlite3_errmsg(dst));
    jb_free(&b);

    int64_t rows = 0;
    for (;;) {
        PGresult *r = PQexec(pg, "FETCH 5000 FROM c");
        if (PQresultStatus(r) != PGRES_TUPLES_OK) mig_die("fetch %s: %s", t->name, PQresultErrorMessage(r));
        int n = PQntuples(r);
        for (int row = 0; row < n; row++) {
            for (int i = 0; i < nparam; i++) {
                int type = (with_rowid && i == 0) ? T_INT : ptype(t->cols[i - with_rowid].pg_type);
                unsigned char *fm = NULL;
                cval v;
                from_pg(r, row, i, type, &v, &fm);
                if (v.isnull) pgplex_real_sqlite3_bind_null(ins, i + 1);
                else if (type == T_INT) pgplex_real_sqlite3_bind_int64(ins, i + 1, v.i);
                else if (type == T_REAL) pgplex_real_sqlite3_bind_double(ins, i + 1, v.d);
                else if (type == T_BLOB) pgplex_real_sqlite3_bind_blob64(ins, i + 1, v.p, v.n, SQLITE_TRANSIENT);
                else pgplex_real_sqlite3_bind_text64(ins, i + 1, (const char *)v.p, v.n, SQLITE_TRANSIENT, SQLITE_UTF8);
                if (fm) PQfreemem(fm);
            }
            if (pgplex_real_sqlite3_step(ins) != SQLITE_DONE) mig_die("insert into %s: %s", t->name, pgplex_real_sqlite3_errmsg(dst));
            pgplex_real_sqlite3_reset(ins);
            rows++;
        }
        PQclear(r);
        if (n == 0) break;
    }
    pgplex_real_sqlite3_finalize(ins);
    mig_pg_exec(pg, "CLOSE c; COMMIT");
    return rows;
}

/* ---- PG (foreign schema) -> PG ---- */

int64_t mig_copy_pg_to_pg(PGconn *src, const char *src_schema, PGconn *dst, const char *dst_schema, const pgx_table *t)
{
    /* source columns and types */
    const char *p[2] = {src_schema, t->name};
    PGresult *r = PQexecParams(src, "SELECT column_name, data_type, coalesce(column_default, '') LIKE 'nextval(%' OR is_identity = 'YES' OR is_generated = 'ALWAYS' "
                                    "FROM information_schema.columns "
                                    "WHERE table_schema = $1 AND table_name = $2", 2, NULL, p, NULL, NULL, 0);
    if (PQresultStatus(r) != PGRES_TUPLES_OK) mig_die("columns of %s.%s: %s", src_schema, t->name, PQresultErrorMessage(r));
    if (PQntuples(r) == 0) {
        PQclear(r);
        mig_log("  %s: not in source schema, left empty", t->name);
        return 0;
    }
    /* a source column the SQLite schema does not know would be lost */
    for (int k = 0; k < PQntuples(r); k++) {
        const char *c = PQgetvalue(r, k, 0);
        if (!strcmp(PQgetvalue(r, k, 1), "tsvector")) continue;   /* plex-postgresql's derived search columns */
        int known = t->rowid_col && !strcasecmp(c, t->rowid_col);
        for (int i = 0; i < t->ncols && !known; i++) known = !strcasecmp(c, t->cols[i].name);
        if (known) continue;
        if (PQgetvalue(r, k, 2)[0] == 't') {   /* a surrogate key plex-postgresql added (schema_migrations.id) */
            mig_log("  %s.%s: generated by the source (key or computed), skipped", t->name, c);
            continue;
        }
        /* plex-postgresql adds columns of newer Plex versions; empty ones lose nothing */
        char *sq = qualified(src, src_schema, t->name), *cid = PQescapeIdentifier(src, c, strlen(c));
        jbuf q;
        jb_init(&q);
        jb_printf(&q, "SELECT count(*) FROM %s WHERE %s IS NOT NULL", sq, cid);
        PGresult *r2 = PQexec(src, q.p);
        long long used = PQresultStatus(r2) == PGRES_TUPLES_OK ? atoll(PQgetvalue(r2, 0, 0)) : -1;
        PQclear(r2);
        jb_free(&q); free(sq); PQfreemem(cid);
        if (used == 0) { mig_log("  %s.%s: not in the SQLite schema and empty, skipped", t->name, c); continue; }
        if (!g_opt.force)
            mig_die("%s.%s.%s is not in the SQLite schema and holds %lld values (schemas out of sync?); --force drops it",
                    src_schema, t->name, c, used);
    }
    jbuf sel, cols;
    jb_init(&sel);
    jb_init(&cols);
    for (int i = 0; i < t->ncols; i++) {
        const char *srctype = NULL;
        for (int k = 0; k < PQntuples(r); k++)
            if (!strcasecmp(PQgetvalue(r, k, 0), t->cols[i].name)) srctype = PQgetvalue(r, k, 1);
        if (!srctype) { mig_log("  %s.%s: not in source, NULL", t->name, t->cols[i].name); continue; }
        char *id = PQescapeIdentifier(src, t->cols[i].name, strlen(t->cols[i].name));
        if (cols.len) { jb_puts(&cols, ", "); jb_puts(&sel, ", "); }
        jb_puts(&cols, id);
        int ty = ptype(t->cols[i].pg_type);
        if (!strcmp(srctype, "boolean") && ty == T_INT) jb_printf(&sel, "(%s)::int", id);
        else if (ty == T_INT) jb_printf(&sel, "(%s)::bigint", id);
        else if (ty == T_REAL) jb_printf(&sel, "(%s)::double precision", id);
        else if (ty == T_BLOB) jb_printf(&sel, "(%s)::bytea", id);
        else if (!strcmp(srctype, "boolean")) jb_printf(&sel, "(%s)::int::text", id);
        else jb_printf(&sel, "(%s)::text", id);
        PQfreemem(id);
    }
    PQclear(r);
    char *sq = qualified(src, src_schema, t->name), *dq = qualified(dst, dst_schema, t->name);
    if (src == dst) {   /* same database: one connection cannot stream COPY out and in at once */
        jbuf q;
        jb_init(&q);
        jb_printf(&q, "INSERT INTO %s (%s) SELECT %s FROM %s", dq, cols.p ? cols.p : "", sel.p ? sel.p : "", sq);
        r = PQexec(dst, q.p);
        if (PQresultStatus(r) != PGRES_COMMAND_OK) mig_die("%s: %s", q.p, PQresultErrorMessage(r));
        int64_t rows = atoll(PQcmdTuples(r));
        PQclear(r);
        jb_free(&q); jb_free(&sel); jb_free(&cols);
        free(sq); free(dq);
        return rows;
    }
    jbuf out, in;
    jb_init(&out);
    jb_init(&in);
    jb_printf(&out, "COPY (SELECT %s FROM %s) TO STDOUT", sel.p ? sel.p : "", sq);
    jb_printf(&in, "COPY %s (%s) FROM STDIN", dq, cols.p ? cols.p : "");
    r = PQexec(src, out.p);
    if (PQresultStatus(r) != PGRES_COPY_OUT) mig_die("%s: %s", out.p, PQresultErrorMessage(r));
    PQclear(r);
    r = PQexec(dst, in.p);
    if (PQresultStatus(r) != PGRES_COPY_IN) mig_die("%s: %s", in.p, PQresultErrorMessage(r));
    PQclear(r);
    int64_t rows = 0;
    char *buf;
    int n;
    while ((n = PQgetCopyData(src, &buf, 0)) > 0) {
        if (PQputCopyData(dst, buf, n) != 1) mig_die("COPY into %s: %s", t->name, PQerrorMessage(dst));
        PQfreemem(buf);
        rows++;
    }
    if (n == -2) mig_die("COPY from %s: %s", t->name, PQerrorMessage(src));
    while ((r = PQgetResult(src))) { if (PQresultStatus(r) != PGRES_COMMAND_OK) mig_die("COPY from %s: %s", t->name, PQresultErrorMessage(r)); PQclear(r); }
    if (PQputCopyEnd(dst, NULL) != 1) mig_die("COPY into %s: %s", t->name, PQerrorMessage(dst));
    while ((r = PQgetResult(dst))) { if (PQresultStatus(r) != PGRES_COMMAND_OK) mig_die("COPY into %s: %s", t->name, PQresultErrorMessage(r)); PQclear(r); }
    jb_free(&sel); jb_free(&cols); jb_free(&out); jb_free(&in);
    free(sq); free(dq);
    return rows;
}

/* ---- hashes ---- */

uint64_t mig_hash_sqlite(sqlite3 *db, const pgx_table *t, int64_t *rows)
{
    char *q = sqlite_select(db, t);
    sqlite3_stmt *st = NULL;
    if (pgplex_real_sqlite3_prepare_v2(db, q, -1, &st, NULL)) mig_die("%s: %s", q, pgplex_real_sqlite3_errmsg(db));
    free(q);
    uint64_t h = 0;
    *rows = 0;
    jbuf b;
    jb_init(&b);
    int ric = rowid_is_col(t);
    while (pgplex_real_sqlite3_step(st) == SQLITE_ROW) {
        jb_reset(&b);
        if (ric < 0) jb_printf(&b, "i%lld\x1f", (long long)pgplex_real_sqlite3_column_int64(st, 0));
        for (int i = 0; i < t->ncols; i++) {
            cval v;
            from_sqlite(st, i + 1, ptype(t->cols[i].pg_type), &v);
            put_canon(&b, &v);
        }
        h += fnv(b.p ? b.p : "", b.len);
        (*rows)++;
    }
    pgplex_real_sqlite3_finalize(st);
    jb_free(&b);
    return h;
}

uint64_t mig_hash_pg(PGconn *pg, const char *schema, const pgx_table *t, int64_t *rows)
{
    int ric = rowid_is_col(t);
    char *cols = pg_collist(pg, t, ric < 0);
    char *qn = qualified(pg, schema, t->name);
    jbuf b;
    jb_init(&b);
    jb_printf(&b, "DECLARE h NO SCROLL CURSOR FOR SELECT %s FROM %s", cols, qn);
    free(cols);
    free(qn);
    mig_pg_exec(pg, "BEGIN READ ONLY");
    mig_pg_exec(pg, b.p);
    uint64_t h = 0;
    *rows = 0;
    for (;;) {
        PGresult *r = PQexec(pg, "FETCH 5000 FROM h");
        if (PQresultStatus(r) != PGRES_TUPLES_OK) mig_die("hash %s: %s", t->name, PQresultErrorMessage(r));
        int n = PQntuples(r);
        for (int row = 0; row < n; row++) {
            jb_reset(&b);
            int off = 0;
            if (ric < 0) { jb_printf(&b, "i%lld\x1f", PQgetisnull(r, row, 0) ? 0LL : atoll(PQgetvalue(r, row, 0))); off = 1; }
            for (int i = 0; i < t->ncols; i++) {
                unsigned char *fm = NULL;
                cval v;
                from_pg(r, row, i + off, ptype(t->cols[i].pg_type), &v, &fm);
                put_canon(&b, &v);
                if (fm) PQfreemem(fm);
            }
            h += fnv(b.p ? b.p : "", b.len);
            (*rows)++;
        }
        PQclear(r);
        if (!n) break;
    }
    mig_pg_exec(pg, "CLOSE h; COMMIT");
    jb_free(&b);
    return h;
}
