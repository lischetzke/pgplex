/* Corpus test: every statement Plex 1.43.5 sent to its library and blobs databases translates,
 * and PostgreSQL 18 prepares the result against the translated Plex schema and the runtime stubs.
 * Needs PGPLEX_TEST_PG (tools/test-pg.sh); creates and drops its own database translate_test.
 * SPDX-License-Identifier: LGPL-3.0-only */
extern const char pgplex_sql_pgplex_runtime[];
#include <libpq-fe.h>
#include <time.h>
#include "test.h"
#include "translate/translate.h"

#define DBNAME "translate_test"

/* ---- files and a tiny JSON reader (flat objects of strings/numbers/null, one per line) ---- */
static char *slurp(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", path); exit(1); }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) exit(1);
    b[n] = 0;
    fclose(f);
    return b;
}

static void put_utf8(char **o, unsigned cp)
{
    char *p = *o;
    if (cp < 0x80) *p++ = (char)cp;
    else if (cp < 0x800) { *p++ = (char)(0xC0 | cp >> 6); *p++ = (char)(0x80 | (cp & 63)); }
    else if (cp < 0x10000) { *p++ = (char)(0xE0 | cp >> 12); *p++ = (char)(0x80 | (cp >> 6 & 63)); *p++ = (char)(0x80 | (cp & 63)); }
    else { *p++ = (char)(0xF0 | cp >> 18); *p++ = (char)(0x80 | (cp >> 12 & 63)); *p++ = (char)(0x80 | (cp >> 6 & 63)); *p++ = (char)(0x80 | (cp & 63)); }
    *o = p;
}

/* parses a JSON string at *z (on the opening quote); returns malloc'd UTF-8 */
static char *json_str(const char **z)
{
    const char *s = *z + 1;
    char *r = malloc(strlen(s) + 1), *o = r;
    while (*s && *s != '"') {
        if (*s != '\\') { *o++ = *s++; continue; }
        s++;
        switch (*s) {
        case 'n': *o++ = '\n'; s++; break;
        case 't': *o++ = '\t'; s++; break;
        case 'r': *o++ = '\r'; s++; break;
        case 'b': *o++ = '\b'; s++; break;
        case 'f': *o++ = '\f'; s++; break;
        case 'u': {
            unsigned cp = (unsigned)strtoul((char[]){ s[1], s[2], s[3], s[4], 0 }, NULL, 16);
            s += 5;
            if (cp >= 0xD800 && cp < 0xDC00 && s[0] == '\\' && s[1] == 'u') {
                unsigned lo = (unsigned)strtoul((char[]){ s[2], s[3], s[4], s[5], 0 }, NULL, 16);
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                s += 6;
            }
            put_utf8(&o, cp);
            break;
        }
        default: *o++ = *s++;
        }
    }
    *o = 0;
    *z = *s ? s + 1 : s;
    return r;
}

/* value of key in a one-line JSON object, malloc'd; NULL when absent or null */
static char *json_get(const char *line, const char *key)
{
    const char *z = strchr(line, '{');
    if (!z) return NULL;
    z++;
    for (;;) {
        while (*z == ' ' || *z == ',') z++;
        if (*z != '"') return NULL;
        char *k = json_str(&z);
        while (*z == ' ' || *z == ':') z++;
        char *v = NULL;
        if (*z == '"') v = json_str(&z);
        else {
            const char *b = z;
            while (*z && *z != ',' && *z != '}') z++;
            if (strncmp(b, "null", 4)) { v = malloc((size_t)(z - b) + 1); memcpy(v, b, (size_t)(z - b)); v[z - b] = 0; }
        }
        int hit = !strcmp(k, key);
        free(k);
        if (hit) return v;
        free(v);
    }
}

/* ---- PostgreSQL helpers ---- */
static PGconn *conn;

static int exec_ok(const char *sql, char **errout)
{
    PGresult *r = PQexec(conn, sql);
    int ok = PQresultStatus(r) == PGRES_COMMAND_OK || PQresultStatus(r) == PGRES_TUPLES_OK;
    if (!ok && errout) *errout = strdup(PQresultErrorMessage(r));
    PQclear(r);
    return ok;
}

