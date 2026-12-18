/* Translator unit tests: one case per DESIGN.md rule, parameters, tails, errors, schema API.
 * SPDX-License-Identifier: LGPL-3.0-only */
#include "test.h"
#include "translate/tr.h"

static pgx_schema *S;
static pgx_translation R;   /* last translation */
static char buf[8192];

static const char *tr_opts(const char *sql, int bookkeeping)
{
    pgx_translate_opts o = { bookkeeping };
    char *err = NULL;
    pgx_translation_free(&R);
    if (pgx_translate(S, sql, -1, &o, &R, NULL, &err)) {
        snprintf(buf, sizeof buf, "error: %s", err);
        free(err);
        return buf;
    }
    snprintf(buf, sizeof buf, "%s", R.pg_sql ? R.pg_sql : "(none)");
    return buf;
}
static const char *T(const char *sql) { return tr_opts(sql, 0); }

static void add(const char *type, const char *name, const char *tbl, const char *sql)
{
    char *err = NULL;
    int rc = pgx_schema_add(S, type, name, tbl, sql, &err);
    if (rc) fprintf(stderr, "schema: %s: %s\n", name, err);
    CHECK(rc == 0);
    free(err);
}

static void schema(void)
{
    S = pgx_schema_new();
    add("table", "t", "t", "CREATE TABLE t (id INTEGER PRIMARY KEY, name varchar(255) COLLATE NOCASE, n integer, r float, b blob, flag boolean, title text, d datetime)");
    add("table", "u", "u", "CREATE TABLE u (a integer, b text, UNIQUE(a))");
    add("table", "k", "k", "CREATE TABLE 'k' ('x' integer NOT NULL, 'y' integer DEFAULT 0, 'z' text, PRIMARY KEY('x'))");
    add("index", "k_z", "k", "CREATE UNIQUE INDEX k_z ON k(z)");
    add("index", "t_n", "t", "CREATE INDEX t_n ON t(n)");
    add("table", "f", "f", "CREATE VIRTUAL TABLE f USING fts4(title, body, tokenize=porter)");
    add("table", "fc", "fc", "CREATE VIRTUAL TABLE fc USING fts4(content='t', name, title)");
    add("table", "r", "r", "CREATE VIRTUAL TABLE r USING rtree(id, minx, maxx, +label text)");
    add("table", "s", "s", "CREATE VIRTUAL TABLE s USING spellfix1");
    add("table", "s_vocab", "s_vocab", "CREATE TABLE s_vocab(id integer primary key, word text)");
    add("table", "f_content", "f_content", "CREATE TABLE 'f_content'(docid INTEGER PRIMARY KEY, 'c0title', 'c1body')");
    add("view", "v", "v", "CREATE VIEW v AS SELECT id, name FROM t");
    add("trigger", "trg", "t", "CREATE TRIGGER trg AFTER INSERT ON t BEGIN INSERT INTO f(docid, title) VALUES (new.rowid, new.title); END");
    add("table", "sqlite_sequence", "sqlite_sequence", "CREATE TABLE sqlite_sequence(name,seq)");
    add("index", "auto", "t", NULL);
    add("index", "Ix_Mixed", "t", "CREATE INDEX Ix_Mixed ON t(r)");
    add("trigger", "Trg_Mixed", "u", "CREATE TRIGGER Trg_Mixed AFTER DELETE ON u BEGIN DELETE FROM k WHERE x = old.a; END");
    CHECK(pgx_schema_finish(S, NULL) == 0);
}

static void test_schema_api(void)
{
    CHECK(pgx_schema_ntables(S) == 11);   /* 10 tables + view v */
    const pgx_table *t = pgx_schema_table(S, "T");
    CHECK(t && !strcmp(t->name, "t"));
    CHECK(t && t->kind == PGX_TABLE_ORDINARY && t->ncols == 8 && !t->has_hidden_rowid);
    CHECK_STR(t->rowid_col, "id");
    CHECK(t->cols[0].pk == 1 && !strcmp(t->cols[0].pg_type, "bigint"));
    CHECK_STR(t->cols[1].pg_type, "text");
    CHECK_STR(t->cols[1].decltype, "varchar(255)");
    CHECK_STR(t->cols[3].pg_type, "double precision");
    CHECK_STR(t->cols[4].pg_type, "bytea");
    CHECK_STR(t->cols[5].pg_type, "bigint");   /* boolean */
    CHECK_STR(t->cols[7].pg_type, "bigint");   /* datetime */
    const pgx_table *u = pgx_schema_table(S, "u");
    CHECK(u && u->has_hidden_rowid);
    CHECK_STR(u->rowid_col, "_rowid");
    const pgx_table *k = pgx_schema_table(S, "k");
    CHECK(k && k->cols[0].notnull && k->cols[0].pk == 1 && !k->has_hidden_rowid);   /* PRIMARY KEY('x') on integer: IPK */
    CHECK_STR(k->rowid_col, "x");
    CHECK(pgx_schema_table(S, "f")->kind == PGX_TABLE_FTS4);
    CHECK_STR(pgx_schema_table(S, "f")->rowid_col, "docid");
    CHECK(pgx_schema_table(S, "f")->ncols == 2);
    CHECK(pgx_schema_table(S, "r")->kind == PGX_TABLE_RTREE);
    CHECK_STR(pgx_schema_table(S, "r")->cols[3].pg_type, "text");
    CHECK(pgx_schema_table(S, "s")->kind == PGX_TABLE_LOCAL);
    CHECK(pgx_schema_table(S, "s_vocab")->kind == PGX_TABLE_LOCAL);
    CHECK(pgx_schema_table(S, "f_content")->kind == PGX_TABLE_LOCAL);
    CHECK(pgx_schema_table(S, "sqlite_sequence")->kind == PGX_TABLE_LOCAL);
    CHECK(pgx_schema_table(S, "nope") == NULL);
    CHECK(pgx_schema_table_at(S, 0) != NULL && pgx_schema_table_at(S, 99) == NULL);
    CHECK(pgx_affinity("INTEGER") == 'i' && pgx_affinity("varchar(9)") == 't' && pgx_affinity("blob") == 'b' &&
          pgx_affinity("") == 'b' && pgx_affinity("double") == 'r' && pgx_affinity("datetime") == 'n' &&
          pgx_affinity("floating point") == 'i');
    char *err = NULL;
    pgx_schema *bad = pgx_schema_new();
    CHECK(pgx_schema_add(bad, "table", "x", "x", "CREATE TABLE x (", &err) == -1);
    CHECK_STR(err, "incomplete input");
    free(err);
    pgx_schema_free(bad);
    /* function table is binary-searched */
    for (int i = 1; i < nfdefs; i++) CHECK(strcmp(fdefs[i - 1].name, fdefs[i].name) < 0);
}

static void test_tokenizer(void)
{
    int ty;
    const char *s = "x'0A'";
    CHECK(sql_token(s, s + 5, &ty) == 5 && ty == TK_BLOB);
    s = "0x1F_00";
    CHECK(sql_token(s, s + 7, &ty) == 7 && ty == TK_INTEGER);
    s = "1e5x";
    CHECK(sql_token(s, s + 4, &ty) == 4 && ty == TK_ILLEGAL);
    s = "'it''s'";
    CHECK(sql_token(s, s + 7, &ty) == 7 && ty == TK_STRING);
    s = "[a b]";
    CHECK(sql_token(s, s + 5, &ty) == 5 && ty == TK_QID);
    s = "/* c */";
    CHECK(sql_token(s, s + 7, &ty) == 7 && ty == -1);
    s = "->>";
    CHECK(sql_token(s, s + 3, &ty) == 3 && ty == TK_PTR2);
    s = "?12";
    CHECK(sql_token(s, s + 3, &ty) == 3 && ty == TK_VARIABLE);
    s = ":a$b";
    CHECK(sql_token(s, s + 4, &ty) == 4 && ty == TK_VARIABLE);
    s = ".5";
    CHECK(sql_token(s, s + 2, &ty) == 2 && ty == TK_FLOAT);
    CHECK(kw_lookup("select", 6) == K_SELECT && kw_lookup("current_timestamp", 17) == K_CURRENT_TIMESTAMP &&
          kw_lookup("selectx", 7) == 0);
}

