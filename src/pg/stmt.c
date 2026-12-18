/* Routed statements: translation, execution on PostgreSQL, results as SQLite values.
 * SPDX-License-Identifier: LGPL-3.0-only */
#include "pg/internal.h"
#include "telemetry/metrics.h"
#include "common/config.h"
#include "common/jbuf.h"
#include "common/log.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* PostgreSQL type OIDs (pg_type.h is server-side only) */
#define BOOLOID 16
#define BYTEAOID 17
#define INT8OID 20
#define INT2OID 21
#define INT4OID 23
#define TEXTOID 25
#define OIDOID 26
#define FLOAT4OID 700
#define FLOAT8OID 701
#define NUMERICOID 1700

/* ---- side table: shadow sqlite3_stmt* -> pgx_stmt* ---- */

#define STRIPES 64
static struct { pthread_mutex_t mu; pgx_stmt **slot; int cap, n; } tab[STRIPES];
static pthread_once_t tab_once = PTHREAD_ONCE_INIT;
static atomic_int n_stmts;

static void tab_init(void)
{
    for (int i = 0; i < STRIPES; i++) pthread_mutex_init(&tab[i].mu, NULL);
}
static unsigned stripe_of(const void *p) { return (unsigned)(((uintptr_t)p >> 4) * 2654435761u) % STRIPES; }

static int tab_put(pgx_stmt *s)
{
    pthread_once(&tab_once, tab_init);
    unsigned st = stripe_of(s->ss);
    pthread_mutex_lock(&tab[st].mu);
    if (tab[st].n == tab[st].cap) {
        int nc = tab[st].cap ? tab[st].cap * 2 : 16;
        pgx_stmt **ns = realloc(tab[st].slot, (size_t)nc * sizeof *ns);
        if (!ns) { pthread_mutex_unlock(&tab[st].mu); return -1; }
        tab[st].slot = ns;
        tab[st].cap = nc;
    }
    tab[st].slot[tab[st].n++] = s;
    pthread_mutex_unlock(&tab[st].mu);
    atomic_fetch_add(&n_stmts, 1);
    return 0;
}

static void tab_del(pgx_stmt *s)
{
    unsigned st = stripe_of(s->ss);
    pthread_mutex_lock(&tab[st].mu);
    for (int i = 0; i < tab[st].n; i++) {
        if (tab[st].slot[i] == s) {
            tab[st].slot[i] = tab[st].slot[--tab[st].n];
            atomic_fetch_sub(&n_stmts, 1);
            break;
        }
    }
    pthread_mutex_unlock(&tab[st].mu);
}

int pgx_any_stmts(void) { return atomic_load_explicit(&n_stmts, memory_order_relaxed) > 0; }

pgx_stmt *pgx_stmt_of(sqlite3_stmt *ss)
{
    if (!ss || !pgx_any_stmts()) return NULL;
    pthread_once(&tab_once, tab_init);
    unsigned st = stripe_of(ss);
    pgx_stmt *r = NULL;
    pthread_mutex_lock(&tab[st].mu);
    for (int i = 0; i < tab[st].n; i++)
        if (tab[st].slot[i]->ss == ss) { r = tab[st].slot[i]; break; }
    pthread_mutex_unlock(&tab[st].mu);
    return r;
}

/* ---- per-row caches ---- */

static void clear_row_cache(pgx_stmt *s)
{
    for (int i = 0; i < s->ncols; i++) {
        if (s->blob && s->blob[i]) { free(s->blob[i]); s->blob[i] = NULL; }
        if (s->val && s->val[i]) { sqlite3_value_free(s->val[i]); s->val[i] = NULL; }
    }
}

static void clear_result(pgx_stmt *s)
{
    clear_row_cache(s);
    if (s->res) PQclear(s->res);
    s->res = NULL;
    s->row = -1;
    s->nrows = 0;
}

/* ---- prepare ---- */

static int pragma_answered(const pgx_translation *t)
{
    return t->kind == PGX_K_PRAGMA && t->pragma &&
           (!strcmp(t->pragma, "integrity_check") || !strcmp(t->pragma, "quick_check") ||
            !strcmp(t->pragma, "journal_mode") || !strcmp(t->pragma, "wal_checkpoint"));
}