static void must(const char *sql)
{
    char *e = NULL;
    if (!exec_ok(sql, &e)) { fprintf(stderr, "FATAL: %s\n%s", sql, e); exit(1); }
}

static int prepare_ok(const char *sql, char **errout)
{
    PGresult *r = PQprepare(conn, "", sql, 0, NULL);
    int ok = PQresultStatus(r) == PGRES_COMMAND_OK;
    if (!ok && errout) *errout = strdup(PQresultErrorMessage(r));
    PQclear(r);
    return ok;
}

/* ---- exclusions: "reason<TAB>sql" per line, '#' comments ---- */
static char **excl;
static int nexcl;

static void load_exclusions(void)
{
    char *b = slurp("tests/translate/corpus_exclusions.txt");
    for (char *line = strtok(b, "\n"); line; line = strtok(NULL, "\n")) {
        if (*line == '#' || !*line) continue;
        char *tab = strchr(line, '\t');
        if (!tab) { fprintf(stderr, "bad exclusion line: %s\n", line); exit(1); }
        excl = realloc(excl, sizeof(char *) * (size_t)(nexcl + 1));
        excl[nexcl++] = tab + 1;
    }
}

static int excluded(const char *sql)
{
    for (int i = 0; i < nexcl; i++) if (!strcmp(excl[i], sql)) return 1;
    return 0;
}

/* ---- statement words, to prepare the database state a DDL statement expects ---- */
static int word(const char *sql, int i, char *buf, size_t n)
{
    const char *z = sql;
    for (int k = 0;; k++) {
        while (*z == ' ' || *z == '\n' || *z == '\t' || *z == '(') z++;
        if (!*z) return 0;
        const char *b = z;
        if (*z == '\'' || *z == '"' || *z == '`') { char q = *z++; b = z; while (*z && *z != q) z++; }
        else while (*z && *z != ' ' && *z != '\n' && *z != '\t' && *z != '(' && *z != ',') z++;
        if (k == i) {
            size_t l = (size_t)(z - b) < n - 1 ? (size_t)(z - b) : n - 1;
            for (size_t j = 0; j < l; j++) buf[j] = (char)(b[j] >= 'A' && b[j] <= 'Z' ? b[j] + 32 : b[j]);
            buf[l] = 0;
            return 1;
        }
        if (*z == '\'' || *z == '"' || *z == '`') z++;
    }
}

static const pgx_schema *schema;
static const pgx_translate_opts opts = { 1 };

/* runs SQLite statement sql through the translator on PG, errors ignored (state preparation) */
static void try_sqlite(const char *sql)
{
    pgx_translation t;
    char *err = NULL;
    if (pgx_translate(schema, sql, -1, &opts, &t, NULL, &err)) { free(err); return; }
    if (t.pg_sql) {
        must("SAVEPOINT prep");
        if (!exec_ok(t.pg_sql, NULL)) must("ROLLBACK TO SAVEPOINT prep");
        must("RELEASE SAVEPOINT prep");
    }
    pgx_translation_free(&t);
}

/* makes a DDL statement's preconditions hold whatever the schema dump already contains */
static void prepare_ddl_state(const char *sql, const pgx_translation *t)
{
    char w0[64], w1[64], w2[64], buf[512];
    if (!word(sql, 0, w0, sizeof w0)) return;
    if (!strcmp(w0, "create")) {
        int i = 1;
        word(sql, i, w1, sizeof w1);
        if (!strcmp(w1, "temp") || !strcmp(w1, "temporary")) word(sql, ++i, w1, sizeof w1);
        if (!strcmp(w1, "unique") || !strcmp(w1, "virtual")) word(sql, ++i, w1, sizeof w1);
        snprintf(buf, sizeof buf, "DROP %s IF EXISTS \"%s\"", !strcmp(w1, "virtual") ? "table" : w1, t->table);
        try_sqlite(buf);
    } else if (!strcmp(w0, "alter")) {
        char tbl[128], col[128];
        word(sql, 2, tbl, sizeof tbl);
        word(sql, 3, w2, sizeof w2);
        int k = 4;
        word(sql, k, col, sizeof col);
        if (!strcmp(col, "column")) word(sql, ++k, col, sizeof col);
        if (!strcmp(w2, "add")) {
            snprintf(buf, sizeof buf, "ALTER TABLE \"%s\" DROP COLUMN \"%s\"", tbl, col);
            try_sqlite(buf);
        } else if (!strcmp(w2, "drop")) {
            snprintf(buf, sizeof buf, "ALTER TABLE \"%s\" ADD COLUMN \"%s\" text", tbl, col);
            try_sqlite(buf);
        }
    }
}