static void test_rules(void)
{
    /* identifiers: every quoting style becomes "x"; schema spelling wins */
    CHECK_STR(T("SELECT `id`, [name], \"n\", 'title' FROM T"), "SELECT \"t\".\"id\", \"t\".\"name\", \"t\".\"n\", 'title' FROM \"t\"");
    CHECK_STR(T("SELECT x.'n' FROM t AS 'x'"), "SELECT \"x\".\"n\" FROM \"t\" AS \"x\"");
    CHECK_STR(T("SELECT \"nosuch\" FROM t"), "SELECT 'nosuch' FROM \"t\"");
    /* main./temp. */
    CHECK_STR(T("SELECT n FROM main.t"), "SELECT \"t\".\"n\" FROM \"t\"");
    /* rowid aliases */
    CHECK_STR(T("SELECT rowid, oid, _rowid_ FROM t"), "SELECT \"t\".\"id\", \"t\".\"id\", \"t\".\"id\" FROM \"t\"");
    CHECK_STR(T("SELECT rowid FROM u"), "SELECT \"u\".\"_rowid\" FROM \"u\"");
    CHECK_STR(T("SELECT rowid, docid FROM f"), "SELECT \"f\".\"docid\", \"f\".\"docid\" FROM \"f\"");
    /* SELECT * hides _rowid and fts docid */
    CHECK_STR(T("SELECT * FROM u"), "SELECT \"u\".\"a\", \"u\".\"b\" FROM \"u\"");
    CHECK_STR(T("SELECT * FROM t"), "SELECT * FROM \"t\"");
    CHECK_STR(T("SELECT f.* FROM f"), "SELECT \"f\".\"title\", \"f\".\"body\" FROM \"f\"");
    /* LIKE / GLOB / REGEXP / MATCH */
    CHECK_STR(T("SELECT 1 FROM t WHERE title LIKE 'a%' AND title NOT LIKE ?"),
              "SELECT 1 FROM \"t\" WHERE \"t\".\"title\" ILIKE 'a%' ESCAPE '' AND \"t\".\"title\" NOT ILIKE $1 ESCAPE ''");
    CHECK_STR(T("SELECT 1 FROM t WHERE name LIKE 'a^%' ESCAPE '^'"),
              "SELECT 1 FROM \"t\" WHERE \"t\".\"name\" COLLATE \"C\" ILIKE 'a^%' ESCAPE '^'");
    CHECK_STR(T("SELECT 1 FROM t WHERE n LIKE '1%'"), "SELECT 1 FROM \"t\" WHERE (\"t\".\"n\")::text ILIKE '1%' ESCAPE ''");
    CHECK_STR(T("SELECT 1 FROM t WHERE title GLOB 'a*' OR title NOT GLOB ?"),
              "SELECT 1 FROM \"t\" WHERE sqlite_glob('a*', \"t\".\"title\") OR NOT sqlite_glob($1, \"t\".\"title\")");
    CHECK_STR(T("SELECT 1 FROM t WHERE title REGEXP '^a'"), "SELECT 1 FROM \"t\" WHERE \"t\".\"title\" ~ '^a'");
    CHECK_STR(T("SELECT docid FROM f WHERE f MATCH ?"),
              "SELECT \"f\".\"docid\" FROM \"f\" WHERE sqlite_fts_match(concat_ws(' ', \"f\".\"title\", \"f\".\"body\"), $1)");
    CHECK_STR(T("SELECT x.rowid FROM f AS x WHERE x.title MATCH 'a*'"),
              "SELECT \"x\".\"docid\" FROM \"f\" AS \"x\" WHERE sqlite_fts_match(\"x\".\"title\", 'a*')");
    CHECK_STR(T("SELECT fc.rowid FROM fc WHERE fc.title MATCH 'a' AND fc.rowid = 3"),
              "SELECT \"fc\".\"docid\" FROM \"fc\" WHERE sqlite_fts_match(\"fc\".\"title\", 'a') AND \"fc\".\"docid\" = 3");
    /* ifnull / coalesce / iif / nullif */
    CHECK_STR(T("SELECT ifnull(n, 0), coalesce(name, title, 'x') FROM t"),
              "SELECT COALESCE(\"t\".\"n\", 0), COALESCE(\"t\".\"name\", \"t\".\"title\", 'x') FROM \"t\"");
    CHECK_STR(T("SELECT ifnull(n > ?, true) FROM t"), "SELECT COALESCE(\"t\".\"n\" > $1, TRUE) FROM \"t\"");
    CHECK_STR(T("SELECT iif(n, 'a', 'b') FROM t"), "SELECT CASE WHEN sqlite_truthy(\"t\".\"n\") THEN 'a' ELSE 'b' END FROM \"t\"");
    CHECK_STR(T("SELECT iif(n > 1, n, title) FROM t"),
              "SELECT CASE WHEN \"t\".\"n\" > 1 THEN (\"t\".\"n\")::text ELSE \"t\".\"title\" END FROM \"t\"");
    CHECK_STR(T("SELECT nullif(n, '') FROM t"), "SELECT NULLIF((\"t\".\"n\")::text, '') FROM \"t\"");
    /* scalar vs aggregate max/min */
    CHECK_STR(T("SELECT max(n, r), min(n, 2) FROM t"), "SELECT sqlite_max(\"t\".\"n\", \"t\".\"r\"), sqlite_min(\"t\".\"n\", 2) FROM \"t\"");
    CHECK_STR(T("SELECT max(n) FROM t"), "SELECT max(\"t\".\"n\") FROM \"t\"");
    /* group_concat, total */
    CHECK_STR(T("SELECT group_concat(title), group_concat(DISTINCT n), group_concat(n, ';'), total(n), total(r) FROM t"),
              "SELECT sqlite_group_concat(\"t\".\"title\"), sqlite_group_concat(DISTINCT \"t\".\"n\"), "
              "sqlite_group_concat(\"t\".\"n\", ';'), sqlite_total(\"t\".\"n\"), sqlite_total(\"t\".\"r\") FROM \"t\"");
    /* sqlite_<name> functions */
    CHECK_STR(T("SELECT instr(title, 'a'), substr(title, 2), substr(title, ?, 3), length(n), typeof(r), round(r, 1), round(?), "
                "random(), randomblob(4), hex(b), unhex('00'), char(65, 66), unicode('a'), printf('%d', n), format('%s', ?) FROM t"),
              "SELECT sqlite_instr(\"t\".\"title\", 'a'), sqlite_substr(\"t\".\"title\", 2::bigint), sqlite_substr(\"t\".\"title\", $1::bigint, 3::bigint), "
              "sqlite_length(\"t\".\"n\"), sqlite_typeof(\"t\".\"r\"), sqlite_round(\"t\".\"r\", 1::bigint), sqlite_round($2::double precision), "
              "sqlite_random(), sqlite_randomblob(4::bigint), sqlite_hex(\"t\".\"b\"), sqlite_unhex('00'), sqlite_char(65::bigint, 66::bigint), "
              "sqlite_unicode('a'), sqlite_printf('%d', (\"t\".\"n\")::text), sqlite_format('%s', $3) FROM \"t\"");
    CHECK_STR(T("SELECT strftime('%s', d, 'utc'), date('now'), time(), datetime(n, 'unixepoch'), julianday(?), unixepoch('now', '-7 day') FROM t"),
              "SELECT sqlite_strftime('%s', \"t\".\"d\", 'utc'), sqlite_date('now'), sqlite_time(), sqlite_datetime(\"t\".\"n\", 'unixepoch'), "
              "sqlite_julianday($1), sqlite_unixepoch('now', '-7 day') FROM \"t\"");
    CHECK_STR(T("SELECT json_extract(title, '$.a'), json_valid(title), json_type(title), json_array_length(title), "
                "concat_ws(',', n, title), levenshtein(title, 'x'), editdist3(title, 'x'), spellfix1_editdist(title, 'y') FROM t"),
              "SELECT sqlite_json_extract(\"t\".\"title\", '$.a'), sqlite_json_valid(\"t\".\"title\"), sqlite_json_type(\"t\".\"title\"), "
              "sqlite_json_array_length(\"t\".\"title\"), sqlite_concat_ws(',', (\"t\".\"n\")::text, \"t\".\"title\"), "
              "sqlite_levenshtein(\"t\".\"title\", 'x'), sqlite_editdist3(\"t\".\"title\", 'x'), sqlite_editdist3(\"t\".\"title\", 'y') FROM \"t\"");
    /* -> and ->> */
    CHECK_STR(T("SELECT title -> 'a', title ->> '$.b', title -> 0 FROM t"),
              "SELECT sqlite_json_arrow(\"t\".\"title\", 'a'), sqlite_json_arrow2(\"t\".\"title\", '$.b'), sqlite_json_arrow(\"t\".\"title\", '0') FROM \"t\"");
    /* division and modulo */
    CHECK_STR(T("SELECT n / 2, n / r, n % 3, n % ?, r / 0 FROM t"),
              "SELECT \"t\".\"n\" / 2, sqlite_div(\"t\".\"n\", \"t\".\"r\"), \"t\".\"n\" % 3, sqlite_mod(\"t\".\"n\", $1::bigint), "
              "sqlite_div(\"t\".\"r\", 0::bigint) FROM \"t\"");
    CHECK_STR(T("SELECT CAST(n / 100 AS INTEGER), n + title, -n, n * 1.5 FROM t"),
              "SELECT \"t\".\"n\" / 100, \"t\".\"n\" + sqlite_cast_numeric(\"t\".\"title\"), -\"t\".\"n\", \"t\".\"n\" * 1.5::double precision FROM \"t\"");
    /* boolean context */
    CHECK_STR(T("SELECT 1 FROM t WHERE n"), "SELECT 1 FROM \"t\" WHERE sqlite_truthy(\"t\".\"n\")");
    CHECK_STR(T("SELECT 1 FROM t WHERE NOT n AND (? OR title)"),
              "SELECT 1 FROM \"t\" WHERE NOT sqlite_truthy(\"t\".\"n\") AND (sqlite_truthy($1) OR sqlite_truthy(\"t\".\"title\"))");
    CHECK_STR(T("SELECT 1 FROM t WHERE CASE WHEN n THEN n > 0 ELSE 1 END"),
              "SELECT 1 FROM \"t\" WHERE sqlite_truthy(CASE WHEN sqlite_truthy(\"t\".\"n\") THEN (\"t\".\"n\" > 0)::integer ELSE 1 END)");
    CHECK_STR(T("SELECT 1 FROM t WHERE 1 AND NOT 0"), "SELECT 1 FROM \"t\" WHERE TRUE AND NOT FALSE");
    CHECK_STR(T("SELECT 1 FROM t WHERE n > 1 = 1"), "SELECT 1 FROM \"t\" WHERE (\"t\".\"n\" > 1)::integer = 1");
    /* predicate in value context stays bool */
    CHECK_STR(T("SELECT n = 1, n IN (1, 2), title IS NULL FROM t"),
              "SELECT \"t\".\"n\" = 1, \"t\".\"n\" IN (1, 2), \"t\".\"title\" IS NULL FROM \"t\"");
    CHECK_STR(T("SELECT sum(n > 0) FROM t"), "SELECT sum((\"t\".\"n\" > 0)::integer) FROM \"t\"");
    /* CAST */
    CHECK_STR(T("SELECT CAST(title AS INTEGER), CAST(n AS REAL), CAST(n AS TEXT), CAST(title AS BLOB), CAST(title AS NUMERIC), CAST(r AS INT) FROM t"),
              "SELECT sqlite_cast_int(\"t\".\"title\"), (\"t\".\"n\")::double precision, (\"t\".\"n\")::text, sqlite_cast_blob(\"t\".\"title\"), "
              "sqlite_cast_numeric(\"t\".\"title\"), sqlite_cast_int(\"t\".\"r\") FROM \"t\"");
    /* REAL to TEXT keeps SQLite's spelling (1.0, not PG's 1) */
    CHECK_STR(T("SELECT CAST(r AS TEXT) FROM t"), "SELECT sqlite_text(\"t\".\"r\") FROM \"t\"");
    /* collations */
    CHECK_STR(T("SELECT 1 FROM t ORDER BY title COLLATE NOCASE, title COLLATE BINARY DESC, title COLLATE icu_root, title COLLATE naturalsort, title COLLATE RTRIM"),
              "SELECT 1 FROM \"t\" ORDER BY \"t\".\"title\" COLLATE pgplex.nocase NULLS FIRST, \"t\".\"title\" COLLATE \"C\" DESC NULLS LAST, "
              "\"t\".\"title\" COLLATE pgplex.icu_root NULLS FIRST, \"t\".\"title\" COLLATE pgplex.naturalsort NULLS FIRST, \"t\".\"title\" COLLATE \"C\" NULLS FIRST");
    CHECK_STR(T("SELECT 1 FROM t WHERE name = title"), "SELECT 1 FROM \"t\" WHERE \"t\".\"name\" COLLATE pgplex.nocase = \"t\".\"title\"");
    CHECK_STR(T("SELECT 1 FROM t ORDER BY n COLLATE nocase"), "SELECT 1 FROM \"t\" ORDER BY \"t\".\"n\" NULLS FIRST");
    /* LIMIT */
    CHECK_STR(T("SELECT n FROM t LIMIT -1 OFFSET 5"), "SELECT \"t\".\"n\" FROM \"t\" LIMIT ALL OFFSET 5");
    CHECK_STR(T("SELECT n FROM t LIMIT 5, 10"), "SELECT \"t\".\"n\" FROM \"t\" LIMIT 10 OFFSET 5");
    /* INDEXED BY */
    CHECK_STR(T("SELECT n FROM t INDEXED BY t_n WHERE n = 1"), "SELECT \"t\".\"n\" FROM \"t\" WHERE \"t\".\"n\" = 1");
    CHECK_STR(T("SELECT n FROM t NOT INDEXED"), "SELECT \"t\".\"n\" FROM \"t\"");
    /* select-list aliases */
    CHECK_STR(T("SELECT n AS cnt, title AS st FROM t WHERE st <> ? GROUP BY st HAVING cnt = 0 ORDER BY cnt"),
              "SELECT sqlite_any_value(\"t\".\"n\") AS \"cnt\", \"t\".\"title\" AS \"st\" FROM \"t\" WHERE \"t\".\"title\" <> $1 GROUP BY \"t\".\"title\" "
              "HAVING sqlite_any_value(\"t\".\"n\") = 0 ORDER BY \"cnt\" NULLS FIRST");
    CHECK_STR(T("SELECT count(*) AS c FROM t GROUP BY n HAVING c > 1 ORDER BY c + 1"),
              "SELECT count(*) AS \"c\" FROM \"t\" GROUP BY \"t\".\"n\" HAVING count(*) > 1 ORDER BY count(*) + 1 NULLS FIRST");
    /* bare columns next to aggregates */
    CHECK_STR(T("SELECT title, count(*) FROM t GROUP BY n"),
              "SELECT sqlite_any_value(\"t\".\"title\") AS \"title\", count(*) FROM \"t\" GROUP BY \"t\".\"n\"");
    CHECK_STR(T("SELECT title, count(*) FROM t GROUP BY id"), "SELECT \"t\".\"title\", count(*) FROM \"t\" GROUP BY \"t\".\"id\"");
    CHECK_STR(T("SELECT title, max(n) FROM t"), "SELECT sqlite_any_value(\"t\".\"title\") AS \"title\", max(\"t\".\"n\") FROM \"t\"");
    /* DISTINCT with ORDER BY outside the select list */
    CHECK_STR(T("SELECT DISTINCT n FROM t ORDER BY title COLLATE icu_root"),
              "SELECT \"t\".\"n\" FROM \"t\" GROUP BY 1 ORDER BY sqlite_any_value(\"t\".\"title\") COLLATE pgplex.icu_root NULLS FIRST");
    CHECK_STR(T("SELECT DISTINCT(t.id) FROM t GROUP BY t.id ORDER BY count(*)"),
              "SELECT \"t\".\"id\" FROM \"t\" GROUP BY \"t\".\"id\" ORDER BY count(*) NULLS FIRST");
    CHECK_STR(T("SELECT DISTINCT n FROM t ORDER BY n DESC"), "SELECT DISTINCT \"t\".\"n\" FROM \"t\" ORDER BY \"t\".\"n\" DESC NULLS LAST");
    /* constants in GROUP BY / ORDER BY */
    CHECK_STR(T("SELECT count(*) FROM t GROUP BY NULL ORDER BY 'x', 1"),
              "SELECT count(*) FROM \"t\" GROUP BY NULL::text ORDER BY NULL::text NULLS FIRST, 1 NULLS FIRST");
    /* CURRENT_TIMESTAMP */
    CHECK_STR(T("SELECT CURRENT_TIMESTAMP, CURRENT_DATE, CURRENT_TIME"),
              "(none)");   /* no table: stays in SQLite */
    CHECK(R.route == PGX_ROUTE_LOCAL);
    CHECK_STR(T("SELECT CURRENT_TIMESTAMP FROM t"), "SELECT sqlite_datetime('now') FROM \"t\"");
    /* IS / IS NOT / postfix NULL tests */
    CHECK_STR(T("SELECT 1 FROM t WHERE n IS ? AND title IS NOT 'a' AND r IS NULL AND b IS NOT NULL AND n ISNULL AND n NOTNULL AND n NOT NULL"),
              "SELECT 1 FROM \"t\" WHERE \"t\".\"n\" IS NOT DISTINCT FROM $1 AND \"t\".\"title\" IS DISTINCT FROM 'a' AND \"t\".\"r\" IS NULL "
              "AND \"t\".\"b\" IS NOT NULL AND \"t\".\"n\" IS NULL AND \"t\".\"n\" IS NOT NULL AND \"t\".\"n\" IS NOT NULL");
    CHECK_STR(T("SELECT 1 FROM t WHERE ? IS NULL"), "SELECT 1 FROM \"t\" WHERE $1::text IS NULL");
    CHECK_STR(T("SELECT 1 FROM t WHERE n IS TRUE"), "SELECT 1 FROM \"t\" WHERE sqlite_truthy(\"t\".\"n\") IS TRUE");
    /* literals */
    CHECK_STR(T("SELECT 'it''s', X'0aFF', 0x10, TRUE, FALSE, 1e3, NULL FROM t"),
              "SELECT 'it''s', '\\x0aFF'::bytea, 16, 1, 0, 1e3::double precision, NULL FROM \"t\"");
    CHECK_STR(T("SELECT 9223372036854775808 FROM t"), "SELECT 9223372036854775808::double precision FROM \"t\"");
    /* text vs number comparisons */
    CHECK_STR(T("SELECT 1 FROM t WHERE n = '5' AND n = 'abc' AND title = n AND n IN ('a', 1)"),
              "SELECT 1 FROM \"t\" WHERE \"t\".\"n\" = '5' AND (\"t\".\"n\")::text = 'abc' AND sqlite_cast_numeric(\"t\".\"title\") = \"t\".\"n\" "
              "AND (\"t\".\"n\")::text IN ('a', '1')");
    /* IN */
    CHECK_STR(T("SELECT 1 FROM t WHERE n IN () OR n NOT IN ()"), "SELECT 1 FROM \"t\" WHERE FALSE OR TRUE");
    CHECK_STR(T("SELECT 1 FROM t WHERE n IN (SELECT a FROM u) AND (n, r) IN (SELECT x, y FROM k)"),
              "SELECT 1 FROM \"t\" WHERE \"t\".\"n\" IN (SELECT \"u\".\"a\" FROM \"u\") AND (\"t\".\"n\", \"t\".\"r\") IN (SELECT \"k\".\"x\", \"k\".\"y\" FROM \"k\")");
    CHECK_STR(T("SELECT 1 FROM t WHERE n IN (SELECT value FROM json_each(?))"),
              "SELECT 1 FROM \"t\" WHERE (\"t\".\"n\")::text IN (SELECT \"json_each\".\"value\" FROM json_array_elements_text(($1)::json) AS \"json_each\"(\"value\"))");
    CHECK_STR(T("SELECT 1 FROM t WHERE n BETWEEN 1 AND ? AND r NOT BETWEEN 0 AND 1"),
              "SELECT 1 FROM \"t\" WHERE \"t\".\"n\" BETWEEN 1 AND $1 AND \"t\".\"r\" NOT BETWEEN 0 AND 1");
    /* precedence */
    CHECK_STR(T("SELECT (n + 1) * 2, n - (r - 1), -(-n), (n || 'a') || 'b', ~n & 3, n << 2 FROM t"),
              "SELECT (\"t\".\"n\" + 1) * 2, \"t\".\"n\" - (\"t\".\"r\" - 1), -(-\"t\".\"n\"), (\"t\".\"n\")::text || 'a' || 'b', ~\"t\".\"n\" & 3, "
              "\"t\".\"n\" << (2)::integer FROM \"t\"");
    CHECK_STR(T("SELECT 1 FROM t WHERE (n = 1 OR n = 2) AND NOT (n = 3 AND r = 4)"),
              "SELECT 1 FROM \"t\" WHERE (\"t\".\"n\" = 1 OR \"t\".\"n\" = 2) AND NOT (\"t\".\"n\" = 3 AND \"t\".\"r\" = 4)");
    /* joins */
    CHECK_STR(T("SELECT 1 FROM t, u, k WHERE t.n = u.a"),
              "SELECT 1 FROM \"t\" CROSS JOIN \"u\" CROSS JOIN \"k\" WHERE \"t\".\"n\" = \"u\".\"a\"");
    CHECK_STR(T("SELECT 1 FROM t JOIN u ON u.a = k.x JOIN k ON k.y = t.n"),
              "SELECT 1 FROM \"t\" JOIN \"u\" ON TRUE JOIN \"k\" ON \"k\".\"y\" = \"t\".\"n\" WHERE \"u\".\"a\" = \"k\".\"x\"");
    CHECK_STR(T("SELECT * FROM u NATURAL JOIN k"), "SELECT \"u\".\"a\", \"u\".\"b\", \"k\".\"x\", \"k\".\"y\", \"k\".\"z\" FROM \"u\" JOIN \"k\" ON TRUE");
    CHECK_STR(T("SELECT * FROM t LEFT OUTER JOIN v USING (id) CROSS JOIN u"),
              "SELECT \"t\".\"id\", \"t\".\"name\", \"t\".\"n\", \"t\".\"r\", \"t\".\"b\", \"t\".\"flag\", \"t\".\"title\", \"t\".\"d\", \"v\".*, "
              "\"u\".\"a\", \"u\".\"b\" FROM \"t\" LEFT JOIN \"v\" USING (\"id\") CROSS JOIN \"u\"");
    CHECK_STR(T("SELECT 1 FROM t INNER JOIN u RIGHT JOIN k ON k.x = u.a FULL JOIN f ON 1"),
              "SELECT 1 FROM \"t\" CROSS JOIN \"u\" RIGHT JOIN \"k\" ON \"k\".\"x\" = \"u\".\"a\" FULL JOIN \"f\" ON TRUE");
    /* subqueries, derived tables, CTEs, compound, VALUES */
    CHECK_STR(T("SELECT c FROM (SELECT count(*) AS c FROM t)"), "SELECT \"pgplex_s1\".\"c\" FROM (SELECT count(*) AS \"c\" FROM \"t\") AS \"pgplex_s1\"");
    CHECK_STR(T("WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 5) SELECT x FROM c, t"),
              "WITH RECURSIVE \"c\"(\"x\") AS (SELECT 1::bigint UNION ALL SELECT \"c\".\"x\" + 1 FROM \"c\" WHERE \"c\".\"x\" < 5) SELECT \"c\".\"x\" FROM \"c\" CROSS JOIN \"t\"");
    CHECK_STR(T("WITH w AS MATERIALIZED (SELECT n FROM t) SELECT n FROM w"),
              "WITH \"w\" AS MATERIALIZED (SELECT \"t\".\"n\" FROM \"t\") SELECT \"w\".\"n\" FROM \"w\"");
    CHECK_STR(T("SELECT n FROM t UNION SELECT title FROM t ORDER BY 1"),
              "SELECT (\"t\".\"n\")::text AS \"n\" FROM \"t\" UNION SELECT \"t\".\"title\" FROM \"t\" ORDER BY 1 NULLS FIRST");
    CHECK_STR(T("SELECT n AS x FROM t EXCEPT SELECT a FROM u INTERSECT SELECT x FROM k ORDER BY x DESC"),
              "SELECT \"t\".\"n\" AS \"x\" FROM \"t\" EXCEPT SELECT \"u\".\"a\" FROM \"u\" INTERSECT SELECT \"k\".\"x\" FROM \"k\" ORDER BY \"x\" DESC NULLS LAST");
    CHECK_STR(T("SELECT * FROM (VALUES (1, 'a'), (2, 3)) AS q JOIN t ON t.n = q.column1"),
              "SELECT * FROM (VALUES (1, 'a'), (2, '3')) AS \"q\" JOIN \"t\" ON \"t\".\"n\" = \"q\".\"column1\"");
    CHECK_STR(T("SELECT EXISTS (SELECT 1 FROM u WHERE u.a = t.n), (SELECT max(a) FROM u) FROM t"),
              "SELECT EXISTS (SELECT 1 FROM \"u\" WHERE \"u\".\"a\" = \"t\".\"n\"), (SELECT max(\"u\".\"a\") FROM \"u\") FROM \"t\"");
    /* window functions */
    CHECK_STR(T("SELECT row_number() OVER (PARTITION BY n ORDER BY r DESC ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW), "
                "sum(n) FILTER (WHERE r > 0) OVER w, lag(n, 1) OVER (w) FROM t WINDOW w AS (ORDER BY id)"),
              "SELECT row_number() OVER (PARTITION BY \"t\".\"n\" ORDER BY \"t\".\"r\" DESC NULLS LAST ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW), "
              "sum(\"t\".\"n\") FILTER (WHERE \"t\".\"r\" > 0) OVER \"w\", lag(\"t\".\"n\", 1) OVER \"w\" FROM \"t\" WINDOW \"w\" AS (ORDER BY \"t\".\"id\" NULLS FIRST)");
    CHECK_STR(T("SELECT group_concat(title ORDER BY n) FROM t"), "SELECT sqlite_group_concat(\"t\".\"title\" ORDER BY \"t\".\"n\" NULLS FIRST) FROM \"t\"");
    CHECK_STR(T("SELECT zeroblob(4) FROM t"), "SELECT decode(repeat('00', (4)::integer), 'hex') FROM \"t\"");
}

