/* Statement tracing for plain SQLite databases (PGPLEX_TRACE_SQLITE=1, level trace).
 * Records SQL, bound values, rows, duration and result code per execution.
 * SPDX-License-Identifier: LGPL-3.0-only */
#ifndef PGPLEX_TRACE_H
#define PGPLEX_TRACE_H
#include <stdint.h>
#include "shim/real.h"

int  pgx_trace_enabled(void);
void pgx_trace_prepared(sqlite3_stmt *s);
void pgx_trace_bind(sqlite3_stmt *s, int idx, int type, int64_t i, double d, const void *p, int64_t n);
void pgx_trace_clear_bindings(sqlite3_stmt *s);
void pgx_trace_step(sqlite3_stmt *s, int rc);
void pgx_trace_reset(sqlite3_stmt *s, int finalize);
void pgx_trace_exec(sqlite3 *db, const char *sql, int rc, uint64_t us);
void pgx_trace_reg(sqlite3 *db, const char *kind, const char *name, int nargs, int rc);
void pgx_trace_open(const char *path, int flags, sqlite3 *db, int rc);
const char *pgx_db_basename(sqlite3 *db);
int pgx_sql_log_len(int n);   /* max SQL bytes to log; n<0 = unknown length */

#endif
