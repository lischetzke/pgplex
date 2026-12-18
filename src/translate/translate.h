/* SQLite SQL -> PostgreSQL SQL. See docs/DESIGN.md, section Translator.
 * Pure C11, no libpq/SQLite dependency, so it can be unit-tested and used by pgplex-migrate.
 * Thread-safety: a pgx_schema is immutable after building and may be shared by threads;
 * pgx_translate() is reentrant.
 * SPDX-License-Identifier: LGPL-3.0-only */
#ifndef PGPLEX_TRANSLATE_H
#define PGPLEX_TRANSLATE_H
#include <stddef.h>

/* ---- schema model ---- */

typedef struct pgx_schema pgx_schema;

pgx_schema *pgx_schema_new(void);
void pgx_schema_free(pgx_schema *s);
/* Add one sqlite_master row. type: table|index|view|trigger. sql may be NULL (auto-indexes).
 * Rows may arrive in any order; call pgx_schema_finish() after the last one.
 * Returns 0, or -1 and *err (malloc'd, caller frees) when the DDL cannot be understood. */
int pgx_schema_add(pgx_schema *s, const char *type, const char *name, const char *tbl_name, const char *sql,
                   char **err);
int pgx_schema_finish(pgx_schema *s, char **err);

/* Introspection used by the engine and pgplex-migrate. Names are matched case-insensitively. */
typedef enum {
    PGX_TABLE_ORDINARY,    /* lives in PostgreSQL */
    PGX_TABLE_FTS4,        /* emulated in PostgreSQL (docid + text columns) */
    PGX_TABLE_RTREE,       /* emulated in PostgreSQL */
    PGX_TABLE_LOCAL        /* stays in the shadow SQLite file: spellfix1, fts3tokenize, fts4 shadow tables, sqlite_* */
} pgx_table_kind;

typedef struct {
    const char *name;
    const char *decltype;  /* as declared in SQLite, may be "" */
    const char *pg_type;   /* bigint | double precision | text | bytea */
    int notnull;
    int pk;                /* 1-based position in the primary key, 0 if not part of it */
} pgx_column;

typedef struct {
    const char *name;
    pgx_table_kind kind;
    int ncols;
    const pgx_column *cols;
    const char *rowid_col;  /* PG column holding the SQLite rowid: the INTEGER PRIMARY KEY column, "docid" for fts4, "_rowid" otherwise */
    int has_hidden_rowid;   /* 1 when rowid_col is the hidden "_rowid" column */
} pgx_table;

const pgx_table *pgx_schema_table(const pgx_schema *s, const char *name);
int pgx_schema_ntables(const pgx_schema *s);
const pgx_table *pgx_schema_table_at(const pgx_schema *s, int i);

/* ---- translation ---- */

typedef enum {
    PGX_K_SELECT, PGX_K_INSERT, PGX_K_UPDATE, PGX_K_DELETE,
    PGX_K_DDL,
    PGX_K_BEGIN, PGX_K_COMMIT, PGX_K_ROLLBACK, PGX_K_SAVEPOINT, PGX_K_RELEASE, PGX_K_ROLLBACK_TO,
    PGX_K_PRAGMA, PGX_K_VACUUM, PGX_K_ANALYZE, PGX_K_REINDEX, PGX_K_ATTACH, PGX_K_DETACH,
    PGX_K_EXPLAIN, PGX_K_OTHER
} pgx_kind;

typedef enum {
    PGX_ROUTE_PG,          /* run pg_sql on PostgreSQL only */
    PGX_ROUTE_LOCAL,       /* run the original SQL on the shadow only (pg_sql is NULL) */
    PGX_ROUTE_BOTH,        /* run pg_sql on PostgreSQL, then the original SQL on the shadow */
    PGX_ROUTE_MIXED        /* reads PostgreSQL tables, writes local ones: run on the shadow with pgplex_remote vtabs */
} pgx_route;

typedef struct {
    pgx_kind kind;
    pgx_route route;
    int begin_mode;          /* PGX_K_BEGIN: 0 deferred, 1 immediate, 2 exclusive */
    int is_write;            /* modifies PostgreSQL data or schema */

    /* PostgreSQL statement(s). For DDL this may be several statements separated by ";\n" and
     * has no parameters (run with the simple query protocol). NULL for PGX_ROUTE_LOCAL and
     * PGX_ROUTE_MIXED (the original SQL runs on the shadow; pg_tables names what it reads). */
    char *pg_sql;
    int n_pg_params;
    int *param_map;          /* [n_pg_params]: $k+1 takes the value of SQLite parameter param_map[k] (1-based) */
    int n_sqlite_params;     /* highest SQLite parameter index used, matches sqlite3_bind_parameter_count */

    int rowid_col;           /* >= 0: 0-based result column carrying the inserted rowid (hidden from Plex) */
    int sets_rowid;          /* writes table's rowid column with explicit values: an identity sequence
                              * does not follow those, the engine advances it afterwards */
    char *table;             /* INSERT/UPDATE/DELETE target or DDL object, NULL otherwise */
    char **pg_tables;        /* NULL-terminated: PostgreSQL tables read or written (for MIXED: the ones to expose) */
    char *savepoint;         /* SAVEPOINT/RELEASE/ROLLBACK TO name */
    char *pragma;            /* PGX_K_PRAGMA: lower-case pragma name; pragma_arg: its argument or NULL */
    char *pragma_arg;
} pgx_translation;

typedef struct {
    /* fold DDL into pgplex.schema_objects bookkeeping statements (engine: 1, migrate tool: 1) */
    int emit_schema_objects;
} pgx_translate_opts;

/* Translates the first statement of sql (nbytes < 0: NUL-terminated). *tail (optional) is set to
 * the first byte after it, as in sqlite3_prepare. Returns 0 on success, -1 with *err (malloc'd)
 * when the statement cannot be translated; the message names the construct, e.g.
 * "unsupported: RAISE(FAIL) in trigger body". An empty statement (only whitespace/comments)
 * returns 0 with kind PGX_K_OTHER and route PGX_ROUTE_LOCAL. */
int pgx_translate(const pgx_schema *s, const char *sql, int nbytes, const pgx_translate_opts *opts,
                  pgx_translation *out, const char **tail, char **err);
void pgx_translation_free(pgx_translation *t);

/* SQLite type affinity of a declared type (SQLite's rules, section 3.1 of datatype3.html):
 * 'i' INTEGER, 't' TEXT, 'b' BLOB, 'r' REAL, 'n' NUMERIC. */
char pgx_affinity(const char *decltype);

#endif
