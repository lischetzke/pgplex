/* pgplex-migrate: move Plex's databases between SQLite, plex-postgresql and pgplex.
 * Run inside the Plex image with Plex stopped (see scripts/migrate-*.sh).
 * SPDX-License-Identifier: LGPL-3.0-only */
#include "migrate/migrate.h"
#include "common/config.h"
#include "common/jbuf.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_DIR "/config/Library/Application Support/Plex Media Server/Plug-in Support/Databases"

static const char *opt_dir = DEFAULT_DIR, *opt_only, *opt_pg, *opt_src_schema = "plex";
static int opt_park;
static const char *opt_template;

typedef struct {
    const char *what;     /* library | blobs */
    char path[1024];
    const char *schema;   /* pgplex target schema */
} target;

static void usage(void)
{
    fputs("usage: pgplex-migrate <command> [options]\n"
          "commands:\n"
          "  sqlite-to-pgplex   copy the SQLite databases into PostgreSQL; the files become pgplex shadows\n"
          "  plexpg-to-pgplex   copy a plex-postgresql schema (library) and blobs.db into pgplex\n"
          "  pgplex-to-sqlite   write the PostgreSQL data back into complete SQLite files\n"
          "  verify             compare complete SQLite files with the pgplex schemas (read only)\n"
          "  check              integrity of the SQLite files and the PostgreSQL schemas\n"
          "options:\n"
          "  --dir DIR          Plex Databases directory (default: " DEFAULT_DIR ")\n"
          "  --only library|blobs\n"
          "  --pg CONNINFO      PostgreSQL connection (default: PGPLEX_PG_* / PLEX_PG_* environment)\n"
          "  --src-schema NAME  plex-postgresql schema (plexpg-to-pgplex, default plex)\n"
          "  --template FILE    plexpg-to-pgplex: schema from FILE instead of a database made by this image's Plex\n"
          "  --plex-sqlite PATH Plex's SQLite shell (default /usr/lib/plexmediaserver/Plex SQLite)\n"
          "  --park             pgplex-to-sqlite: afterwards rename the pgplex schemas to <name>_pgplex_<time>\n"
          "                     (frees the name, e.g. for plex-postgresql's import)\n"
          "  --force            replace existing pgplex data / accept dropped columns\n"
          "  --coerce           convert values that do not fit their column type instead of stopping\n"
          "environment: PGPLEX_PG_SCHEMA (plex), PGPLEX_PG_BLOBS_SCHEMA (plex_blobs)\n", stderr);
    exit(1);
}

static int ntargets(target *t)
{
    const pgplex_config *cfg = pgplex_cfg();
    int n = 0;
    if (!opt_only || !strcmp(opt_only, "library")) {
        t[n].what = "library";
        t[n].schema = cfg->pg_schema;
        snprintf(t[n].path, sizeof t[n].path, "%s/com.plexapp.plugins.library.db", opt_dir);
        n++;
    }
    if (!opt_only || !strcmp(opt_only, "blobs")) {
        t[n].what = "blobs";
        t[n].schema = cfg->pg_blobs_schema;
        snprintf(t[n].path, sizeof t[n].path, "%s/com.plexapp.plugins.library.blobs.db", opt_dir);
        n++;
    }
    if (!n) usage();
    return n;
}

static int exists(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0;
}

/* Checkpoints and closes the database. A -wal file that survives our close means another
 * process (Plex) still has it open. */
static void quiesce(const char *path)
{
    sqlite3 *db = mig_sqlite_open(path, 0);
    char *err = NULL;
    pgplex_real_sqlite3_exec(db, "PRAGMA wal_checkpoint(TRUNCATE)", NULL, NULL, &err);
    sqlite3_free(err);
    pgplex_real_sqlite3_close(db);
    char wal[1100];
    snprintf(wal, sizeof wal, "%s-wal", path);
    if (exists(wal)) mig_die("%s is in use (its -wal file stays after closing): stop Plex first", path);
}

static void stamp(char *out, size_t n)
{
    time_t now = time(NULL);
    struct tm tm;
    gmtime_r(&now, &tm);
    strftime(out, n, "%Y%m%dT%H%M%SZ", &tm);
}

