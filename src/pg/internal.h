/* Engine internals shared by the files in src/pg.
 * SPDX-License-Identifier: LGPL-3.0-only */
#ifndef PGPLEX_PG_INTERNAL_H
#define PGPLEX_PG_INTERNAL_H
#include <pthread.h>
#include <stdint.h>
#include <libpq-fe.h>
#include "pg/engine.h"
#include "translate/translate.h"

/* PG prepared statement cache entry, per connection */
typedef struct pcache_ent {
    struct pcache_ent *next, *lru_prev, *lru_next;
    char *key;                 /* pg_sql + '\x01' + param type signature */
    char name[24];
    uint64_t hash;
} pcache_ent;

struct pgx_conn {
    sqlite3 *shadow;
    int which;                 /* PGX_DB_LIBRARY / PGX_DB_BLOBS */
    const char *dbtag;         /* "library" | "blobs" for logs/metrics */
    char *schema;              /* PG data schema */
    int64_t lock_key;          /* advisory lock key for the writer lock */
    PGconn *pg;
    pthread_mutex_t mu;        /* serialises use of pg (recursive) */

    /* transaction state */
    int in_txn;                /* PG transaction open */
    int have_lock;             /* writer lock held in this transaction */
    int txn_failed;            /* PG transaction is aborted (needs ROLLBACK) */
    int savepoint_depth;       /* Plex's own SAVEPOINTs (a SAVEPOINT outside a txn starts one) */
    int sp_started_txn;

    /* results */
    int err;                   /* extended SQLite code of the last failed call, 0 if none */
    char *errmsg;
    char sqlstate[6];          /* SQLSTATE of the last PostgreSQL error, "sqlite" for local ones */
    int64_t changes, total_changes, last_rowid;

    int extended;              /* sqlite3_extended_result_codes / SQLITE_OPEN_EXRESCODE */
    int busy_ms;
    int (*busy_cb)(void *, int);
    void *busy_arg;

    /* schema model, rebuilt when the shadow's schema_version changes */
    pgx_schema *schema_model;
    int schema_version;
    sqlite3_stmt *schema_version_stmt;

    /* prepared statements */
    pcache_ent *pc_buckets[256];
    pcache_ent *lru_head, *lru_tail;
    int pc_count;
    uint64_t pc_seq;
};

typedef struct {
    int type;                  /* SQLITE_INTEGER/FLOAT/TEXT/BLOB/NULL, 0 = unbound (NULL) */
    int64_t i;
    double d;
    char *p;                   /* owned copy of text (NUL-terminated) or blob */
    int64_t n;
} pgx_bindval;

struct pgx_stmt {
    sqlite3_stmt *ss;
    pgx_conn *c;
    pgx_translation tr;
    char *sql;                 /* original SQLite text of this statement */
    int ncols;                 /* visible columns (shadow column_count) */
    int nbind;
    pgx_bindval *binds;

    PGresult *res;
    int row, nrows;            /* row = current row index, -1 before first step */
    int started, finished;
    int last_rc;

    /* synthetic result (PRAGMAs pgplex answers itself) */
    int synth;
    int synth_rows;
    char **synth_vals;         /* synth_rows * ncols, NULL = SQL NULL */

    /* per-row caches, valid until the next step/reset */
    unsigned char **blob;      /* decoded bytea per column */
    int *blob_len;
    sqlite3_value **val;
};

/* conn.c */
void pgx_set_error(pgx_conn *c, int code, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
int pgx_error_from_pg(pgx_conn *c, PGresult *r, const char *what);
int pgx_ensure_pg(pgx_conn *c);
int pgx_exec_simple(pgx_conn *c, const char *sql, const char *what);
int pgx_take_writer_lock(pgx_conn *c);
int pgx_schema_refresh(pgx_conn *c);
int pgx_txn_begin(pgx_conn *c, int mode);
int pgx_txn_commit(pgx_conn *c);
int pgx_txn_rollback(pgx_conn *c);
void pgx_pc_forget(pgx_conn *c, int deallocate);
const char *pgx_prepared_name(pgx_conn *c, const char *pg_sql, int nparams, const Oid *types, int *rc);

/* integrity.c */
int pgx_integrity_check(pgx_conn *c, int quick, char ***rows, int *nrows);

#endif