static void test_dml(void)
{
    /* INSERT: explicit column list, RETURNING of the rowid column */
    CHECK_STR(T("INSERT INTO t (n, title) VALUES (?, ?)"), "INSERT INTO \"t\" (\"n\", \"title\") VALUES ($1, $2) RETURNING \"id\"");
    CHECK(R.kind == PGX_K_INSERT && R.route == PGX_ROUTE_PG && R.is_write && R.rowid_col == 0);
    CHECK_STR(R.table, "t");
    CHECK_STR(T("INSERT INTO u VALUES (1, 'x')"), "INSERT INTO \"u\" (\"a\", \"b\") VALUES (1, 'x') RETURNING \"_rowid\"");
    CHECK_STR(T("INSERT INTO t (n) VALUES (1) RETURNING id, title"), "INSERT INTO \"t\" (\"n\") VALUES (1) RETURNING \"t\".\"id\", \"t\".\"title\", \"id\"");
    CHECK(R.rowid_col == 2);
    CHECK_STR(T("INSERT INTO u DEFAULT VALUES"), "INSERT INTO \"u\" DEFAULT VALUES RETURNING \"_rowid\"");
    CHECK_STR(T("INSERT INTO t (n, title, b, flag) VALUES (?, 5, 'x', 2 > 1)"),
              "INSERT INTO \"t\" (\"n\", \"title\", \"b\", \"flag\") VALUES ($1, '5', sqlite_cast_blob('x'), (2 > 1)::integer) RETURNING \"id\"");
    CHECK_STR(T("INSERT INTO t (n) SELECT title FROM t"), "INSERT INTO \"t\" (\"n\") SELECT sqlite_cast_int(\"t\".\"title\") AS \"title\" FROM \"t\" RETURNING \"id\"");
    CHECK_STR(T("INSERT INTO f(rowid, title) SELECT id, title FROM t"),
              "INSERT INTO \"f\" (\"docid\", \"title\") SELECT \"t\".\"id\", \"t\".\"title\" FROM \"t\" RETURNING \"docid\"");
    CHECK_STR(T("INSERT INTO fc(rowid, name) VALUES (1, 'a')"), "INSERT INTO \"fc\" (\"docid\", \"name\") VALUES (1, 'a')");
    /* OR IGNORE / OR REPLACE / REPLACE */
    CHECK_STR(T("INSERT OR IGNORE INTO u (a, b) VALUES (1, 'x')"),
              "INSERT INTO \"u\" (\"a\", \"b\") VALUES (1, 'x') ON CONFLICT DO NOTHING RETURNING \"_rowid\"");
    CHECK_STR(T("INSERT OR REPLACE INTO u (a, b) VALUES (1, 'x')"),
              "INSERT INTO \"u\" (\"a\", \"b\") VALUES (1, 'x') ON CONFLICT (\"a\") DO UPDATE SET \"b\" = EXCLUDED.\"b\" RETURNING \"_rowid\"");
    CHECK_STR(T("REPLACE INTO t (id, n) VALUES (?, ?)"),
              "INSERT INTO \"t\" (\"id\", \"n\") VALUES ($1, $2) ON CONFLICT (\"id\") DO UPDATE SET \"name\" = EXCLUDED.\"name\", \"n\" = EXCLUDED.\"n\", "
              "\"r\" = EXCLUDED.\"r\", \"b\" = EXCLUDED.\"b\", \"flag\" = EXCLUDED.\"flag\", \"title\" = EXCLUDED.\"title\", \"d\" = EXCLUDED.\"d\" RETURNING \"id\"");
    /* two keys: PG cannot replace on both in one statement (a DELETE CTE is not seen by the unique check) */
    CHECK_STR(T("INSERT OR REPLACE INTO k (x, y, z) VALUES (?, 2, ?)"),
              "error: unsupported: INSERT OR REPLACE that can conflict on several unique keys");
    CHECK_STR(T("INSERT OR REPLACE INTO u (b) VALUES ('x')"), "INSERT INTO \"u\" (\"b\") VALUES ('x') RETURNING \"_rowid\"");
    /* upsert */
    CHECK_STR(T("INSERT INTO u (a, b) VALUES (:a, :b) ON CONFLICT (a) DO UPDATE SET b = excluded.b || u.b WHERE u.a > 0"),
              "INSERT INTO \"u\" (\"a\", \"b\") VALUES ($1, $2) ON CONFLICT (\"a\") DO UPDATE SET \"b\" = \"excluded\".\"b\" || \"u\".\"b\" "
              "WHERE \"u\".\"a\" > 0 RETURNING \"_rowid\"");
    CHECK_STR(T("INSERT INTO u (a) VALUES (1) ON CONFLICT DO NOTHING"), "INSERT INTO \"u\" (\"a\") VALUES (1) ON CONFLICT DO NOTHING RETURNING \"_rowid\"");
    /* UPDATE */
    CHECK_STR(T("UPDATE OR IGNORE t SET n = ?, title = n, n = 3 WHERE id = ?"),
              "UPDATE \"t\" SET \"title\" = (\"t\".\"n\")::text, \"n\" = 3 WHERE \"t\".\"id\" = $1");
    CHECK(R.kind == PGX_K_UPDATE && R.n_sqlite_params == 2 && R.n_pg_params == 1 && R.param_map[0] == 2);
    CHECK_STR(T("UPDATE t SET n = u.a FROM u WHERE u.b = t.title"),
              "UPDATE \"t\" SET \"n\" = \"u\".\"a\" FROM \"u\" WHERE \"u\".\"b\" = \"t\".\"title\"");
    CHECK_STR(T("UPDATE t SET (n, r) = (1, 2.5), rowid = 4"), "UPDATE \"t\" SET (\"n\", \"r\") = (1, 2.5::double precision), \"id\" = 4");
    CHECK_STR(T("UPDATE t SET n = 1 ORDER BY n LIMIT 1"), "error: unsupported: UPDATE with ORDER BY/LIMIT");
    /* DELETE */
    CHECK_STR(T("DELETE FROM u WHERE rowid = ? RETURNING a"), "DELETE FROM \"u\" WHERE \"u\".\"_rowid\" = $1 RETURNING \"u\".\"a\"");
    CHECK(R.kind == PGX_K_DELETE && R.rowid_col == -1);
    CHECK_STR(T("WITH x AS (SELECT 1 AS v) DELETE FROM t WHERE n IN (SELECT v FROM x)"),
              "WITH \"x\" AS (SELECT 1 AS \"v\") DELETE FROM \"t\" WHERE \"t\".\"n\" IN (SELECT \"x\".\"v\" FROM \"x\")");
}