/* original -> original.<suffix>-<time>, replacement -> original */
static void swap_in(const char *original, const char *replacement, const char *suffix)
{
    char ts[32], keep[1100];
    stamp(ts, sizeof ts);
    /* we usually run as root: the new file gets the owner and mode of the one it replaces */
    struct stat st;
    if (stat(original, &st) == 0) {
        if (chown(replacement, st.st_uid, st.st_gid) && geteuid() == 0) mig_die("chown %s: %s", replacement, strerror(errno));
        chmod(replacement, st.st_mode & 07777);
    }
    snprintf(keep, sizeof keep, "%s.%s-%s", original, suffix, ts);
    if (rename(original, keep)) mig_die("rename %s: %s", original, strerror(errno));
    if (rename(replacement, original)) {
        rename(keep, original);
        mig_die("rename %s: %s", replacement, strerror(errno));
    }
    /* the old file's WAL companions go with it (quiesce left the -wal empty), so the new file
     * does not look in use or pick up a stale -shm */
    static const char *const side[] = {"-wal", "-shm"};
    for (int i = 0; i < 2; i++) {
        char from[1100], to[1110];
        snprintf(from, sizeof from, "%s%s", original, side[i]);
        snprintf(to, sizeof to, "%s%s", keep, side[i]);
        if (exists(from) && rename(from, to)) mig_die("rename %s: %s", from, strerror(errno));
    }
    mig_log("  kept the previous file as %s", keep);
}

/* Hash every PostgreSQL-held table on both sides. Returns the number of mismatches. */
static int verify(sqlite3 *db, PGconn *pg, const char *schema, const pgx_schema *s)
{
    int bad = 0;
    for (int i = 0; i < pgx_schema_ntables(s); i++) {
        const pgx_table *t = pgx_schema_table_at(s, i);
        if (!mig_table_copied(s, t)) continue;
        int64_t ns = 0, np = 0;
        uint64_t hs = mig_hash_sqlite(db, t, &ns), hp = mig_hash_pg(pg, schema, t, &np);
        if (hs != hp || ns != np) {
            mig_log("  MISMATCH %s: SQLite %lld rows (%016llx), PostgreSQL %lld rows (%016llx)", t->name, (long long)ns,
                    (unsigned long long)hs, (long long)np, (unsigned long long)hp);
            bad++;
        } else if (g_opt.verbose)
            mig_log("  %s: %lld rows match", t->name, (long long)ns);
    }
    return bad;
}

static void prepare_target_schema(PGconn *pg, const char *schema)
{
    int state = mig_pg_schema_state(pg, schema);
    if (state == 2) mig_die("schema %s holds tables that pgplex did not create; choose another PGPLEX_PG_SCHEMA", schema);
    if (state == 1) {
        if (!g_opt.force) mig_die("schema %s already holds pgplex data; --force replaces it", schema);
        mig_log("  dropping existing schema %s (--force)", schema);
        mig_pg_drop_schema(pg, schema);
    }
}

/* ---- sqlite-to-pgplex ---- */

static void sqlite_to_pgplex_one(PGconn *pg, target *t)
{
    mig_log("%s: %s -> schema %s", t->what, t->path, t->schema);
    if (!exists(t->path)) mig_die("%s not found", t->path);
    quiesce(t->path);
    sqlite3 *db = mig_sqlite_open(t->path, 1);
    if (mig_sqlite_check(db, 0)) mig_die("%s fails integrity_check: repair it first (e.g. with DBRepair)", t->path);
    pgx_schema *s = mig_sqlite_schema(db);
    prepare_target_schema(pg, t->schema);

    mig_pg_exec(pg, "BEGIN");
    mig_pg_create(pg, t->schema, db, s, 1);
    int64_t total = 0;
    for (int i = 0; i < pgx_schema_ntables(s); i++) {
        const pgx_table *tb = pgx_schema_table_at(s, i);
        if (!mig_table_copied(s, tb)) continue;
        int64_t n = mig_copy_sqlite_to_pg(db, pg, t->schema, tb);
        total += n;
        if (g_opt.verbose || n > 10000) mig_log("  %s: %lld rows", tb->name, (long long)n);
    }
    mig_pg_create(pg, t->schema, db, s, 2);
    mig_pg_reset_sequences(pg, t->schema, s, db);
    mig_pg_exec(pg, "COMMIT");
    mig_log("  copied %lld rows", (long long)total);

    if (verify(db, pg, t->schema, s)) mig_die("verification failed: %s was left unchanged", t->path);
    mig_log("  verified: every table matches");
    pgplex_real_sqlite3_close(db);

    char shadow[1100];
    snprintf(shadow, sizeof shadow, "%s.pgplex-new", t->path);
    mig_make_shadow(t->path, shadow, s);
    swap_in(t->path, shadow, "pre-pgplex");
    pgx_schema_free(s);
}