int pgx_prepare(pgx_conn *c, sqlite3_stmt *ss, const char *sql, int nbytes)
{
    pthread_mutex_lock(&c->mu);
    pgx_schema_refresh(c);
    pgx_translation tr;
    char *err = NULL;
    const char *tail = NULL;
    pgx_translate_opts opts = {.emit_schema_objects = 1};
    uint64_t t0 = pgplex_now_us();
    int rc = pgx_translate(c->schema_model, sql, nbytes, &opts, &tr, &tail, &err);
    uint64_t us = pgplex_now_us() - t0;
    pgx_metric_translate(c->dbtag, rc == 0, us);
    if (rc != 0) {
        pgx_set_error(c, SQLITE_ERROR, "pgplex: cannot translate statement: %s", err ? err : "unknown error");
        if (pgplex_log_on(PGL_ERROR)) {
            jbuf b;
            jb_init(&b);
            jb_kv_str(&b, "db", c->dbtag);
            jb_kv_str(&b, "error", err ? err : "");
            jb_key(&b, "sql");
            jb_json_str(&b, sql, nbytes);
            pgplex_log_event(PGL_ERROR, "translate", "translate_failed", NULL, b.p);
            jb_free(&b);
        }
        free(err);
        pthread_mutex_unlock(&c->mu);
        return SQLITE_ERROR;
    }
    if (tr.route == PGX_ROUTE_LOCAL && !pragma_answered(&tr)) {
        pgx_translation_free(&tr);
        pthread_mutex_unlock(&c->mu);
        return SQLITE_OK;   /* plain SQLite statement on the shadow */
    }
    if (tr.route == PGX_ROUTE_MIXED) {
        /* shortcut: runs on the shadow, so PG tables read as empty (Plex's spellfix rebuild only
         * loses suggestions); implement the pgplex_remote vtab when Plex needs more. */
        static int warned;
        if (!__atomic_exchange_n(&warned, 1, __ATOMIC_RELAXED))
            PGLOG(PGL_WARN, "translate", "statement mixing local and PostgreSQL tables runs locally: %.*s",
                  nbytes < 0 ? 300 : (nbytes > 300 ? 300 : nbytes), sql);
        pgx_translation_free(&tr);
        pthread_mutex_unlock(&c->mu);
        return SQLITE_OK;
    }
    pgx_stmt *s = calloc(1, sizeof *s);
    if (!s) { pgx_translation_free(&tr); pthread_mutex_unlock(&c->mu); return SQLITE_NOMEM; }
    s->ss = ss;
    s->c = c;
    s->tr = tr;
    size_t len = tail ? (size_t)(tail - sql) : (nbytes < 0 ? strlen(sql) : (size_t)nbytes);
    s->sql = malloc(len + 1);
    if (s->sql) { memcpy(s->sql, sql, len); s->sql[len] = 0; }
    s->ncols = sqlite3_column_count(ss);
    s->nbind = sqlite3_bind_parameter_count(ss);
    s->binds = s->nbind ? calloc((size_t)s->nbind, sizeof(pgx_bindval)) : NULL;
    if (s->ncols) {
        s->blob = calloc((size_t)s->ncols, sizeof *s->blob);
        s->blob_len = calloc((size_t)s->ncols, sizeof *s->blob_len);
        s->val = calloc((size_t)s->ncols, sizeof *s->val);
    }
    s->row = -1;
    if ((s->nbind && !s->binds) || (s->ncols && (!s->blob || !s->blob_len || !s->val)) || tab_put(s)) {
        pgx_finalize(s);
        pthread_mutex_unlock(&c->mu);
        return SQLITE_NOMEM;
    }
    if (pgplex_log_on(PGL_TRACE)) {
        jbuf b;
        jb_init(&b);
        jb_kv_str(&b, "db", c->dbtag);
        jb_kv_int(&b, "route", tr.route);
        jb_kv_int(&b, "kind", tr.kind);
        jb_kv_int(&b, "translate_us", (int64_t)us);
        jb_kv_str(&b, "sql", s->sql);
        jb_kv_str(&b, "pg_sql", tr.pg_sql);
        pgplex_log_event(PGL_TRACE, "translate", "prepared", NULL, b.p);
        jb_free(&b);
    }
    pthread_mutex_unlock(&c->mu);
    return SQLITE_OK;
}

/* ---- binds ---- */

int pgx_bind(pgx_stmt *s, int idx, int type, int64_t i, double d, const void *p, int64_t n, void (*del)(void *))
{
    (void)del;   /* the caller bound the value on the shadow statement too; SQLite owns del */
    if (idx < 1 || idx > s->nbind) return SQLITE_RANGE;
    pgx_bindval *b = &s->binds[idx - 1];
    free(b->p);
    memset(b, 0, sizeof *b);
    b->type = type;
    b->i = i;
    b->d = d;
    if (type == SQLITE_TEXT || type == SQLITE_BLOB) {
        if (!p && type == SQLITE_BLOB && n > 0) {          /* zeroblob */
            b->p = calloc((size_t)n + 1, 1);
        } else {
            if (type == SQLITE_TEXT && n < 0) n = (int64_t)strlen(p);
            b->p = malloc((size_t)n + 1);
            if (b->p) { if (n) memcpy(b->p, p, (size_t)n); b->p[n] = 0; }
        }
        if (!b->p) { b->type = SQLITE_NULL; return SQLITE_NOMEM; }
        b->n = n;
        if (type == SQLITE_TEXT && memchr(b->p, 0, (size_t)n)) b->n = (int64_t)strlen(b->p);   /* PG text cannot hold NUL */
    }
    return SQLITE_OK;
}

int pgx_clear_bindings(pgx_stmt *s)
{
    for (int i = 0; i < s->nbind; i++) {
        free(s->binds[i].p);
        memset(&s->binds[i], 0, sizeof(pgx_bindval));
    }
    return SQLITE_OK;
}

/* ---- execution ---- */