static void test_routing(void)
{
    CHECK_STR(T("SELECT * FROM sqlite_master"), "(none)");
    CHECK(R.kind == PGX_K_SELECT && R.route == PGX_ROUTE_LOCAL && !R.pg_tables);
    CHECK_STR(T("SELECT word FROM s_vocab"), "(none)");
    CHECK(R.route == PGX_ROUTE_LOCAL);
    T("INSERT INTO s(word, rank) SELECT title, count(*) FROM t GROUP BY title");
    CHECK(R.route == PGX_ROUTE_MIXED && !R.pg_sql && R.pg_tables && !strcmp(R.pg_tables[0], "t") && !R.pg_tables[1] && !R.is_write);
    T("SELECT word FROM s JOIN t ON t.title = s.word");
    CHECK(R.route == PGX_ROUTE_MIXED && R.kind == PGX_K_SELECT);
    T("INSERT INTO t (title) SELECT word FROM s");
    CHECK_STR(buf, "error: unsupported: statement writes PostgreSQL table t and reads local tables");
    T("INSERT INTO f(f) VALUES('optimize')");
    CHECK(R.route == PGX_ROUTE_LOCAL && R.kind == PGX_K_INSERT);
    T("UPDATE sqlite_schema SET sql = 'x' WHERE name = 't'");
    CHECK(R.route == PGX_ROUTE_LOCAL);
    T("DELETE FROM s");
    CHECK(R.route == PGX_ROUTE_LOCAL);
    T("SELECT n FROM t WHERE id IN (SELECT rowid FROM temp.tok)");
    CHECK(R.route == PGX_ROUTE_MIXED);
    T("SELECT last_insert_rowid()");
    CHECK(R.route == PGX_ROUTE_LOCAL);
    T("SELECT * FROM nosuch");
    CHECK(R.route == PGX_ROUTE_PG && R.pg_tables && !strcmp(R.pg_tables[0], "nosuch"));
    /* transactions */
    CHECK_STR(T("BEGIN IMMEDIATE"), "BEGIN");
    CHECK(R.kind == PGX_K_BEGIN && R.route == PGX_ROUTE_BOTH && R.begin_mode == 1);
    CHECK_STR(T("END TRANSACTION"), "COMMIT");
    CHECK(R.kind == PGX_K_COMMIT);
    CHECK_STR(T("ROLLBACK"), "ROLLBACK");
    CHECK_STR(T("SAVEPOINT Sp1"), "SAVEPOINT \"sp1\"");
    CHECK(R.kind == PGX_K_SAVEPOINT && !strcmp(R.savepoint, "sp1"));
    CHECK_STR(T("RELEASE sp1"), "RELEASE SAVEPOINT \"sp1\"");
    CHECK(R.kind == PGX_K_RELEASE);
    CHECK_STR(T("ROLLBACK TRANSACTION TO SAVEPOINT SP1"), "ROLLBACK TO SAVEPOINT \"sp1\"");
    CHECK(R.kind == PGX_K_ROLLBACK_TO);
    /* PRAGMA and friends */
    CHECK_STR(T("PRAGMA Cache_Size = -2000"), "(none)");
    CHECK(R.kind == PGX_K_PRAGMA && R.route == PGX_ROUTE_LOCAL && !strcmp(R.pragma, "cache_size") && !strcmp(R.pragma_arg, "-2000"));
    T("PRAGMA writable_schema = 'RESET'");
    CHECK(R.route == PGX_ROUTE_LOCAL && !strcmp(R.pragma_arg, "RESET"));
    T("pragma main.integrity_check;");
    CHECK(R.kind == PGX_K_PRAGMA && !strcmp(R.pragma, "integrity_check") && !R.pragma_arg);
    CHECK_STR(T("VACUUM"), "VACUUM");
    CHECK(R.kind == PGX_K_VACUUM && R.route == PGX_ROUTE_BOTH);
    CHECK_STR(T("ANALYZE"), "ANALYZE");
    CHECK_STR(T("ANALYZE t"), "ANALYZE \"t\"");
    CHECK_STR(T("REINDEX"), "(none)");
    CHECK(R.kind == PGX_K_REINDEX && R.route == PGX_ROUTE_LOCAL);
    CHECK_STR(T("REINDEX t_n"), "REINDEX INDEX \"t_n\"");
    T("ATTACH DATABASE 'x.db' AS x");
    CHECK(R.kind == PGX_K_ATTACH && R.route == PGX_ROUTE_LOCAL);
    T("DETACH x");
    CHECK(R.kind == PGX_K_DETACH && R.route == PGX_ROUTE_LOCAL);
    T("EXPLAIN QUERY PLAN SELECT * FROM t");
    CHECK(R.kind == PGX_K_EXPLAIN && R.route == PGX_ROUTE_LOCAL);
    T("  -- nothing\n  ");
    CHECK(R.kind == PGX_K_OTHER && R.route == PGX_ROUTE_LOCAL && !R.pg_sql);
}

