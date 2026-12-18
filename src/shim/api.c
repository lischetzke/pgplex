/* Public SQLite entry points that pgplex intercepts.
 * SPDX-License-Identifier: LGPL-3.0-only */
#include "shim/real.h"
#include "shim/trace.h"
#include "common/log.h"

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

static void log_startup_once(void)
{
    static int done;
    if (__atomic_exchange_n(&done, 1, __ATOMIC_SEQ_CST)) return;
    PGLOG(PGL_INFO, "init", "pgplex %s loaded (SQLite %s, built for Plex %s)", PGPLEX_VERSION, sqlite3_libversion(),
          PGPLEX_PLEX_VERSION);
}

int sqlite3_open_v2(const char *filename, sqlite3 **ppDb, int flags, const char *zVfs)
{
    log_startup_once();
    int rc = pgplex_real_sqlite3_open_v2(filename, ppDb, flags, zVfs);
    pgx_trace_open(filename, flags, ppDb ? *ppDb : NULL, rc);
    return rc;
}

int sqlite3_open(const char *filename, sqlite3 **ppDb)
{
    return sqlite3_open_v2(filename, ppDb, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL);
}

int sqlite3_close(sqlite3 *db) { return pgplex_real_sqlite3_close(db); }
int sqlite3_close_v2(sqlite3 *db) { return pgplex_real_sqlite3_close_v2(db); }

int sqlite3_prepare_v3(sqlite3 *db, const char *zSql, int nByte, unsigned int prepFlags, sqlite3_stmt **ppStmt,
                       const char **pzTail)
{
    int rc = pgplex_real_sqlite3_prepare_v3(db, zSql, nByte, prepFlags, ppStmt, pzTail);
    if (rc == SQLITE_OK && ppStmt && *ppStmt) pgx_trace_prepared(*ppStmt);
    else if (rc != SQLITE_OK && pgplex_log_on(PGL_WARN))
        pgplex_logf(PGL_WARN, "sqlite", "prepare failed on %s: %s (rc=%d) sql=%.*s", pgx_db_basename(db),
                    sqlite3_errmsg(db), rc, nByte < 0 ? 4000 : (nByte > 4000 ? 4000 : nByte), zSql ? zSql : "");
    return rc;
}

int sqlite3_prepare_v2(sqlite3 *db, const char *zSql, int nByte, sqlite3_stmt **ppStmt, const char **pzTail)
{
    return sqlite3_prepare_v3(db, zSql, nByte, 0, ppStmt, pzTail);
}

int sqlite3_prepare(sqlite3 *db, const char *zSql, int nByte, sqlite3_stmt **ppStmt, const char **pzTail)
{
    /* legacy prepare differs only in error reporting from step; keep the real one */
    int rc = pgplex_real_sqlite3_prepare(db, zSql, nByte, ppStmt, pzTail);
    if (rc == SQLITE_OK && ppStmt && *ppStmt) pgx_trace_prepared(*ppStmt);
    return rc;
}

int sqlite3_step(sqlite3_stmt *s)
{
    int rc = pgplex_real_sqlite3_step(s);
    pgx_trace_step(s, rc);
    return rc;
}

int sqlite3_reset(sqlite3_stmt *s)
{
    pgx_trace_reset(s, 0);
    return pgplex_real_sqlite3_reset(s);
}

int sqlite3_finalize(sqlite3_stmt *s)
{
    pgx_trace_reset(s, 1);
    return pgplex_real_sqlite3_finalize(s);
}

int sqlite3_exec(sqlite3 *db, const char *sql, int (*cb)(void *, int, char **, char **), void *arg, char **errmsg)
{
    uint64_t t0 = pgplex_now_us();
    int rc = pgplex_real_sqlite3_exec(db, sql, cb, arg, errmsg);
    pgx_trace_exec(db, sql, rc, pgplex_now_us() - t0);
    return rc;
}

