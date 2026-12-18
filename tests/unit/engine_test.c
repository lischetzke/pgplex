/* Engine against a real PostgreSQL: routed handles through the public sqlite3 API, as Plex uses it.
 * Needs PGPLEX_TEST_PG (tools/test-pg.sh); skips without it.
 * SPDX-License-Identifier: LGPL-3.0-only */
#include "test.h"
#include "sqlite3.h"
#include <libpq-fe.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

static char dir[64], lib[128], blobs[128], schema[64], bschema[64];

static void pg_admin(const char *sql)
{
    PGconn *c = PQconnectdb(test_pg());
    PGresult *r = PQexec(c, sql);
    if (PQresultStatus(r) != PGRES_COMMAND_OK && PQresultStatus(r) != PGRES_TUPLES_OK)
        fprintf(stderr, "admin: %s", PQresultErrorMessage(r));
    PQclear(r);
    PQfinish(c);
}

static long pg_count(const char *sql)
{
    PGconn *c = PQconnectdb(test_pg());
    PGresult *r = PQexec(c, sql);
    long n = PQresultStatus(r) == PGRES_TUPLES_OK && PQntuples(r) ? atol(PQgetvalue(r, 0, 0)) : -1;
    if (n < 0) fprintf(stderr, "count: %s", PQresultErrorMessage(r));
    PQclear(r);
    PQfinish(c);
    return n;
}

static int exec(sqlite3 *db, const char *sql)
{
    char *err = NULL;
    int rc = sqlite3_exec(db, sql, NULL, NULL, &err);
    if (rc) fprintf(stderr, "exec rc=%d: %s\n  in: %s\n", rc, err ? err : "?", sql);
    sqlite3_free(err);
    return rc;
}

static int64_t one_int(sqlite3 *db, const char *sql)
{
    sqlite3_stmt *st = NULL;
    int64_t v = -1;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
    else fprintf(stderr, "one_int: %s\n  in: %s\n", sqlite3_errmsg(db), sql);
    sqlite3_finalize(st);
    return v;
}

static void test_ddl_and_rows(sqlite3 *db)
{
    CHECK(exec(db, "CREATE TABLE \"metadata_items\" (\"id\" INTEGER PRIMARY KEY AUTOINCREMENT NOT NULL, \"title\" varchar(255), "
                   "\"title_sort\" varchar(255) COLLATE NOCASE, \"rating\" float, \"added_at\" dt_integer(8), "
                   "\"extra_data\" varchar(255), \"guid\" varchar(255) NOT NULL DEFAULT '')") == SQLITE_OK);
    CHECK(exec(db, "CREATE UNIQUE INDEX \"index_metadata_items_on_guid\" ON \"metadata_items\" (\"guid\")") == SQLITE_OK);
    CHECK(exec(db, "CREATE TABLE \"schema_migrations\" (\"version\" varchar(255) NOT NULL)") == SQLITE_OK);
    char q[256];
    snprintf(q, sizeof q, "SELECT count(*) FROM information_schema.tables WHERE table_schema = '%s'", schema);
    CHECK(pg_count(q) >= 2);

    sqlite3_stmt *st = NULL;
    CHECK(sqlite3_prepare_v2(db, "INSERT INTO metadata_items (title, title_sort, rating, added_at, guid) VALUES (?, ?, ?, ?, ?)", -1,
                             &st, NULL) == SQLITE_OK);
    const char *titles[] = {"The Assassin Eats Bread", "the assassin plays", "Äpfel"};
    for (int i = 0; i < 3; i++) {
        char guid[32];
        snprintf(guid, sizeof guid, "plex://episode/%d", i);
        sqlite3_bind_text(st, 1, titles[i], -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, titles[i], -1, SQLITE_STATIC);
        sqlite3_bind_double(st, 3, 7.5 + i);
        sqlite3_bind_int64(st, 4, 1797600000 + i);
        sqlite3_bind_text(st, 5, guid, -1, SQLITE_TRANSIENT);
        CHECK(sqlite3_step(st) == SQLITE_DONE);
        CHECK(sqlite3_changes(db) == 1);
        CHECK(sqlite3_last_insert_rowid(db) == i + 1);
        sqlite3_reset(st);
    }
    sqlite3_finalize(st);
    CHECK(one_int(db, "SELECT count(*) FROM metadata_items") == 3);
    CHECK(one_int(db, "select last_insert_rowid()") == 3);   /* runs on the shadow, answered from PG */
    CHECK(one_int(db, "select changes()") == 1);
    snprintf(q, sizeof q, "SELECT count(*) FROM \"%s\".metadata_items", schema);
    CHECK(pg_count(q) == 3);

    /* types come back as SQLite would give them */
    CHECK(sqlite3_prepare_v2(db, "SELECT id, title, rating, added_at, extra_data FROM metadata_items WHERE title_sort = ? ORDER BY id",
                             -1, &st, NULL) == SQLITE_OK);
    sqlite3_bind_text(st, 1, "THE ASSASSIN PLAYS", -1, SQLITE_STATIC);   /* COLLATE NOCASE column */
    CHECK(sqlite3_step(st) == SQLITE_ROW);
    CHECK(sqlite3_column_count(st) == 5);
    CHECK(sqlite3_column_type(st, 0) == SQLITE_INTEGER && sqlite3_column_int(st, 0) == 2);
    CHECK(sqlite3_column_type(st, 1) == SQLITE_TEXT);
    CHECK_STR((const char *)sqlite3_column_text(st, 1), "the assassin plays");
    CHECK(sqlite3_column_type(st, 2) == SQLITE_FLOAT && sqlite3_column_double(st, 2) == 8.5);
    CHECK(sqlite3_column_type(st, 3) == SQLITE_INTEGER && sqlite3_column_int64(st, 3) == 1797600001);
    CHECK(sqlite3_column_type(st, 4) == SQLITE_NULL);
    CHECK(sqlite3_step(st) == SQLITE_DONE);
    sqlite3_finalize(st);

    /* upsert */
    CHECK(exec(db, "INSERT INTO metadata_items (guid, title) VALUES ('plex://episode/0', 'renamed') "
                   "ON CONFLICT(guid) DO UPDATE SET title = excluded.title") == SQLITE_OK);
    CHECK(one_int(db, "SELECT count(*) FROM metadata_items WHERE title = 'renamed'") == 1);
    CHECK(one_int(db, "SELECT count(*) FROM metadata_items") == 3);

    /* explicit ids (Plex's table rebuilds copy them) must not make the next automatic id collide */
    CHECK(exec(db, "INSERT INTO metadata_items (id, guid) VALUES (100, 'plex://explicit')") == SQLITE_OK);
    CHECK(exec(db, "INSERT INTO metadata_items (guid) VALUES ('plex://after-explicit')") == SQLITE_OK);
    CHECK(sqlite3_last_insert_rowid(db) == 101);
    CHECK(exec(db, "DELETE FROM metadata_items WHERE id >= 100") == SQLITE_OK);
    CHECK(sqlite3_changes(db) == 2);
}

