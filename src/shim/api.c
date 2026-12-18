/* Public SQLite entry points that pgplex intercepts: route to the PG engine or to real SQLite.
 * SPDX-License-Identifier: LGPL-3.0-only */
#include "shim/real.h"
#include "shim/trace.h"
#include "pg/engine.h"
#include "common/log.h"

#include <stdlib.h>
#include <string.h>

PGPLEX_API(sqlite3_open)
PGPLEX_API(sqlite3_open_v2)
PGPLEX_API(sqlite3_close)
PGPLEX_API(sqlite3_close_v2)
PGPLEX_API(sqlite3_prepare)
PGPLEX_API(sqlite3_prepare_v2)
PGPLEX_API(sqlite3_prepare_v3)
PGPLEX_API(sqlite3_step)
PGPLEX_API(sqlite3_reset)
PGPLEX_API(sqlite3_finalize)
PGPLEX_API(sqlite3_exec)
PGPLEX_API(sqlite3_bind_blob)
PGPLEX_API(sqlite3_bind_blob64)
PGPLEX_API(sqlite3_bind_double)
PGPLEX_API(sqlite3_bind_int)
PGPLEX_API(sqlite3_bind_int64)
PGPLEX_API(sqlite3_bind_null)
PGPLEX_API(sqlite3_bind_text)
PGPLEX_API(sqlite3_bind_text64)
PGPLEX_API(sqlite3_bind_value)
PGPLEX_API(sqlite3_bind_zeroblob)
PGPLEX_API(sqlite3_clear_bindings)
PGPLEX_API(sqlite3_create_function)
PGPLEX_API(sqlite3_create_function_v2)
PGPLEX_API(sqlite3_create_window_function)
PGPLEX_API(sqlite3_create_collation)
PGPLEX_API(sqlite3_create_collation_v2)
PGPLEX_API(sqlite3_create_module)
PGPLEX_API(sqlite3_create_module_v2)
PGPLEX_API(sqlite3_collation_needed)
PGPLEX_API(sqlite3_backup_init)
PGPLEX_API(sqlite3_deserialize)
PGPLEX_API(sqlite3_load_extension)
PGPLEX_API(sqlite3_column_blob)
PGPLEX_API(sqlite3_column_bytes)
PGPLEX_API(sqlite3_column_double)
PGPLEX_API(sqlite3_column_int)
PGPLEX_API(sqlite3_column_int64)
PGPLEX_API(sqlite3_column_text)
PGPLEX_API(sqlite3_column_type)
PGPLEX_API(sqlite3_column_value)
PGPLEX_API(sqlite3_data_count)
PGPLEX_API(sqlite3_stmt_busy)
PGPLEX_API(sqlite3_errmsg)
PGPLEX_API(sqlite3_errcode)
PGPLEX_API(sqlite3_extended_errcode)
PGPLEX_API(sqlite3_extended_result_codes)
PGPLEX_API(sqlite3_error_offset)
PGPLEX_API(sqlite3_changes)
PGPLEX_API(sqlite3_changes64)
PGPLEX_API(sqlite3_total_changes)
PGPLEX_API(sqlite3_total_changes64)
PGPLEX_API(sqlite3_last_insert_rowid)
PGPLEX_API(sqlite3_set_last_insert_rowid)
PGPLEX_API(sqlite3_interrupt)
PGPLEX_API(sqlite3_busy_timeout)
PGPLEX_API(sqlite3_busy_handler)

static void log_startup_once(void)
{
    static int done;
    if (__atomic_exchange_n(&done, 1, __ATOMIC_SEQ_CST)) return;
    PGLOG(PGL_INFO, "init", "pgplex %s loaded (SQLite %s, built for Plex %s, PostgreSQL routing %s)", PGPLEX_VERSION,
          sqlite3_libversion(), PGPLEX_PLEX_VERSION, pgx_route_path("/com.plexapp.plugins.library.db") ? "on" : "off");
}

/* ---- open / close ---- */

