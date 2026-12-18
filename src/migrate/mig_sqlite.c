/* SPDX-License-Identifier: LGPL-3.0-only */
#include "migrate/migrate.h"
#include "common/jbuf.h"

#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;
mig_opts g_opt;
static struct timespec t_start;

static double elapsed(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    if (!t_start.tv_sec) t_start = t;
    return (double)(t.tv_sec - t_start.tv_sec) + (double)(t.tv_nsec - t_start.tv_nsec) / 1e9;
}

void mig_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[%8.2fs] ", elapsed());
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

void mig_die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[%8.2fs] ERROR: ", elapsed());
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(2);
}

/* Plex's index on title_sort uses icu_root; register the same collation so SQLite can read and
 * check it. Index order is re-verified with Plex's own binary where it matters. */
static void register_collations(sqlite3 *db)
{
    char *err = NULL;
    if (pgplex_real_sqlite3_exec(db, "SELECT icu_load_collation('root', 'icu_root')", NULL, NULL, &err) != SQLITE_OK) {
        mig_log("warning: icu_root collation unavailable: %s", err ? err : "?");
        sqlite3_free(err);
    }
}

sqlite3 *mig_sqlite_open(const char *path, int readonly)
{
    sqlite3 *db = NULL;
    int flags = readonly ? SQLITE_OPEN_READONLY : (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    if (pgplex_real_sqlite3_open_v2(path, &db, flags, NULL) != SQLITE_OK)
        mig_die("cannot open %s: %s", path, db ? pgplex_real_sqlite3_errmsg(db) : "out of memory");
    pgplex_real_sqlite3_busy_timeout(db, 10000);
    register_collations(db);
    return db;
}

void mig_sqlite_exec(sqlite3 *db, const char *sql)
{
    char *err = NULL;
    if (pgplex_real_sqlite3_exec(db, sql, NULL, NULL, &err) != SQLITE_OK)
        mig_die("SQLite: %s\n  in: %.500s", err ? err : "?", sql);
}

int mig_sqlite_check(sqlite3 *db, int quick)
{
    sqlite3_stmt *st = NULL;
    int bad = 0;
    if (pgplex_real_sqlite3_prepare_v2(db, quick ? "PRAGMA quick_check" : "PRAGMA integrity_check", -1, &st, NULL))
        mig_die("integrity check: %s", pgplex_real_sqlite3_errmsg(db));
    while (pgplex_real_sqlite3_step(st) == SQLITE_ROW) {
        const char *v = (const char *)pgplex_real_sqlite3_column_text(st, 0);
        if (v && strcmp(v, "ok")) {
            if (bad++ < 20) mig_log("  integrity: %s", v);
        }
    }
    pgplex_real_sqlite3_finalize(st);
    return bad;
}

pgx_schema *mig_sqlite_schema(sqlite3 *db)
{
    pgx_schema *s = pgx_schema_new();
    sqlite3_stmt *st = NULL;
    if (!s || pgplex_real_sqlite3_prepare_v2(db, "SELECT type, name, tbl_name, sql FROM sqlite_master ORDER BY rowid", -1,
                                             &st, NULL))
        mig_die("reading sqlite_master: %s", pgplex_real_sqlite3_errmsg(db));
    while (pgplex_real_sqlite3_step(st) == SQLITE_ROW) {
        char *err = NULL;
        if (pgx_schema_add(s, (const char *)pgplex_real_sqlite3_column_text(st, 0),
                           (const char *)pgplex_real_sqlite3_column_text(st, 1),
                           (const char *)pgplex_real_sqlite3_column_text(st, 2),
                           (const char *)pgplex_real_sqlite3_column_text(st, 3), &err))
            mig_die("schema object %s not understood: %s", pgplex_real_sqlite3_column_text(st, 1), err ? err : "?");
    }
    pgplex_real_sqlite3_finalize(st);
    char *err = NULL;
    if (pgx_schema_finish(s, &err)) mig_die("schema: %s", err ? err : "?");
    return s;
}

int64_t mig_sqlite_count(sqlite3 *db, const char *table)
{
    char *q = sqlite3_mprintf("SELECT count(*) FROM \"%w\"", table);
    sqlite3_stmt *st = NULL;
    int64_t n = -1;
    if (pgplex_real_sqlite3_prepare_v2(db, q, -1, &st, NULL) == SQLITE_OK && pgplex_real_sqlite3_step(st) == SQLITE_ROW)
        n = pgplex_real_sqlite3_column_int64(st, 0);
    pgplex_real_sqlite3_finalize(st);
    sqlite3_free(q);
    return n;
}

static void backup_copy(const char *src, const char *dst)
{
    unlink(dst);
    sqlite3 *s = mig_sqlite_open(src, 1), *d = mig_sqlite_open(dst, 0);
    sqlite3_backup *b = pgplex_real_sqlite3_backup_init(d, "main", s, "main");
    if (!b) mig_die("backup %s -> %s: %s", src, dst, pgplex_real_sqlite3_errmsg(d));
    int rc;
    while ((rc = sqlite3_backup_step(b, 4096)) == SQLITE_OK || rc == SQLITE_BUSY || rc == SQLITE_LOCKED)
        if (rc != SQLITE_OK) usleep(100000);
    sqlite3_backup_finish(b);
    if (rc != SQLITE_DONE) mig_die("backup %s -> %s failed: %s", src, dst, sqlite3_errstr(rc));
    pgplex_real_sqlite3_close(s);
    pgplex_real_sqlite3_close(d);
}

/* Tables pgplex keeps in PG, plus the FTS4 shadow tables that SQLite manages for them. */
static int emptied_in_shadow(const pgx_schema *s, const char *name)
{
    const pgx_table *t = pgx_schema_table(s, name);
    if (t && t->kind != PGX_TABLE_LOCAL) return 1;
    static const char *sfx[] = {"_content", "_segments", "_segdir", "_docsize", "_stat"};
    for (int i = 0; i < pgx_schema_ntables(s); i++) {
        const pgx_table *f = pgx_schema_table_at(s, i);
        if (f->kind != PGX_TABLE_FTS4) continue;
        size_t fl = strlen(f->name);
        if (strncasecmp(name, f->name, fl)) continue;
        for (int k = 0; k < 5; k++)
            if (!strcasecmp(name + fl, sfx[k])) return 1;
    }
    return 0;
}

void mig_make_shadow(const char *src, const char *dst, const pgx_schema *s)
{
    mig_log("creating shadow %s", dst);
    backup_copy(src, dst);
    sqlite3 *db = mig_sqlite_open(dst, 0);
    mig_sqlite_exec(db, "PRAGMA journal_mode=DELETE");
    mig_sqlite_exec(db, "BEGIN");
    /* Triggers would write into FTS tables (needs Plex's tokenizer); indexes with ICU collations
     * must not be touched with a collation that may differ from Plex's. Drop both, empty the
     * tables, recreate them: on empty tables nothing is compared. */
    jbuf recreate;
    jb_init(&recreate);
    sqlite3_stmt *st = NULL;
    pgplex_real_sqlite3_prepare_v2(db,
        "SELECT type, name, sql FROM sqlite_master WHERE (type = 'trigger' OR (type = 'index' AND sql IS NOT NULL AND "
        "(sql LIKE '%collate icu%' OR sql LIKE '%collate naturalsort%'))) ORDER BY rowid", -1, &st, NULL);
    while (pgplex_real_sqlite3_step(st) == SQLITE_ROW) {
        const char *type = (const char *)pgplex_real_sqlite3_column_text(st, 0);
        const char *name = (const char *)pgplex_real_sqlite3_column_text(st, 1);
        jb_puts(&recreate, (const char *)pgplex_real_sqlite3_column_text(st, 2));
        jb_puts(&recreate, ";\n");
        char *q = sqlite3_mprintf("DROP %s \"%w\"", !strcmp(type, "trigger") ? "TRIGGER" : "INDEX", name);
        mig_sqlite_exec(db, q);
        sqlite3_free(q);
    }
    pgplex_real_sqlite3_finalize(st);
    pgplex_real_sqlite3_prepare_v2(db, "SELECT name FROM sqlite_master WHERE type = 'table' AND sql NOT LIKE 'CREATE VIRTUAL%'",
                                   -1, &st, NULL);
    while (pgplex_real_sqlite3_step(st) == SQLITE_ROW) {
        const char *name = (const char *)pgplex_real_sqlite3_column_text(st, 0);
        if (!emptied_in_shadow(s, name)) continue;
        char *q = sqlite3_mprintf("DELETE FROM \"%w\"", name);
        mig_sqlite_exec(db, q);
        sqlite3_free(q);
    }
    pgplex_real_sqlite3_finalize(st);
    if (recreate.len) mig_sqlite_exec(db, recreate.p);
    jb_free(&recreate);
    mig_sqlite_exec(db, "COMMIT");
    mig_sqlite_exec(db, "VACUUM");
    if (mig_sqlite_check(db, 1)) mig_die("shadow %s fails quick_check", dst);
    pgplex_real_sqlite3_close(db);
}

void mig_plex_sqlite(const char *dbpath, const char *sql)
{
    const char *bin = g_opt.plex_sqlite ? g_opt.plex_sqlite : "/usr/lib/plexmediaserver/Plex SQLite";
    if (access(bin, X_OK)) mig_die("%s not found: run pgplex-migrate inside the Plex image (or pass --plex-sqlite)", bin);
    char tmpl[] = "/tmp/pgplex-migrate-XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0) mig_die("mkstemp: %s", strerror(errno));
    size_t n = strlen(sql);
    if (write(fd, sql, n) != (ssize_t)n) mig_die("write %s: %s", tmpl, strerror(errno));
    close(fd);
    /* "Plex SQLite" is the sqlite3 shell: feed the script on stdin, stop at the first error */
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, tmpl, O_RDONLY, 0);
    /* -safe: no .shell/.system/file dot-commands, whatever the schema text contains */
    char *argv[] = {(char *)bin, "-safe", "-bail", (char *)dbpath, NULL};
    /* the child must never route to PostgreSQL, whatever file name it gets */
    size_t ne = 0;
    while (environ[ne]) ne++;
    char **env = calloc(ne + 1, sizeof *env);
    if (!env) mig_die("out of memory");
    size_t k = 0;
    for (size_t i = 0; i < ne; i++)
        if (strncmp(environ[i], "PGPLEX_PG_", 10) && strncmp(environ[i], "PLEX_PG_", 8)) env[k++] = environ[i];
    pid_t pid;
    int rc = posix_spawn(&pid, bin, &fa, NULL, argv, env);
    free(env);
    posix_spawn_file_actions_destroy(&fa);
    if (rc) mig_die("spawn %s: %s", bin, strerror(rc));
    int status = 0;
    waitpid(pid, &status, 0);
    unlink(tmpl);
    if (!WIFEXITED(status) || WEXITSTATUS(status)) mig_die("Plex SQLite failed on %s (status %d)", dbpath, status);
}