/* runs a sequence of SQLite statements on PG for real (not rolled back one by one): DDL that only
 * works after earlier DDL, and values PG would reject at execution time; 1 when all succeed */
static int run_seq(const pgx_schema *sc, const char *const *seq, int n)
{
    int ok = 1;
    for (int i = 0; i < n; i++) {
        pgx_translation t;
        char *err = NULL, *e = NULL;
        if (pgx_translate(sc, seq[i], -1, &opts, &t, NULL, &err)) { fprintf(stderr, "SEQ translate: %s\n  %s\n", err, seq[i]); free(err); ok = 0; continue; }
        if (t.pg_sql && !exec_ok(t.pg_sql, &e)) { fprintf(stderr, "SEQ exec: %s  %s\n  -> %s\n", e, seq[i], t.pg_sql); free(e); ok = 0; }
        pgx_translation_free(&t);
    }
    return ok;
}

static const char *route_name[] = { "PG", "LOCAL", "BOTH", "MIXED" };
static const char *kind_name[] = { "SELECT", "INSERT", "UPDATE", "DELETE", "DDL", "BEGIN", "COMMIT", "ROLLBACK", "SAVEPOINT",
                                   "RELEASE", "ROLLBACK_TO", "PRAGMA", "VACUUM", "ANALYZE", "REINDEX", "ATTACH", "DETACH",
                                   "EXPLAIN", "OTHER" };

