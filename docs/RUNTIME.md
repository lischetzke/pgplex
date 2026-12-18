# Runtime library contract (`sql/pgplex_runtime.sql`)

The translator (src/translate) emits calls to these objects; the runtime library defines them in
schema `pgplex`, which is on every pgplex connection's `search_path` (`<data schema>, pgplex`).
Both sides must match this list exactly. Types used for SQLite values in PostgreSQL:
`bigint` (INTEGER), `double precision` (REAL), `text` (TEXT), `bytea` (BLOB), `boolean`
(result of a predicate), and NULL.

Every function is overloaded for the argument types listed; where SQLite accepts "any value",
overloads exist for `bigint`, `double precision`, `text`, `bytea` and `boolean`, and calls with an
untyped literal or parameter must resolve to the `text` overload (declare it, so PostgreSQL's
"unknown → text" preference picks it). All are `IMMUTABLE` (or `STABLE`/`VOLATILE` where SQLite's
is: time 'now', random) and `PARALLEL SAFE`, written in `LANGUAGE sql` where possible (inlinable),
else `plpgsql`. No extension is required.

| Object | Signature(s) | SQLite semantics |
|---|---|---|
| `sqlite_truthy` | (any) → boolean | NULL→NULL; numbers: ≠0; text: leading numeric prefix ≠0 (`'1abc'`→true, `'abc'`→false); bytea: as text; boolean: itself |
| `sqlite_instr` | (text,text), (bytea,bytea) → bigint | 1-based position, 0 if absent, NULL if any NULL |
| `sqlite_substr` | (any, bigint [, bigint]) → text (bytea for bytea) | negative start counts from end, negative length takes chars before start, start 0 quirk |
| `sqlite_length` | (any) → bigint | chars for text, bytes for bytea, text length of numbers |
| `sqlite_typeof` | (any) → text | `integer`, `real`, `text`, `blob`, `null`; boolean → `integer` |
| `sqlite_round` | (double precision [, bigint]) and (bigint [, bigint]) → double precision | SQLite rounding (half away from zero) |
| `sqlite_random` | () → bigint | random 64-bit signed |
| `sqlite_randomblob` | (bigint) → bytea | |
| `sqlite_hex` | (any) → text | upper-case hex of the text/blob bytes |
| `sqlite_unhex` | (text [, text]) → bytea | |
| `sqlite_char` | (VARIADIC bigint[]) → text | |
| `sqlite_unicode` | (text) → bigint | |
| `sqlite_printf`, `sqlite_format` | (text, VARIADIC "any") → text | `%d %i %s %q %Q %f %x %X %c %%` with width/precision/flags |
| `sqlite_max`, `sqlite_min` | (VARIADIC anycompatiblearray) → anycompatible | scalar: NULL if any argument is NULL |
| `sqlite_group_concat` | aggregate (any), (any, text) → text | default separator `,`, NULLs skipped, numbers in SQLite text form |
| `sqlite_total` | aggregate (bigint), (double precision) → double precision | 0.0 for no rows |
| `sqlite_any_value` | aggregate (anyelement) → anyelement | any value of the group |
| `sqlite_div` | (bigint,bigint) → bigint; (double precision, double precision) → double precision; mixed via overloads | NULL when divisor is 0; integer division truncates toward zero |
| `sqlite_mod` | same overloads as `sqlite_div` | NULL when divisor is 0 |
| `sqlite_cast_int` | (any) → bigint | SQLite CAST AS INTEGER: text → leading integer prefix, else 0; real → truncate |
| `sqlite_cast_real` | (any) → double precision | text → leading numeric prefix, else 0.0 |
| `sqlite_cast_numeric` | (any) → anything numeric: returns bigint when integral else double precision — declared as `double precision` | |
| `sqlite_cast_blob` | (any) → bytea | bytes of the text form |
| `sqlite_glob` | (pattern text, value text) → boolean | `*`, `?`, `[...]`, `[^...]`, case-sensitive |
| `sqlite_like` | (pattern text, value text [, escape text]) → boolean | ASCII case-insensitive LIKE (used when the translator cannot emit ILIKE) |
| `sqlite_strftime` | (format text, time any, VARIADIC modifiers text[]) → text | SQLite date/time functions: time values `now`, ISO-8601 text, Julian day (double), unix seconds with `'unixepoch'`; modifiers `±N days/hours/minutes/seconds/months/years`, `start of day/month/year`, `unixepoch`, `utc`, `localtime` (treated as UTC), `weekday N` |
| `sqlite_date`, `sqlite_time`, `sqlite_datetime`, `sqlite_julianday`, `sqlite_unixepoch` | (time any, VARIADIC text[]) and () → text / double / bigint | as SQLite (`datetime()` = now) |
| `sqlite_json_extract` | (json text, VARIADIC path text[]) → text | returns SQLite-typed text form; numbers as text |
| `sqlite_json_arrow` | (json text, path text) → text | `->`: JSON text of the element; label without `$` means object key, integer means array index |
| `sqlite_json_arrow2` | (json text, path text) → text | `->>`: SQL value as text |
| `sqlite_json_valid`, `sqlite_json_type`, `sqlite_json_array_length` | as SQLite | |
| `sqlite_concat_ws` | (sep text, VARIADIC "any") → text | NULLs skipped |
| `sqlite_levenshtein`, `sqlite_editdist3` | (text,text) → bigint | edit distance (editdist3: default costs ×100) |
| `sqlite_fts_match` | (doc text, query text) → boolean | FTS4 MATCH emulation: case- and accent-insensitive tokens (letters/digits, Unicode), terms ANDed, `term*` prefix, `"a b"` phrase, `OR`, `-term`/`NOT term`, `column:term` ignored as plain term |
| collation `pgplex.nocase` | ICU `und-u-ks-level2`, deterministic = false | |
| collation `pgplex.icu_root` | ICU `und` | |
| collation `pgplex.naturalsort` | ICU `und-u-kn-true` | numbers compare numerically |
| table `pgplex.meta` | (key text primary key, value text) | `runtime_version` row |
| table `pgplex.schema_objects` | see below | `sqlite_master` rows of the PG-side schema, written by the translator's bookkeeping statements |

`pgplex.schema_objects` is created exactly as:

```sql
CREATE TABLE IF NOT EXISTS pgplex.schema_objects (schema_name text NOT NULL DEFAULT current_schema(), type text NOT NULL, name text NOT NULL, tbl_name text NOT NULL, sql text, PRIMARY KEY (schema_name, name));
```

Notes from the translator side:

- The date functions are called with zero or more modifiers (`sqlite_date('now')`,
  `sqlite_time()`), so each needs `VARIADIC text[] DEFAULT '{}'` or explicit overloads.
- `VARIADIC "any"` can only be implemented in C. A pure SQL/plpgsql runtime cannot declare
  `sqlite_printf`, `sqlite_format` or `sqlite_concat_ws` that way; the translator therefore casts
  every value argument of these three to `::text`, so `(text, VARIADIC text[])` is enough.
- `spellfix1_editdist(a, b)` is emitted as `sqlite_editdist3(a, b)`.

The translator passes the whole fts row text to `sqlite_fts_match` as the columns joined with
`' '` when the MATCH left side is the table, or the single column when it is a column.
