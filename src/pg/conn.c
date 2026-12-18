/* Routed handles: PG connection, bootstrap, transactions, errors.
 * SPDX-License-Identifier: LGPL-3.0-only */
#include "pg/internal.h"
#include "telemetry/metrics.h"
#include "common/config.h"
#include "common/jbuf.h"
#include "common/log.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#define CLIENTDATA_KEY "pgplex"

extern const char pgplex_sql_pgplex_runtime[] __attribute__((weak));

static const char LIB_FILE[] = "com.plexapp.plugins.library.db";
static const char BLOBS_FILE[] = "com.plexapp.plugins.library.blobs.db";

int pgx_route_path(const char *path)
{
    if (!path || !pgplex_pg_enabled()) return PGX_DB_NONE;
    const char *q = strchr(path, '?');            /* file: URIs */
    size_t len = q ? (size_t)(q - path) : strlen(path);
    const char *base = path + len;
    while (base > path && base[-1] != '/') base--;
    size_t blen = (size_t)(path + len - base);
    if (blen == sizeof LIB_FILE - 1 && !memcmp(base, LIB_FILE, blen)) return PGX_DB_LIBRARY;
    if (blen == sizeof BLOBS_FILE - 1 && !memcmp(base, BLOBS_FILE, blen)) return PGX_DB_BLOBS;
    return PGX_DB_NONE;
}

static uint64_t fnv1a(const char *s)
{
    uint64_t h = 1469598103934665603ULL;
    for (; *s; s++) { h ^= (unsigned char)*s; h *= 1099511628211ULL; }
    return h;
}

/* ---- errors ---- */

void pgx_set_error(pgx_conn *c, int code, const char *fmt, ...)
{
    jbuf b;
    jb_init(&b);
    va_list ap;
    va_start(ap, fmt);
    jb_vprintf(&b, fmt, ap);
    va_end(ap);
    free(c->errmsg);
    c->errmsg = jb_take(&b);
    c->err = code;
}

void pgx_conn_clear_error(pgx_conn *c) { c->err = 0; c->sqlstate[0] = 0; }
int pgx_conn_has_error(pgx_conn *c) { return c->err != 0; }
int pgx_conn_errcode(pgx_conn *c) { return c->err; }
const char *pgx_conn_errmsg(pgx_conn *c) { return c->errmsg ? c->errmsg : "not an error"; }

static int map_sqlstate(const char *st, const char *constraint, const char *msg)
{
    if (!st) return SQLITE_IOERR;
    if (!strcmp(st, "23505")) {
        return constraint && strstr(constraint, "_pkey") ? SQLITE_CONSTRAINT_PRIMARYKEY : SQLITE_CONSTRAINT_UNIQUE;
    }
    if (!strcmp(st, "23502")) return SQLITE_CONSTRAINT_NOTNULL;
    if (!strcmp(st, "23503")) return SQLITE_CONSTRAINT_FOREIGNKEY;
    if (!strcmp(st, "23514")) return SQLITE_CONSTRAINT_CHECK;
    if (!strncmp(st, "23", 2)) return SQLITE_CONSTRAINT;
    if (!strcmp(st, "40P01") || !strcmp(st, "40001") || !strcmp(st, "55P03")) return SQLITE_BUSY;
    if (!strcmp(st, "57014")) return msg && strstr(msg, "lock timeout") ? SQLITE_BUSY : SQLITE_INTERRUPT;
    if (!strncmp(st, "08", 2) || !strcmp(st, "57P01") || !strcmp(st, "57P02") || !strcmp(st, "57P03"))
        return SQLITE_IOERR;
    if (!strcmp(st, "53100")) return SQLITE_FULL;
    if (!strncmp(st, "53", 2)) return SQLITE_NOMEM;
    if (!strcmp(st, "42501")) return SQLITE_PERM;
    return SQLITE_ERROR;
}

/* Records the error of r (or of the connection when r is NULL) and returns the SQLite code. */
int pgx_error_from_pg(pgx_conn *c, PGresult *r, const char *what)
{
    const char *st = r ? PQresultErrorField(r, PG_DIAG_SQLSTATE) : NULL;
    const char *msg = r ? PQresultErrorField(r, PG_DIAG_MESSAGE_PRIMARY) : NULL;
    const char *cons = r ? PQresultErrorField(r, PG_DIAG_CONSTRAINT_NAME) : NULL;
    const char *tab = r ? PQresultErrorField(r, PG_DIAG_TABLE_NAME) : NULL;
    const char *col = r ? PQresultErrorField(r, PG_DIAG_COLUMN_NAME) : NULL;
    if (!msg) msg = c->pg ? PQerrorMessage(c->pg) : "no connection";
    int code = map_sqlstate(st, cons, msg);
    snprintf(c->sqlstate, sizeof c->sqlstate, "%s", st ? st : "sqlite");
    if (code == SQLITE_CONSTRAINT_UNIQUE || code == SQLITE_CONSTRAINT_PRIMARYKEY)
        pgx_set_error(c, code, "UNIQUE constraint failed: %s (%s)", tab ? tab : "?", cons ? cons : "?");
    else if (code == SQLITE_CONSTRAINT_NOTNULL)
        pgx_set_error(c, code, "NOT NULL constraint failed: %s.%s", tab ? tab : "?", col ? col : "?");
    else if (code == SQLITE_BUSY)
        pgx_set_error(c, code, "database is locked");
    else
        pgx_set_error(c, code, "pgplex: %s (SQLSTATE %s)", msg, st ? st : "none");
    if (pgplex_log_on(code == SQLITE_BUSY ? PGL_DEBUG : PGL_ERROR)) {
        jbuf b;
        jb_init(&b);
        jb_kv_str(&b, "db", c->dbtag);
        jb_kv_str(&b, "what", what);
        jb_kv_str(&b, "sqlstate", st ? st : "");
        jb_kv_str(&b, "pg_message", msg);
        /* DETAIL carries row values ("Key (x)=(...) already exists"): only with PGPLEX_LOG_BINDS */
        const char *detail = r && pgplex_cfg()->log_binds ? PQresultErrorField(r, PG_DIAG_MESSAGE_DETAIL) : NULL;
        if (detail) jb_kv_str(&b, "pg_detail", detail);
        if (cons) jb_kv_str(&b, "constraint", cons);
        if (tab) jb_kv_str(&b, "table", tab);
        if (col) jb_kv_str(&b, "column", col);
        jb_kv_int(&b, "sqlite_code", code);
        pgplex_log_event(code == SQLITE_BUSY ? PGL_DEBUG : PGL_ERROR, "pg", "pg_error", NULL, b.p);
        jb_free(&b);
    }
    if (st && (!strcmp(st, "25P02") || (c->in_txn && c->pg && PQtransactionStatus(c->pg) == PQTRANS_INERROR)))
        c->txn_failed = 1;
    return code;
}