static void test_transactions(sqlite3 *db)
{
    CHECK(exec(db, "BEGIN") == SQLITE_OK);
    CHECK(sqlite3_get_autocommit(db) == 0);
    CHECK(exec(db, "INSERT INTO schema_migrations VALUES ('1')") == SQLITE_OK);
    CHECK(exec(db, "ROLLBACK") == SQLITE_OK);
    CHECK(sqlite3_get_autocommit(db) == 1);
    CHECK(one_int(db, "SELECT count(*) FROM schema_migrations") == 0);

    CHECK(exec(db, "BEGIN IMMEDIATE; INSERT INTO schema_migrations VALUES ('2'); SAVEPOINT a; "
                   "INSERT INTO schema_migrations VALUES ('3'); ROLLBACK TO a; RELEASE a; COMMIT") == SQLITE_OK);
    CHECK(one_int(db, "SELECT count(*) FROM schema_migrations") == 1);

    /* a failing statement inside a transaction does not abort it (SQLite semantics) */
    CHECK(exec(db, "BEGIN") == SQLITE_OK);
    CHECK(sqlite3_exec(db, "INSERT INTO metadata_items (guid) VALUES (NULL)", NULL, NULL, NULL) == SQLITE_CONSTRAINT);
    CHECK(exec(db, "INSERT INTO schema_migrations VALUES ('4')") == SQLITE_OK);
    CHECK(exec(db, "COMMIT") == SQLITE_OK);
    CHECK(one_int(db, "SELECT count(*) FROM schema_migrations") == 2);

    /* a cached SELECT * survives a column added under it (Plex's migrations do this) */
    CHECK(exec(db, "CREATE TABLE stale_t (a integer); INSERT INTO stale_t VALUES (1)") == SQLITE_OK);
    for (int round = 0; round < 2; round++) {
        if (round) CHECK(exec(db, "ALTER TABLE stale_t ADD COLUMN b varchar(255)") == SQLITE_OK);
        sqlite3_stmt *st = NULL;
        CHECK(sqlite3_prepare_v2(db, "SELECT * FROM stale_t", -1, &st, NULL) == SQLITE_OK);
        CHECK(sqlite3_step(st) == SQLITE_ROW);
        CHECK(sqlite3_column_count(st) == 1 + round);
        sqlite3_finalize(st);
    }
}