static int retryable_type_error(const char *st)
{
    return st && (!strcmp(st, "42P18") || !strcmp(st, "42804") || !strcmp(st, "42725") || !strcmp(st, "42883") ||
                  !strcmp(st, "22P02"));
}

/* "cached plan must not change result type": a table changed under a cached statement
 * (Plex's migrations add columns; another process may have run the DDL) */
static int stale_plan(const char *st) { return st && !strcmp(st, "0A000"); }

static Oid bind_oid(const pgx_bindval *b, int typed)
{
    switch (b->type) {
    case SQLITE_BLOB: return BYTEAOID;
    case SQLITE_INTEGER: return typed ? INT8OID : 0;
    case SQLITE_FLOAT: return typed ? FLOAT8OID : 0;
    case SQLITE_TEXT: return typed ? TEXTOID : 0;
    default: return 0;
    }
}

/* One attempt: prepare (cached) and execute. Returns the result or NULL with *rc set. */
static PGresult *run_once(pgx_stmt *s, int typed, int *rc, const char **sqlstate)
{
    pgx_conn *c = s->c;
    int np = s->tr.n_pg_params;
    Oid types[np > 0 ? np : 1];
    const char *vals[np > 0 ? np : 1];
    int lens[np > 0 ? np : 1], fmts[np > 0 ? np : 1];
    char numbuf[np > 0 ? np : 1][32];
    static const pgx_bindval null_bind;
    for (int k = 0; k < np; k++) {
        int si = s->tr.param_map[k];
        const pgx_bindval *b = (si >= 1 && si <= s->nbind) ? &s->binds[si - 1] : &null_bind;
        types[k] = bind_oid(b, typed);
        fmts[k] = 0;
        lens[k] = 0;
        switch (b->type) {
        case SQLITE_INTEGER:
            snprintf(numbuf[k], sizeof numbuf[k], "%lld", (long long)b->i);
            vals[k] = numbuf[k];
            break;
        case SQLITE_FLOAT:
            snprintf(numbuf[k], sizeof numbuf[k], "%.17g", b->d);
            vals[k] = numbuf[k];
            break;
        case SQLITE_TEXT: vals[k] = b->p; break;
        case SQLITE_BLOB: vals[k] = b->p; lens[k] = (int)b->n; fmts[k] = 1; pgx_metric_blob_bytes(c->dbtag, b->n, 0); break;
        default: vals[k] = NULL;
        }
    }
    *sqlstate = NULL;
    const char *name = pgx_prepared_name(c, s->tr.pg_sql, np, types, rc);
    if (!name) return NULL;
    PGresult *r = PQexecPrepared(c->pg, name, np, vals, lens, fmts, 0);
    ExecStatusType st = PQresultStatus(r);
    if (st == PGRES_TUPLES_OK || st == PGRES_COMMAND_OK) return r;
    *sqlstate = PQresultErrorField(r, PG_DIAG_SQLSTATE);
    if (stale_plan(*sqlstate)) *rc = SQLITE_SCHEMA;   /* run_protected prepares again */
    else if (typed || !retryable_type_error(*sqlstate)) *rc = pgx_error_from_pg(c, r, "execute");
    else *rc = SQLITE_ERROR;
    PQclear(r);
    return NULL;
}

/* Statement inside a PG transaction: protect it with a savepoint so a failure does not abort the
 * transaction (SQLite keeps it usable). Outside a transaction: run directly. */
static PGresult *run_protected(pgx_stmt *s, int *rc)
{
    pgx_conn *c = s->c;
    int sp = c->in_txn;
    if (sp && (*rc = pgx_exec_simple(c, "SAVEPOINT pgplex_s", "savepoint"))) return NULL;
    const char *state = NULL;
    PGresult *r = run_once(s, 0, rc, &state);
    if (!r && *rc == SQLITE_SCHEMA) {
        if (sp) pgx_exec_simple(c, "ROLLBACK TO SAVEPOINT pgplex_s", "rollback to savepoint");
        PGLOG(PGL_DEBUG, "pg", "schema changed under cached statements: preparing again");
        pgx_pc_forget(c, 1);
        r = run_once(s, 0, rc, &state);
    }
    if (!r && *rc == SQLITE_ERROR && retryable_type_error(state)) {
        /* PG could not infer a parameter type (or the value did not fit the inferred one):
         * retry with types taken from the bound values. */
        if (sp) pgx_exec_simple(c, "ROLLBACK TO SAVEPOINT pgplex_s", "rollback to savepoint");
        PGLOG(PGL_DEBUG, "pg", "retrying with typed parameters (SQLSTATE %s)", state ? state : "?");
        pgx_metric_retyped(c->dbtag);
        r = run_once(s, 1, rc, &state);
    }
    if (!r && *rc == SQLITE_SCHEMA) pgx_set_error(c, SQLITE_SCHEMA, "pgplex: database schema has changed");
    if (sp) {
        if (r) pgx_exec_simple(c, "RELEASE SAVEPOINT pgplex_s", "release savepoint");
        else {
            int keep = c->err;
            char *msg = c->errmsg ? strdup(c->errmsg) : NULL;
            if (pgx_exec_simple(c, "ROLLBACK TO SAVEPOINT pgplex_s; RELEASE SAVEPOINT pgplex_s", "rollback to savepoint") == SQLITE_OK)
                c->txn_failed = 0;
            c->err = keep;
            if (msg) { free(c->errmsg); c->errmsg = msg; }
        }
    }
    return r;
}