/* ---- connection ---- */

static int connect_pg(pgx_conn *c)
{
    const pgplex_config *cfg = pgplex_cfg();
    char timeout[16], appname[64];
    snprintf(timeout, sizeof timeout, "%d", cfg->pg_connect_timeout);
    char proc[32] = "?";
    FILE *f = fopen("/proc/self/comm", "r");
    if (f) {
        if (fgets(proc, sizeof proc, f)) proc[strcspn(proc, "\n")] = 0;
        fclose(f);
    }
    snprintf(appname, sizeof appname, "pgplex/%s/%s", c->dbtag, proc);

    const char *kw[10], *val[10];
    int n = 0;
    if (cfg->pg_dsn && *cfg->pg_dsn) { kw[n] = "dbname"; val[n++] = cfg->pg_dsn; }   /* expand_dbname=1 */
    else {
        kw[n] = "host"; val[n++] = cfg->pg_host;
        kw[n] = "port"; val[n++] = cfg->pg_port;
        kw[n] = "dbname"; val[n++] = cfg->pg_database;
        kw[n] = "user"; val[n++] = cfg->pg_user;
        if (cfg->pg_password) { kw[n] = "password"; val[n++] = cfg->pg_password; }
    }
    kw[n] = "connect_timeout"; val[n++] = timeout;
    kw[n] = "application_name"; val[n++] = appname;
    kw[n] = NULL; val[n] = NULL;

    uint64_t t0 = pgplex_now_us();
    c->pg = PQconnectdbParams(kw, val, 1);
    if (!c->pg || PQstatus(c->pg) != CONNECTION_OK) {
        pgx_set_error(c, SQLITE_CANTOPEN, "pgplex: cannot connect to PostgreSQL: %s",
                      c->pg ? PQerrorMessage(c->pg) : "out of memory");
        PGLOG(PGL_ERROR, "pg", "%s", c->errmsg);
        if (c->pg) PQfinish(c->pg);
        c->pg = NULL;
        pgx_metric_conn(c->dbtag, "connect_fail");
        return SQLITE_CANTOPEN;
    }
    jbuf b;
    jb_init(&b);
    jb_puts(&b, "SET search_path TO ");
    char *ident = PQescapeIdentifier(c->pg, c->schema, strlen(c->schema));
    jb_puts(&b, ident ? ident : "\"plex\"");
    PQfreemem(ident);
    jb_puts(&b, ", pgplex; SET TIME ZONE 'UTC'; SET extra_float_digits = 3; SET bytea_output = 'hex'; "
                "SET standard_conforming_strings = on; SET client_encoding = 'UTF8'");
    PGresult *r = PQexec(c->pg, b.p);
    jb_free(&b);
    int ok = PQresultStatus(r) == PGRES_COMMAND_OK;
    if (!ok) pgx_error_from_pg(c, r, "session setup");
    PQclear(r);
    if (!ok) {
        PQfinish(c->pg);
        c->pg = NULL;
        return SQLITE_CANTOPEN;
    }
    pgx_metric_conn(c->dbtag, "connect");
    pgx_metric_gauge_conns(1);
    PGLOG(PGL_INFO, "pg", "connected %s schema=%s server=%d in %llu ms", c->dbtag, c->schema, PQserverVersion(c->pg),
          (unsigned long long)((pgplex_now_us() - t0) / 1000));
    pgx_pc_forget(c, 0);   /* prepared statements died with the old session */
    return SQLITE_OK;
}

/* Makes sure there is a usable connection. Outside a transaction a broken one is replaced. */
int pgx_ensure_pg(pgx_conn *c)
{
    if (c->pg && PQstatus(c->pg) == CONNECTION_OK) return SQLITE_OK;
    if (c->in_txn) {
        pgx_set_error(c, SQLITE_IOERR, "pgplex: connection to PostgreSQL lost inside a transaction");
        return SQLITE_IOERR;
    }
    if (c->pg) {
        PGLOG(PGL_WARN, "pg", "connection of %s lost, reconnecting", c->dbtag);
        pgx_metric_conn(c->dbtag, "reconnect");
        pgx_metric_gauge_conns(-1);
        PQfinish(c->pg);
        c->pg = NULL;
    }
    return connect_pg(c);
}

int pgx_exec_simple(pgx_conn *c, const char *sql, const char *what)
{
    int rc = pgx_ensure_pg(c);
    if (rc) return rc;
    PGresult *r = PQexec(c->pg, sql);
    ExecStatusType st = PQresultStatus(r);
    rc = (st == PGRES_COMMAND_OK || st == PGRES_TUPLES_OK) ? SQLITE_OK : pgx_error_from_pg(c, r, what);
    PQclear(r);
    return rc;
}