static void fail_fn(sqlite3_context *ctx, int n, sqlite3_value **v)
{
    (void)n;
    sqlite3_result_error(ctx, (const char *)sqlite3_value_text(v[0]), -1);
}

int sqlite3_open_v2(const char *filename, sqlite3 **ppDb, int flags, const char *zVfs)
{
    log_startup_once();
    int rc = pgplex_real_sqlite3_open_v2(filename, ppDb, flags, zVfs);
    pgx_trace_open(filename, flags, ppDb ? *ppDb : NULL, rc);
    int which = rc == SQLITE_OK ? pgx_route_path(filename) : PGX_DB_NONE;
    if (which != PGX_DB_NONE) {
        char *err = NULL;
        int arc = pgx_conn_attach(*ppDb, which, &err);
        if (arc != SQLITE_OK) {
            /* SQLite reports open errors through a handle: hand back one that carries the message */
            pgplex_real_sqlite3_close_v2(*ppDb);
            *ppDb = NULL;
            pgplex_real_sqlite3_open_v2(":memory:", ppDb, SQLITE_OPEN_READWRITE, NULL);
            if (*ppDb) {
                char *q = sqlite3_mprintf("SELECT pgplex_fail(%Q)", err ? err : "pgplex: open failed");
                pgplex_real_sqlite3_create_function(*ppDb, "pgplex_fail", 1, SQLITE_UTF8, NULL, fail_fn, NULL, NULL);
                pgplex_real_sqlite3_exec(*ppDb, q, NULL, NULL, NULL);   /* leaves the message in errmsg */
                sqlite3_free(q);
            }
            free(err);
            return arc;
        }
        if (flags & SQLITE_OPEN_EXRESCODE) pgx_conn_set_extended(pgx_conn_of(*ppDb), 1);
    }
    return rc;
}

int sqlite3_open(const char *filename, sqlite3 **ppDb)
{
    return sqlite3_open_v2(filename, ppDb, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL);
}

int sqlite3_close(sqlite3 *db)
{
    pgx_conn_detach(db);
    return pgplex_real_sqlite3_close(db);
}

int sqlite3_close_v2(sqlite3 *db)
{
    pgx_conn_detach(db);
    return pgplex_real_sqlite3_close_v2(db);
}

/* ---- prepare / step ---- */

int sqlite3_prepare_v3(sqlite3 *db, const char *zSql, int nByte, unsigned int prepFlags, sqlite3_stmt **ppStmt,
                       const char **pzTail)
{
    pgx_conn *c = pgx_conn_of(db);
    if (c) pgx_conn_clear_error(c);
    const char *tail = NULL;
    int rc = pgplex_real_sqlite3_prepare_v3(db, zSql, nByte, prepFlags, ppStmt, &tail);
    if (pzTail) *pzTail = tail;
    if (rc == SQLITE_OK && ppStmt && *ppStmt) {
        if (c) {
            int n = tail ? (int)(tail - zSql) : nByte;
            int prc = pgx_prepare(c, *ppStmt, zSql, n);
            if (prc != SQLITE_OK) {
                pgplex_real_sqlite3_finalize(*ppStmt);
                *ppStmt = NULL;
                return prc;
            }
        }
        pgx_trace_prepared(*ppStmt);
    } else if (rc != SQLITE_OK && pgplex_log_on(PGL_WARN)) {
        pgplex_logf(PGL_WARN, "sqlite", "prepare failed on %s: %s (rc=%d) sql=%.*s", pgx_db_basename(db),
                    pgplex_real_sqlite3_errmsg(db), rc, pgx_sql_log_len(nByte), zSql ? zSql : "");
    }
    return rc;
}

int sqlite3_prepare_v2(sqlite3 *db, const char *zSql, int nByte, sqlite3_stmt **ppStmt, const char **pzTail)
{
    return sqlite3_prepare_v3(db, zSql, nByte, 0, ppStmt, pzTail);
}