/* ---- plexpg-to-pgplex ---- */

/* plex-postgresql keeps no FTS data that pgplex can use; pgplex's FTS tables are filled the way
 * Plex's triggers fill them. shortcut: mirrors the 1.43 triggers, revisit when Plex changes them. */
static const struct { const char *table, *sql; } fts_fill[] = {
    {"fts4_metadata_titles_icu", "INSERT INTO fts4_metadata_titles_icu(docid, title, title_sort, original_title) "
                                 "SELECT id, title, title_sort, original_title FROM metadata_items"},
    {"fts4_tag_titles_icu", "INSERT INTO fts4_tag_titles_icu(docid, tag) SELECT id, tag FROM tags "
                            "WHERE tag_type IN (0,1,2,4,6,207,400)"},
};

static void rename_schema(PGconn *pg, const char *from, const char *to)
{
    char *a = PQescapeIdentifier(pg, from, strlen(from)), *b = PQescapeIdentifier(pg, to, strlen(to));
    jbuf q;
    jb_init(&q);
    jb_printf(&q, "ALTER SCHEMA %s RENAME TO %s", a, b);
    mig_pg_exec(pg, q.p);
    jb_free(&q);
    PQfreemem(a);
    PQfreemem(b);
}

static char *pg_migrations(PGconn *pg, const char *schema)
{
    char *sid = PQescapeIdentifier(pg, schema, strlen(schema));
    jbuf q;
    jb_init(&q);
    jb_printf(&q, "SELECT version::text FROM %s.schema_migrations ORDER BY version::text COLLATE \"C\"", sid);
    PQfreemem(sid);
    PGresult *r = PQexec(pg, q.p);
    if (PQresultStatus(r) != PGRES_TUPLES_OK) mig_die("%s: %s", q.p, PQresultErrorMessage(r));
    jb_reset(&q);
    for (int i = 0; i < PQntuples(r); i++) {
        jb_puts(&q, PQgetvalue(r, i, 0));
        jb_putc(&q, '\n');
    }
    PQclear(r);
    return jb_take(&q);
}

/* plex-postgresql keeps both databases in one schema: the library's tables plus the rows of
 * blobs.db's `blobs` table. Checks it and moves it aside when its name is one pgplex uses.
 * Returns the schema to read from. */
static const char *plexpg_source(PGconn *pg, const char *tpl)
{
    static char renamed[128];
    const pgplex_config *cfg = pgplex_cfg();
    const char *src = opt_src_schema;
    if (mig_pg_schema_state(pg, src) != 2) mig_die("schema %s has no plex-postgresql tables", src);
    /* Plex cannot run on a schema older or newer than its own */
    sqlite3 *sdb = mig_sqlite_open(tpl, 1);
    char *want = mig_sqlite_migrations(sdb), *have = pg_migrations(pg, src);
    pgplex_real_sqlite3_close(sdb);
    if (strcmp(want, have))
        mig_die("plex-postgresql's database is at a different Plex schema version than this image's Plex %s: "
                "run this image's Plex version with plex-postgresql first, or use the matching pgplex release",
                PGPLEX_PLEX_VERSION);
    free(want);
    free(have);
    if (strcmp(src, cfg->pg_schema) && strcmp(src, cfg->pg_blobs_schema)) return src;
    snprintf(renamed, sizeof renamed, "%s_plexpg", src);
    if (mig_pg_schema_state(pg, renamed)) mig_die("schema %s already exists; drop it or pass --src-schema %s", renamed, renamed);
    rename_schema(pg, src, renamed);
    mig_log("renamed plex-postgresql's schema %s to %s (kept as a backup)", src, renamed);
    return renamed;
}

/* library: every table from plex-postgresql's schema except blobs.db's `blobs`.
 * blobs: `blobs` from there, the rest as this Plex creates it (plex-postgresql dropped the
 * blobs.db copies of accounts and preferences). */