static const char *verb_of(pgx_kind k)
{
    switch (k) {
    case PGX_K_SELECT: return "select";
    case PGX_K_INSERT: return "insert";
    case PGX_K_UPDATE: return "update";
    case PGX_K_DELETE: return "delete";
    case PGX_K_DDL: return "ddl";
    case PGX_K_BEGIN: case PGX_K_COMMIT: case PGX_K_ROLLBACK: case PGX_K_SAVEPOINT: case PGX_K_RELEASE:
    case PGX_K_ROLLBACK_TO: return "txn";
    case PGX_K_PRAGMA: return "pragma";
    default: return "other";
    }
}

static void log_stmt(pgx_stmt *s, int rc, uint64_t us, int64_t rows)
{
    static const char *routes[] = {"pg", "local", "both", "mixed"};
    int ok = rc == SQLITE_ROW || rc == SQLITE_DONE;
    pgx_metric_stmt(s->c->dbtag, verb_of(s->tr.kind), routes[s->tr.route & 3], us, rows,
                    ok ? NULL : rc == SQLITE_BUSY ? "55P03" : s->c->sqlstate[0] ? s->c->sqlstate : "sqlite");
    int lvl = ok ? PGL_TRACE : (rc == SQLITE_BUSY ? PGL_DEBUG : PGL_ERROR);
    if (!pgplex_log_on(lvl)) return;
    jbuf b;
    jb_init(&b);
    jb_kv_str(&b, "db", s->c->dbtag);
    jb_kv_str(&b, "sql", s->sql);
    jb_kv_str(&b, "pg_sql", s->tr.pg_sql);
    jb_kv_int(&b, "rc", rc);
    jb_kv_int(&b, "rows", rows);
    jb_kv_int(&b, "us", (int64_t)us);
    if (s->nbind) {
        jb_key(&b, "params");
        jb_putc(&b, '[');
        for (int i = 0; i < s->nbind; i++) {
            pgx_bindval *v = &s->binds[i];
            if (i) jb_putc(&b, ',');
            if (v->type == SQLITE_INTEGER) jb_printf(&b, "%lld", (long long)v->i);
            else if (v->type == SQLITE_FLOAT) jb_printf(&b, "%.17g", v->d);
            else if (v->type == SQLITE_TEXT) {
                if (pgplex_cfg()->log_binds) jb_json_str(&b, v->p, (long)v->n);
                else jb_printf(&b, "\"<text %lld>\"", (long long)v->n);
            } else if (v->type == SQLITE_BLOB) jb_printf(&b, "\"<blob %lld>\"", (long long)v->n);
            else jb_puts(&b, "null");
        }
        jb_putc(&b, ']');
    }
    if (lvl <= PGL_DEBUG) jb_kv_str(&b, "error", s->c->errmsg ? s->c->errmsg : "");
    pgplex_log_event(lvl, "pg", "stmt", NULL, b.p);
    jb_free(&b);
}

/* An explicit rowid (table rebuilds in Plex's migrations copy ids) does not move the identity
 * sequence; move it past the highest id, as SQLite's max(rowid)+1 would. */
static void advance_rowid_seq(pgx_stmt *s)
{
    pgx_conn *c = s->c;
    const pgx_table *t = c->schema_model && s->tr.table ? pgx_schema_table(c->schema_model, s->tr.table) : NULL;
    if (!t || !t->rowid_col) return;
    char *sid = PQescapeIdentifier(c->pg, c->schema, strlen(c->schema));
    char *tid = PQescapeIdentifier(c->pg, t->name, strlen(t->name));
    char *cid = PQescapeIdentifier(c->pg, t->rowid_col, strlen(t->rowid_col));
    jbuf q;
    jb_init(&q);
    jb_printf(&q, "SELECT setval(x.s, x.m) FROM (SELECT pg_get_serial_sequence($1, $2) AS s, (SELECT max(%s) FROM %s.%s) AS m) x "
                  "WHERE x.s IS NOT NULL AND x.m > COALESCE(pg_sequence_last_value(x.s::regclass), 0)", cid, sid, tid);
    char *qual = NULL;
    if (sid && tid) {
        jbuf n;
        jb_init(&n);
        jb_printf(&n, "%s.%s", sid, tid);
        qual = jb_take(&n);
    }
    const char *p[2] = {qual, t->rowid_col};
    int sp = c->in_txn && pgx_exec_simple(c, "SAVEPOINT pgplex_q", "savepoint") == SQLITE_OK;
    PGresult *r = qual ? PQexecParams(c->pg, q.p, 2, NULL, p, NULL, NULL, 0) : NULL;
    int ok = PQresultStatus(r) == PGRES_TUPLES_OK;
    if (!ok) PGLOG(PGL_ERROR, "pg", "advancing the id sequence of %s failed: %s", t->name, r ? PQresultErrorMessage(r) : "oom");
    PQclear(r);
    if (sp) pgx_exec_simple(c, ok ? "RELEASE SAVEPOINT pgplex_q" : "ROLLBACK TO SAVEPOINT pgplex_q; RELEASE SAVEPOINT pgplex_q", "savepoint");
    free(qual);
    jb_free(&q);
    PQfreemem(sid);
    PQfreemem(tid);
    PQfreemem(cid);
}

