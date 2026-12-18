/* pgplex-migrate internals. Runs inside the Plex image (Plex's musl and ICU), while Plex is stopped.
 * Uses the real SQLite API directly (pgplex_real_* names), never the routing layer.
 * SPDX-License-Identifier: LGPL-3.0-only */
#ifndef PGPLEX_MIGRATE_H
#define PGPLEX_MIGRATE_H
#include <stdint.h>
#include <libpq-fe.h>
#include "real_rename.h"
#include "sqlite3.h"
#include "translate/translate.h"

typedef struct {
    int force;            /* replace a non-empty target */
    int coerce;           /* convert values that do not fit the PG column type (reported) instead of failing */
    int verbose;
    const char *plex_sqlite;   /* path of Plex's "Plex SQLite" binary for FTS rebuilds */
} mig_opts;

extern mig_opts g_opt;

/* logging to stderr, prefixed with the elapsed time */
void mig_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void mig_die(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));

/* ---- SQLite side (mig_sqlite.c) ---- */
sqlite3 *mig_sqlite_open(const char *path, int readonly);
void mig_sqlite_exec(sqlite3 *db, const char *sql);
int mig_sqlite_check(sqlite3 *db, int quick);                      /* 0 = ok; prints findings */
pgx_schema *mig_sqlite_schema(sqlite3 *db);                        /* model from sqlite_master */
/* Copies src to dst (backup API, consistent snapshot) and empties every table whose data lives
 * in PostgreSQL, keeping schema, local tables and triggers: the shadow file pgplex runs on. */
void mig_make_shadow(const char *src, const char *dst, const pgx_schema *s);
int64_t mig_sqlite_count(sqlite3 *db, const char *table);
/* Runs SQL through Plex's own SQLite binary (it has Plex's FTS tokenizer and collations). */
void mig_plex_sqlite(const char *dbpath, const char *sql);
int mig_plex_sqlite_rc(const char *dbpath, const char *sql, int readonly);   /* 0 = success */

/* Fresh library.db made by this image's Plex Media Server (blobs.db next to it, same schema).
 * Only inside the Plex image. */
const char *mig_plex_template(void);
/* Set of schema_migrations versions, sorted, newline-joined (malloc'd). */
char *mig_sqlite_migrations(sqlite3 *db);

/* 1 when name is a table SQLite keeps for an FTS4 or rtree table (%_content, %_node, ...);
 * *kind (optional) gets the owner's kind. Those never go to PostgreSQL. */
int mig_vtab_shadow(const pgx_schema *s, const char *name, int *kind);

/* ---- PostgreSQL side (mig_pg.c) ---- */
PGconn *mig_pg_connect(const char *dsn);   /* dsn NULL: PGPLEX_PG_* / PLEX_PG_* environment */
void mig_pg_exec(PGconn *pg, const char *sql);
int mig_pg_schema_state(PGconn *pg, const char *schema);           /* 0 missing/empty, 1 pgplex, 2 foreign tables */
void mig_pg_install_runtime(PGconn *pg);
void mig_pg_drop_schema(PGconn *pg, const char *schema);
/* phase 1: schema, tables, views; phase 2 (after the data): indexes, triggers. Runs inside the
 * caller's transaction. */
void mig_pg_create(PGconn *pg, const char *schema, sqlite3 *src, const pgx_schema *s, int phase);
int64_t mig_pg_count(PGconn *pg, const char *schema, const char *table);
void mig_pg_reset_sequences(PGconn *pg, const char *schema, const pgx_schema *s, sqlite3 *src);

/* ---- data movement and verification (mig_copy.c) ---- */
/* SQLite table -> PG table via COPY. Returns rows copied. */
int64_t mig_copy_sqlite_to_pg(sqlite3 *src, PGconn *pg, const char *schema, const pgx_table *t);
/* PG table -> SQLite table (target table must exist and be empty). */
int64_t mig_copy_pg_to_sqlite(PGconn *pg, const char *schema, sqlite3 *dst, const pgx_table *t);
/* PG (foreign schema, e.g. plex-postgresql) -> PG pgplex schema, column by column with casts. */
int64_t mig_copy_pg_to_pg(PGconn *src, const char *src_schema, PGconn *dst, const char *dst_schema, const pgx_table *t);
/* order-independent content hash of a table: same value for equal data on either side */
uint64_t mig_hash_sqlite(sqlite3 *db, const pgx_table *t, int64_t *rows);
uint64_t mig_hash_pg(PGconn *pg, const char *schema, const pgx_table *t, int64_t *rows);

/* tables whose rows pgplex keeps in PostgreSQL (ordinary, FTS4 content, rtree) */
int mig_table_copied(const pgx_schema *s, const pgx_table *t);

#endif