static void plexpg_to_pgplex_one(PGconn *pg, target *t, const char *tpl, const char *src)
{
    int is_blobs = !strcmp(t->what, "blobs");
    mig_log("%s: plex-postgresql schema %s -> schema %s", t->what, src, t->schema);
    if (!exists(t->path)) mig_die("%s not found", t->path);
    quiesce(t->path);
    sqlite3 *sdb = mig_sqlite_open(tpl, 1);
    pgx_schema *s = mig_sqlite_schema(sdb);
    prepare_target_schema(pg, t->schema);

    mig_pg_exec(pg, "BEGIN");
    mig_pg_create(pg, t->schema, sdb, s, 1);
    int64_t total = 0;
    for (int i = 0; i < pgx_schema_ntables(s); i++) {
        const pgx_table *tb = pgx_schema_table_at(s, i);
        if (!mig_table_copied(s, tb) || tb->kind == PGX_TABLE_FTS4) continue;
        int from_pg = is_blobs == !strcasecmp(tb->name, "blobs");
        if (from_pg) total += mig_copy_pg_to_pg(pg, src, pg, t->schema, tb);
        else if (is_blobs) total += mig_copy_sqlite_to_pg(sdb, pg, t->schema, tb);
    }
    if (!is_blobs)
        for (size_t i = 0; i < sizeof fts_fill / sizeof *fts_fill; i++)
            if (pgx_schema_table(s, fts_fill[i].table)) mig_pg_exec(pg, fts_fill[i].sql);
    mig_pg_create(pg, t->schema, sdb, s, 2);
    mig_pg_reset_sequences(pg, t->schema, s, NULL);
    mig_pg_exec(pg, "COMMIT");
    mig_log("  copied %lld rows", (long long)total);

    /* row counts against the source (values were cast, so no hash comparison here) */
    int bad = 0;
    for (int i = 0; i < pgx_schema_ntables(s); i++) {
        const pgx_table *tb = pgx_schema_table_at(s, i);
        if (!mig_table_copied(s, tb) || tb->kind == PGX_TABLE_FTS4) continue;
        int from_pg = is_blobs == !strcasecmp(tb->name, "blobs");
        int64_t a = from_pg ? mig_pg_count(pg, src, tb->name) : is_blobs ? mig_sqlite_count(sdb, tb->name) : 0;
        int64_t b = mig_pg_count(pg, t->schema, tb->name);
        if (a >= 0 && a != b) { mig_log("  MISMATCH %s: %lld vs %lld rows", tb->name, (long long)a, (long long)b); bad++; }
    }
    if (bad) mig_die("verification failed");
    mig_log("  verified: row counts match");
    pgplex_real_sqlite3_close(sdb);

    char shadow[1100];
    snprintf(shadow, sizeof shadow, "%s.pgplex-new", t->path);
    mig_make_shadow(tpl, shadow, s);
    swap_in(t->path, shadow, "plexpg");
    pgx_schema_free(s);
}

/* ---- pgplex-to-sqlite ---- */