static int exec_dml(pgx_stmt *s)
{
    pgx_conn *c = s->c;
    int rc = pgx_ensure_pg(c);
    if (rc) return rc;
    if (c->txn_failed) {
        pgx_set_error(c, SQLITE_ERROR, "pgplex: transaction is aborted, roll it back");
        return SQLITE_ERROR;
    }
    int own_txn = 0;
    if (s->tr.is_write) {
        if (!c->in_txn) {
            if ((rc = pgx_txn_begin(c, 1))) return rc;
            own_txn = 1;
        } else if ((rc = pgx_take_writer_lock(c))) {
            return rc;
        }
    }
    uint64_t t0 = pgplex_now_us();
    PGresult *r = run_protected(s, &rc);
    if (r && s->tr.sets_rowid) advance_rowid_seq(s);
    if (own_txn) {
        if (r) rc = pgx_txn_commit(c);
        else { int keep = c->err; char *m = c->errmsg ? strdup(c->errmsg) : NULL; pgx_txn_rollback(c); c->err = keep; if (m) { free(c->errmsg); c->errmsg = m; } }
        if (rc && r) { PQclear(r); r = NULL; }
    }
    if (!r) {
        log_stmt(s, rc, pgplex_now_us() - t0, 0);
        return rc;
    }
    int nt = PQntuples(r);
    if (s->tr.kind == PGX_K_INSERT || s->tr.kind == PGX_K_UPDATE || s->tr.kind == PGX_K_DELETE) {
        const char *ct = PQcmdTuples(r);
        c->changes = ct && *ct ? atoll(ct) : 0;
        c->total_changes += c->changes;
    }
    if (s->tr.kind == PGX_K_INSERT && s->tr.rowid_col >= 0 && nt > 0 && s->tr.rowid_col < PQnfields(r) &&
        !PQgetisnull(r, nt - 1, s->tr.rowid_col))
        c->last_rowid = atoll(PQgetvalue(r, nt - 1, s->tr.rowid_col));
    log_stmt(s, SQLITE_DONE, pgplex_now_us() - t0, nt ? nt : c->changes);
    if (s->ncols == 0 || nt == 0) {
        PQclear(r);
        return SQLITE_DONE;
    }
    s->res = r;
    s->nrows = nt;
    s->row = 0;
    return SQLITE_ROW;
}

/* Runs on PostgreSQL, then the same statement on the shadow (DDL, maintenance). */
static int exec_both(pgx_stmt *s)
{
    pgx_conn *c = s->c;
    int rc = pgx_ensure_pg(c);
    if (rc) return rc;
    if (s->tr.kind == PGX_K_VACUUM || s->tr.kind == PGX_K_ANALYZE || s->tr.kind == PGX_K_REINDEX) {
        if (s->tr.pg_sql && !c->in_txn) rc = pgx_exec_simple(c, s->tr.pg_sql, "maintenance");
        if (rc) return rc;
        rc = pgplex_real_sqlite3_step(s->ss);
        return rc == SQLITE_ROW ? SQLITE_DONE : rc;
    }
    int own_txn = !c->in_txn;
    if (own_txn && (rc = pgx_txn_begin(c, 1))) return rc;
    if (!own_txn && (rc = pgx_take_writer_lock(c))) return rc;
    if ((rc = pgx_exec_simple(c, "SAVEPOINT pgplex_ddl", "savepoint"))) goto out;
    if (s->tr.pg_sql) rc = pgx_exec_simple(c, s->tr.pg_sql, "ddl");
    if (rc == SQLITE_OK) {
        int src = pgplex_real_sqlite3_step(s->ss);
        if (src != SQLITE_DONE && src != SQLITE_ROW) {
            rc = pgplex_real_sqlite3_extended_errcode(c->shadow);
            pgx_set_error(c, rc, "%s", pgplex_real_sqlite3_errmsg(c->shadow));
        }
    }
    if (rc == SQLITE_OK) pgx_exec_simple(c, "RELEASE SAVEPOINT pgplex_ddl", "release");
    else {
        int keep = c->err;
        char *m = c->errmsg ? strdup(c->errmsg) : NULL;
        if (pgx_exec_simple(c, "ROLLBACK TO SAVEPOINT pgplex_ddl; RELEASE SAVEPOINT pgplex_ddl", "rollback") == SQLITE_OK)
            c->txn_failed = 0;
        c->err = keep;
        if (m) { free(c->errmsg); c->errmsg = m; }
    }
out:
    if (own_txn) {
        if (rc == SQLITE_OK) rc = pgx_txn_commit(c);
        else { int keep = c->err; pgx_txn_rollback(c); c->err = keep; }
    }
    log_stmt(s, rc ? rc : SQLITE_DONE, 0, 0);
    return rc ? rc : SQLITE_DONE;
}