int sqlite3_prepare(sqlite3 *db, const char *zSql, int nByte, sqlite3_stmt **ppStmt, const char **pzTail)
{
    /* the legacy interface only differs in how step reports errors; route like v2 */
    return sqlite3_prepare_v3(db, zSql, nByte, 0, ppStmt, pzTail);
}

int sqlite3_step(sqlite3_stmt *s)
{
    pgx_stmt *p = pgx_stmt_of(s);
    if (p) return pgx_conn_mask(pgx_conn_of(sqlite3_db_handle(s)), pgx_step(p));
    pgx_conn *c = pgx_conn_of(sqlite3_db_handle(s));
    if (c) pgx_conn_clear_error(c);
    int rc = pgplex_real_sqlite3_step(s);
    pgx_trace_step(s, rc);
    return rc;
}

int sqlite3_reset(sqlite3_stmt *s)
{
    pgx_stmt *p = pgx_stmt_of(s);
    if (p) {
        int rc = pgx_reset(p);
        pgplex_real_sqlite3_reset(s);
        return pgx_conn_mask(pgx_conn_of(sqlite3_db_handle(s)), rc);
    }
    pgx_trace_reset(s, 0);
    return pgplex_real_sqlite3_reset(s);
}

int sqlite3_finalize(sqlite3_stmt *s)
{
    pgx_stmt *p = pgx_stmt_of(s);
    if (p) {
        pgx_conn *c = pgx_conn_of(sqlite3_db_handle(s));
        int rc = pgx_reset(p);
        pgx_finalize(p);
        pgplex_real_sqlite3_finalize(s);
        return pgx_conn_mask(c, rc);
    }
    pgx_trace_reset(s, 1);
    return pgplex_real_sqlite3_finalize(s);
}

/* SQLite's exec calls the real prepare internally, which would bypass routing: same loop here. */
int sqlite3_exec(sqlite3 *db, const char *sql, int (*cb)(void *, int, char **, char **), void *arg, char **errmsg)
{
    uint64_t t0 = pgplex_now_us();
    if (errmsg) *errmsg = NULL;
    if (!sql) sql = "";
    int rc = SQLITE_OK;
    const char *rest = sql;
    while (rc == SQLITE_OK && rest && rest[0]) {
        sqlite3_stmt *st = NULL;
        const char *tail = NULL;
        rc = sqlite3_prepare_v2(db, rest, -1, &st, &tail);
        if (rc != SQLITE_OK) break;
        rest = tail;
        if (!st) continue;   /* only whitespace or comments */
        int ncol = sqlite3_column_count(st);
        char **cols = NULL;
        for (;;) {
            rc = sqlite3_step(st);
            if (rc != SQLITE_ROW) break;
            if (!cb) continue;
            if (!cols) {
                cols = sqlite3_malloc64(sizeof(char *) * (size_t)(2 * ncol + 1));
                if (!cols) { rc = SQLITE_NOMEM; break; }
                for (int i = 0; i < ncol; i++) cols[i] = (char *)sqlite3_column_name(st, i);
            }
            int oom = 0;
            for (int i = 0; i < ncol; i++) {
                cols[ncol + i] = (char *)sqlite3_column_text(st, i);
                if (!cols[ncol + i] && sqlite3_column_type(st, i) != SQLITE_NULL) oom = 1;
            }
            if (oom) { rc = SQLITE_NOMEM; break; }
            if (cb(arg, ncol, &cols[ncol], cols)) { rc = SQLITE_ABORT; break; }
        }
        sqlite3_free(cols);
        if (rc == SQLITE_ABORT) {
            sqlite3_finalize(st);
            if (errmsg) *errmsg = sqlite3_mprintf("%s", sqlite3_errstr(SQLITE_ABORT));
            pgx_trace_exec(db, sql, rc, pgplex_now_us() - t0);
            return SQLITE_ABORT;
        }
        if (rc == SQLITE_DONE) {
            rc = sqlite3_finalize(st);
        } else {
            /* keep the step error: finalize would report it again, errmsg must stay */
            sqlite3_finalize(st);
        }
    }
    if (rc != SQLITE_OK && errmsg) *errmsg = sqlite3_mprintf("%s", sqlite3_errmsg(db));
    pgx_trace_exec(db, sql, rc, pgplex_now_us() - t0);
    return rc;
}

