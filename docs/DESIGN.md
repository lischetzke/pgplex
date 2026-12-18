# pgplex design

pgplex is a drop-in `libsqlite3.so` for Plex Media Server. It contains the real SQLite 3.53.3
(same version and compile options as the library Plex ships) and routes Plex's two library
databases to PostgreSQL:

| SQLite file                               | PostgreSQL schema (default) |
|-------------------------------------------|-----------------------------|
| `com.plexapp.plugins.library.db`          | `plex`                      |
| `com.plexapp.plugins.library.blobs.db`    | `plex_blobs`                |

Every other database (and both files when `PGPLEX_PG_*` is not set) is plain SQLite.

## Layers

```
Plex ──sqlite3_* API──▶ src/shim      public entry points, handle routing
                         │
                         ├─▶ real SQLite (amalgamation, symbols renamed pgplex_real_*)
                         │      └─ shadow database: the on-disk .db file, schema only
                         │
                         └─▶ src/pg     engine: connections, statements, binds, results, txns
                                │
                                ├─▶ src/translate   SQLite SQL ─▶ PostgreSQL SQL (parser + emitter)
                                └─▶ libpq ─▶ PostgreSQL (schema plex / plex_blobs, helper schema pgplex)
```

### Shadow database

For a routed file pgplex opens the real file with real SQLite and hands **that** `sqlite3*` to
Plex. The file holds the complete Plex schema (tables, indexes, triggers, virtual tables) but no
rows, except for tables that stay local (see routing). Its `journal_mode` is always `DELETE`
(many users keep `/config` on NFS); `PRAGMA journal_mode=WAL` is answered with `wal` but not
applied.

Because Plex gets the real handle, everything that only needs the schema works unchanged:
`sqlite3_column_name/decltype/count`, `sqlite3_bind_parameter_*`, `PRAGMA table_info`,
`sqlite_master`, `sqlite3_table_column_metadata`, `sqlite3_stmt_readonly`, custom functions and
collations Plex registers, the `collating` FTS tokenizer Plex installs with `fts3_tokenizer()`.

PostgreSQL is the source of truth. The table `pgplex.schema_objects` in each PG schema stores the
`sqlite_master` rows; if the shadow file is missing or older than PG (`schema_version`), pgplex
rebuilds it from there at open.

### Statement routing

`sqlite3_prepare*` on a routed handle:

1. Prepare the SQL on the shadow handle with pgplex's authorizer installed (chained to Plex's
   own authorizer, which pgplex records in `sqlite3_set_authorizer`). SQLite reports every
   table read/written and every function used. Syntax errors, unknown tables/columns and so on
   come back exactly as SQLite reports them, because SQLite produced them.