static void test_errors(sqlite3 *db)
{
    int rc = sqlite3_exec(db, "INSERT INTO metadata_items (guid) VALUES ('plex://episode/1')", NULL, NULL, NULL);
    CHECK(rc == SQLITE_CONSTRAINT);
    CHECK(sqlite3_extended_errcode(db) == SQLITE_CONSTRAINT_UNIQUE);
    CHECK(strstr(sqlite3_errmsg(db), "UNIQUE constraint failed") != NULL);
    rc = sqlite3_exec(db, "INSERT INTO metadata_items (guid) VALUES (NULL)", NULL, NULL, NULL);
    CHECK(sqlite3_extended_errcode(db) == SQLITE_CONSTRAINT_NOTNULL);
    sqlite3_stmt *st = NULL;
    CHECK(sqlite3_prepare_v2(db, "SELECT nosuchcolumn FROM metadata_items", -1, &st, NULL) == SQLITE_ERROR);
    CHECK(st == NULL);
    CHECK(strstr(sqlite3_errmsg(db), "no such column") != NULL);
    CHECK(exec(db, "SELECT 1") == SQLITE_OK);   /* the handle recovers */
}

/* Plex copies a small template database when it starts without one: its rows are imported */
static void make_template(const char *path)
{
    sqlite3 *t = NULL;
    char tmp[200];
    snprintf(tmp, sizeof tmp, "%s/template.db", dir);
    CHECK(sqlite3_open(tmp, &t) == SQLITE_OK);
    CHECK(exec(t, "CREATE TABLE \"blobs\" (\"id\" INTEGER PRIMARY KEY AUTOINCREMENT NOT NULL, \"blob_type\" integer, "
                  "\"linked_id\" integer, \"blob\" blob, \"created_at\" datetime, \"seen\" boolean);"
                  "CREATE TABLE \"schema_migrations\" (\"version\" varchar(255) NOT NULL);"
                  "INSERT INTO schema_migrations VALUES ('20240101'), ('20240102');"
                  "INSERT INTO blobs (id, blob_type, blob, created_at, seen) VALUES (7, 3, x'00ff10', '1970-01-02 00:00:00', 't')") == SQLITE_OK);
    sqlite3_close(t);
    CHECK(rename(tmp, path) == 0);
}

static void test_blobs(sqlite3 *db)
{
    CHECK(one_int(db, "SELECT count(*) FROM schema_migrations") == 2);
    CHECK(one_int(db, "SELECT length(blob) FROM blobs WHERE id = 7") == 3);
    CHECK(one_int(db, "SELECT seen FROM blobs WHERE id = 7") == 1);
    CHECK(one_int(db, "SELECT created_at FROM blobs WHERE id = 7") == 86400);   /* TZ unset in the test: UTC */
    CHECK(exec(db, "DELETE FROM blobs") == SQLITE_OK);
    unsigned char data[3000];
    for (size_t i = 0; i < sizeof data; i++) data[i] = (unsigned char)(i * 7);   /* contains NUL bytes */
    sqlite3_stmt *st = NULL;
    CHECK(sqlite3_prepare_v2(db, "INSERT INTO blobs (blob_type, blob) VALUES (1, ?)", -1, &st, NULL) == SQLITE_OK);
    sqlite3_bind_blob(st, 1, data, sizeof data, SQLITE_STATIC);
    CHECK(sqlite3_step(st) == SQLITE_DONE);
    sqlite3_finalize(st);
    CHECK(sqlite3_last_insert_rowid(db) == 8);   /* the identity continues after the imported id */
    CHECK(sqlite3_prepare_v2(db, "SELECT blob, length(blob) FROM blobs WHERE id = 8", -1, &st, NULL) == SQLITE_OK);
    CHECK(sqlite3_step(st) == SQLITE_ROW);
    CHECK(sqlite3_column_type(st, 0) == SQLITE_BLOB);
    CHECK(sqlite3_column_bytes(st, 0) == (int)sizeof data);
    const void *p = sqlite3_column_blob(st, 0);
    CHECK(p && memcmp(p, data, sizeof data) == 0);
    CHECK(sqlite3_column_int(st, 1) == (int)sizeof data);
    sqlite3_finalize(st);
}

static double now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec * 1000.0 + tv.tv_usec / 1000.0;
}