/* ---- binds: always bound on the shadow statement as well (keeps SQLite's destructor rules,
 * range checks and sqlite3_expanded_sql working) ---- */

#define BIND(call, ...)                                                   \
    int rc = call;                                                        \
    if (rc == SQLITE_OK) {                                                \
        pgx_stmt *p = pgx_stmt_of(s);                                     \
        if (p) rc = pgx_bind(p, i, __VA_ARGS__);                          \
    }                                                                     \
    return rc;

int sqlite3_bind_blob(sqlite3_stmt *s, int i, const void *v, int n, void (*d)(void *))
{
    pgx_trace_bind(s, i, v ? SQLITE_BLOB : SQLITE_NULL, 0, 0, v, n);
    BIND(pgplex_real_sqlite3_bind_blob(s, i, v, n, d), v ? SQLITE_BLOB : SQLITE_NULL, 0, 0, v, n, NULL)
}
int sqlite3_bind_blob64(sqlite3_stmt *s, int i, const void *v, sqlite3_uint64 n, void (*d)(void *))
{
    pgx_trace_bind(s, i, v ? SQLITE_BLOB : SQLITE_NULL, 0, 0, v, (int64_t)n);
    BIND(pgplex_real_sqlite3_bind_blob64(s, i, v, n, d), v ? SQLITE_BLOB : SQLITE_NULL, 0, 0, v, (int64_t)n, NULL)
}
int sqlite3_bind_double(sqlite3_stmt *s, int i, double v)
{
    pgx_trace_bind(s, i, SQLITE_FLOAT, 0, v, NULL, 0);
    BIND(pgplex_real_sqlite3_bind_double(s, i, v), SQLITE_FLOAT, 0, v, NULL, 0, NULL)
}
int sqlite3_bind_int(sqlite3_stmt *s, int i, int v)
{
    pgx_trace_bind(s, i, SQLITE_INTEGER, v, 0, NULL, 0);
    BIND(pgplex_real_sqlite3_bind_int(s, i, v), SQLITE_INTEGER, v, 0, NULL, 0, NULL)
}
int sqlite3_bind_int64(sqlite3_stmt *s, int i, sqlite3_int64 v)
{
    pgx_trace_bind(s, i, SQLITE_INTEGER, v, 0, NULL, 0);
    BIND(pgplex_real_sqlite3_bind_int64(s, i, v), SQLITE_INTEGER, v, 0, NULL, 0, NULL)
}
int sqlite3_bind_null(sqlite3_stmt *s, int i)
{
    pgx_trace_bind(s, i, SQLITE_NULL, 0, 0, NULL, 0);
    BIND(pgplex_real_sqlite3_bind_null(s, i), SQLITE_NULL, 0, 0, NULL, 0, NULL)
}
int sqlite3_bind_text(sqlite3_stmt *s, int i, const char *v, int n, void (*d)(void *))
{
    pgx_trace_bind(s, i, v ? SQLITE_TEXT : SQLITE_NULL, 0, 0, v, n);
    BIND(pgplex_real_sqlite3_bind_text(s, i, v, n, d), v ? SQLITE_TEXT : SQLITE_NULL, 0, 0, v, n, NULL)
}
int sqlite3_bind_text64(sqlite3_stmt *s, int i, const char *v, sqlite3_uint64 n, void (*d)(void *), unsigned char enc)
{
    pgx_trace_bind(s, i, v ? SQLITE_TEXT : SQLITE_NULL, 0, 0, v, (int64_t)n);
    /* shortcut: assumes UTF-8; Plex binds no UTF-16 text (it does not import bind_text16) */
    BIND(pgplex_real_sqlite3_bind_text64(s, i, v, n, d, enc), v ? SQLITE_TEXT : SQLITE_NULL, 0, 0, v, (int64_t)n, NULL)
}
int sqlite3_bind_value(sqlite3_stmt *s, int i, const sqlite3_value *v)
{
    sqlite3_value *vv = (sqlite3_value *)v;
    int t = sqlite3_value_type(vv);
    int64_t iv = 0;
    double dv = 0;
    const void *pv = NULL;
    int64_t n = 0;
    if (t == SQLITE_INTEGER) iv = sqlite3_value_int64(vv);
    else if (t == SQLITE_FLOAT) dv = sqlite3_value_double(vv);
    else if (t == SQLITE_TEXT) { pv = sqlite3_value_text(vv); n = sqlite3_value_bytes(vv); }
    else if (t == SQLITE_BLOB) { pv = sqlite3_value_blob(vv); n = sqlite3_value_bytes(vv); }
    else t = SQLITE_NULL;
    pgx_trace_bind(s, i, t, iv, dv, pv, n);
    BIND(pgplex_real_sqlite3_bind_value(s, i, v), t, iv, dv, pv, n, NULL)
}
int sqlite3_bind_zeroblob(sqlite3_stmt *s, int i, int n)
{
    pgx_trace_bind(s, i, SQLITE_BLOB, 0, 0, NULL, n);
    BIND(pgplex_real_sqlite3_bind_zeroblob(s, i, n), SQLITE_BLOB, 0, 0, NULL, n, NULL)
}
int sqlite3_clear_bindings(sqlite3_stmt *s)
{
    pgx_trace_clear_bindings(s);
    pgx_stmt *p = pgx_stmt_of(s);
    if (p) pgx_clear_bindings(p);
    return pgplex_real_sqlite3_clear_bindings(s);
}

