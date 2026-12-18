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
#include <sys/stat.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <signal.h>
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
    if (pgplex_real_sqlite3_prepare_v2(db, quick ? "PRAGMA quick_check" : "PRAGMA integrity_check", -1, &st, NULL)) {
        /* FTS tables with Plex's own tokenizer ("collating") can only be checked by Plex's SQLite:
         * it prints the findings, and a failing check ends the script with an error */
        const char *path = sqlite3_db_filename(db, "main");
        if (!path || !*path || !strstr(pgplex_real_sqlite3_errmsg(db), "tokenizer"))
            mig_die("integrity check: %s", pgplex_real_sqlite3_errmsg(db));
        /* one pass (a full check of a large file takes minutes), kept in a temp table to print and count */
        char *q = sqlite3_mprintf("CREATE TEMP TABLE r AS SELECT %s AS v FROM pragma_%s WHERE schema = 'main';\n"
                                  "SELECT v FROM r WHERE v <> 'ok';\n"
                                  "SELECT CASE WHEN (SELECT count(*) FROM r WHERE v <> 'ok') = 0 THEN 'integrity ok' "
                                  "ELSE abs(-9223372036854775807 - 1) END;\n",   /* overflow error: -bail exits 1 */
                                  quick ? "quick_check" : "integrity_check", quick ? "quick_check" : "integrity_check");
        int rc = mig_plex_sqlite_rc(path, q, 1);
        sqlite3_free(q);
        return rc != 0;
    }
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

int mig_vtab_shadow(const pgx_schema *s, const char *name, int *kind)
{
    static const char *fts[] = {"_content", "_segments", "_segdir", "_docsize", "_stat"};
    static const char *rtree[] = {"_node", "_rowid", "_parent"};
    for (int i = 0; i < pgx_schema_ntables(s); i++) {
        const pgx_table *v = pgx_schema_table_at(s, i);
        if (v->kind != PGX_TABLE_FTS4 && v->kind != PGX_TABLE_RTREE) continue;
        size_t vl = strlen(v->name);
        if (strncasecmp(name, v->name, vl)) continue;
        const char **sfx = v->kind == PGX_TABLE_FTS4 ? fts : rtree;
        int n = v->kind == PGX_TABLE_FTS4 ? 5 : 3;
        for (int k = 0; k < n; k++)
            if (!strcasecmp(name + vl, sfx[k])) {
                if (kind) *kind = v->kind;
                return 1;
            }
    }
    return 0;
}

/* Tables whose rows live in PostgreSQL, plus the FTS4 shadow tables that SQLite manages for them
 * (FTS4 cannot be emptied through the module: its tokenizer is in Plex's binary). Rtree tables
 * are emptied through the module so their node tables stay consistent. */
static int emptied_in_shadow(const pgx_schema *s, const char *name)
{
    int kind = 0;
    if (mig_vtab_shadow(s, name, &kind)) return kind == PGX_TABLE_FTS4;
    const pgx_table *t = pgx_schema_table(s, name);
    return t && t->kind != PGX_TABLE_LOCAL && t->kind != PGX_TABLE_FTS4;
}

void mig_make_shadow(const char *src, const char *dst, const pgx_schema *s)
{
    mig_log("creating shadow %s", dst);
    backup_copy(src, dst);
    sqlite3 *db = mig_sqlite_open(dst, 0);
    mig_sqlite_exec(db, "PRAGMA journal_mode=DELETE");
    /* a scratch copy, checked before use: emptying it needs no journal of every deleted page */
    mig_sqlite_exec(db, "PRAGMA journal_mode=OFF; PRAGMA cache_size=-262144");
    mig_sqlite_exec(db, "BEGIN");
    /* Triggers would write into FTS tables (needs Plex's tokenizer); indexes with ICU collations
     * must not be touched with a collation that may differ from Plex's. Drop both, empty the
     * tables, recreate them: on empty tables nothing is compared. */
    jbuf recreate, drops;
    jb_init(&recreate);
    jb_init(&drops);
    sqlite3_stmt *st = NULL;
    pgplex_real_sqlite3_prepare_v2(db,
        "SELECT type, name, sql FROM sqlite_master WHERE (type = 'trigger' OR (type = 'index' AND sql IS NOT NULL AND "
        "(sql LIKE '%collate icu%' OR sql LIKE '%collate naturalsort%'))) ORDER BY rowid", -1, &st, NULL);
    while (pgplex_real_sqlite3_step(st) == SQLITE_ROW) {
        const char *type = (const char *)pgplex_real_sqlite3_column_text(st, 0);
        const char *name = (const char *)pgplex_real_sqlite3_column_text(st, 1);
        jb_puts(&recreate, (const char *)pgplex_real_sqlite3_column_text(st, 2));
        jb_puts(&recreate, ";\n");
        char *q = sqlite3_mprintf("DROP %s \"%w\";\n", !strcmp(type, "trigger") ? "TRIGGER" : "INDEX", name);
        jb_puts(&drops, q);
        sqlite3_free(q);
    }
    pgplex_real_sqlite3_finalize(st);   /* sqlite_master cannot change while it is being read */
    if (drops.len) mig_sqlite_exec(db, drops.p);
    jb_free(&drops);
    pgplex_real_sqlite3_prepare_v2(db, "SELECT name FROM sqlite_master WHERE type = 'table' AND "
                                       "(sql NOT LIKE 'CREATE VIRTUAL%' OR sql LIKE '%USING rtree%')", -1, &st, NULL);
    while (pgplex_real_sqlite3_step(st) == SQLITE_ROW) {
        const char *name = (const char *)pgplex_real_sqlite3_column_text(st, 0);
        if (!emptied_in_shadow(s, name)) continue;
        char *q = sqlite3_mprintf("DELETE FROM \"%w\"", name);
        mig_sqlite_exec(db, q);
        sqlite3_free(q);
    }
    pgplex_real_sqlite3_finalize(st);
    mig_sqlite_exec(db, "COMMIT");
    mig_sqlite_exec(db, "VACUUM");   /* here: the collation indexes are gone, and -safe forbids it below */
    pgplex_real_sqlite3_close(db);
    /* Plex's SQLite knows its collations (naturalsort, icu_root): it recreates what was dropped */
    if (recreate.len) mig_plex_sqlite(dst, recreate.p);
    jb_free(&recreate);
    db = mig_sqlite_open(dst, 1);
    if (mig_sqlite_check(db, 1)) mig_die("shadow %s fails quick_check", dst);
    pgplex_real_sqlite3_close(db);
}