2. Classify:
   - **local**: only local tables are touched (`sqlite_*`, `spellfix*` virtual tables and their
     `_vocab`, `temp` virtual tables such as `fts3tokenize`), or PRAGMAs other than the ones
     pgplex answers. Runs on the shadow, unchanged.
   - **both**: DDL, `BEGIN/COMMIT/ROLLBACK/SAVEPOINT/RELEASE`, `VACUUM`, `ANALYZE`, `REINDEX`.
     Runs on PostgreSQL first, then on the shadow. A PG failure aborts before the shadow is
     touched.
   - **pg**: everything else. The SQL is translated (src/translate) and runs on PostgreSQL.
   - **mixed**: reads PG tables and writes local ones (Plex's spellfix rebuild). The PG tables are
     exposed to the shadow as `temp` virtual tables of module `pgplex_remote`, which scans
     PostgreSQL; the statement then runs locally.
3. The `sqlite3_stmt*` returned to Plex is the shadow statement. pgplex keeps its own state in
   a side table keyed by that pointer (`src/pg/stmt.c`). Functions that read data from a
   statement (`step`, `reset`, `finalize`, `bind_*`, `column_*` value accessors, `data_count`,
   `clear_bindings`, `stmt_busy`) look the pointer up and use PG state when present.

Handle-level functions that report results (`errmsg`, `errcode`, `extended_errcode`,
`error_offset`, `changes(64)`, `total_changes(64)`, `last_insert_rowid`, `get_autocommit`,
`txn_state`, `interrupt`, `busy_timeout`, `busy_handler`) use the PG connection state of the
handle, found with `sqlite3_get_clientdata(db, "pgplex")`.

`sqlite3_exec` is reimplemented on top of the public prepare/step/finalize so that every statement
it runs is routed (the amalgamation's own `exec` calls the real prepare directly).

### PostgreSQL engine (src/pg)

- One libpq connection per routed `sqlite3*`, opened lazily, `search_path = <schema>, pgplex`,
  `application_name = pgplex/<proc>`. No pool.
- Statements are prepared with `PQprepare` at first step and cached per connection, keyed by
  the translated SQL (LRU). Parameters are untyped (OID 0) so PostgreSQL infers them; on
  `42P18`, `42804`, `42725`, `22P02` the statement is re-prepared with types derived from the
  bound values (int8, float8, text, bytea) and the result is cached as well.
- Bound values: integers/floats/text are sent as text, blobs as binary `bytea`.
- Results are fetched in text format (single-row mode for large results is a later
  optimisation). Conversion to SQLite values uses the PG column type:
  `int2/int4/int8/oid` → INTEGER, `bool` → INTEGER 0/1, `float4/float8` → REAL,
  `numeric` → INTEGER when integral and in range, else REAL, `bytea` → BLOB, everything else →
  TEXT, NULL → NULL. Result columns beyond the shadow statement's `column_count` (the hidden
  rowid column) are not visible to Plex.
- **Writers are serialised like SQLite.** `BEGIN IMMEDIATE/EXCLUSIVE` takes
  `pg_advisory_xact_lock(<schema key>)` right after `BEGIN`; a deferred transaction takes it
  before its first write; an autocommit write runs inside `BEGIN; lock; stmt; COMMIT`. Waiting
  for the lock honours `sqlite3_busy_timeout` (`lock_timeout`) and returns `SQLITE_BUSY`.
- Inside an explicit transaction every statement runs under `SAVEPOINT pgplex_s` so that a
  failing statement does not abort the PG transaction (SQLite keeps the transaction usable).
- `last_insert_rowid`: the translator appends `RETURNING <rowid column>` to INSERTs on tables
  with a rowid; the engine records the value of the last returned row.
- `changes()` comes from `PQcmdTuples`.
- Error mapping (SQLSTATE → SQLite extended code): `23505` → `SQLITE_CONSTRAINT_UNIQUE` or
  `_PRIMARYKEY`, `23502` → `_NOTNULL`, `23503` → `_FOREIGNKEY`, `23514` → `_CHECK`,
  `40P01/40001/55P03/57014(lock timeout)` → `SQLITE_BUSY`, `57014(cancel)` → `SQLITE_INTERRUPT`,
  connection failures → `SQLITE_IOERR` (the connection is re-established on the next statement
  outside a transaction), anything else → `SQLITE_ERROR`. Messages follow SQLite's wording
  where Plex might parse them (`UNIQUE constraint failed: t.c`), otherwise
  `pgplex: <PG message> (SQLSTATE xxxxx)`.
- Answered by pgplex, not by SQLite or PG: `PRAGMA integrity_check/quick_check` (PG-side checks,
  `ok` only when they all pass), `PRAGMA journal_mode`, `PRAGMA wal_checkpoint`.

### Translator (src/translate)

Input: one SQLite statement plus the schema model; output: PostgreSQL SQL and metadata
(`translate.h`). It tokenizes with SQLite's rules, parses into an AST, resolves names against the
schema and emits PostgreSQL. It never uses regular expressions on SQL text.

Rules (the runtime library provides every `sqlite_*` function named here):

| SQLite                                   | PostgreSQL                                               |
|------------------------------------------|----------------------------------------------------------|
| `` `x` ``, `[x]`, `"x"`, `'x'` as identifier | `"x"` (all identifiers are emitted quoted)           |
| `?`, `?N`, `:n`, `@n`, `$n`              | `$k`, with a map to the SQLite parameter index           |
| `main.t`                                 | `t`; `temp.t` → `pg_temp.t`                              |
| `rowid`, `_rowid_`, `oid`                | the INTEGER PRIMARY KEY column, or hidden `_rowid`       |
| `LIKE` (ASCII case-insensitive)          | `ILIKE ... ESCAPE ''` (`NOT LIKE` likewise)              |
| `GLOB`                                   | `sqlite_glob(pattern, value)`                            |
| `a MATCH q` on an fts4 table             | `sqlite_fts_match(<fts row columns>, q)`                 |
| `ifnull(a,b)`                            | `COALESCE(a,b)`                                          |
| `iif(c,a,b)`                             | `CASE WHEN <bool c> THEN a ELSE b END`                   |
| scalar `max(a,b,..)`, `min(a,b,..)`      | `sqlite_max(a,b,..)`, `sqlite_min(...)` (NULL if any NULL)|
| `group_concat(x[,sep])`                  | `sqlite_group_concat(x[,sep])` (aggregate)               |
| `total(x)`                               | `sqlite_total(x)`                                        |
| `instr, substr, length, typeof, round, random, randomblob, hex, unhex, char, unicode, printf/format, strftime, date, time, datetime, julianday, unixepoch, json_extract, json_*, concat_ws, levenshtein, editdist3, spellfix1_editdist` | `sqlite_<name>(...)` |
| `->`, `->>`                              | `sqlite_json_arrow(a,b)`, `sqlite_json_arrow2(a,b)`      |
| `a / b`                                  | `sqlite_div(a,b)` only when `b` is not a non-zero literal (SQLite: x/0 is NULL) |
| `a % b`                                  | `sqlite_mod(a,b)` likewise                               |
| boolean context (WHERE, ON, HAVING, CASE WHEN, NOT/AND/OR operands, CHECK) with a non-predicate operand | `sqlite_truthy(x)` |
| predicate in value context (`SELECT a = b`) | left as `bool`; the engine returns 0/1                |
| `CAST(x AS INTEGER/REAL/TEXT/BLOB/NUMERIC)` | `sqlite_cast_int(x)`, `sqlite_cast_real`, `::text`, `sqlite_cast_blob`, `sqlite_cast_numeric` |
| `COLLATE NOCASE / BINARY / RTRIM`        | `COLLATE pgplex.nocase` / `COLLATE "C"` / `COLLATE "C"`  |
| `COLLATE icu_root`, `COLLATE naturalsort`| `COLLATE pgplex.icu_root`, `COLLATE pgplex.naturalsort`  |
| `LIMIT -1` / `LIMIT o, n`                | `LIMIT ALL` / `LIMIT n OFFSET o`; a non-literal limit `NULLIF(GREATEST(x, -1), -1)`, offset `GREATEST(x, 0)` (SQLite: negative means no limit / 0, PG rejects it) |
| `INDEXED BY i`, `NOT INDEXED`            | dropped                                                  |
| `INSERT OR IGNORE`                       | `ON CONFLICT DO NOTHING`                                 |
| `INSERT OR REPLACE`, `REPLACE INTO`      | `ON CONFLICT (<pk or the unique index hit>) DO UPDATE SET <all columns> = EXCLUDED.<col>`; with several unique indexes: an error (see below) |
| `UPDATE OR IGNORE/REPLACE`               | plain UPDATE (logged at warn when it matters)            |
| `ON CONFLICT ... DO UPDATE` (upsert)     | same syntax, identifiers quoted                          |
| select-list alias used in WHERE/GROUP BY/HAVING | the aliased expression (SQLite allows it, PG does not) |
| bare columns next to aggregates with GROUP BY on non-PK | wrapped in `sqlite_any_value(...)`            |
| `DEFAULT CURRENT_TIMESTAMP`, `CURRENT_TIMESTAMP` | `sqlite_datetime('now')` (SQLite's text format)  |
| `x IS y` / `x IS NOT y` (non-NULL y)     | `x IS NOT DISTINCT FROM y` / `IS DISTINCT FROM`          |
| `NOT NULL` / `NOTNULL` / `ISNULL` postfix | `IS NOT NULL` / `IS NULL`                               |
| string literal `'..'` / blob literal `X'ab'` | unchanged / `'\xab'::bytea`                          |
| `TRUE/FALSE` literals                    | `1/0`                                                    |
| `INSERT ... DEFAULT VALUES`              | unchanged                                                |

DDL:

| SQLite                                   | PostgreSQL                                              |
|------------------------------------------|---------------------------------------------------------|
| column type with affinity INTEGER (`integer`, `int`, `boolean`, `datetime`, `integer(8)`, `tinyint`, `bigint`) | `bigint` |
| affinity TEXT (`varchar(255)`, `text`, `string`, `char`, `clob`) | `text COLLATE "C"`                   |
| affinity REAL (`float`, `real`, `double`) | `double precision`                                     |
| `blob`                                   | `bytea`                                                 |
| affinity NUMERIC (`numeric`, `decimal`, `date`) and no type | `text COLLATE "C"` if the column only ever holds text, else `double precision`; decided per column by a table in the translator, default `text` |
| `INTEGER PRIMARY KEY [AUTOINCREMENT]`    | `bigint GENERATED BY DEFAULT AS IDENTITY PRIMARY KEY`   |
| table without INTEGER PRIMARY KEY        | extra hidden column `_rowid bigint GENERATED BY DEFAULT AS IDENTITY UNIQUE`; `SELECT *` expansions never show it |
| `CREATE [UNIQUE] INDEX ... (c COLLATE x, expr)` | same, collations mapped, `IF NOT EXISTS` kept  |
| partial index `WHERE ...`                | translated expression                                   |
| `ALTER TABLE t ADD [COLUMN] c type`      | same with type mapping                                  |
| `ALTER TABLE t DROP [COLUMN] c`, `RENAME [COLUMN]`, `RENAME TO` | same                             |
| `DROP TABLE/INDEX/VIEW [IF EXISTS]`      | same, `CASCADE` never added                             |
| `DROP TRIGGER [IF EXISTS] x`             | `DROP FUNCTION [IF EXISTS] "pgplex_trg_x"() CASCADE` (drops the trigger with its function; PG's `DROP TRIGGER` needs the table name, SQLite's has none) |
| `CREATE VIEW v AS SELECT`                | `CREATE VIEW` with translated SELECT                    |
| `CREATE TRIGGER`                         | `CREATE OR REPLACE FUNCTION pgplex_trg_<name>() RETURNS trigger LANGUAGE plpgsql` (body: each statement translated, `new.x/old.x` → `NEW."x"/OLD."x"`, `RAISE(ABORT, msg)` → `RAISE EXCEPTION`, `WHEN` → `IF`) + `CREATE TRIGGER ... FOR EACH ROW EXECUTE FUNCTION` |
| `CREATE VIRTUAL TABLE x USING fts4(cols, ...)` | table `x(docid bigint GENERATED BY DEFAULT AS IDENTITY PRIMARY KEY, <cols> text COLLATE "C")`; `rowid`/`docid` of x → `docid`; `content=` option: no own table, a view over the content table |
| `USING rtree(id, min, max, ...)`         | table `x(id bigint PRIMARY KEY, <cols> double precision)` |
| `USING spellfix1`, `USING fts3tokenize`  | local only (no PG statement)                            |
| `CREATE TEMP TABLE`                      | `CREATE TEMP TABLE`                                     |

Each SQLite `CREATE` also produces an upsert into `pgplex.schema_objects`, each `DROP` a delete,
in the same PG transaction.

Rules fixed while implementing the translator against the Plex corpus (each with its reason):

- Column types: `datetime`, `timestamp`, `boolean`/`bool` map to `bigint` (Plex stores unix
  seconds and 0/1 in them); `string` maps to `text` (SQLite gives it NUMERIC affinity, but Plex only
  stores text there). The per-column NUMERIC table is empty today, so every other NUMERIC column is
  `text`.
- fts4 `docid` is an identity column: Plex inserts into fts tables without a docid.
- fts4 with `content=`: a view over the content table plus `DO INSTEAD NOTHING` rules for
  INSERT/UPDATE/DELETE (`<name>_i/_u/_d`): the fts triggers Plex writes keep working and change
  nothing, since the view already reflects the content table.
- Identifiers longer than 63 bytes: the first 54 bytes (whole UTF-8 characters) + `_` + 8 hex
  digits of FNV-1a of the full name. PG truncates silently at 63, so two long Plex index names
  would collide.
- `CREATE VIEW IF NOT EXISTS` → `CREATE OR REPLACE VIEW` (PG has no `IF NOT EXISTS` for views).
- A `DEFAULT 't'`/`'f'` on a `bigint` column becomes `1`/`0`; any other non-numeric text default
  on a numeric column is an error (PG would reject it at insert time, far from the cause).
- Float literals get `::double precision` and integer literals in function arguments `::bigint`, so
  PG picks the runtime overload SQLite's types imply instead of `numeric`/`integer`.
- `ORDER BY` always spells the NULL order (`NULLS FIRST` ascending, `NULLS LAST` descending):
  SQLite sorts NULL lowest, PG highest. Index columns get the same.
- A constant term in `GROUP BY`/`ORDER BY` (other than a column number) becomes `NULL::text`:
  SQLite ignores it, PG would read an integer as a column number or reject it.
- `SELECT DISTINCT ... ORDER BY <term not in the select list>`: PG forbids it; it becomes
  `GROUP BY 1..n` with `ORDER BY sqlite_any_value(term)`, which is what SQLite computes.
- Comma joins become `CROSS JOIN`, and an `ON` that references a table joined later moves to
  `WHERE` (SQLite accepts both; PG resolves `ON` against the tables joined so far).
- Derived tables without alias get `AS "pgplex_sN"` (PG requires an alias).
- `x IN (SELECT value FROM json_each(?))` → `json_array_elements_text(($k)::json)`; other uses of
  `json_each`/`json_tree` and other table-valued functions are local (route MIXED).
- `zeroblob(n)` → `decode(repeat('00', n), 'hex')`.
- `INSERT OR REPLACE` only conflicts on unique keys whose columns the statement sets: with one, it
  is `ON CONFLICT (key) DO UPDATE`; with several it is an error: a `DELETE` in a CTE is not visible
  to the INSERT's unique check, so no single PG statement can replace on two keys. `UPDATE OR IGNORE/REPLACE` drops the conflict clause. When a column is
  assigned twice in one UPDATE, the last assignment wins (as in SQLite).
- Triggers: `RAISE(ABORT, m)` → `RAISE EXCEPTION '%', m`; `RAISE(IGNORE)` → `RETURN NULL`;
  `RAISE(FAIL/ROLLBACK)` is an error (no PG equivalent inside a function). `SELECT RAISE(...) WHERE
  c` / `FROM ... WHERE c` / `SELECT CASE WHEN c THEN RAISE(...) END` become `IF [EXISTS] ... THEN`;
  any other SELECT becomes `PERFORM`. Inserts inside a trigger get no `RETURNING`.
- A trigger on a PG table that touches local tables, and a statement that writes a PG table while
  reading local ones, are errors: neither side could run it.
- `SAVEPOINT`/`RELEASE`/`ROLLBACK TO` names are lower-cased (SQLite compares them
  case-insensitively). `REINDEX` without argument is local only; `REINDEX x` / `ANALYZE x` go to
  both when x is a PG table or index.
- Statements with parameters in DDL are errors (DDL runs with the simple query protocol).
- `DROP INDEX/VIEW/TRIGGER/TABLE` name the object as it was created (PG identifiers are quoted, so
  case-sensitive; SQLite's are not). Trigger functions are `CREATE OR REPLACE`: `DROP TABLE` drops
  the PG trigger but not its function, and SQLite re-creates triggers of the same name after a
  table rebuild.
- A TEXT-affinity column compared with a number that has no affinity (literal, arithmetic, function
  result) compares as text (`title > 3` → `title > '3'`); against a numeric column or CAST it
  compares numerically (SQLite's affinity rules).
- Expression and subquery nesting is limited to 400 levels (error `Expression tree is too large`):
  the translator is recursive and must fit in musl's 128 KB default thread stack.
- `schema_objects` rows are keyed by `(schema_name, name)` so several data schemas can share the
  runtime schema. `ALTER TABLE` rewrites the stored `sql` of the table only; stored index and
  trigger `sql` is not rewritten on `RENAME COLUMN`/`RENAME TO` (only `tbl_name` follows a rename).

### Runtime library (sql/pgplex_runtime.sql)

Installed by pgplex (idempotent, versioned) into schema `pgplex` of the target database:
all `sqlite_*` functions and aggregates named above, collations `pgplex.nocase` (ICU level 2,
non-deterministic), `pgplex.icu_root` (ICU `und`), `pgplex.naturalsort` (ICU `und-u-kn-true`),
table `pgplex.meta(key, value)`. Every function behaves like SQLite 3.53 for the types pgplex
uses (bigint, double precision, text, bytea, boolean, NULL); tests compare results with SQLite.
No superuser or untrusted extension is required (PostgreSQL ≥ 15, ICU support required).

### Telemetry (src/telemetry)

Counters and latency histograms in a lock-free registry; a background thread sends InfluxDB v2
line protocol over HTTPS (mbedTLS, certificate always verified) every `PGPLEX_INFLUX_INTERVAL`
seconds. Logs: see `src/common/log.c` (file or syslog).

### Migration (tools/pgplex-migrate)

Runs while Plex is stopped. `sqlite-to-pgplex`, `pgplex-to-sqlite`, `plexpg-to-pgplex`,
`pgplex-to-plexpg`, each with checks before and after (row counts and content hashes per table,
`integrity_check`).