static int shadow_exec(pgx_conn *c, const char *sql)
{
    char *e = NULL;
    int rc = pgplex_real_sqlite3_exec(c->shadow, sql, NULL, NULL, &e);
    if (rc) {
        pgx_set_error(c, rc, "%s", e ? e : sqlite3_errstr(rc));
        sqlite3_free(e);
    }
    return rc;
}

static int exec_txn(pgx_stmt *s)
{
    pgx_conn *c = s->c;
    int rc;
    switch (s->tr.kind) {
    case PGX_K_BEGIN:
        /* PG lock first, shadow second, everywhere: no lock-order deadlocks between processes */
        if ((rc = pgx_txn_begin(c, s->tr.begin_mode))) return rc;
        if ((rc = shadow_exec(c, "BEGIN"))) { int k = c->err; pgx_txn_rollback(c); c->err = k; return rc; }
        return SQLITE_DONE;
    case PGX_K_COMMIT:
        rc = pgx_txn_commit(c);
        if (rc) {
            int k = c->err;
            char *m = c->errmsg ? strdup(c->errmsg) : NULL;
            if (!sqlite3_get_autocommit(c->shadow)) shadow_exec(c, "ROLLBACK");
            c->err = k;
            if (m) { free(c->errmsg); c->errmsg = m; }
            return rc;
        }
        if (!sqlite3_get_autocommit(c->shadow) && (rc = shadow_exec(c, "COMMIT"))) return rc;
        return SQLITE_DONE;
    case PGX_K_ROLLBACK:
        rc = pgx_txn_rollback(c);
        if (!sqlite3_get_autocommit(c->shadow)) shadow_exec(c, "ROLLBACK");
        return rc ? rc : SQLITE_DONE;
    case PGX_K_SAVEPOINT:
    case PGX_K_RELEASE:
    case PGX_K_ROLLBACK_TO: {
        if (s->tr.kind == PGX_K_SAVEPOINT && !c->in_txn) {
            if ((rc = pgx_txn_begin(c, 0))) return rc;
            c->sp_started_txn = 1;
        }
        if (!c->in_txn) {
            pgx_set_error(c, SQLITE_ERROR, "no such savepoint: %s", s->tr.savepoint ? s->tr.savepoint : "");
            return SQLITE_ERROR;
        }
        if (s->tr.pg_sql && (rc = pgx_exec_simple(c, s->tr.pg_sql, "savepoint"))) return rc;
        if (s->tr.kind == PGX_K_ROLLBACK_TO) c->txn_failed = 0;
        int src = pgplex_real_sqlite3_step(s->ss);
        if (src != SQLITE_DONE && src != SQLITE_ROW) {
            pgx_set_error(c, pgplex_real_sqlite3_extended_errcode(c->shadow), "%s", pgplex_real_sqlite3_errmsg(c->shadow));
            return src;
        }
        /* RELEASE of the outermost savepoint ends the transaction it started */
        if (s->tr.kind == PGX_K_RELEASE && c->sp_started_txn && sqlite3_get_autocommit(c->shadow)) {
            c->sp_started_txn = 0;
            if ((rc = pgx_txn_commit(c))) return rc;
        }
        return SQLITE_DONE;
    }
    default:
        return SQLITE_DONE;
    }
}

static int exec_pragma(pgx_stmt *s)
{
    pgx_conn *c = s->c;
    const char *p = s->tr.pragma;
    char **rows = NULL;
    int n = 0;
    if (!strcmp(p, "integrity_check") || !strcmp(p, "quick_check")) {
        int rc = pgx_integrity_check(c, !strcmp(p, "quick_check"), &rows, &n);
        if (rc) return rc;
    } else if (!strcmp(p, "journal_mode")) {
        /* the shadow stays in DELETE mode; Plex is told what it asked for */
        rows = calloc(1, sizeof *rows);
        if (rows) {
            const char *a = s->tr.pragma_arg;
            rows[0] = strdup(a && *a ? a : "wal");
            for (char *q = rows[0]; q && *q; q++) *q = (char)(*q >= 'A' && *q <= 'Z' ? *q + 32 : *q);
            n = 1;
        }
    } else if (!strcmp(p, "wal_checkpoint")) {
        rows = calloc(3, sizeof *rows);
        if (rows) { rows[0] = strdup("0"); rows[1] = strdup("0"); rows[2] = strdup("0"); n = 1; }
    }
    if (!rows) return SQLITE_NOMEM;
    s->synth = 1;
    s->synth_vals = rows;
    s->synth_rows = n;
    s->row = 0;
    return n > 0 && s->ncols > 0 ? SQLITE_ROW : SQLITE_DONE;
}