/* ---- binds ---- */
int sqlite3_bind_blob(sqlite3_stmt *s, int i, const void *p, int n, void (*d)(void *))
{
    pgx_trace_bind(s, i, p ? SQLITE_BLOB : SQLITE_NULL, 0, 0, p, n);
    return pgplex_real_sqlite3_bind_blob(s, i, p, n, d);
}
int sqlite3_bind_blob64(sqlite3_stmt *s, int i, const void *p, sqlite3_uint64 n, void (*d)(void *))
{
    pgx_trace_bind(s, i, p ? SQLITE_BLOB : SQLITE_NULL, 0, 0, p, (int64_t)n);
    return pgplex_real_sqlite3_bind_blob64(s, i, p, n, d);
}
int sqlite3_bind_double(sqlite3_stmt *s, int i, double v)
{
    pgx_trace_bind(s, i, SQLITE_FLOAT, 0, v, NULL, 0);
    return pgplex_real_sqlite3_bind_double(s, i, v);
}
int sqlite3_bind_int(sqlite3_stmt *s, int i, int v)
{
    pgx_trace_bind(s, i, SQLITE_INTEGER, v, 0, NULL, 0);
    return pgplex_real_sqlite3_bind_int(s, i, v);
}
int sqlite3_bind_int64(sqlite3_stmt *s, int i, sqlite3_int64 v)
{
    pgx_trace_bind(s, i, SQLITE_INTEGER, v, 0, NULL, 0);
    return pgplex_real_sqlite3_bind_int64(s, i, v);
}
int sqlite3_bind_null(sqlite3_stmt *s, int i)
{
    pgx_trace_bind(s, i, SQLITE_NULL, 0, 0, NULL, 0);
    return pgplex_real_sqlite3_bind_null(s, i);
}
int sqlite3_bind_text(sqlite3_stmt *s, int i, const char *p, int n, void (*d)(void *))
{
    pgx_trace_bind(s, i, p ? SQLITE_TEXT : SQLITE_NULL, 0, 0, p, n);
    return pgplex_real_sqlite3_bind_text(s, i, p, n, d);
}
int sqlite3_bind_text64(sqlite3_stmt *s, int i, const char *p, sqlite3_uint64 n, void (*d)(void *), unsigned char enc)
{
    pgx_trace_bind(s, i, p ? SQLITE_TEXT : SQLITE_NULL, 0, 0, p, (int64_t)n);
    return pgplex_real_sqlite3_bind_text64(s, i, p, n, d, enc);
}
int sqlite3_bind_value(sqlite3_stmt *s, int i, const sqlite3_value *v)
{
    int t = sqlite3_value_type((sqlite3_value *)v);
    sqlite3_value *vv = (sqlite3_value *)v;
    if (t == SQLITE_INTEGER) pgx_trace_bind(s, i, t, sqlite3_value_int64(vv), 0, NULL, 0);
    else if (t == SQLITE_FLOAT) pgx_trace_bind(s, i, t, 0, sqlite3_value_double(vv), NULL, 0);
    else if (t == SQLITE_TEXT) pgx_trace_bind(s, i, t, 0, 0, sqlite3_value_text(vv), sqlite3_value_bytes(vv));
    else if (t == SQLITE_BLOB) pgx_trace_bind(s, i, t, 0, 0, sqlite3_value_blob(vv), sqlite3_value_bytes(vv));
    else pgx_trace_bind(s, i, SQLITE_NULL, 0, 0, NULL, 0);
    return pgplex_real_sqlite3_bind_value(s, i, v);
}
int sqlite3_bind_zeroblob(sqlite3_stmt *s, int i, int n)
{
    pgx_trace_bind(s, i, SQLITE_BLOB, 0, 0, NULL, n);
    return pgplex_real_sqlite3_bind_zeroblob(s, i, n);
}
int sqlite3_clear_bindings(sqlite3_stmt *s)
{
    pgx_trace_clear_bindings(s);
    return pgplex_real_sqlite3_clear_bindings(s);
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
    if (pgplex_log_on(PGL_DEBUG))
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