static void pgplex_to_sqlite_one(PGconn *pg, target *t)
{
    mig_log("%s: schema %s -> %s", t->what, t->schema, t->path);
    if (!exists(t->path)) mig_die("%s (the pgplex shadow) not found", t->path);
    if (mig_pg_schema_state(pg, t->schema) != 1) mig_die("schema %s holds no pgplex data", t->schema);
    quiesce(t->path);
    char out[1100];
    snprintf(out, sizeof out, "%s.pgplex-export", t->path);
    unlink(out);
    {
        /* start from the shadow: schema, local tables (spellfix, sqlite_sequence) */
        sqlite3 *sh = mig_sqlite_open(t->path, 1), *d = mig_sqlite_open(out, 0);
        sqlite3_backup *b = pgplex_real_sqlite3_backup_init(d, "main", sh, "main");
        if (!b || sqlite3_backup_step(b, -1) != SQLITE_DONE) mig_die("copy %s: %s", t->path, pgplex_real_sqlite3_errmsg(d));
        sqlite3_backup_finish(b);
        pgplex_real_sqlite3_close(sh);
        pgplex_real_sqlite3_close(d);
    }
    sqlite3 *db = mig_sqlite_open(out, 0);
    pgx_schema *s = mig_sqlite_schema(db);

    /* triggers write into FTS tables and ICU/naturalsort indexes compare with Plex's collations:
     * drop them, load the rows, then let Plex's own SQLite recreate them and rebuild the FTS index */
    jbuf after;
    jb_init(&after);
    sqlite3_stmt *st = NULL;
    pgplex_real_sqlite3_prepare_v2(db,
        "SELECT type, name, sql FROM sqlite_master WHERE type = 'trigger' OR (type = 'index' AND sql IS NOT NULL AND "
        "(sql LIKE '%collate icu%' OR sql LIKE '%collate naturalsort%')) ORDER BY type, rowid", -1, &st, NULL);
    jbuf drops;
    jb_init(&drops);
    while (pgplex_real_sqlite3_step(st) == SQLITE_ROW) {
        const char *type = (const char *)pgplex_real_sqlite3_column_text(st, 0);
        char *q = sqlite3_mprintf("DROP %s \"%w\";\n", !strcmp(type, "trigger") ? "TRIGGER" : "INDEX",
                                  (const char *)pgplex_real_sqlite3_column_text(st, 1));
        jb_puts(&drops, q);
        sqlite3_free(q);
        jb_puts(&after, (const char *)pgplex_real_sqlite3_column_text(st, 2));
        jb_puts(&after, ";\n");
    }
    pgplex_real_sqlite3_finalize(st);
    mig_sqlite_exec(db, "PRAGMA journal_mode=DELETE");
    mig_sqlite_exec(db, "BEGIN");
    if (drops.len) mig_sqlite_exec(db, drops.p);
    int64_t total = 0;
    for (int i = 0; i < pgx_schema_ntables(s); i++) {
        const pgx_table *tb = pgx_schema_table_at(s, i);
        if (!mig_table_copied(s, tb)) continue;
        if (tb->kind == PGX_TABLE_FTS4) {
            char *q = sqlite3_mprintf("DELETE FROM \"%w_content\"", tb->name);
            mig_sqlite_exec(db, q);
            sqlite3_free(q);
            q = sqlite3_mprintf("INSERT INTO \"%w\"(\"%w\") VALUES('rebuild');\n", tb->name, tb->name);
            jb_puts(&after, q);
            sqlite3_free(q);
        } else {
            char *q = sqlite3_mprintf("DELETE FROM \"%w\"", tb->name);
            mig_sqlite_exec(db, q);
            sqlite3_free(q);
        }
        total += mig_copy_pg_to_sqlite(pg, t->schema, db, tb);
    }
    mig_sqlite_exec(db, "COMMIT");
    mig_log("  copied %lld rows", (long long)total);
    if (verify(db, pg, t->schema, s)) mig_die("verification failed: %s was left unchanged", t->path);
    mig_log("  verified: every table matches");
    pgplex_real_sqlite3_close(db);

    jb_puts(&after, "PRAGMA integrity_check;\n");
    mig_plex_sqlite(out, after.p);
    jb_free(&after);
    jb_free(&drops);
    db = mig_sqlite_open(out, 1);
    if (mig_sqlite_check(db, 0)) mig_die("%s fails integrity_check after the rebuild", out);
    pgplex_real_sqlite3_close(db);
    swap_in(t->path, out, "pgplex-shadow");
    if (opt_park) {
        char ts[32], parked[128];
        stamp(ts, sizeof ts);
        snprintf(parked, sizeof parked, "%s_pgplex_%s", t->schema, ts);
        for (char *c = parked; *c; c++) *c = (char)(*c >= 'A' && *c <= 'Z' ? *c + 32 : *c);
        char *a = PQescapeIdentifier(pg, t->schema, strlen(t->schema)), *b = PQescapeIdentifier(pg, parked, strlen(parked));
        jbuf q;
        jb_init(&q);
        jb_printf(&q, "ALTER SCHEMA %s RENAME TO %s", a, b);
        mig_pg_exec(pg, q.p);
        jb_free(&q);
        PQfreemem(a);
        PQfreemem(b);
        mig_log("  renamed schema %s to %s", t->schema, parked);
    }
    mig_log("  %s is a complete SQLite database again; the PostgreSQL data was kept", t->path);
    pgx_schema_free(s);
}

/* ---- verify / check ---- */

static int verify_one(PGconn *pg, target *t)
{
    sqlite3 *db = mig_sqlite_open(t->path, 1);
    pgx_schema *s = mig_sqlite_schema(db);
    int bad = verify(db, pg, t->schema, s);
    mig_log("%s: %s", t->what, bad ? "DIFFERENT" : "identical");
    pgx_schema_free(s);
    pgplex_real_sqlite3_close(db);
    return bad;
}

