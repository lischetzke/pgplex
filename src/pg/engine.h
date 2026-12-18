/* PostgreSQL engine: state behind routed sqlite3 handles and statements (docs/DESIGN.md).
 * SPDX-License-Identifier: LGPL-3.0-only */
#ifndef PGPLEX_ENGINE_H
#define PGPLEX_ENGINE_H
#include <stdint.h>
#include "shim/real.h"

typedef struct pgx_conn pgx_conn;
typedef struct pgx_stmt pgx_stmt;

enum { PGX_DB_NONE = 0, PGX_DB_LIBRARY = 1, PGX_DB_BLOBS = 2 };

/* Which routed database a path names (PGX_DB_NONE when PG is off or the file is not routed). */
int pgx_route_path(const char *path);

/* Attach engine state to a freshly opened shadow handle. Returns SQLITE_OK or an error code
 * (the caller closes the handle); *err gets a malloc'd message. */
int pgx_conn_attach(sqlite3 *shadow, int which, char **err);
/* Engine state of a handle, NULL when the handle is not routed. */
pgx_conn *pgx_conn_of(sqlite3 *db);
/* Called before the real close; frees the engine state. */
void pgx_conn_detach(sqlite3 *db);

/* Handle-level results (valid when pgx_conn_of(db) != NULL). */
int pgx_conn_has_error(pgx_conn *c);       /* last API call on this handle failed in pgplex/PG */
int pgx_conn_errcode(pgx_conn *c);         /* extended code */
const char *pgx_conn_errmsg(pgx_conn *c);
void pgx_conn_clear_error(pgx_conn *c);
int64_t pgx_conn_changes(pgx_conn *c);
int64_t pgx_conn_total_changes(pgx_conn *c);
int64_t pgx_conn_last_rowid(pgx_conn *c);
void pgx_conn_set_last_rowid(pgx_conn *c, int64_t v);
int pgx_conn_in_txn(pgx_conn *c);
void pgx_conn_busy_timeout(pgx_conn *c, int ms);
void pgx_conn_busy_handler(pgx_conn *c, int (*h)(void *, int), void *arg);
void pgx_conn_interrupt(pgx_conn *c);
/* SQLite masks result codes to the primary code unless extended codes are on for the handle */
void pgx_conn_set_extended(pgx_conn *c, int on);
int pgx_conn_mask(pgx_conn *c, int rc);

/* Statements. pgx_prepare is called after the shadow prepare succeeded; it may replace
 * nothing but decides how the statement runs. Returns SQLITE_OK or an error (the caller then
 * finalizes the shadow statement and reports the error through the handle). */
int pgx_prepare(pgx_conn *c, sqlite3_stmt *ss, const char *sql, int nbytes);
pgx_stmt *pgx_stmt_of(sqlite3_stmt *ss);   /* NULL: plain SQLite statement */
int pgx_any_stmts(void);                   /* cheap check: are there PG statements at all */

int pgx_step(pgx_stmt *s);
int pgx_reset(pgx_stmt *s);
void pgx_finalize(pgx_stmt *s);            /* frees s; the caller finalizes the shadow statement */
int pgx_bind(pgx_stmt *s, int idx, int type, int64_t i, double d, const void *p, int64_t n, void (*del)(void *));
int pgx_clear_bindings(pgx_stmt *s);
int pgx_busy(pgx_stmt *s);
int pgx_data_count(pgx_stmt *s);
int pgx_column_type(pgx_stmt *s, int col);
int64_t pgx_column_int64(pgx_stmt *s, int col);
double pgx_column_double(pgx_stmt *s, int col);
const unsigned char *pgx_column_text(pgx_stmt *s, int col);
const void *pgx_column_blob(pgx_stmt *s, int col);
int pgx_column_bytes(pgx_stmt *s, int col);
sqlite3_value *pgx_column_value(pgx_stmt *s, int col);

#endif