static void test_ddl(void)
{
    CHECK_STR(T("CREATE TABLE IF NOT EXISTS 'x' ('id' INTEGER PRIMARY KEY AUTOINCREMENT NOT NULL, 'name' varchar(255) COLLATE NOCASE, "
                "'flag' boolean DEFAULT 't', 'n' integer(8) default '0', 'w' string, d datetime DEFAULT CURRENT_TIMESTAMP, "
                "r float CHECK (r > 0), b blob, \"pid\" integer REFERENCES t(id) ON DELETE CASCADE, CONSTRAINT u1 UNIQUE (name, n) ON CONFLICT REPLACE)"),
              "CREATE TABLE IF NOT EXISTS \"x\" (\"id\" bigint GENERATED BY DEFAULT AS IDENTITY PRIMARY KEY, \"name\" text COLLATE pgplex.nocase, "
              "\"flag\" bigint DEFAULT 1, \"n\" bigint DEFAULT '0', \"w\" text COLLATE \"C\", \"d\" bigint DEFAULT sqlite_cast_int(sqlite_datetime('now')), "
              "\"r\" double precision CHECK (\"r\" > 0), \"b\" bytea, \"pid\" bigint REFERENCES \"t\" (\"id\") ON DELETE CASCADE, "
              "UNIQUE (\"name\", \"n\"))");
    CHECK(R.kind == PGX_K_DDL && R.route == PGX_ROUTE_BOTH && R.is_write && !strcmp(R.table, "x"));
    CHECK_STR(T("CREATE TABLE y (a INT, b TEXT COLLATE BINARY, PRIMARY KEY (a, b)) WITHOUT ROWID"),
              "CREATE TABLE \"y\" (\"a\" bigint, \"b\" text COLLATE \"C\", PRIMARY KEY (\"a\", \"b\"))");
    CHECK_STR(T("CREATE TABLE z (a, b NUMERIC, c INT COLLATE NOCASE)"),
              "CREATE TABLE \"z\" (\"a\" text COLLATE \"C\", \"b\" text COLLATE \"C\", \"c\" bigint, \"_rowid\" bigint GENERATED BY DEFAULT AS IDENTITY UNIQUE)");
    CHECK_STR(T("CREATE TEMP TABLE tt (a integer primary key)"), "CREATE TEMP TABLE \"tt\" (\"a\" bigint GENERATED BY DEFAULT AS IDENTITY PRIMARY KEY)");
    CHECK_STR(T("CREATE TABLE zz (a text DEFAULT 'x', b integer DEFAULT 'abc')"), "error: unsupported: text DEFAULT on a numeric column");
    /* indexes */
    CHECK_STR(T("CREATE UNIQUE INDEX IF NOT EXISTS i1 ON t (name COLLATE NOCASE, n DESC, title COLLATE icu_root, lower(title), n COLLATE naturalsort) WHERE n > 0"),
              "CREATE UNIQUE INDEX IF NOT EXISTS \"i1\" ON \"t\" (\"name\" COLLATE pgplex.nocase NULLS FIRST, \"n\" DESC NULLS LAST, "
              "\"title\" COLLATE pgplex.icu_root NULLS FIRST, (lower(\"title\")) NULLS FIRST, \"n\" NULLS FIRST) WHERE \"n\" > 0");
    CHECK_STR(T("CREATE INDEX 'index_metadata_agent_provider_group_items_on_metadata_agent_provider_id' ON 'u' ('a')"),
              "CREATE INDEX \"index_metadata_agent_provider_group_items_on_metadata__58096d3c\" ON \"u\" (\"a\" NULLS FIRST)");
    T("CREATE INDEX sv ON s_vocab(word)");
    CHECK(R.route == PGX_ROUTE_LOCAL);
    /* views */
    CHECK_STR(T("CREATE VIEW IF NOT EXISTS w AS SELECT n, count(*) FROM t GROUP BY n"),
              "CREATE OR REPLACE VIEW \"w\" AS SELECT \"t\".\"n\", count(*) FROM \"t\" GROUP BY \"t\".\"n\"");
    /* virtual tables */
    CHECK_STR(T("CREATE VIRTUAL TABLE ft USING fts4(title, body, tokenize=collating 'root@colstrength=primary')"),
              "CREATE TABLE \"ft\" (\"docid\" bigint GENERATED BY DEFAULT AS IDENTITY PRIMARY KEY, \"title\" text COLLATE \"C\", \"body\" text COLLATE \"C\")");
    CHECK_STR(T("CREATE VIRTUAL TABLE ftc USING fts4(content='t', title, name)"),
              "CREATE VIEW \"ftc\" AS SELECT \"id\" AS \"docid\", \"title\", \"name\" FROM \"t\";\n"
              "CREATE RULE \"ftc_i\" AS ON INSERT TO \"ftc\" DO INSTEAD NOTHING;\n"
              "CREATE RULE \"ftc_u\" AS ON UPDATE TO \"ftc\" DO INSTEAD NOTHING;\n"
              "CREATE RULE \"ftc_d\" AS ON DELETE TO \"ftc\" DO INSTEAD NOTHING");
    CHECK_STR(T("CREATE VIRTUAL TABLE rt USING rtree(id, minX, maxX)"),
              "CREATE TABLE \"rt\" (\"id\" bigint PRIMARY KEY, \"minX\" double precision, \"maxX\" double precision)");
    T("CREATE VIRTUAL TABLE sp USING spellfix1");
    CHECK(R.route == PGX_ROUTE_LOCAL && R.kind == PGX_K_DDL);
    T("CREATE VIRTUAL TABLE temp.tok USING fts3tokenize('icu')");
    CHECK(R.route == PGX_ROUTE_LOCAL);
    /* triggers */
    CHECK_STR(T("CREATE TRIGGER tg AFTER UPDATE OF title, n ON t WHEN new.n IN (1, 2) BEGIN "
                "INSERT INTO f(docid, title) VALUES(new.rowid, new.title); DELETE FROM f WHERE docid = old.rowid; END"),
              "CREATE OR REPLACE FUNCTION \"pgplex_trg_tg\"() RETURNS trigger LANGUAGE plpgsql AS $pgplex$ BEGIN IF NEW.\"n\" IN (1, 2) THEN "
              "INSERT INTO \"f\" (\"docid\", \"title\") VALUES (NEW.\"id\", NEW.\"title\"); DELETE FROM \"f\" WHERE \"f\".\"docid\" = OLD.\"id\"; "
              "END IF; RETURN NULL; END $pgplex$;\n"
              "CREATE TRIGGER \"tg\" AFTER UPDATE OF \"title\", \"n\" ON \"t\" FOR EACH ROW EXECUTE FUNCTION \"pgplex_trg_tg\"()");
    CHECK_STR(T("CREATE TRIGGER IF NOT EXISTS tb BEFORE DELETE ON u BEGIN SELECT RAISE(ABORT, 'no') WHERE old.a = 1; "
                "SELECT RAISE(IGNORE) FROM k WHERE k.x = old.a; SELECT CASE WHEN old.b IS NULL THEN RAISE(ABORT, 'null') END; SELECT max(1, 2); END"),
              "CREATE OR REPLACE FUNCTION \"pgplex_trg_tb\"() RETURNS trigger LANGUAGE plpgsql AS $pgplex$ BEGIN "
              "IF OLD.\"a\" = 1 THEN RAISE EXCEPTION '%', 'no'; END IF; "
              "IF EXISTS (SELECT 1 FROM \"k\" WHERE \"k\".\"x\" = OLD.\"a\") THEN RETURN NULL; END IF; "
              "IF OLD.\"b\" IS NULL THEN RAISE EXCEPTION '%', 'null'; END IF; "
              "PERFORM sqlite_max(1, 2); RETURN OLD; END $pgplex$;\n"
              "CREATE OR REPLACE TRIGGER \"tb\" BEFORE DELETE ON \"u\" FOR EACH ROW EXECUTE FUNCTION \"pgplex_trg_tb\"()");
    CHECK_STR(T("CREATE TRIGGER tf BEFORE INSERT ON u BEGIN SELECT RAISE(FAIL, 'x'); END"), "error: unsupported: RAISE(FAIL) in trigger body");
    CHECK_STR(T("CREATE TRIGGER tl AFTER INSERT ON u BEGIN INSERT INTO s(word) VALUES (new.b); END"),
              "error: unsupported: trigger on a PostgreSQL table that touches local tables");
    /* ALTER */
    CHECK_STR(T("ALTER TABLE 'u' ADD 'c' integer(8) default '0'"), "ALTER TABLE \"u\" ADD COLUMN \"c\" bigint DEFAULT '0'");
    CHECK_STR(T("ALTER TABLE 'u' DROP 'b'"), "ALTER TABLE \"u\" DROP COLUMN \"b\"");
    CHECK_STR(T("ALTER TABLE u RENAME COLUMN B TO c"), "ALTER TABLE \"u\" RENAME COLUMN \"b\" TO \"c\"");
    CHECK_STR(T("ALTER TABLE u RENAME TO u2"), "ALTER TABLE \"u\" RENAME TO \"u2\"");
    CHECK_STR(T("ALTER TABLE fc RENAME TO fc2"), "ALTER VIEW \"fc\" RENAME TO \"fc2\"");
    /* DROP */
    CHECK_STR(T("DROP TABLE IF EXISTS 'old'"), "DROP TABLE IF EXISTS \"old\"");
    CHECK_STR(T("DROP TABLE fc"), "DROP VIEW \"fc\"");
    CHECK_STR(T("DROP INDEX t_n"), "DROP INDEX \"t_n\"");
    CHECK_STR(T("DROP VIEW IF EXISTS v"), "DROP VIEW IF EXISTS \"v\"");
    CHECK_STR(T("DROP TRIGGER IF EXISTS trg"), "DROP FUNCTION IF EXISTS \"pgplex_trg_trg\"() CASCADE");
    T("DROP TABLE temp.tok");
    CHECK(R.route == PGX_ROUTE_LOCAL);
    T("DROP TABLE s");
    CHECK(R.route == PGX_ROUTE_LOCAL);
}

