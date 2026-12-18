/* SPDX-License-Identifier: LGPL-3.0-only */
#include "migrate/migrate.h"
#include "common/config.h"
#include "common/jbuf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

extern const char pgplex_sql_pgplex_runtime[] __attribute__((weak));

PGconn *mig_pg_connect(const char *dsn)
{
    const pgplex_config *cfg = pgplex_cfg();
    const char *kw[8], *val[8];
    int n = 0;
    if (dsn && *dsn) { kw[n] = "dbname"; val[n++] = dsn; }
    else if (cfg->pg_dsn && *cfg->pg_dsn) { kw[n] = "dbname"; val[n++] = cfg->pg_dsn; }
    else {
        if (!cfg->pg_host) mig_die("no PostgreSQL configured: set PGPLEX_PG_HOST (and _PORT, _DATABASE, _USER, _PASSWORD) or --pg");
        kw[n] = "host"; val[n++] = cfg->pg_host;
        kw[n] = "port"; val[n++] = cfg->pg_port;
        kw[n] = "dbname"; val[n++] = cfg->pg_database;
        kw[n] = "user"; val[n++] = cfg->pg_user;
        if (cfg->pg_password) { kw[n] = "password"; val[n++] = cfg->pg_password; }
    }
    kw[n] = "application_name"; val[n++] = "pgplex-migrate";
    kw[n] = NULL; val[n] = NULL;
    PGconn *pg = PQconnectdbParams(kw, val, 1);
    if (!pg || PQstatus(pg) != CONNECTION_OK) mig_die("cannot connect to PostgreSQL: %s", pg ? PQerrorMessage(pg) : "oom");
    mig_pg_exec(pg, "SET TIME ZONE 'UTC'; SET extra_float_digits = 3; SET client_encoding = 'UTF8'; "
                    "SET standard_conforming_strings = on; SET bytea_output = 'hex'; SET synchronous_commit = off");
    return pg;
}

void mig_pg_exec(PGconn *pg, const char *sql)
{
    PGresult *r = PQexec(pg, sql);
    ExecStatusType st = PQresultStatus(r);
    if (st != PGRES_COMMAND_OK && st != PGRES_TUPLES_OK)
        mig_die("PostgreSQL: %s  in: %.800s", PQresultErrorMessage(r), sql);
    PQclear(r);
}

int mig_pg_schema_state(PGconn *pg, const char *schema)
{
    const char *p[1] = {schema};
    PGresult *r = PQexecParams(pg,
        "SELECT count(*) FILTER (WHERE table_name = 'pgplex_schema_objects'), count(*) "
        "FROM information_schema.tables WHERE table_schema = $1", 1, NULL, p, NULL, NULL, 0);
    if (PQresultStatus(r) != PGRES_TUPLES_OK) mig_die("inspect schema %s: %s", schema, PQresultErrorMessage(r));
    long marker = atol(PQgetvalue(r, 0, 0)), n = atol(PQgetvalue(r, 0, 1));
    PQclear(r);
    if (!n) return 0;
    return marker ? 1 : 2;
}

static uint64_t fnv1a(const char *s)
{
    uint64_t h = 1469598103934665603ULL;
    for (; *s; s++) { h ^= (unsigned char)*s; h *= 1099511628211ULL; }
    return h;
}

void mig_pg_install_runtime(PGconn *pg)
{
    if (!pgplex_sql_pgplex_runtime) mig_die("built without the runtime library");
    char hash[32];
    snprintf(hash, sizeof hash, "%016llx", (unsigned long long)fnv1a(pgplex_sql_pgplex_runtime));
    jbuf b;
    jb_init(&b);
    jb_puts(&b, "SELECT pg_advisory_lock(7067084712049386);\nBEGIN;\n");
    jb_puts(&b, pgplex_sql_pgplex_runtime);
    jb_printf(&b, "\n;INSERT INTO pgplex.meta(key, value) VALUES ('runtime_hash', '%s') "
                  "ON CONFLICT (key) DO UPDATE SET value = EXCLUDED.value;\nCOMMIT;\n"
                  "SELECT pg_advisory_unlock(7067084712049386);", hash);
    mig_pg_exec(pg, b.p);
    jb_free(&b);
}

void mig_pg_drop_schema(PGconn *pg, const char *schema)
{
    char *id = PQescapeIdentifier(pg, schema, strlen(schema));
    jbuf b;
    jb_init(&b);
    jb_printf(&b, "DROP SCHEMA IF EXISTS %s CASCADE", id);
    mig_pg_exec(pg, b.p);
    jb_free(&b);
    PQfreemem(id);
}

static void set_search_path(PGconn *pg, const char *schema)
{
    char *id = PQescapeIdentifier(pg, schema, strlen(schema));
    jbuf b;
    jb_init(&b);
    jb_printf(&b, "SET search_path TO %s, pgplex", id);
    mig_pg_exec(pg, b.p);
    jb_free(&b);
    PQfreemem(id);
}