/* ---- results ---- */

#define COL(realcall, pgcall)          \
    pgx_stmt *p = pgx_stmt_of(s);      \
    if (p) return pgcall;              \
    return realcall;

const void *sqlite3_column_blob(sqlite3_stmt *s, int i) { COL(pgplex_real_sqlite3_column_blob(s, i), pgx_column_blob(p, i)) }
int sqlite3_column_bytes(sqlite3_stmt *s, int i) { COL(pgplex_real_sqlite3_column_bytes(s, i), pgx_column_bytes(p, i)) }
double sqlite3_column_double(sqlite3_stmt *s, int i) { COL(pgplex_real_sqlite3_column_double(s, i), pgx_column_double(p, i)) }
int sqlite3_column_int(sqlite3_stmt *s, int i) { COL(pgplex_real_sqlite3_column_int(s, i), (int)pgx_column_int64(p, i)) }
sqlite3_int64 sqlite3_column_int64(sqlite3_stmt *s, int i) { COL(pgplex_real_sqlite3_column_int64(s, i), pgx_column_int64(p, i)) }
const unsigned char *sqlite3_column_text(sqlite3_stmt *s, int i) { COL(pgplex_real_sqlite3_column_text(s, i), pgx_column_text(p, i)) }
int sqlite3_column_type(sqlite3_stmt *s, int i) { COL(pgplex_real_sqlite3_column_type(s, i), pgx_column_type(p, i)) }
sqlite3_value *sqlite3_column_value(sqlite3_stmt *s, int i) { COL(pgplex_real_sqlite3_column_value(s, i), pgx_column_value(p, i)) }
int sqlite3_data_count(sqlite3_stmt *s) { COL(pgplex_real_sqlite3_data_count(s), pgx_data_count(p)) }
int sqlite3_stmt_busy(sqlite3_stmt *s) { COL(pgplex_real_sqlite3_stmt_busy(s), pgx_busy(p)) }

/* ---- handle state ---- */

#define CONN_OR_REAL(realcall, pgcall)                        \
    pgx_conn *c = pgx_conn_of(db);                            \
    if (c && pgx_conn_has_error(c)) return pgcall;            \
    return realcall;