static int check_one(PGconn *pg, target *t)
{
    int bad = 0;
    if (exists(t->path)) {
        sqlite3 *db = mig_sqlite_open(t->path, 1);
        bad += mig_sqlite_check(db, 0);
        pgplex_real_sqlite3_close(db);
    }
    if (pg && mig_pg_schema_state(pg, t->schema) == 1) {
        /* constraints PostgreSQL could not validate and indexes left invalid by an aborted build */
        const char *p[1] = {t->schema};
        PGresult *r = PQexecParams(pg,
            "SELECT 'invalid index ' || c.relname FROM pg_index i JOIN pg_class c ON c.oid = i.indexrelid "
            "JOIN pg_namespace n ON n.oid = c.relnamespace WHERE n.nspname = $1 AND NOT i.indisvalid "
            "UNION ALL SELECT 'unvalidated constraint ' || conname FROM pg_constraint k JOIN pg_namespace n "
            "ON n.oid = k.connamespace WHERE n.nspname = $1 AND NOT k.convalidated", 1, NULL, p, NULL, NULL, 0);
        if (PQresultStatus(r) != PGRES_TUPLES_OK) mig_die("check %s: %s", t->schema, PQresultErrorMessage(r));
        for (int i = 0; i < PQntuples(r); i++, bad++) mig_log("  %s: %s", t->schema, PQgetvalue(r, i, 0));
        PQclear(r);
    }
    mig_log("%s: %s", t->what, bad ? "PROBLEMS FOUND" : "ok");
    return bad;
}

int main(int argc, char **argv)
{
    if (argc < 2) usage();
    const char *cmd = argv[1];
    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--force")) g_opt.force = 1;
        else if (!strcmp(a, "--coerce")) g_opt.coerce = 1;
        else if (!strcmp(a, "--park")) opt_park = 1;
        else if (!strcmp(a, "-v") || !strcmp(a, "--verbose")) g_opt.verbose = 1;
        else if (v && !strcmp(a, "--dir")) opt_dir = argv[++i];
        else if (v && !strcmp(a, "--only")) opt_only = argv[++i];
        else if (v && !strcmp(a, "--pg")) opt_pg = argv[++i];
        else if (v && !strcmp(a, "--src-schema")) opt_src_schema = argv[++i];
        else if (v && !strcmp(a, "--template")) opt_template = argv[++i];
        else if (v && !strcmp(a, "--plex-sqlite")) g_opt.plex_sqlite = argv[++i];
        else usage();
    }
    target t[2];
    int n = ntargets(t);
    int bad = 0;
    if (!strcmp(cmd, "check")) {
        PGconn *pg = (opt_pg || pgplex_pg_enabled()) ? mig_pg_connect(opt_pg) : NULL;
        for (int i = 0; i < n; i++) bad += check_one(pg, &t[i]);
        if (pg) PQfinish(pg);
        return bad ? 1 : 0;
    }
    PGconn *pg = mig_pg_connect(opt_pg);
    if (!strcmp(cmd, "sqlite-to-pgplex")) {
        mig_pg_install_runtime(pg);
        for (int i = 0; i < n; i++) sqlite_to_pgplex_one(pg, &t[i]);
    } else if (!strcmp(cmd, "plexpg-to-pgplex")) {
        mig_pg_install_runtime(pg);
        /* plex-postgresql's SQLite files carry its own schema, without Plex's virtual tables: the
         * schema comes from a fresh database made by this image's Plex (both files share it) */
        const char *tpl = opt_template ? opt_template : mig_plex_template();
        const char *src = plexpg_source(pg, tpl);
        /* the blobs file of Plex's own template holds the rows a fresh blobs.db starts with */
        char tpl_blobs[1100] = "";
        const char *lib = strstr(tpl, "library.db");
        if (!opt_template && lib)
            snprintf(tpl_blobs, sizeof tpl_blobs, "%.*slibrary.blobs.db%s", (int)(lib - tpl), tpl, lib + 10);
        for (int i = 0; i < n; i++)
            plexpg_to_pgplex_one(pg, &t[i], !strcmp(t[i].what, "blobs") && exists(tpl_blobs) ? tpl_blobs : tpl, src);
    } else if (!strcmp(cmd, "pgplex-to-sqlite")) {
        for (int i = 0; i < n; i++) pgplex_to_sqlite_one(pg, &t[i]);
    } else if (!strcmp(cmd, "verify")) {
        for (int i = 0; i < n; i++) bad += verify_one(pg, &t[i]);
    } else usage();
    PQfinish(pg);
    if (!bad) mig_log("done");
    return bad ? 1 : 0;
}
