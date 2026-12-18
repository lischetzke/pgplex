-- Stubs of every object of the runtime library contract (docs/RUNTIME.md): the exact signatures
-- with trivial bodies, so translator output can be prepared against a database without the real
-- runtime (tests/unit/translate_corpus_test.c).
-- SPDX-License-Identifier: LGPL-3.0-only
CREATE SCHEMA IF NOT EXISTS pgplex;

CREATE COLLATION pgplex.nocase (provider = icu, locale = 'und-u-ks-level2', deterministic = false);
CREATE COLLATION pgplex.icu_root (provider = icu, locale = 'und');
CREATE COLLATION pgplex.naturalsort (provider = icu, locale = 'und-u-kn-true');

CREATE TABLE pgplex.meta (key text PRIMARY KEY, value text);
CREATE TABLE IF NOT EXISTS pgplex.schema_objects (schema_name text NOT NULL DEFAULT current_schema(), type text NOT NULL, name text NOT NULL, tbl_name text NOT NULL, sql text, PRIMARY KEY (schema_name, name));

-- "any value": one overload per SQLite storage type
DO $$
DECLARE
  t text;
BEGIN
  FOREACH t IN ARRAY ARRAY['bigint', 'double precision', 'text', 'bytea', 'boolean'] LOOP
    EXECUTE format('CREATE FUNCTION pgplex.sqlite_truthy(%s) RETURNS boolean LANGUAGE sql IMMUTABLE AS ''SELECT NULL::boolean''', t);
    EXECUTE format('CREATE FUNCTION pgplex.sqlite_substr(%s, bigint) RETURNS %s LANGUAGE sql IMMUTABLE AS ''SELECT NULL::%s''',
                   t, CASE WHEN t = 'bytea' THEN 'bytea' ELSE 'text' END, CASE WHEN t = 'bytea' THEN 'bytea' ELSE 'text' END);
    EXECUTE format('CREATE FUNCTION pgplex.sqlite_substr(%s, bigint, bigint) RETURNS %s LANGUAGE sql IMMUTABLE AS ''SELECT NULL::%s''',
                   t, CASE WHEN t = 'bytea' THEN 'bytea' ELSE 'text' END, CASE WHEN t = 'bytea' THEN 'bytea' ELSE 'text' END);
    EXECUTE format('CREATE FUNCTION pgplex.sqlite_length(%s) RETURNS bigint LANGUAGE sql IMMUTABLE AS ''SELECT NULL::bigint''', t);
    EXECUTE format('CREATE FUNCTION pgplex.sqlite_typeof(%s) RETURNS text LANGUAGE sql IMMUTABLE AS ''SELECT NULL::text''', t);
    EXECUTE format('CREATE FUNCTION pgplex.sqlite_hex(%s) RETURNS text LANGUAGE sql IMMUTABLE AS ''SELECT NULL::text''', t);
    EXECUTE format('CREATE FUNCTION pgplex.sqlite_cast_int(%s) RETURNS bigint LANGUAGE sql IMMUTABLE AS ''SELECT NULL::bigint''', t);
    EXECUTE format('CREATE FUNCTION pgplex.sqlite_cast_real(%s) RETURNS double precision LANGUAGE sql IMMUTABLE AS ''SELECT NULL::double precision''', t);
    EXECUTE format('CREATE FUNCTION pgplex.sqlite_cast_numeric(%s) RETURNS double precision LANGUAGE sql IMMUTABLE AS ''SELECT NULL::double precision''', t);
    EXECUTE format('CREATE FUNCTION pgplex.sqlite_cast_blob(%s) RETURNS bytea LANGUAGE sql IMMUTABLE AS ''SELECT NULL::bytea''', t);
    EXECUTE format('CREATE FUNCTION pgplex.sqlite_gc_step(text, %s) RETURNS text LANGUAGE sql IMMUTABLE AS ''SELECT $1''', t);
    EXECUTE format('CREATE FUNCTION pgplex.sqlite_gc_step(text, %s, text) RETURNS text LANGUAGE sql IMMUTABLE AS ''SELECT $1''', t);
    EXECUTE format('CREATE AGGREGATE pgplex.sqlite_group_concat(%s) (sfunc = pgplex.sqlite_gc_step, stype = text)', t);
    EXECUTE format('CREATE AGGREGATE pgplex.sqlite_group_concat(%s, text) (sfunc = pgplex.sqlite_gc_step, stype = text)', t);
    EXECUTE format('CREATE FUNCTION pgplex.sqlite_strftime(text, %s, VARIADIC text[] DEFAULT ''{}'') RETURNS text LANGUAGE sql STABLE AS ''SELECT NULL::text''', t);
    EXECUTE format('CREATE FUNCTION pgplex.sqlite_date(%s, VARIADIC text[] DEFAULT ''{}'') RETURNS text LANGUAGE sql STABLE AS ''SELECT NULL::text''', t);
    EXECUTE format('CREATE FUNCTION pgplex.sqlite_time(%s, VARIADIC text[] DEFAULT ''{}'') RETURNS text LANGUAGE sql STABLE AS ''SELECT NULL::text''', t);
    EXECUTE format('CREATE FUNCTION pgplex.sqlite_datetime(%s, VARIADIC text[] DEFAULT ''{}'') RETURNS text LANGUAGE sql STABLE AS ''SELECT NULL::text''', t);
    EXECUTE format('CREATE FUNCTION pgplex.sqlite_julianday(%s, VARIADIC text[] DEFAULT ''{}'') RETURNS double precision LANGUAGE sql STABLE AS ''SELECT NULL::double precision''', t);
    EXECUTE format('CREATE FUNCTION pgplex.sqlite_unixepoch(%s, VARIADIC text[] DEFAULT ''{}'') RETURNS bigint LANGUAGE sql STABLE AS ''SELECT NULL::bigint''', t);
  END LOOP;