/* ---- bootstrap: runtime library and data schema ---- */

static int install_runtime(pgx_conn *c)
{
    if (!pgplex_sql_pgplex_runtime) {
        pgx_set_error(c, SQLITE_CANTOPEN, "pgplex: built without the runtime library");
        return SQLITE_CANTOPEN;
    }
    char hash[32];
    snprintf(hash, sizeof hash, "%016llx", (unsigned long long)fnv1a(pgplex_sql_pgplex_runtime));
    const char *p[1] = {hash};
    PGresult *r = PQexecParams(c->pg,
        "SELECT 1 FROM pg_namespace n JOIN pg_class t ON t.relnamespace = n.oid "
        "WHERE n.nspname = 'pgplex' AND t.relname = 'meta' AND t.relkind = 'r'", 0, NULL, NULL, NULL, NULL, 0);
    int have_meta = PQresultStatus(r) == PGRES_TUPLES_OK && PQntuples(r) == 1;
    PQclear(r);
    if (have_meta) {
        r = PQexecParams(c->pg, "SELECT 1 FROM pgplex.meta WHERE key = 'runtime_hash' AND value = $1", 1, NULL, p,
                         NULL, NULL, 0);
        int current = PQresultStatus(r) == PGRES_TUPLES_OK && PQntuples(r) == 1;
        PQclear(r);
        if (current) return SQLITE_OK;
    }
    /* Several processes start at once (PMS and scanners): one installs, the others wait. */
    int rc = pgx_exec_simple(c, "SELECT pg_advisory_lock(7067084712049386)", "runtime lock");
    if (rc) return rc;
    r = PQexecParams(c->pg, "SELECT 1 FROM pgplex.meta WHERE key = 'runtime_hash' AND value = $1", 1, NULL, p, NULL,
                     NULL, 0);
    int current = PQresultStatus(r) == PGRES_TUPLES_OK && PQntuples(r) == 1;
    PQclear(r);
    if (!current) {
        PGLOG(PGL_INFO, "pg", "installing runtime library %s", hash);
        jbuf b;
        jb_init(&b);
        jb_puts(&b, "BEGIN;\n");
        jb_puts(&b, pgplex_sql_pgplex_runtime);
        jb_puts(&b, "\n;INSERT INTO pgplex.meta(key, value) VALUES ('runtime_hash', '");
        jb_puts(&b, hash);
        jb_puts(&b, "') ON CONFLICT (key) DO UPDATE SET value = EXCLUDED.value;\nCOMMIT;");
        rc = pgx_exec_simple(c, b.p, "install runtime");
        jb_free(&b);
        if (rc) pgx_exec_simple(c, "ROLLBACK", "rollback runtime");
    }
    pgx_exec_simple(c, "SELECT pg_advisory_unlock(7067084712049386)", "runtime unlock");
    return rc;
}

/* SQLite source of a PG-backed table's rows: FTS4 tables are read from %_content (no tokenizer
 * needed), the rest directly. Yields the rowid first when the PG table keeps it apart. */
static char *shadow_select(const pgx_table *t, int *with_rowid)
{
    int fts = t->kind == PGX_TABLE_FTS4, ric = 0;
    for (int i = 0; i < t->ncols; i++) if (t->rowid_col && !strcasecmp(t->cols[i].name, t->rowid_col)) ric = 1;
    *with_rowid = t->rowid_col && !ric;
    jbuf b;
    jb_init(&b);
    jb_puts(&b, *with_rowid ? (fts ? "SELECT docid" : "SELECT rowid") : "SELECT NULL");
    for (int i = 0; i < t->ncols; i++) {
        char *q = fts ? sqlite3_mprintf(", \"c%d%w\"", i, t->cols[i].name) : sqlite3_mprintf(", \"%w\"", t->cols[i].name);
        if (!fts && !strcmp(t->cols[i].pg_type, "bigint")) {
            /* the template predates Plex's conversions: 't'/'f' booleans and local-time datetime text
             * become what Plex's own migrations make of them (strftime('%s', x, 'utc'))
             * shortcut: 'utc' is what Plex uses for created_at/updated_at; enough for the template rows */
            sqlite3_free(q);
            q = sqlite3_mprintf(", CASE WHEN typeof(\"%w\") <> 'text' THEN \"%w\" WHEN \"%w\" IN ('t', 'true') THEN 1 "
                                "WHEN \"%w\" IN ('f', 'false') THEN 0 ELSE coalesce(CAST(strftime('%%s', \"%w\", 'utc') AS INTEGER), \"%w\") END",
                                t->cols[i].name, t->cols[i].name, t->cols[i].name, t->cols[i].name, t->cols[i].name, t->cols[i].name);
        }
        jb_puts(&b, q);
        sqlite3_free(q);
    }
    char *q = sqlite3_mprintf(fts ? " FROM \"%w_content\"" : " FROM \"%w\"", t->name);
    jb_puts(&b, q);
    sqlite3_free(q);
    return jb_take(&b);
}

static int64_t shadow_count(pgx_conn *c, const pgx_table *t)
{
    char *q = sqlite3_mprintf(t->kind == PGX_TABLE_FTS4 ? "SELECT count(*) FROM \"%w_content\"" : "SELECT count(*) FROM \"%w\"",
                              t->name);
    sqlite3_stmt *st = NULL;
    int64_t n = 0;
    if (pgplex_real_sqlite3_prepare_v2(c->shadow, q, -1, &st, NULL) == SQLITE_OK && pgplex_real_sqlite3_step(st) == SQLITE_ROW)
        n = pgplex_real_sqlite3_column_int64(st, 0);
    pgplex_real_sqlite3_finalize(st);
    sqlite3_free(q);
    return n;
}