static void test_bookkeeping(void)
{
    CHECK_STR(tr_opts("CREATE TABLE IF NOT EXISTS x (a integer)", 1),
              "CREATE TABLE IF NOT EXISTS \"x\" (\"a\" bigint, \"_rowid\" bigint GENERATED BY DEFAULT AS IDENTITY UNIQUE);\n"
              "INSERT INTO pgplex.schema_objects (type, name, tbl_name, sql) VALUES ('table', 'x', 'x', 'CREATE TABLE x (a integer)') "
              "ON CONFLICT (schema_name, name) DO NOTHING");
    CHECK_STR(tr_opts("CREATE UNIQUE INDEX i ON u(b)", 1),
              "CREATE UNIQUE INDEX \"i\" ON \"u\" (\"b\" NULLS FIRST);\n"
              "INSERT INTO pgplex.schema_objects (type, name, tbl_name, sql) VALUES ('index', 'i', 'u', 'CREATE UNIQUE INDEX i ON u(b)') "
              "ON CONFLICT (schema_name, name) DO UPDATE SET type = EXCLUDED.type, tbl_name = EXCLUDED.tbl_name, sql = EXCLUDED.sql");
    CHECK_STR(tr_opts("CREATE VIRTUAL TABLE sp USING spellfix1", 1),
              "INSERT INTO pgplex.schema_objects (type, name, tbl_name, sql) VALUES ('table', 'sp', 'sp', 'CREATE VIRTUAL TABLE sp USING spellfix1') "
              "ON CONFLICT (schema_name, name) DO UPDATE SET type = EXCLUDED.type, tbl_name = EXCLUDED.tbl_name, sql = EXCLUDED.sql");
    CHECK(R.route == PGX_ROUTE_BOTH);
    CHECK_STR(tr_opts("CREATE VIRTUAL TABLE temp.tok USING fts3tokenize('icu')", 1), "(none)");
    CHECK(R.route == PGX_ROUTE_LOCAL);
    CHECK_STR(tr_opts("DROP TABLE u", 1),
              "DROP TABLE \"u\";\nDELETE FROM pgplex.schema_objects WHERE schema_name = current_schema() AND (lower(name) = lower('u') OR lower(tbl_name) = lower('u'))");
    CHECK_STR(tr_opts("DROP INDEX k_z", 1),
              "DROP INDEX \"k_z\";\nDELETE FROM pgplex.schema_objects WHERE schema_name = current_schema() AND (lower(name) = lower('k_z'))");
    CHECK_STR(tr_opts("ALTER TABLE 'k' ADD 'w' integer", 1),
              "ALTER TABLE \"k\" ADD COLUMN \"w\" bigint;\nUPDATE pgplex.schema_objects SET sql = "
              "'CREATE TABLE ''k'' (''x'' integer NOT NULL, ''y'' integer DEFAULT 0, ''z'' text, PRIMARY KEY(''x''), ''w'' integer)' "
              "WHERE schema_name = current_schema() AND lower(name) = lower('k')");
    CHECK_STR(tr_opts("ALTER TABLE k DROP COLUMN y", 1),
              "ALTER TABLE \"k\" DROP COLUMN \"y\";\nUPDATE pgplex.schema_objects SET sql = "
              "'CREATE TABLE ''k'' (''x'' integer NOT NULL, ''z'' text, PRIMARY KEY(''x''))' "
              "WHERE schema_name = current_schema() AND lower(name) = lower('k')");
    CHECK_STR(tr_opts("ALTER TABLE k RENAME COLUMN z TO zz", 1),
              "ALTER TABLE \"k\" RENAME COLUMN \"z\" TO \"zz\";\nUPDATE pgplex.schema_objects SET sql = "
              "'CREATE TABLE ''k'' (''x'' integer NOT NULL, ''y'' integer DEFAULT 0, \"zz\" text, PRIMARY KEY(''x''))' "
              "WHERE schema_name = current_schema() AND lower(name) = lower('k')");
    CHECK_STR(tr_opts("ALTER TABLE k RENAME TO k2", 1),
              "ALTER TABLE \"k\" RENAME TO \"k2\";\nUPDATE pgplex.schema_objects SET tbl_name = 'k2' WHERE schema_name = current_schema() "
              "AND lower(tbl_name) = lower('k');\nUPDATE pgplex.schema_objects SET name = 'k2', sql = "
              "'CREATE TABLE \"k2\" (''x'' integer NOT NULL, ''y'' integer DEFAULT 0, ''z'' text, PRIMARY KEY(''x''))' "
              "WHERE schema_name = current_schema() AND lower(name) = lower('k')");
}