const char *sqlite3_errmsg(sqlite3 *db) { CONN_OR_REAL(pgplex_real_sqlite3_errmsg(db), pgx_conn_errmsg(c)) }
int sqlite3_errcode(sqlite3 *db) { CONN_OR_REAL(pgplex_real_sqlite3_errcode(db), pgx_conn_mask(c, pgx_conn_errcode(c))) }

int sqlite3_extended_result_codes(sqlite3 *db, int onoff)
{
    pgx_conn *c = pgx_conn_of(db);
    if (c) pgx_conn_set_extended(c, onoff != 0);
    return pgplex_real_sqlite3_extended_result_codes(db, onoff);
}
int sqlite3_extended_errcode(sqlite3 *db) { CONN_OR_REAL(pgplex_real_sqlite3_extended_errcode(db), pgx_conn_errcode(c)) }
int sqlite3_error_offset(sqlite3 *db) { CONN_OR_REAL(pgplex_real_sqlite3_error_offset(db), -1) }

/* Routed handles: counters come from PG; the shadow's own only move for local statements. */
int sqlite3_changes(sqlite3 *db) { return (int)sqlite3_changes64(db); }
sqlite3_int64 sqlite3_changes64(sqlite3 *db)
{
    pgx_conn *c = pgx_conn_of(db);
    return c ? pgx_conn_changes(c) : pgplex_real_sqlite3_changes64(db);
}
int sqlite3_total_changes(sqlite3 *db) { return (int)sqlite3_total_changes64(db); }
sqlite3_int64 sqlite3_total_changes64(sqlite3 *db)
{
    pgx_conn *c = pgx_conn_of(db);
    sqlite3_int64 local = pgplex_real_sqlite3_total_changes64(db);
    return c ? pgx_conn_total_changes(c) + local : local;
}
sqlite3_int64 sqlite3_last_insert_rowid(sqlite3 *db)
{
    pgx_conn *c = pgx_conn_of(db);
    return c ? pgx_conn_last_rowid(c) : pgplex_real_sqlite3_last_insert_rowid(db);
}
void sqlite3_set_last_insert_rowid(sqlite3 *db, sqlite3_int64 v)
{
    pgx_conn *c = pgx_conn_of(db);
    if (c) pgx_conn_set_last_rowid(c, v);
    pgplex_real_sqlite3_set_last_insert_rowid(db, v);
}
void sqlite3_interrupt(sqlite3 *db)
{
    pgx_conn *c = pgx_conn_of(db);
    if (c) pgx_conn_interrupt(c);
    pgplex_real_sqlite3_interrupt(db);
}
int sqlite3_busy_timeout(sqlite3 *db, int ms)
{
    pgx_conn *c = pgx_conn_of(db);
    if (c) pgx_conn_busy_timeout(c, ms);
    return pgplex_real_sqlite3_busy_timeout(db, ms);
}
int sqlite3_busy_handler(sqlite3 *db, int (*h)(void *, int), void *arg)
{
    pgx_conn *c = pgx_conn_of(db);
    if (c) pgx_conn_busy_handler(c, h, arg);
    return pgplex_real_sqlite3_busy_handler(db, h, arg);
}