/* Rows in the shadow's PG-backed tables; *big names a table when the total is past `limit` */
static int64_t shadow_rows(pgx_conn *c, int64_t limit, const char **big)
{
    int64_t total = 0;
    for (int i = 0; i < pgx_schema_ntables(c->schema_model); i++) {
        const pgx_table *t = pgx_schema_table_at(c->schema_model, i);
        if (t->kind == PGX_TABLE_LOCAL) continue;
        int64_t n = shadow_count(c, t);
        total += n;
        if (n && total > limit && !*big) *big = t->name;
    }
    return total;
}

/* Copies the shadow's rows into the new PG tables (inside the bootstrap transaction). Used for the
 * small database Plex copies from its template when it starts without one. */
static int import_shadow_rows(pgx_conn *c)
{
    char *sid = PQescapeIdentifier(c->pg, c->schema, strlen(c->schema));
    int rc = SQLITE_OK;
    int64_t total = 0;
    for (int i = 0; i < pgx_schema_ntables(c->schema_model) && rc == SQLITE_OK; i++) {
        const pgx_table *t = pgx_schema_table_at(c->schema_model, i);
        if (t->kind == PGX_TABLE_LOCAL || !shadow_count(c, t)) continue;
        int with_rowid;
        char *sel = shadow_select(t, &with_rowid);
        sqlite3_stmt *st = NULL;
        if (pgplex_real_sqlite3_prepare_v2(c->shadow, sel, -1, &st, NULL) != SQLITE_OK) {
            pgx_set_error(c, SQLITE_CANTOPEN, "pgplex: cannot read %s from the database file: %s", t->name,
                          pgplex_real_sqlite3_errmsg(c->shadow));
            rc = SQLITE_CANTOPEN;
            free(sel);
            break;
        }
        free(sel);
        char *tid = PQescapeIdentifier(c->pg, t->name, strlen(t->name));
        jbuf q;
        jb_init(&q);
        jb_printf(&q, "INSERT INTO %s.%s (", sid, tid);
        int np = 0;
        if (with_rowid) {
            char *id = PQescapeIdentifier(c->pg, t->rowid_col, strlen(t->rowid_col));
            jb_puts(&q, id);
            PQfreemem(id);
            np++;
        }
        for (int k = 0; k < t->ncols; k++) {
            char *id = PQescapeIdentifier(c->pg, t->cols[k].name, strlen(t->cols[k].name));
            jb_printf(&q, "%s%s", np++ ? ", " : "", id);
            PQfreemem(id);
        }
        jb_puts(&q, ") VALUES (");
        for (int k = 1; k <= np; k++) jb_printf(&q, "%s$%d", k > 1 ? ", " : "", k);
        jb_puts(&q, ")");
        const char **vals = calloc((size_t)np, sizeof *vals);
        int *lens = calloc((size_t)np, sizeof *lens), *fmts = calloc((size_t)np, sizeof *fmts);
        while (rc == SQLITE_OK && vals && lens && fmts && pgplex_real_sqlite3_step(st) == SQLITE_ROW) {
            for (int k = 0; k < np; k++) {
                int col = with_rowid ? k : k + 1, ci = with_rowid ? k - 1 : k;   /* ci < 0: the rowid */
                int ty = pgplex_real_sqlite3_column_type(st, col);
                int blob = ty == SQLITE_BLOB || (ty != SQLITE_NULL && ci >= 0 && !strcmp(t->cols[ci].pg_type, "bytea"));
                vals[k] = ty == SQLITE_NULL ? NULL
                        : blob ? pgplex_real_sqlite3_column_blob(st, col) : (const char *)pgplex_real_sqlite3_column_text(st, col);
                lens[k] = pgplex_real_sqlite3_column_bytes(st, col);
                fmts[k] = blob;
                if (blob && !vals[k]) vals[k] = "";
            }
            PGresult *r = PQexecParams(c->pg, q.p, np, NULL, vals, lens, fmts, 0);
            if (PQresultStatus(r) != PGRES_COMMAND_OK) rc = pgx_error_from_pg(c, r, "import template row");
            PQclear(r);
            total++;
        }
        if (!vals || !lens || !fmts) rc = SQLITE_NOMEM;
        free(vals); free(lens); free(fmts);
        pgplex_real_sqlite3_finalize(st);
        if (rc == SQLITE_OK && t->rowid_col) {   /* identity sequences continue after the imported ids */
            char *cid = PQescapeIdentifier(c->pg, t->rowid_col, strlen(t->rowid_col));
            jb_reset(&q);
            jb_printf(&q, "SELECT setval(pg_get_serial_sequence('%s.%s', '%s'), max(%s)) FROM %s.%s HAVING max(%s) IS NOT NULL",
                      sid, tid, t->rowid_col, cid, sid, tid, cid);
            PQfreemem(cid);
            /* identifiers inside the string literal: names from Plex's schema never hold a quote */
            if (!strchr(c->schema, '\'') && !strchr(t->name, '\'') && !strchr(t->rowid_col, '\''))
                rc = pgx_exec_simple(c, q.p, "import sequence");
        }
        jb_free(&q);
        PQfreemem(tid);
    }
    PQfreemem(sid);
    if (rc == SQLITE_OK) PGLOG(PGL_INFO, "pg", "imported %lld rows of the new %s database into PostgreSQL", (long long)total, c->dbtag);
    return rc;
}