static void free_synth(pgx_stmt *s)
{
    if (!s->synth_vals) return;
    for (int i = 0; i < s->synth_rows * (s->ncols > 0 ? s->ncols : 1); i++) free(s->synth_vals[i]);
    free(s->synth_vals);
    s->synth_vals = NULL;
    s->synth_rows = 0;
}

int pgx_step(pgx_stmt *s)
{
    pgx_conn *c = s->c;
    if (s->started && !s->finished) {
        clear_row_cache(s);
        s->row++;
        int n = s->synth ? s->synth_rows : s->nrows;
        if (s->row < n) return SQLITE_ROW;
        s->finished = 1;
        return s->last_rc = SQLITE_DONE;
    }
    if (s->finished) pgx_reset(s);   /* SQLite auto-resets a finished statement */
    pthread_mutex_lock(&c->mu);
    pgx_conn_clear_error(c);
    s->started = 1;
    int rc;
    switch (s->tr.kind) {
    case PGX_K_BEGIN: case PGX_K_COMMIT: case PGX_K_ROLLBACK:
    case PGX_K_SAVEPOINT: case PGX_K_RELEASE: case PGX_K_ROLLBACK_TO:
        rc = exec_txn(s);
        break;
    case PGX_K_PRAGMA:
        rc = exec_pragma(s);
        break;
    default:
        rc = s->tr.route == PGX_ROUTE_BOTH ? exec_both(s) : exec_dml(s);
    }
    pthread_mutex_unlock(&c->mu);
    if (rc != SQLITE_ROW) s->finished = 1;
    s->last_rc = rc;
    return rc;
}

int pgx_reset(pgx_stmt *s)
{
    int prev = s->last_rc;
    clear_result(s);
    free_synth(s);
    s->synth = 0;
    s->started = s->finished = 0;
    s->last_rc = SQLITE_OK;
    return (prev == SQLITE_ROW || prev == SQLITE_DONE || prev == SQLITE_OK) ? SQLITE_OK : prev;
}

void pgx_finalize(pgx_stmt *s)
{
    if (!s) return;
    tab_del(s);
    clear_result(s);
    free_synth(s);
    pgx_clear_bindings(s);
    free(s->binds);
    free(s->blob);
    free(s->blob_len);
    free(s->val);
    free(s->sql);
    pgx_translation_free(&s->tr);
    free(s);
}

int pgx_busy(pgx_stmt *s) { return s->started && !s->finished; }

int pgx_data_count(pgx_stmt *s) { return (s->started && !s->finished) ? s->ncols : 0; }

/* ---- column access ---- */

static const char *cell(pgx_stmt *s, int col, Oid *type)
{
    *type = TEXTOID;
    if (col < 0 || col >= s->ncols || !s->started || s->finished) return NULL;
    if (s->synth) {
        if (s->row < 0 || s->row >= s->synth_rows) return NULL;
        const char *v = s->synth_vals[s->row * s->ncols + col];
        if (v) {
            char *end;
            errno = 0;
            strtoll(v, &end, 10);
            if (*v && !*end && !errno) *type = INT8OID;
        }
        return v;
    }
    if (!s->res || s->row < 0 || s->row >= s->nrows || col >= PQnfields(s->res)) return NULL;
    if (PQgetisnull(s->res, s->row, col)) return NULL;
    *type = PQftype(s->res, col);
    return PQgetvalue(s->res, s->row, col);
}

static int numeric_is_integer(const char *v)
{
    if (!v || !*v) return 0;
    const char *p = v + (*v == '-');
    size_t n = strlen(p);
    if (!n || n > 19 || strspn(p, "0123456789") != n) return 0;
    if (n == 19) {
        errno = 0;
        strtoll(v, NULL, 10);
        if (errno) return 0;
    }
    return 1;
}

int pgx_column_type(pgx_stmt *s, int col)
{
    Oid t;
    const char *v = cell(s, col, &t);
    if (!v) return SQLITE_NULL;
    switch (t) {
    case INT2OID: case INT4OID: case INT8OID: case OIDOID: case BOOLOID: return SQLITE_INTEGER;
    case FLOAT4OID: case FLOAT8OID: return SQLITE_FLOAT;
    case NUMERICOID: return numeric_is_integer(v) ? SQLITE_INTEGER : SQLITE_FLOAT;
    case BYTEAOID: return SQLITE_BLOB;
    default: return SQLITE_TEXT;
    }
}

int64_t pgx_column_int64(pgx_stmt *s, int col)
{
    Oid t;
    const char *v = cell(s, col, &t);
    if (!v) return 0;
    if (t == BOOLOID) return v[0] == 't';
    if (t == BYTEAOID) {
        const unsigned char *b = pgx_column_blob(s, col);
        return b ? strtoll((const char *)b, NULL, 10) : 0;
    }
    if (t == FLOAT4OID || t == FLOAT8OID || (t == NUMERICOID && !numeric_is_integer(v))) {
        double d = strtod(v, NULL);
        if (d != d) return 0;
        if (d >= 9223372036854775807.0) return INT64_MAX;
        if (d <= -9223372036854775808.0) return INT64_MIN;
        return (int64_t)d;
    }
    errno = 0;
    long long r = strtoll(v, NULL, 10);
    if (errno == ERANGE) return r;
    /* SQLite: text like "1.5e3" converts through REAL */
    char *end;
    double d = strtod(v, &end);
    if (end != v && (double)r != d && d < 9.2e18 && d > -9.2e18) return (int64_t)d;
    return r;
}