void mig_pg_create(PGconn *pg, const char *schema, sqlite3 *src, const pgx_schema *s, int phase)
{
    char *id = PQescapeIdentifier(pg, schema, strlen(schema));
    jbuf b;
    jb_init(&b);
    if (phase == 1)
        jb_printf(&b, "CREATE SCHEMA IF NOT EXISTS %s; CREATE TABLE IF NOT EXISTS %s.pgplex_schema_objects ("
                      "type text NOT NULL, name text PRIMARY KEY, tbl_name text, sql text);", id, id);
    PQfreemem(id);
    if (b.len) mig_pg_exec(pg, b.p);
    jb_reset(&b);
    set_search_path(pg, schema);

    /* phase 1: tables and views; phase 2, after the data is in: indexes and triggers (FTS tables
     * are copied like the others, so the triggers that maintain them must not fire during COPY) */
    const char *q = phase == 1
        ? "SELECT sql, type, name FROM sqlite_master WHERE sql IS NOT NULL AND type IN ('table','view') "
          "ORDER BY CASE type WHEN 'table' THEN 0 ELSE 1 END, rowid"
        : "SELECT sql, type, name FROM sqlite_master WHERE sql IS NOT NULL AND type IN ('index','trigger') "
          "ORDER BY CASE type WHEN 'index' THEN 0 ELSE 1 END, rowid";
    sqlite3_stmt *st = NULL;
    if (pgplex_real_sqlite3_prepare_v2(src, q, -1, &st, NULL)) mig_die("sqlite_master: %s", pgplex_real_sqlite3_errmsg(src));
    int n = 0;
    while (pgplex_real_sqlite3_step(st) == SQLITE_ROW) {
        const char *sql = (const char *)pgplex_real_sqlite3_column_text(st, 0);
        pgx_translation tr;
        char *err = NULL;
        pgx_translate_opts o = {.emit_schema_objects = 1};
        if (pgx_translate(s, sql, -1, &o, &tr, NULL, &err))
            mig_die("cannot translate %s %s: %s", pgplex_real_sqlite3_column_text(st, 1),
                    pgplex_real_sqlite3_column_text(st, 2), err ? err : "?");
        if (tr.pg_sql && tr.route != PGX_ROUTE_LOCAL) {
            jb_puts(&b, tr.pg_sql);
            jb_puts(&b, ";\n");
            n++;
        }
        pgx_translation_free(&tr);
    }
    pgplex_real_sqlite3_finalize(st);
    if (b.len) mig_pg_exec(pg, b.p);   /* the caller holds the transaction */
    mig_log("  %s: %d objects in schema %s", phase == 1 ? "tables and views" : "indexes and triggers", n, schema);
    jb_free(&b);
}

int64_t mig_pg_count(PGconn *pg, const char *schema, const char *table)
{
    char *sid = PQescapeIdentifier(pg, schema, strlen(schema));
    char *tid = PQescapeIdentifier(pg, table, strlen(table));
    jbuf b;
    jb_init(&b);
    jb_printf(&b, "SELECT count(*) FROM %s.%s", sid, tid);
    PQfreemem(sid);
    PQfreemem(tid);
    PGresult *r = PQexec(pg, b.p);
    jb_free(&b);
    int64_t n = PQresultStatus(r) == PGRES_TUPLES_OK ? atoll(PQgetvalue(r, 0, 0)) : -1;
    PQclear(r);
    return n;
}

/* Identity sequences continue after the highest id ever handed out (SQLite's sqlite_sequence
 * remembers deleted ids for AUTOINCREMENT tables). */
void mig_pg_reset_sequences(PGconn *pg, const char *schema, const pgx_schema *s, sqlite3 *src)
{
    char *sid = PQescapeIdentifier(pg, schema, strlen(schema));
    for (int i = 0; i < pgx_schema_ntables(s); i++) {
        const pgx_table *t = pgx_schema_table_at(s, i);
        if (t->kind != PGX_TABLE_ORDINARY || !t->rowid_col) continue;
        int64_t seq = 0;
        if (src) {
            sqlite3_stmt *st = NULL;
            if (pgplex_real_sqlite3_prepare_v2(src, "SELECT seq FROM sqlite_sequence WHERE name = ?1", -1, &st, NULL) == SQLITE_OK) {
                pgplex_real_sqlite3_bind_text(st, 1, t->name, -1, SQLITE_STATIC);
                if (pgplex_real_sqlite3_step(st) == SQLITE_ROW) seq = pgplex_real_sqlite3_column_int64(st, 0);
            }
            pgplex_real_sqlite3_finalize(st);
        }
        char *tid = PQescapeIdentifier(pg, t->name, strlen(t->name));
        char *cid = PQescapeIdentifier(pg, t->rowid_col, strlen(t->rowid_col));
        jbuf b;
        jb_init(&b);
        jb_printf(&b, "SELECT setval(seq, GREATEST(COALESCE((SELECT max(%s) FROM %s.%s), 0), %lld, 1), "
                      "GREATEST(COALESCE((SELECT max(%s) FROM %s.%s), 0), %lld) > 0) "
                      "FROM pg_get_serial_sequence('%s.%s', '%s') AS seq WHERE seq IS NOT NULL",
                  cid, sid, tid, (long long)seq, cid, sid, tid, (long long)seq, sid, tid, t->rowid_col);
        PGresult *r = PQexec(pg, b.p);
        if (PQresultStatus(r) != PGRES_TUPLES_OK) mig_die("sequence of %s: %s", t->name, PQresultErrorMessage(r));
        PQclear(r);
        jb_free(&b);
        PQfreemem(tid);
        PQfreemem(cid);
    }
    PQfreemem(sid);
}