END
$$;

CREATE FUNCTION pgplex.sqlite_date() RETURNS text LANGUAGE sql STABLE AS 'SELECT NULL::text';
CREATE FUNCTION pgplex.sqlite_time() RETURNS text LANGUAGE sql STABLE AS 'SELECT NULL::text';
CREATE FUNCTION pgplex.sqlite_datetime() RETURNS text LANGUAGE sql STABLE AS 'SELECT NULL::text';
CREATE FUNCTION pgplex.sqlite_julianday() RETURNS double precision LANGUAGE sql STABLE AS 'SELECT NULL::double precision';
CREATE FUNCTION pgplex.sqlite_unixepoch() RETURNS bigint LANGUAGE sql STABLE AS 'SELECT NULL::bigint';

CREATE FUNCTION pgplex.sqlite_instr(text, text) RETURNS bigint LANGUAGE sql IMMUTABLE AS 'SELECT NULL::bigint';
CREATE FUNCTION pgplex.sqlite_instr(bytea, bytea) RETURNS bigint LANGUAGE sql IMMUTABLE AS 'SELECT NULL::bigint';
CREATE FUNCTION pgplex.sqlite_round(double precision) RETURNS double precision LANGUAGE sql IMMUTABLE AS 'SELECT NULL::double precision';
CREATE FUNCTION pgplex.sqlite_round(double precision, bigint) RETURNS double precision LANGUAGE sql IMMUTABLE AS 'SELECT NULL::double precision';
CREATE FUNCTION pgplex.sqlite_round(bigint) RETURNS double precision LANGUAGE sql IMMUTABLE AS 'SELECT NULL::double precision';
CREATE FUNCTION pgplex.sqlite_round(bigint, bigint) RETURNS double precision LANGUAGE sql IMMUTABLE AS 'SELECT NULL::double precision';
CREATE FUNCTION pgplex.sqlite_random() RETURNS bigint LANGUAGE sql VOLATILE AS 'SELECT NULL::bigint';
CREATE FUNCTION pgplex.sqlite_randomblob(bigint) RETURNS bytea LANGUAGE sql VOLATILE AS 'SELECT NULL::bytea';
CREATE FUNCTION pgplex.sqlite_unhex(text) RETURNS bytea LANGUAGE sql IMMUTABLE AS 'SELECT NULL::bytea';
CREATE FUNCTION pgplex.sqlite_unhex(text, text) RETURNS bytea LANGUAGE sql IMMUTABLE AS 'SELECT NULL::bytea';
CREATE FUNCTION pgplex.sqlite_char(VARIADIC bigint[]) RETURNS text LANGUAGE sql IMMUTABLE AS 'SELECT NULL::text';
CREATE FUNCTION pgplex.sqlite_unicode(text) RETURNS bigint LANGUAGE sql IMMUTABLE AS 'SELECT NULL::bigint';
-- VARIADIC "any" is only possible in C: borrow the built-in format()/concat_ws() implementations
CREATE FUNCTION pgplex.sqlite_printf(text, VARIADIC "any") RETURNS text LANGUAGE internal IMMUTABLE AS 'text_format';
CREATE FUNCTION pgplex.sqlite_format(text, VARIADIC "any") RETURNS text LANGUAGE internal IMMUTABLE AS 'text_format';
CREATE FUNCTION pgplex.sqlite_concat_ws(text, VARIADIC "any") RETURNS text LANGUAGE internal IMMUTABLE AS 'text_concat_ws';
CREATE FUNCTION pgplex.sqlite_max(VARIADIC anycompatiblearray) RETURNS anycompatible LANGUAGE sql IMMUTABLE AS 'SELECT $1[1]';
CREATE FUNCTION pgplex.sqlite_min(VARIADIC anycompatiblearray) RETURNS anycompatible LANGUAGE sql IMMUTABLE AS 'SELECT $1[1]';
CREATE FUNCTION pgplex.sqlite_total_step(double precision, bigint) RETURNS double precision LANGUAGE sql IMMUTABLE AS 'SELECT $1';
CREATE FUNCTION pgplex.sqlite_total_step(double precision, double precision) RETURNS double precision LANGUAGE sql IMMUTABLE AS 'SELECT $1';
CREATE AGGREGATE pgplex.sqlite_total(bigint) (sfunc = pgplex.sqlite_total_step, stype = double precision, initcond = '0');
CREATE AGGREGATE pgplex.sqlite_total(double precision) (sfunc = pgplex.sqlite_total_step, stype = double precision, initcond = '0');
CREATE FUNCTION pgplex.sqlite_any_value_step(anyelement, anyelement) RETURNS anyelement LANGUAGE sql IMMUTABLE AS 'SELECT coalesce($1, $2)';
CREATE AGGREGATE pgplex.sqlite_any_value(anyelement) (sfunc = pgplex.sqlite_any_value_step, stype = anyelement);
CREATE FUNCTION pgplex.sqlite_div(bigint, bigint) RETURNS bigint LANGUAGE sql IMMUTABLE AS 'SELECT NULL::bigint';
CREATE FUNCTION pgplex.sqlite_div(double precision, double precision) RETURNS double precision LANGUAGE sql IMMUTABLE AS 'SELECT NULL::double precision';
CREATE FUNCTION pgplex.sqlite_div(bigint, double precision) RETURNS double precision LANGUAGE sql IMMUTABLE AS 'SELECT NULL::double precision';
CREATE FUNCTION pgplex.sqlite_div(double precision, bigint) RETURNS double precision LANGUAGE sql IMMUTABLE AS 'SELECT NULL::double precision';
CREATE FUNCTION pgplex.sqlite_mod(bigint, bigint) RETURNS bigint LANGUAGE sql IMMUTABLE AS 'SELECT NULL::bigint';
CREATE FUNCTION pgplex.sqlite_mod(double precision, double precision) RETURNS double precision LANGUAGE sql IMMUTABLE AS 'SELECT NULL::double precision';
CREATE FUNCTION pgplex.sqlite_mod(bigint, double precision) RETURNS double precision LANGUAGE sql IMMUTABLE AS 'SELECT NULL::double precision';
CREATE FUNCTION pgplex.sqlite_mod(double precision, bigint) RETURNS double precision LANGUAGE sql IMMUTABLE AS 'SELECT NULL::double precision';
CREATE FUNCTION pgplex.sqlite_glob(text, text) RETURNS boolean LANGUAGE sql IMMUTABLE AS 'SELECT NULL::boolean';
CREATE FUNCTION pgplex.sqlite_like(text, text) RETURNS boolean LANGUAGE sql IMMUTABLE AS 'SELECT NULL::boolean';
CREATE FUNCTION pgplex.sqlite_like(text, text, text) RETURNS boolean LANGUAGE sql IMMUTABLE AS 'SELECT NULL::boolean';
CREATE FUNCTION pgplex.sqlite_json_extract(text, VARIADIC text[]) RETURNS text LANGUAGE sql IMMUTABLE AS 'SELECT NULL::text';
CREATE FUNCTION pgplex.sqlite_json_arrow(text, text) RETURNS text LANGUAGE sql IMMUTABLE AS 'SELECT NULL::text';
CREATE FUNCTION pgplex.sqlite_json_arrow2(text, text) RETURNS text LANGUAGE sql IMMUTABLE AS 'SELECT NULL::text';
CREATE FUNCTION pgplex.sqlite_json_valid(text) RETURNS bigint LANGUAGE sql IMMUTABLE AS 'SELECT NULL::bigint';
CREATE FUNCTION pgplex.sqlite_json_type(text) RETURNS text LANGUAGE sql IMMUTABLE AS 'SELECT NULL::text';
CREATE FUNCTION pgplex.sqlite_json_type(text, text) RETURNS text LANGUAGE sql IMMUTABLE AS 'SELECT NULL::text';
CREATE FUNCTION pgplex.sqlite_json_array_length(text) RETURNS bigint LANGUAGE sql IMMUTABLE AS 'SELECT NULL::bigint';
CREATE FUNCTION pgplex.sqlite_json_array_length(text, text) RETURNS bigint LANGUAGE sql IMMUTABLE AS 'SELECT NULL::bigint';
CREATE FUNCTION pgplex.sqlite_levenshtein(text, text) RETURNS bigint LANGUAGE sql IMMUTABLE AS 'SELECT NULL::bigint';
CREATE FUNCTION pgplex.sqlite_editdist3(text, text) RETURNS bigint LANGUAGE sql IMMUTABLE AS 'SELECT NULL::bigint';
CREATE FUNCTION pgplex.sqlite_fts_match(text, text) RETURNS boolean LANGUAGE sql IMMUTABLE AS 'SELECT NULL::boolean';