double pgx_column_double(pgx_stmt *s, int col)
{
    Oid t;
    const char *v = cell(s, col, &t);
    if (!v) return 0.0;
    if (t == BOOLOID) return v[0] == 't' ? 1.0 : 0.0;
    if (t == BYTEAOID) {
        const unsigned char *b = pgx_column_blob(s, col);
        return b ? strtod((const char *)b, NULL) : 0.0;
    }
    if (!strcmp(v, "Infinity")) return 1.0 / 0.0;
    if (!strcmp(v, "-Infinity")) return -1.0 / 0.0;
    return strtod(v, NULL);
}

static int ensure_blob(pgx_stmt *s, int col, const char *v)
{
    if (s->blob[col]) return 1;
    size_t n = 0;
    unsigned char *raw = PQunescapeBytea((const unsigned char *)v, &n);
    if (!raw) return 0;
    /* PQunescapeBytea does not terminate; SQLite's text view of a blob must be NUL-terminated */
    s->blob[col] = malloc(n + 1);
    if (s->blob[col]) { memcpy(s->blob[col], raw, n); s->blob[col][n] = 0; }
    PQfreemem(raw);
    if (!s->blob[col]) return 0;
    s->blob_len[col] = (int)n;
    pgx_metric_blob_bytes(s->c->dbtag, 0, (int64_t)n);
    return 1;
}

const unsigned char *pgx_column_text(pgx_stmt *s, int col)
{
    Oid t;
    const char *v = cell(s, col, &t);
    if (!v) return NULL;
    if (t == BOOLOID) return (const unsigned char *)(v[0] == 't' ? "1" : "0");
    if (t == BYTEAOID) {
        /* SQLite returns the blob bytes, NUL-terminated */
        if (!ensure_blob(s, col, v)) return NULL;
        return s->blob[col];
    }
    return (const unsigned char *)v;
}

const void *pgx_column_blob(pgx_stmt *s, int col)
{
    Oid t;
    const char *v = cell(s, col, &t);
    if (!v) return NULL;
    if (t == BYTEAOID) {
        if (!ensure_blob(s, col, v)) return NULL;
        return s->blob_len[col] ? s->blob[col] : NULL;
    }
    return pgx_column_text(s, col);
}

int pgx_column_bytes(pgx_stmt *s, int col)
{
    Oid t;
    const char *v = cell(s, col, &t);
    if (!v) return 0;
    if (t == BYTEAOID) return ensure_blob(s, col, v) ? s->blob_len[col] : 0;
    if (t == BOOLOID) return 1;
    return (int)strlen(v);
}

/* sqlite3_value objects can only be made by SQLite: evaluate "SELECT ?1" on a private
 * in-memory database and duplicate the result. */
static pthread_mutex_t vmu = PTHREAD_MUTEX_INITIALIZER;
static sqlite3 *vdb;
static sqlite3_stmt *vstmt;

sqlite3_value *pgx_column_value(pgx_stmt *s, int col)
{
    if (col < 0 || col >= s->ncols) return NULL;
    if (s->val[col]) return s->val[col];
    int type = pgx_column_type(s, col);
    pthread_mutex_lock(&vmu);
    if (!vdb) {
        if (pgplex_real_sqlite3_open_v2(":memory:", &vdb, SQLITE_OPEN_READWRITE | SQLITE_OPEN_MEMORY, NULL) != SQLITE_OK ||
            pgplex_real_sqlite3_prepare_v2(vdb, "SELECT ?1", -1, &vstmt, NULL) != SQLITE_OK) {
            pthread_mutex_unlock(&vmu);
            return NULL;
        }
    }
    switch (type) {
    case SQLITE_INTEGER: pgplex_real_sqlite3_bind_int64(vstmt, 1, pgx_column_int64(s, col)); break;
    case SQLITE_FLOAT: pgplex_real_sqlite3_bind_double(vstmt, 1, pgx_column_double(s, col)); break;
    case SQLITE_TEXT: pgplex_real_sqlite3_bind_text(vstmt, 1, (const char *)pgx_column_text(s, col), pgx_column_bytes(s, col), SQLITE_TRANSIENT); break;
    case SQLITE_BLOB: pgplex_real_sqlite3_bind_blob(vstmt, 1, pgx_column_blob(s, col), pgx_column_bytes(s, col), SQLITE_TRANSIENT); break;
    default: pgplex_real_sqlite3_bind_null(vstmt, 1);
    }
    sqlite3_value *v = NULL;
    if (pgplex_real_sqlite3_step(vstmt) == SQLITE_ROW) v = sqlite3_value_dup(pgplex_real_sqlite3_column_value(vstmt, 0));
    pgplex_real_sqlite3_reset(vstmt);
    pthread_mutex_unlock(&vmu);
    s->val[col] = v;
    return v;
}