int main(void)
{
    const char *ci = test_pg();
    if (!ci) { fprintf(stderr, "translate_corpus_test: PGPLEX_TEST_PG not set, skipped\n"); return 0; }

    /* own database */
    conn = PQconnectdb(ci);
    if (PQstatus(conn) != CONNECTION_OK) { fprintf(stderr, "connect: %s", PQerrorMessage(conn)); return 1; }
    must("DROP DATABASE IF EXISTS " DBNAME " WITH (FORCE)");
    must("CREATE DATABASE " DBNAME);
    PQfinish(conn);
    const char *kw[] = { "dbname", "dbname", NULL }, *vals[] = { ci, DBNAME, NULL };
    conn = PQconnectdbParams(kw, vals, 1);
    if (PQstatus(conn) != CONNECTION_OK) { fprintf(stderr, "connect: %s", PQerrorMessage(conn)); return 1; }
    must("SET client_min_messages = warning");
    /* the real runtime: every function the translator emits must resolve against it */
    must(pgplex_sql_pgplex_runtime);
    must("CREATE SCHEMA plex");
    must("SET search_path = plex, pgplex");

    /* schema model from sqlite_master */
    pgx_schema *s = pgx_schema_new();
    char *master = slurp("test/corpus/sqlite_master-library.jsonl");
    char **rows = NULL;
    int nrows = 0;
    for (char *line = strtok(master, "\n"); line; line = strtok(NULL, "\n")) {
        rows = realloc(rows, sizeof(char *) * (size_t)(nrows + 1));
        rows[nrows++] = line;
    }
    for (int i = 0; i < nrows; i++) {
        char *type = json_get(rows[i], "type"), *name = json_get(rows[i], "name"), *tn = json_get(rows[i], "tbl_name"),
             *sql = json_get(rows[i], "sql"), *err = NULL;
        CHECK(pgx_schema_add(s, type, name, tn, sql, &err) == 0);
        if (err) { fprintf(stderr, "schema %s: %s\n", name, err); free(err); }
        free(type); free(name); free(tn); free(sql);
    }
    CHECK(pgx_schema_finish(s, NULL) == 0);
    schema = s;

    /* the schema's DDL, in dependency order: tables, views, indexes, triggers */
    static const char *order[] = { "table", "view", "index", "trigger" };
    int ddl_ok = 0, ddl_n = 0;
    for (int pass = 0; pass < 4; pass++)
        for (int i = 0; i < nrows; i++) {
            char *type = json_get(rows[i], "type"), *sql = json_get(rows[i], "sql");
            if (type && sql && !strcmp(type, order[pass])) {
                pgx_translation t;
                char *err = NULL;
                ddl_n++;
                if (pgx_translate(s, sql, -1, &opts, &t, NULL, &err)) {
                    fprintf(stderr, "schema DDL translate: %s\n  %s\n", err, sql);
                    free(err);
                } else {
                    char *e = NULL;
                    if (!t.pg_sql || exec_ok(t.pg_sql, &e)) ddl_ok++;
                    else { fprintf(stderr, "schema DDL exec: %s  %s\n  -> %s\n", e, sql, t.pg_sql); free(e); }
                    pgx_translation_free(&t);
                }
            }
            free(type); free(sql);
        }
    fprintf(stderr, "schema DDL: %d/%d\n", ddl_ok, ddl_n);
    CHECK(ddl_ok == ddl_n);

    /* corpus statements (library and blobs), each distinct text once */
    load_exclusions();
    char *corpus = slurp("test/corpus/plex-1.43.5.11079.jsonl");
    char **stmts = NULL;
    int nstmts = 0;
    for (char *line = strtok(corpus, "\n"); line; line = strtok(NULL, "\n")) {
        char *db = json_get(line, "db"), *sql = json_get(line, "sql");
        int keep = db && sql && (!strcmp(db, "library") || !strcmp(db, "blobs"));
        for (int i = 0; keep && i < nstmts; i++) if (!strcmp(stmts[i], sql)) keep = 0;
        if (keep) { stmts = realloc(stmts, sizeof(char *) * (size_t)(nstmts + 1)); stmts[nstmts++] = sql; }
        else free(sql);
        free(db);
    }
    int by_route[4] = { 0 }, by_kind[PGX_K_OTHER + 1] = { 0 };
    int n_tr = 0, n_prep = 0, n_need = 0, n_excl = 0, n_excl_ok = 0;
    must("BEGIN");
    for (int i = 0; i < nstmts; i++) {
        const char *sql = stmts[i];
        int ex = excluded(sql);
        n_excl += ex;
        pgx_translation t;
        char *err = NULL;
        if (pgx_translate(s, sql, -1, &opts, &t, NULL, &err)) {
            if (!ex) fprintf(stderr, "TRANSLATE: %s\n  %s\n", err, sql);
            free(err);
            continue;
        }
        if (!ex) n_tr++;
        if (getenv("PGPLEX_TRANSLATE_DUMP"))
            fprintf(stderr, "DUMP %s %s\n  %s\n  -> %s\n", route_name[t.route], kind_name[t.kind], sql, t.pg_sql ? t.pg_sql : "");
        by_route[t.route]++;
        by_kind[t.kind]++;
        if (t.route != PGX_ROUTE_LOCAL) {
            int ok = 1;
            char *e = NULL;
            if (!ex) n_need++;
            must("SAVEPOINT stmt");
            if (t.route == PGX_ROUTE_MIXED) {
                for (char **p = t.pg_tables; ok && p && *p; p++) {
                    char q[300];
                    snprintf(q, sizeof q, "SELECT * FROM \"%s\"", *p);
                    ok = prepare_ok(q, &e);
                }
            } else if (t.kind == PGX_K_DDL) {
                prepare_ddl_state(sql, &t);
                ok = exec_ok(t.pg_sql, &e);
            } else ok = prepare_ok(t.pg_sql, &e);
            must("ROLLBACK TO SAVEPOINT stmt");
            if (ex) n_excl_ok += ok;
            else if (ok) n_prep++;
            else fprintf(stderr, "PREPARE: %s  %s\n  -> %s\n", e, sql, t.pg_sql ? t.pg_sql : "(mixed)");
            free(e);
        }
        pgx_translation_free(&t);
    }
    must("ROLLBACK");
    fprintf(stderr, "corpus: %d statements, %d excluded; translated %d/%d, prepared %d/%d\n", nstmts, n_excl, n_tr,
            nstmts - n_excl, n_prep, n_need);
    for (int r = 0; r < 4; r++) fprintf(stderr, "  route %-6s %4d\n", route_name[r], by_route[r]);
    for (int k = 0; k <= PGX_K_OTHER; k++) if (by_kind[k]) fprintf(stderr, "  kind %-12s %4d\n", kind_name[k], by_kind[k]);
    if (n_excl_ok) fprintf(stderr, "note: %d excluded statements work now\n", n_excl_ok);
    CHECK(n_tr == nstmts - n_excl);
    CHECK(n_prep == n_need);

    /* sequences: a trigger re-created after its table was dropped, DROP in another letter case */
    {
        pgx_schema *sc = pgx_schema_new();
        pgx_schema_add(sc, "table", "a", "a", "CREATE TABLE a (id integer primary key, v text)", NULL);
        pgx_schema_add(sc, "table", "k", "k", "CREATE TABLE k (x integer primary key, y integer)", NULL);
        pgx_schema_add(sc, "trigger", "Trg_A", "a", "CREATE TRIGGER Trg_A AFTER INSERT ON a BEGIN UPDATE k SET y = y + 1; END", NULL);
        pgx_schema_add(sc, "index", "Ix_A", "a", "CREATE INDEX Ix_A ON a(v)", NULL);
        pgx_schema_finish(sc, NULL);
        static const char *const seq[] = {
            "CREATE TABLE a (id integer primary key, v text)", "CREATE TABLE k (x integer primary key, y integer)",
            "CREATE TRIGGER Trg_A AFTER INSERT ON a BEGIN UPDATE k SET y = y + 1; END", "CREATE INDEX Ix_A ON a(v)",
            "DROP INDEX ix_a", "DROP TABLE a", "CREATE TABLE a (id integer primary key, v text)",
            "CREATE TRIGGER Trg_A AFTER INSERT ON a BEGIN UPDATE k SET y = y + 1; END", "DROP TRIGGER TRG_A",
            "INSERT INTO k (y) VALUES (1)", "SELECT x FROM k LIMIT -1 OFFSET -1",
        };
        must("CREATE SCHEMA scn");
        must("SET search_path = scn, pgplex");
        CHECK(run_seq(sc, seq, (int)(sizeof seq / sizeof seq[0])));
        pgx_translation t;
        CHECK(pgx_translate(sc, "SELECT x FROM k LIMIT ? OFFSET ?", -1, &opts, &t, NULL, NULL) == 0);
        const char *vals2[] = { "-1", "-5" };
        PGresult *r = PQexecParams(conn, t.pg_sql, 2, NULL, vals2, NULL, NULL, 0);
        CHECK(PQresultStatus(r) == PGRES_TUPLES_OK && PQntuples(r) == 1);
        if (PQresultStatus(r) != PGRES_TUPLES_OK) fprintf(stderr, "LIMIT -1: %s", PQresultErrorMessage(r));
        PQclear(r);
        pgx_translation_free(&t);
        must("SET search_path = plex, pgplex");
        must("DROP SCHEMA scn CASCADE");
        pgx_schema_free(sc);
    }

    /* micro-benchmark: translation only */
    struct timespec a, b;
    int loops = 20, count = 0;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int l = 0; l < loops; l++)
        for (int i = 0; i < nstmts; i++) {
            pgx_translation t;
            char *err = NULL;
            if (pgx_translate(s, stmts[i], -1, &opts, &t, NULL, &err) == 0) pgx_translation_free(&t);
            free(err);
            count++;
        }
    clock_gettime(CLOCK_MONOTONIC, &b);
    double us = ((double)(b.tv_sec - a.tv_sec) * 1e6 + (double)(b.tv_nsec - a.tv_nsec) / 1e3) / count;
    fprintf(stderr, "benchmark: %.1f us per statement (%d translations)\n", us, count);
    CHECK(us < 100.0);

    for (int i = 0; i < nstmts; i++) free(stmts[i]);
    free(stmts);
    free(rows);
    free(master);
    free(corpus);
    pgx_schema_free(s);
    PQfinish(conn);
    conn = PQconnectdb(ci);
    must("DROP DATABASE IF EXISTS " DBNAME " WITH (FORCE)");
    PQfinish(conn);
    TEST_DONE();
}