void mig_plex_sqlite(const char *dbpath, const char *sql)
{
    int status = mig_plex_sqlite_rc(dbpath, sql, 0);
    if (status) mig_die("Plex SQLite failed on %s (status %d)", dbpath, status);
}

/* Runs a script through "Plex SQLite"; returns its wait status (0 = success) */
int mig_plex_sqlite_rc(const char *dbpath, const char *sql, int readonly)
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
    char *argv[] = {(char *)bin, "-safe", "-bail", readonly ? "-readonly" : "-batch", (char *)dbpath, NULL};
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
    return WIFEXITED(status) ? WEXITSTATUS(status) : status ? status : 1;
}

/* Starts the Plex Media Server of this image on an empty data directory until it has created its
 * databases, then stops it: a schema exactly as this Plex version makes it, without user data. */
const char *mig_plex_template(void)
{
    static char dir[] = "/tmp/pgplex-template-XXXXXX";
    static char lib[256];
    if (lib[0]) return lib;
    if (!mkdtemp(dir)) mig_die("mkdtemp: %s", strerror(errno));
    const char *home = "/usr/lib/plexmediaserver";
    char bin[300], env_dir[300], env_tmp[300], tmpd[300];
    snprintf(bin, sizeof bin, "%s/Plex Media Server", home);
    snprintf(tmpd, sizeof tmpd, "%s/tmp", dir);
    mkdir(tmpd, 0700);
    snprintf(env_dir, sizeof env_dir, "PLEX_MEDIA_SERVER_APPLICATION_SUPPORT_DIR=%s", dir);
    snprintf(env_tmp, sizeof env_tmp, "TMPDIR=%s", tmpd);
    /* PMS insists on this path as its temp dir */
    mkdir("/run/plex-temp", 01777);
    char *env[] = {env_dir, env_tmp, "PLEX_MEDIA_SERVER_HOME=/usr/lib/plexmediaserver", "HOME=/tmp", NULL};
    char *argv[] = {bin, NULL};
    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&at, 0);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    pid_t pid;
    int rc = posix_spawn(&pid, bin, &fa, &at, argv, env);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    if (rc) mig_die("cannot start %s: %s (run pgplex-migrate inside the Plex image)", bin, strerror(rc));
    mig_log("creating a schema template with this image's Plex Media Server");
    snprintf(lib, sizeof lib, "%s/Plex Media Server/Plug-in Support/Databases/com.plexapp.plugins.library.db", dir);
    char blobs[300];
    snprintf(blobs, sizeof blobs, "%s/Plex Media Server/Plug-in Support/Databases/com.plexapp.plugins.library.blobs.db", dir);
    int ready = 0;
    for (int i = 0; i < 240 && !ready; i++) {
        usleep(500000);
        if (access(lib, R_OK) || access(blobs, R_OK)) continue;
        /* the HTTP port opens after the database migrations are done */
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(32400), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        ready = fd >= 0 && connect(fd, (struct sockaddr *)&a, sizeof a) == 0;
        if (fd >= 0) close(fd);
    }
    kill(-pid, SIGTERM);
    for (int i = 0; i < 100 && waitpid(pid, NULL, WNOHANG) == 0; i++) usleep(100000);
    kill(-pid, SIGKILL);
    waitpid(pid, NULL, 0);
    if (!ready) mig_die("Plex Media Server did not create its databases within 2 minutes");
    return lib;
}

char *mig_sqlite_migrations(sqlite3 *db)
{
    sqlite3_stmt *st = NULL;
    if (pgplex_real_sqlite3_prepare_v2(db, "SELECT version FROM schema_migrations ORDER BY version", -1, &st, NULL))
        mig_die("schema_migrations: %s", pgplex_real_sqlite3_errmsg(db));
    jbuf b;
    jb_init(&b);
    int rc;
    while ((rc = pgplex_real_sqlite3_step(st)) == SQLITE_ROW) {
        const char *v = (const char *)pgplex_real_sqlite3_column_text(st, 0);
        jb_puts(&b, v ? v : "");
        jb_putc(&b, '\n');
    }
    if (rc != SQLITE_DONE) mig_die("schema_migrations: %s", pgplex_real_sqlite3_errmsg(db));
    pgplex_real_sqlite3_finalize(st);
    return jb_take(&b);
}