/* Creates the PG objects for every object in the shadow; runs inside the bootstrap transaction. */
static int create_pg_schema_from_shadow(pgx_conn *c)
{
    static const char *order[] = {"table", "index", "view", "trigger"};
    jbuf all;
    jb_init(&all);
    int rc = SQLITE_OK;
    for (int o = 0; o < 4 && rc == SQLITE_OK; o++) {
        sqlite3_stmt *st = NULL;
        pgplex_real_sqlite3_prepare_v2(c->shadow,
            "SELECT sql FROM sqlite_master WHERE type = ?1 AND sql IS NOT NULL ORDER BY rowid", -1, &st, NULL);
        pgplex_real_sqlite3_bind_text(st, 1, order[o], -1, SQLITE_STATIC);
        while (rc == SQLITE_OK && pgplex_real_sqlite3_step(st) == SQLITE_ROW) {
            const char *sql = (const char *)pgplex_real_sqlite3_column_text(st, 0);
            pgx_translation tr;
            char *err = NULL;
            pgx_translate_opts opts = {.emit_schema_objects = 1};
            if (pgx_translate(c->schema_model, sql, -1, &opts, &tr, NULL, &err) != 0) {
                pgx_set_error(c, SQLITE_CANTOPEN, "pgplex: cannot translate schema object: %s: %s", err ? err : "?", sql);
                free(err);
                rc = SQLITE_CANTOPEN;
                break;
            }
            if (tr.pg_sql && tr.route != PGX_ROUTE_LOCAL) {
                jb_puts(&all, tr.pg_sql);
                jb_puts(&all, ";\n");
            }
            pgx_translation_free(&tr);
        }
        pgplex_real_sqlite3_finalize(st);
    }
    if (rc == SQLITE_OK && all.len) rc = pgx_exec_simple(c, all.p, "create schema from shadow");
    jb_free(&all);
    return rc;
}

/* A file with more rows than this goes through pgplex-migrate (integrity checks, hashes, backup) */
#define IMPORT_MAX_ROWS 10000

static int bootstrap_schema(pgx_conn *c)
{
    for (int locked = 0;; locked = 1) {
        const char *p[1] = {c->schema};
        PGresult *r = PQexecParams(c->pg,
            "SELECT count(*) FILTER (WHERE table_name = 'pgplex_schema_objects'), count(*) "
            "FROM information_schema.tables WHERE table_schema = $1", 1, NULL, p, NULL, NULL, 0);
        if (PQresultStatus(r) != PGRES_TUPLES_OK) {
            int rc = pgx_error_from_pg(c, r, "inspect schema");
            PQclear(r);
            if (locked) pgx_exec_simple(c, "ROLLBACK", "rollback");
            return rc;
        }
        long marker = atol(PQgetvalue(r, 0, 0)), ntables = atol(PQgetvalue(r, 0, 1));
        PQclear(r);
        if (!marker && ntables) {
            pgx_set_error(c, SQLITE_CANTOPEN,
                          "pgplex: PostgreSQL schema \"%s\" holds %ld tables that pgplex did not create (plex-postgresql?). "
                          "Migrate them with pgplex-migrate plexpg-to-pgplex or choose another PGPLEX_PG_%sSCHEMA",
                          c->schema, ntables, c->which == PGX_DB_BLOBS ? "BLOBS_" : "");
            PGLOG(PGL_ERROR, "pg", "%s", c->errmsg);
            if (locked) pgx_exec_simple(c, "ROLLBACK", "rollback");
            return SQLITE_CANTOPEN;
        }
        if (marker) return locked ? pgx_exec_simple(c, "COMMIT", "commit") : SQLITE_OK;
        if (locked) break;
        /* Plex Media Server and the scanner may both get here: one creates, the other waits and sees it */
        char lk[96];
        snprintf(lk, sizeof lk, "BEGIN; SELECT pg_advisory_xact_lock(%lld)", (long long)c->lock_key);
        int rc = pgx_exec_simple(c, lk, "bootstrap lock");
        if (rc) return rc;
    }

    /* Fresh PG schema. The shadow may be new (Plex creates everything through us) or a copy of
     * Plex's small template (Plex copies one when it starts without a database): those rows are
     * imported. A real library goes through pgplex-migrate, never silently shadowed. */
    const char *big = NULL;
    int64_t rows = shadow_rows(c, IMPORT_MAX_ROWS, &big);
    if (big) {
        pgx_set_error(c, SQLITE_CANTOPEN,
                      "pgplex: %s contains data (%lld rows, table %s) but PostgreSQL schema \"%s\" is empty. "
                      "Run pgplex-migrate sqlite-to-pgplex first.", c->which == PGX_DB_BLOBS ? BLOBS_FILE : LIB_FILE,
                      (long long)rows, big, c->schema);
        PGLOG(PGL_ERROR, "pg", "%s", c->errmsg);
        pgx_exec_simple(c, "ROLLBACK", "rollback");
        return SQLITE_CANTOPEN;
    }
    jbuf b;
    jb_init(&b);
    char *ident = PQescapeIdentifier(c->pg, c->schema, strlen(c->schema));
    jb_printf(&b, "CREATE SCHEMA IF NOT EXISTS %s; CREATE TABLE IF NOT EXISTS %s.pgplex_schema_objects ("
                  "type text NOT NULL, name text PRIMARY KEY, tbl_name text, sql text)", ident, ident);
    PQfreemem(ident);
    int rc = pgx_exec_simple(c, b.p, "create schema");
    jb_free(&b);
    if (!rc && pgx_schema_ntables(c->schema_model) > 0) rc = create_pg_schema_from_shadow(c);
    if (!rc && rows) rc = import_shadow_rows(c);
    if (!rc) rc = pgx_exec_simple(c, "COMMIT", "commit");
    if (rc) {
        pgx_exec_simple(c, "ROLLBACK", "rollback");
        return rc == SQLITE_NOMEM ? rc : SQLITE_CANTOPEN;
    }
    PGLOG(PGL_INFO, "pg", "created PostgreSQL schema %s for %s", c->schema, c->dbtag);
    return SQLITE_OK;
}

/* ---- schema model ---- */