static void test_params_tail_errors(void)
{
    /* ?, ?N, named reuse, mixed */
    T("SELECT ?, ?3, ?, :a, @b, :a, $c FROM t");
    CHECK_STR(buf, "SELECT $1, $2, $3, $4, $5, $6, $7 FROM \"t\"");
    CHECK(R.n_sqlite_params == 7 && R.n_pg_params == 7);
    int want[] = { 1, 3, 4, 5, 6, 5, 7 };
    for (int i = 0; i < 7; i++) CHECK(R.param_map[i] == want[i]);
    T("UPDATE t SET n = :n WHERE id = :id OR n = :n");
    CHECK(R.n_sqlite_params == 2 && R.n_pg_params == 3 && R.param_map[0] == 1 && R.param_map[1] == 2 && R.param_map[2] == 1);
    T("SELECT ?5 FROM t");
    CHECK(R.n_sqlite_params == 5 && R.n_pg_params == 1 && R.param_map[0] == 5);
    /* tails */
    const char *sql = "SELECT n FROM t; INSERT INTO u (a) VALUES (1);  -- end\n", *tail = NULL;
    pgx_translation t;
    char *err = NULL;
    CHECK(pgx_translate(S, sql, -1, NULL, &t, &tail, &err) == 0);
    CHECK_STR(t.pg_sql, "SELECT \"t\".\"n\" FROM \"t\"");
    CHECK(tail == sql + 16);
    pgx_translation_free(&t);
    CHECK(pgx_translate(S, tail, -1, NULL, &t, &tail, &err) == 0);
    CHECK(t.kind == PGX_K_INSERT);
    pgx_translation_free(&t);
    CHECK(pgx_translate(S, tail, -1, NULL, &t, &tail, &err) == 0);
    CHECK(t.kind == PGX_K_OTHER && *tail == 0);
    pgx_translation_free(&t);
    const char *two = "SELECT n FROM t; SELECT 2";
    CHECK(pgx_translate(S, two, 15, NULL, &t, &tail, &err) == 0);   /* nbytes bounds the text */
    CHECK(t.kind == PGX_K_SELECT && tail == two + 15);
    pgx_translation_free(&t);
    /* errors */
    CHECK_STR(T("SELEC 1"), "error: near \"SELEC\": syntax error");
    CHECK_STR(T("SELECT (1"), "error: incomplete input");
    CHECK_STR(T("SELECT n FROM t WHERE n = 'abc"), "error: unrecognized token: \"'abc\"");
    CHECK_STR(T("SELECT 1 2"), "error: near \"2\": syntax error");
    CHECK_STR(T("SELECT soundex(title) FROM t"), "error: unsupported: function soundex()");
    CHECK_STR(T("SELECT nosuchfn(n) FROM t"), "error: unsupported: function nosuchfn()");
    CHECK_STR(T("SELECT json_object('a', n) FROM t"), "error: unsupported: function json_object()");
    CHECK_STR(T("SELECT n FROM t, json_tree(?)"), "(none)");   /* eponymous vtab: local, so MIXED */
    CHECK(R.route == PGX_ROUTE_MIXED);
    CHECK_STR(T("SELECT RAISE(ABORT, 'x') FROM t"), "error: unsupported: RAISE() outside a trigger");
    CHECK_STR(T("SELECT 1 FROM t WHERE r MATCH 'a'"), "error: unsupported: MATCH on something other than an fts4 table");
    CHECK_STR(T("SELECT n FROM t ORDER BY title COLLATE klingon"), "error: unsupported: collation klingon");
    CHECK_STR(T("INSERT INTO nosuch VALUES (1)"), "error: no such table: nosuch");
    CHECK_STR(T("INSERT INTO u (zz) VALUES (1)"), "error: table u has no column named zz");
    CHECK_STR(T("SELECT ?0"), "error: variable number must be between ?1 and ?32766");
    CHECK_STR(T("CREATE TABLE p (a DEFAULT ?)"), "error: unsupported: parameters in DDL");
    CHECK_STR(T("INSERT INTO u (a) VALUES (1) ON CONFLICT DO UPDATE SET a = 2"),
              "error: unsupported: ON CONFLICT DO UPDATE without a conflict target");
}