static void test_writer_lock(sqlite3 *a)
{
    sqlite3 *b = NULL;
    CHECK(sqlite3_open_v2(lib, &b, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK);
    sqlite3_busy_timeout(b, 300);
    CHECK(exec(a, "BEGIN IMMEDIATE") == SQLITE_OK);
    double t0 = now_ms();
    int rc = sqlite3_exec(b, "INSERT INTO schema_migrations VALUES ('busy')", NULL, NULL, NULL);
    double waited = now_ms() - t0;
    CHECK(rc == SQLITE_BUSY);
    CHECK(waited >= 250 && waited < 5000);
    CHECK(one_int(b, "SELECT count(*) FROM schema_migrations") == 2);   /* readers are not blocked */
    CHECK(exec(a, "COMMIT") == SQLITE_OK);
    CHECK(exec(b, "INSERT INTO schema_migrations VALUES ('after')") == SQLITE_OK);
    sqlite3_close(b);
}

static void test_pragmas(sqlite3 *db)
{
    sqlite3_stmt *st = NULL;
    CHECK(sqlite3_prepare_v2(db, "PRAGMA integrity_check", -1, &st, NULL) == SQLITE_OK);
    CHECK(sqlite3_step(st) == SQLITE_ROW);
    CHECK_STR((const char *)sqlite3_column_text(st, 0), "ok");
    sqlite3_finalize(st);
    CHECK(sqlite3_prepare_v2(db, "PRAGMA journal_mode=WAL", -1, &st, NULL) == SQLITE_OK);
    CHECK(sqlite3_step(st) == SQLITE_ROW);
    CHECK_STR((const char *)sqlite3_column_text(st, 0), "wal");
    sqlite3_finalize(st);
}

int main(void)
{
    if (!test_pg()) {
        fprintf(stderr, "skipped: PGPLEX_TEST_PG not set\n");
        return 0;
    }
    snprintf(dir, sizeof dir, "/tmp/pgplex-engine-%d", (int)getpid());
    mkdir(dir, 0700);
    snprintf(lib, sizeof lib, "%s/com.plexapp.plugins.library.db", dir);
    snprintf(blobs, sizeof blobs, "%s/com.plexapp.plugins.library.blobs.db", dir);
    snprintf(schema, sizeof schema, "engine_lib_%d", (int)getpid());
    snprintf(bschema, sizeof bschema, "engine_blobs_%d", (int)getpid());
    char logf[128];
    snprintf(logf, sizeof logf, "%s/pgplex.log", dir);
    setenv("PGPLEX_PG_DSN", test_pg(), 1);
    setenv("PGPLEX_PG_SCHEMA", schema, 1);
    setenv("PGPLEX_PG_BLOBS_SCHEMA", bschema, 1);
    setenv("PGPLEX_LOG_FILE", logf, 1);
    setenv("PGPLEX_LOG_LEVEL", "debug", 1);

    sqlite3 *db = NULL;
    CHECK(sqlite3_open_v2(lib, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) == SQLITE_OK);
    if (!db || sqlite3_errcode(db)) {
        fprintf(stderr, "open: %s\n", db ? sqlite3_errmsg(db) : "?");
        TEST_DONE();
    }
    test_ddl_and_rows(db);
    test_transactions(db);
    test_errors(db);
    test_writer_lock(db);
    test_pragmas(db);
    sqlite3_close(db);

    /* reopen: schema from the shadow, rows from PostgreSQL */
    CHECK(sqlite3_open_v2(lib, &db, SQLITE_OPEN_READWRITE, NULL) == SQLITE_OK);
    CHECK(one_int(db, "SELECT count(*) FROM metadata_items") == 3);
    sqlite3_close(db);

    /* the shadow file itself holds no rows: open a copy under a name that is not routed */
    char copy[160], cmd[400];
    snprintf(copy, sizeof copy, "%s/copy.db", dir);
    snprintf(cmd, sizeof cmd, "cp '%s' '%s'", lib, copy);
    CHECK(system(cmd) == 0);
    CHECK(sqlite3_open_v2(copy, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK);
    CHECK(one_int(db, "SELECT count(*) FROM metadata_items") == 0);
    sqlite3_close(db);

    make_template(blobs);
    CHECK(sqlite3_open_v2(blobs, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) == SQLITE_OK);
    test_blobs(db);
    sqlite3_close(db);

    char q[200];
    snprintf(q, sizeof q, "DROP SCHEMA IF EXISTS \"%s\" CASCADE; DROP SCHEMA IF EXISTS \"%s\" CASCADE", schema, bschema);
    pg_admin(q);
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    if (!t_failed) CHECK(system(cmd) == 0);
    else fprintf(stderr, "log kept in %s\n", logf);
    TEST_DONE();
}