static int read_schema_version(pgx_conn *c)
{
    if (!c->schema_version_stmt &&
        pgplex_real_sqlite3_prepare_v2(c->shadow, "PRAGMA schema_version", -1, &c->schema_version_stmt, NULL))
        return -1;
    int v = -1;
    if (pgplex_real_sqlite3_step(c->schema_version_stmt) == SQLITE_ROW) v = pgplex_real_sqlite3_column_int(c->schema_version_stmt, 0);
    pgplex_real_sqlite3_reset(c->schema_version_stmt);
    return v;
}

/* Rebuilds the translator's schema model when the shadow schema changed (DDL by any connection). */
int pgx_schema_refresh(pgx_conn *c)
{
    int v = read_schema_version(c);
    if (c->schema_model && v == c->schema_version) return SQLITE_OK;
    pgx_schema *s = pgx_schema_new();
    if (!s) return SQLITE_NOMEM;
    sqlite3_stmt *st = NULL;
    int rc = pgplex_real_sqlite3_prepare_v2(c->shadow, "SELECT type, name, tbl_name, sql FROM sqlite_master", -1, &st,
                                            NULL);
    char *err = NULL;
    while (rc == SQLITE_OK && pgplex_real_sqlite3_step(st) == SQLITE_ROW) {
        if (pgx_schema_add(s, (const char *)pgplex_real_sqlite3_column_text(st, 0), (const char *)pgplex_real_sqlite3_column_text(st, 1),
                           (const char *)pgplex_real_sqlite3_column_text(st, 2), (const char *)pgplex_real_sqlite3_column_text(st, 3), &err)) {
            PGLOG(PGL_WARN, "schema", "schema object %s not understood: %s", pgplex_real_sqlite3_column_text(st, 1), err ? err : "?");
            free(err);
            err = NULL;
        }
    }
    pgplex_real_sqlite3_finalize(st);
    if (pgx_schema_finish(s, &err)) {
        PGLOG(PGL_WARN, "schema", "schema model incomplete: %s", err ? err : "?");
        free(err);
    }
    if (c->schema_model) pgx_schema_free(c->schema_model);
    c->schema_model = s;
    c->schema_version = v;
    return SQLITE_OK;
}

/* ---- attach / detach ---- */

static void conn_free(void *p)
{
    pgx_conn *c = p;
    if (!c) return;
    if (c->pg) {
        PQfinish(c->pg);
        pgx_metric_conn(c->dbtag, "close");
        pgx_metric_gauge_conns(-1);
        if (c->in_txn) pgx_metric_gauge_txns(-1);
    }
    if (c->schema_version_stmt) pgplex_real_sqlite3_finalize(c->schema_version_stmt);
    if (c->schema_model) pgx_schema_free(c->schema_model);
    for (int i = 0; i < 256; i++) {
        pcache_ent *e = c->pc_buckets[i];
        while (e) { pcache_ent *nx = e->next; free(e->key); free(e); e = nx; }
    }
    pthread_mutex_destroy(&c->mu);
    free(c->schema);
    free(c->errmsg);
    free(c);
}

static void fn_last_rowid(sqlite3_context *x, int n, sqlite3_value **v) { sqlite3_result_int64(x, ((pgx_conn *)sqlite3_user_data(x))->last_rowid); }
static void fn_changes(sqlite3_context *x, int n, sqlite3_value **v) { sqlite3_result_int64(x, ((pgx_conn *)sqlite3_user_data(x))->changes); }
static void fn_total_changes(sqlite3_context *x, int n, sqlite3_value **v) { sqlite3_result_int64(x, ((pgx_conn *)sqlite3_user_data(x))->total_changes); }

int pgx_conn_attach(sqlite3 *shadow, int which, char **err)
{
    const pgplex_config *cfg = pgplex_cfg();
    pgx_conn *c = calloc(1, sizeof *c);
    if (!c) return SQLITE_NOMEM;
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&c->mu, &ma);
    pthread_mutexattr_destroy(&ma);
    pgx_metrics_start();
    c->shadow = shadow;
    c->which = which;
    c->dbtag = which == PGX_DB_BLOBS ? "blobs" : "library";
    c->schema = strdup(which == PGX_DB_BLOBS ? cfg->pg_blobs_schema : cfg->pg_schema);
    char key[300];
    snprintf(key, sizeof key, "pgplex-writer:%s", c->schema);
    c->lock_key = (int64_t)(fnv1a(key) & 0x7fffffffffffffffULL);
    c->schema_version = -1;

    /* The shadow never uses WAL: it is tiny, rarely written, and /config is often on NFS. */
    pgplex_real_sqlite3_exec(shadow, "PRAGMA journal_mode=DELETE", NULL, NULL, NULL);

    int rc = connect_pg(c);
    if (!rc) rc = install_runtime(c);
    if (!rc) rc = pgx_schema_refresh(c);
    if (!rc) rc = bootstrap_schema(c);
    if (rc) {
        if (err) *err = strdup(c->errmsg ? c->errmsg : "pgplex: open failed");
        conn_free(c);
        return rc == SQLITE_NOMEM ? rc : SQLITE_CANTOPEN;
    }
    sqlite3_set_clientdata(shadow, CLIENTDATA_KEY, c, conn_free);
    /* `SELECT last_insert_rowid()` and friends have no table, so they run on the shadow: answer
     * them from the PostgreSQL side (application functions take precedence over built-ins) */
    pgplex_real_sqlite3_create_function_v2(shadow, "last_insert_rowid", 0, SQLITE_UTF8, c, fn_last_rowid, NULL, NULL, NULL);
    pgplex_real_sqlite3_create_function_v2(shadow, "changes", 0, SQLITE_UTF8, c, fn_changes, NULL, NULL, NULL);
    pgplex_real_sqlite3_create_function_v2(shadow, "total_changes", 0, SQLITE_UTF8, c, fn_total_changes, NULL, NULL, NULL);
    return SQLITE_OK;
}