/* defects found in review; each case failed before its fix */
static void test_review(void)
{
    /* tokens are not NUL-terminated: nbytes ends the statement, digits after it are not read */
    const char *sql = "SELECT name, count(*) FROM t GROUP BY 10";
    pgx_translation r;
    char *err = NULL;
    CHECK(pgx_translate(S, sql, (int)strlen(sql) - 1, NULL, &r, NULL, &err) == 0);
    CHECK_STR(r.pg_sql, "SELECT \"t\".\"name\", count(*) FROM \"t\" GROUP BY 1");
    pgx_translation_free(&r);
    sql = "SELECT ?12 FROM t";
    CHECK(pgx_translate(S, sql, 9, NULL, &r, NULL, &err) == 0 && r.n_sqlite_params == 1);
    pgx_translation_free(&r);
    /* hex literal with digit separators */
    CHECK_STR(T("SELECT 0x1_0 FROM t"), "SELECT 16 FROM \"t\"");
    /* DROP uses the name as created: PG identifiers are case-sensitive */
    CHECK_STR(T("DROP INDEX ix_mixed"), "DROP INDEX \"Ix_Mixed\"");
    CHECK_STR(T("DROP TRIGGER TRG_MIXED"), "DROP FUNCTION \"pgplex_trg_Trg_Mixed\"() CASCADE");
    CHECK_STR(T("DROP VIEW V"), "DROP VIEW \"v\"");
    /* negative LIMIT / OFFSET (literal or bound) mean "no limit" / 0 in SQLite; PG rejects them */
    CHECK_STR(T("SELECT n FROM t LIMIT ? OFFSET ?"),
              "SELECT \"t\".\"n\" FROM \"t\" LIMIT NULLIF(GREATEST($1::bigint, -1::bigint), -1) OFFSET GREATEST($2::bigint, 0::bigint)");
    CHECK_STR(T("SELECT n FROM t LIMIT 3 OFFSET -1"), "SELECT \"t\".\"n\" FROM \"t\" LIMIT 3");
    /* TEXT column vs a number without affinity compares as text; vs a numeric column, as numbers */
    CHECK_STR(T("SELECT 1 FROM t WHERE title > 3 AND 5 = title AND title = n + 1 AND title = n"),
              "SELECT 1 FROM \"t\" WHERE \"t\".\"title\" > '3' AND '5' = \"t\".\"title\" AND \"t\".\"title\" = (\"t\".\"n\" + 1)::text "
              "AND sqlite_cast_numeric(\"t\".\"title\") = \"t\".\"n\"");
    /* nesting is bounded instead of overflowing the stack */
    char *deep = malloc(200100), *o = deep;
    o += sprintf(o, "SELECT ");
    for (int i = 0; i < 100000; i++) *o++ = '(';
    *o++ = '1';
    for (int i = 0; i < 100000; i++) *o++ = ')';
    strcpy(o, " FROM t");
    CHECK_STR(T(deep), "error: Expression tree is too large (maximum depth 400)");
    o = deep + sprintf(deep, "SELECT 1 FROM t WHERE n");
    for (int i = 0; i < 2000; i++) o += sprintf(o, " OR n");
    CHECK_STR(T(deep), "error: Expression tree is too large (maximum depth 400)");
    o = deep;
    for (int i = 0; i < 2000; i++) o += sprintf(o, "SELECT * FROM (");
    o += sprintf(o, "SELECT n FROM t");
    for (int i = 0; i < 2000; i++) *o++ = ')';
    *o = 0;
    CHECK_STR(T(deep), "error: Expression tree is too large (maximum depth 400)");
    free(deep);
}

int main(void)
{
    schema();
    test_schema_api();
    test_tokenizer();
    test_rules();
    test_dml();
    test_routing();
    test_ddl();
    test_bookkeeping();
    test_params_tail_errors();
    test_review();
    pgx_translation_free(&R);
    pgx_schema_free(S);
    TEST_DONE();
}