/* ---- registrations: logged so we know which custom functions/collations Plex relies on ---- */
int sqlite3_create_function(sqlite3 *db, const char *name, int nArg, int enc, void *app,
                            void (*xFunc)(sqlite3_context *, int, sqlite3_value **),
                            void (*xStep)(sqlite3_context *, int, sqlite3_value **), void (*xFinal)(sqlite3_context *))
{
    int rc = pgplex_real_sqlite3_create_function(db, name, nArg, enc, app, xFunc, xStep, xFinal);
    pgx_trace_reg(db, xStep ? "aggregate" : "function", name, nArg, rc);
    return rc;
}
int sqlite3_create_function_v2(sqlite3 *db, const char *name, int nArg, int enc, void *app,
                               void (*xFunc)(sqlite3_context *, int, sqlite3_value **),
                               void (*xStep)(sqlite3_context *, int, sqlite3_value **),
                               void (*xFinal)(sqlite3_context *), void (*xDestroy)(void *))
{
    int rc = pgplex_real_sqlite3_create_function_v2(db, name, nArg, enc, app, xFunc, xStep, xFinal, xDestroy);
    pgx_trace_reg(db, xStep ? "aggregate" : "function", name, nArg, rc);
    return rc;
}
int sqlite3_create_window_function(sqlite3 *db, const char *name, int nArg, int enc, void *app,
                                   void (*xStep)(sqlite3_context *, int, sqlite3_value **),
                                   void (*xFinal)(sqlite3_context *), void (*xValue)(sqlite3_context *),
                                   void (*xInverse)(sqlite3_context *, int, sqlite3_value **),
                                   void (*xDestroy)(void *))
{
    int rc = pgplex_real_sqlite3_create_window_function(db, name, nArg, enc, app, xStep, xFinal, xValue, xInverse,
                                                        xDestroy);
    pgx_trace_reg(db, "window", name, nArg, rc);
    return rc;
}
int sqlite3_create_collation(sqlite3 *db, const char *name, int enc, void *arg,
                             int (*cmp)(void *, int, const void *, int, const void *))
{
    int rc = pgplex_real_sqlite3_create_collation(db, name, enc, arg, cmp);
    pgx_trace_reg(db, "collation", name, -1, rc);
    return rc;
}
int sqlite3_create_collation_v2(sqlite3 *db, const char *name, int enc, void *arg,
                                int (*cmp)(void *, int, const void *, int, const void *), void (*d)(void *))
{
    int rc = pgplex_real_sqlite3_create_collation_v2(db, name, enc, arg, cmp, d);
    pgx_trace_reg(db, "collation", name, -1, rc);
    return rc;
}
int sqlite3_create_module(sqlite3 *db, const char *name, const sqlite3_module *m, void *aux)
{
    int rc = pgplex_real_sqlite3_create_module(db, name, m, aux);
    pgx_trace_reg(db, "module", name, -1, rc);
    return rc;
}
int sqlite3_create_module_v2(sqlite3 *db, const char *name, const sqlite3_module *m, void *aux, void (*d)(void *))
{
    int rc = pgplex_real_sqlite3_create_module_v2(db, name, m, aux, d);
    pgx_trace_reg(db, "module", name, -1, rc);
    return rc;
}
int sqlite3_collation_needed(sqlite3 *db, void *arg, void (*cb)(void *, sqlite3 *, int, const char *))
{
    int rc = pgplex_real_sqlite3_collation_needed(db, arg, cb);
    pgx_trace_reg(db, "collation_needed", "", -1, rc);
    return rc;
}
sqlite3_backup *sqlite3_backup_init(sqlite3 *dst, const char *dstName, sqlite3 *src, const char *srcName)
{
    if (pgx_conn_of(src))
        PGLOG(PGL_WARN, "sqlite", "backup of routed database %s copies only the schema shadow; back up PostgreSQL instead",
              pgx_db_basename(src));
    else if (pgplex_log_on(PGL_DEBUG))
        pgplex_logf(PGL_DEBUG, "sqlite", "backup_init %s(%s) -> %s(%s)", pgx_db_basename(src), srcName,
                    pgx_db_basename(dst), dstName);
    return pgplex_real_sqlite3_backup_init(dst, dstName, src, srcName);
}
int sqlite3_deserialize(sqlite3 *db, const char *schema, unsigned char *data, sqlite3_int64 sz, sqlite3_int64 buf,
                        unsigned flags)
{
    PGLOG(PGL_DEBUG, "sqlite", "deserialize into %s (%lld bytes)", pgx_db_basename(db), (long long)sz);
    return pgplex_real_sqlite3_deserialize(db, schema, data, sz, buf, flags);
}
int sqlite3_load_extension(sqlite3 *db, const char *file, const char *proc, char **err)
{
    int rc = pgplex_real_sqlite3_load_extension(db, file, proc, err);
    PGLOG(PGL_INFO, "sqlite", "load_extension %s (%s) rc=%d", file ? file : "", proc ? proc : "", rc);
    return rc;
}