pgx_conn *pgx_conn_of(sqlite3 *db)
{
    return db ? sqlite3_get_clientdata(db, CLIENTDATA_KEY) : NULL;
}

void pgx_conn_detach(sqlite3 *db)
{
    pgx_conn *c = pgx_conn_of(db);
    if (!c) return;
    if (c->in_txn) {
        PGLOG(PGL_WARN, "pg", "%s closed with an open transaction, rolling back", c->dbtag);
        pgx_exec_simple(c, "ROLLBACK", "rollback on close");
    }
    sqlite3_set_clientdata(db, CLIENTDATA_KEY, NULL, NULL);   /* runs conn_free */
}

/* ---- simple accessors ---- */

int64_t pgx_conn_changes(pgx_conn *c) { return c->changes; }
int64_t pgx_conn_total_changes(pgx_conn *c) { return c->total_changes; }
int64_t pgx_conn_last_rowid(pgx_conn *c) { return c->last_rowid; }
void pgx_conn_set_last_rowid(pgx_conn *c, int64_t v) { c->last_rowid = v; }
int pgx_conn_in_txn(pgx_conn *c) { return c->in_txn; }
void pgx_conn_set_extended(pgx_conn *c, int on) { c->extended = on; }
int pgx_conn_mask(pgx_conn *c, int rc) { return c->extended ? rc : rc & 0xff; }
void pgx_conn_busy_timeout(pgx_conn *c, int ms) { c->busy_ms = ms; c->busy_cb = NULL; }
void pgx_conn_busy_handler(pgx_conn *c, int (*h)(void *, int), void *arg) { c->busy_cb = h; c->busy_arg = arg; c->busy_ms = 0; }

void pgx_conn_interrupt(pgx_conn *c)
{
    /* PQcancel is safe from another thread; the connection itself is not touched. */
    PGconn *pg = c->pg;
    if (!pg) return;
    PGcancel *cn = PQgetCancel(pg);
    if (!cn) return;
    char buf[256];
    PQcancel(cn, buf, sizeof buf);
    PQfreeCancel(cn);
}

/* ---- transactions and the writer lock ---- */

/* SQLite allows one writer at a time; pgplex keeps that rule across processes with an advisory
 * lock held until the end of the transaction. */
int pgx_take_writer_lock(pgx_conn *c)
{
    if (c->have_lock) return SQLITE_OK;
    char q[160];
    uint64_t t0 = pgplex_now_us();
    int rc;
    if (c->busy_cb) {
        for (int n = 0;; n++) {
            snprintf(q, sizeof q, "SELECT pg_try_advisory_xact_lock(%lld)", (long long)c->lock_key);
            PGresult *r = PQexec(c->pg, q);
            if (PQresultStatus(r) != PGRES_TUPLES_OK) { rc = pgx_error_from_pg(c, r, "writer lock"); PQclear(r); return rc; }
            int got = PQgetvalue(r, 0, 0)[0] == 't';
            PQclear(r);
            if (got) break;
            if (!c->busy_cb(c->busy_arg, n)) {
                pgx_set_error(c, SQLITE_BUSY, "database is locked");
                pgx_metric_lock_wait(c->dbtag, pgplex_now_us() - t0, 1);
                return SQLITE_BUSY;
            }
        }
    } else {
        /* in a savepoint: a lock timeout must not abort the transaction (SQLITE_BUSY leaves a
         * SQLite transaction usable) */
        snprintf(q, sizeof q, "SAVEPOINT pgplex_l; SET LOCAL lock_timeout = %d; SELECT pg_advisory_xact_lock(%lld)",
                 c->busy_ms > 0 ? c->busy_ms : 1, (long long)c->lock_key);
        PGresult *r = PQexec(c->pg, q);
        if (PQresultStatus(r) != PGRES_TUPLES_OK) {
            rc = pgx_error_from_pg(c, r, "writer lock");
            PQclear(r);
            int keep = c->err;
            char *msg = c->errmsg ? strdup(c->errmsg) : NULL;
            if (pgx_exec_simple(c, "ROLLBACK TO SAVEPOINT pgplex_l; RELEASE SAVEPOINT pgplex_l", "lock savepoint") == SQLITE_OK)
                c->txn_failed = 0;
            c->err = keep;
            if (msg) { free(c->errmsg); c->errmsg = msg; }
            if (rc == SQLITE_BUSY) pgx_set_error(c, SQLITE_BUSY, "database is locked");
            pgx_metric_lock_wait(c->dbtag, pgplex_now_us() - t0, rc == SQLITE_BUSY);
            return rc;
        }
        PQclear(r);
        pgx_exec_simple(c, "RELEASE SAVEPOINT pgplex_l; SET LOCAL lock_timeout = 0", "lock_timeout");
    }
    uint64_t waited = pgplex_now_us() - t0;
    pgx_metric_lock_wait(c->dbtag, waited, 0);
    if (waited > 1000000 && pgplex_log_on(PGL_INFO))
        pgplex_logf(PGL_INFO, "pg", "%s waited %llu ms for the writer lock", c->dbtag, (unsigned long long)(waited / 1000));
    c->have_lock = 1;
    return SQLITE_OK;
}

int pgx_txn_begin(pgx_conn *c, int mode)
{
    int rc = pgx_ensure_pg(c);
    if (rc) return rc;
    if (c->in_txn) {
        pgx_set_error(c, SQLITE_ERROR, "cannot start a transaction within a transaction");
        return SQLITE_ERROR;
    }
    rc = pgx_exec_simple(c, "BEGIN", "begin");
    if (rc) return rc;
    c->in_txn = 1;
    pgx_metric_gauge_txns(1);
    c->have_lock = 0;
    c->txn_failed = 0;
    if (mode > 0) {
        rc = pgx_take_writer_lock(c);
        if (rc) {
            pgx_exec_simple(c, "ROLLBACK", "rollback after lock failure");
            c->in_txn = 0;
            c->txn_failed = 0;
            pgx_metric_gauge_txns(-1);
            c->have_lock = 0;
            pgx_set_error(c, rc, "%s", rc == SQLITE_BUSY ? "database is locked" : c->errmsg);
            return rc;
        }
    }
    return SQLITE_OK;
}

int pgx_txn_commit(pgx_conn *c)
{
    if (!c->in_txn) {
        pgx_set_error(c, SQLITE_ERROR, "cannot commit - no transaction is active");
        return SQLITE_ERROR;
    }
    int rc;
    if (c->txn_failed) {
        pgx_exec_simple(c, "ROLLBACK", "rollback failed txn");
        pgx_set_error(c, SQLITE_ERROR, "pgplex: transaction was aborted by an earlier PostgreSQL error and rolled back");
        rc = SQLITE_ERROR;
    } else {
        rc = pgx_exec_simple(c, "COMMIT", "commit");
        if (rc && c->pg && PQtransactionStatus(c->pg) != PQTRANS_IDLE) pgx_exec_simple(c, "ROLLBACK", "rollback after commit failure");
    }
    c->in_txn = c->have_lock = c->txn_failed = 0;
    c->savepoint_depth = 0;
    pgx_metric_gauge_txns(-1);
    return rc;
}

int pgx_txn_rollback(pgx_conn *c)
{
    if (!c->in_txn) {
        pgx_set_error(c, SQLITE_ERROR, "cannot rollback - no transaction is active");
        return SQLITE_ERROR;
    }
    int rc = pgx_exec_simple(c, "ROLLBACK", "rollback");
    c->in_txn = c->have_lock = c->txn_failed = 0;
    c->savepoint_depth = 0;
    pgx_metric_gauge_txns(-1);
    return rc;
}

/* ---- prepared statement cache ---- */

#define PC_MAX 512

static void lru_unlink(pgx_conn *c, pcache_ent *e)
{
    if (e->lru_prev) e->lru_prev->lru_next = e->lru_next; else c->lru_head = e->lru_next;
    if (e->lru_next) e->lru_next->lru_prev = e->lru_prev; else c->lru_tail = e->lru_prev;
    e->lru_prev = e->lru_next = NULL;
}

static void lru_push_front(pgx_conn *c, pcache_ent *e)
{
    e->lru_next = c->lru_head;
    e->lru_prev = NULL;
    if (c->lru_head) c->lru_head->lru_prev = e; else c->lru_tail = e;
    c->lru_head = e;
}

static void pc_evict(pgx_conn *c)
{
    pcache_ent *e = c->lru_tail;
    if (!e) return;
    lru_unlink(c, e);
    pcache_ent **pp = &c->pc_buckets[e->hash & 255];
    while (*pp && *pp != e) pp = &(*pp)->next;
    if (*pp) *pp = e->next;
    char q[64];
    snprintf(q, sizeof q, "DEALLOCATE %s", e->name);
    if (!c->txn_failed) pgx_exec_simple(c, q, "deallocate");
    free(e->key);
    free(e);
    c->pc_count--;
}

/* Drops every cached prepared statement (and the server's copies when `deallocate`) */
void pgx_pc_forget(pgx_conn *c, int deallocate)
{
    for (int i = 0; i < 256; i++) {
        pcache_ent *e = c->pc_buckets[i];
        while (e) { pcache_ent *nx = e->next; free(e->key); free(e); e = nx; }
        c->pc_buckets[i] = NULL;
    }
    c->lru_head = c->lru_tail = NULL;
    c->pc_count = 0;
    if (deallocate && c->pg) pgx_exec_simple(c, "DEALLOCATE ALL", "deallocate");
}

/* Name of a server-side prepared statement for pg_sql with the given parameter types,
 * preparing it if needed. Returns NULL and sets *rc on error. */
const char *pgx_prepared_name(pgx_conn *c, const char *pg_sql, int nparams, const Oid *types, int *rc)
{
    jbuf k;
    jb_init(&k);
    jb_puts(&k, pg_sql);
    jb_putc(&k, '\x01');
    for (int i = 0; i < nparams; i++) jb_printf(&k, "%u,", types ? types[i] : 0);
    uint64_t h = fnv1a(k.p);
    for (pcache_ent *e = c->pc_buckets[h & 255]; e; e = e->next) {
        if (e->hash == h && !strcmp(e->key, k.p)) {
            jb_free(&k);
            lru_unlink(c, e);
            lru_push_front(c, e);
            return e->name;
        }
    }
    while (c->pc_count >= PC_MAX) pc_evict(c);
    pcache_ent *e = calloc(1, sizeof *e);
    if (!e) { jb_free(&k); *rc = SQLITE_NOMEM; return NULL; }
    snprintf(e->name, sizeof e->name, "pgx%llu", (unsigned long long)++c->pc_seq);
    PGresult *r = PQprepare(c->pg, e->name, pg_sql, nparams, types);
    if (PQresultStatus(r) != PGRES_COMMAND_OK) {
        *rc = pgx_error_from_pg(c, r, "prepare");
        PQclear(r);
        free(e);
        jb_free(&k);
        return NULL;
    }
    PQclear(r);
    e->key = jb_take(&k);
    e->hash = h;
    e->next = c->pc_buckets[h & 255];
    c->pc_buckets[h & 255] = e;
    lru_push_front(c, e);
    c->pc_count++;
    return e->name;
}
