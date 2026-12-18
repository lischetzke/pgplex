-- pgplex runtime library: SQLite 3.53 semantics for the SQL the translator emits (docs/RUNTIME.md).
-- SPDX-License-Identifier: LGPL-3.0-only
--
-- Idempotent. Contains no BEGIN/COMMIT: the caller runs the whole text as one transaction
-- (PQexec of the full text does that implicitly). No superuser, no extension; PostgreSQL 15+.
-- Functions reference each other schema-qualified because SQL bodies are parsed with the
-- caller's search_path.

-- concurrent installers (several Plex processes starting at once) would collide on pg_proc rows
SELECT pg_advisory_xact_lock(7106210590817264);

CREATE SCHEMA IF NOT EXISTS pgplex;

CREATE TABLE IF NOT EXISTS pgplex.meta (key text PRIMARY KEY, value text);
-- sqlite_master of every data schema (library and blobs share object names): key (schema_name, name)
CREATE TABLE IF NOT EXISTS pgplex.schema_objects (schema_name text NOT NULL DEFAULT current_schema(), type text NOT NULL,
  name text NOT NULL, tbl_name text NOT NULL, sql text, PRIMARY KEY (schema_name, name));

CREATE COLLATION IF NOT EXISTS pgplex.nocase (provider = icu, locale = 'und-u-ks-level2', deterministic = false);
CREATE COLLATION IF NOT EXISTS pgplex.icu_root (provider = icu, locale = 'und');
CREATE COLLATION IF NOT EXISTS pgplex.naturalsort (provider = icu, locale = 'und-u-kn-true');

DO $$ BEGIN
  IF to_regtype('pgplex._dtstate') IS NULL THEN
    -- mirror of SQLite's struct DateTime (date.c)
    CREATE TYPE pgplex._dtstate AS (ijd bigint, y int, mo int, d int, h int, mi int, s double precision,
      tz int, nfloor int, vjd boolean, vymd boolean, vhms boolean, raws boolean, iserr boolean,
      isutc boolean, islocal boolean, subsec boolean);
  END IF;
END $$;

------------------------------------------------------------------------------------------------
-- text -> number conversions (sqlite3AtoF, sqlite3Atoi64, computeNumericType)
------------------------------------------------------------------------------------------------

-- value of the longest numeric prefix, 0.0 if none (sqlite3AtoF)
CREATE OR REPLACE FUNCTION pgplex._real(t text) RETURNS double precision
LANGUAGE plpgsql IMMUTABLE STRICT PARALLEL SAFE AS $$
DECLARE m text[]; mant numeric; ex int; mag int; neg boolean;
BEGIN
  m := regexp_match(t COLLATE "C", '^[ \t\n\v\f\r]*([+-]?(?:\d+\.?\d*|\.\d+))(?:[eE]([+-]?\d+))?');
  IF m IS NULL THEN RETURN 0.0; END IF;
  IF m[2] IS NULL AND length(m[1]) < 300 THEN RETURN m[1]::double precision; END IF;
  -- float8in raises errors on overflow/underflow where SQLite yields Inf/0.0
  neg := left(m[1], 1) = '-';
  mant := m[1]::numeric;
  IF mant = 0 THEN RETURN CASE WHEN neg THEN '-0'::double precision ELSE 0.0 END; END IF;
  ex := CASE WHEN m[2] IS NULL THEN 0
             WHEN length(ltrim(m[2], '+-0')) > 6 THEN CASE WHEN left(m[2], 1) = '-' THEN -1000000 ELSE 1000000 END
             ELSE m[2]::int END;
  mag := ex + floor(log(abs(mant)))::int;
  IF mag > 308 THEN RETURN CASE WHEN neg THEN '-Infinity' ELSE 'Infinity' END::double precision; END IF;
  IF mag < -324 THEN RETURN CASE WHEN neg THEN '-0' ELSE '0' END::double precision; END IF;
  IF mag BETWEEN -323 AND 307 THEN RETURN (m[1] || 'e' || ex)::double precision; END IF;
  BEGIN
    RETURN (m[1] || 'e' || ex)::double precision;
  EXCEPTION WHEN numeric_value_out_of_range OR invalid_text_representation THEN
    RETURN CASE WHEN mag > 0 THEN (CASE WHEN neg THEN '-Infinity' ELSE 'Infinity' END)
                ELSE (CASE WHEN neg THEN '-0' ELSE '0' END) END::double precision;
  END;
END $$;

-- integer prefix, saturating (sqlite3Atoi64)
CREATE OR REPLACE FUNCTION pgplex._int(t text) RETURNS bigint
LANGUAGE plpgsql IMMUTABLE STRICT PARALLEL SAFE AS $$
DECLARE m text[]; v numeric;
BEGIN
  m := regexp_match(t COLLATE "C", '^[ \t\n\v\f\r]*([+-]?)0*(\d*)');
  IF m[2] = '' THEN RETURN 0; END IF;
  IF length(m[2]) > 19 THEN
    RETURN CASE WHEN m[1] = '-' THEN -9223372036854775808 ELSE 9223372036854775807 END;
  END IF;
  v := CASE WHEN m[1] = '-' THEN -(m[2]::numeric) ELSE m[2]::numeric END;
  RETURN greatest(least(v, 9223372036854775807), -9223372036854775808)::bigint;
END $$;

-- true when SQLite arithmetic treats the text as INTEGER (computeNumericType)
CREATE OR REPLACE FUNCTION pgplex._isint(t text) RETURNS boolean
LANGUAGE plpgsql IMMUTABLE STRICT PARALLEL SAFE AS $$
DECLARE m text[]; d text;
BEGIN
  m := regexp_match(t COLLATE "C", '^[ \t\n\v\f\r]*([+-]?)(\d*)(\.?)(\d*)([eE][+-]?\d)?');
  IF m[2] = '' AND m[4] = '' THEN RETURN true; END IF;
  IF m[3] = '.' OR m[5] IS NOT NULL THEN RETURN false; END IF;
  d := ltrim(m[2], '0');
  IF length(d) <> 19 THEN RETURN length(d) < 19; END IF;
  RETURN d::numeric <= CASE WHEN m[1] = '-' THEN 9223372036854775808 ELSE 9223372036854775807 END;
END $$;

-- blobs convert like their bytes read as text; escaping keeps every ASCII byte that can matter
CREATE OR REPLACE FUNCTION pgplex._b2t(bytea) RETURNS text
LANGUAGE sql IMMUTABLE STRICT PARALLEL SAFE AS $$ SELECT encode($1, 'escape') $$;

------------------------------------------------------------------------------------------------
-- floating point to text (sqlite3FpDecode + the etFLOAT/etEXP/etGENERIC part of printf)
------------------------------------------------------------------------------------------------

CREATE OR REPLACE FUNCTION pgplex._fpdecode(r double precision, iround int, mxround int,
  OUT neg boolean, OUT z text, OUT idp int, OUT special int)
LANGUAGE plpgsql IMMUTABLE PARALLEL SAFE AS $$
DECLARE s text; n int; jj int; v2 numeric;
BEGIN
  special := 0; neg := false;
  IF r = 'NaN'::double precision THEN special := 2; z := ''; idp := 0; RETURN; END IF;
  IF r < 0 THEN neg := true; r := -r; END IF;
  IF r = 0 THEN z := '0'; idp := 1; RETURN; END IF;
  IF r = 'Infinity'::double precision THEN special := 1; z := ''; idp := 0; RETURN; END IF;
  -- 18 correctly rounded significant digits, as sqlite3Fp2Convert10 computes.
  -- shortcut: "%!.19g"/"%!.20g" show at most 18 digits here (SQLite sometimes 19-20)
  s := ltrim(to_char(r, '9.99999999999999999EEEE'));
  z := substr(s, 1, 1) || substr(s, 3, 17);
  idp := substr(s, 21)::int + 1;
  n := 18;
  IF iround <= 0 THEN
    iround := idp - iround;
    IF iround = 0 AND substr(z, 1, 1) >= '5' THEN
      iround := 1; z := '0' || z; n := n + 1; idp := idp + 1;
    END IF;
  END IF;
  IF iround > 0 AND (iround < n OR n > mxround) THEN
    IF iround > mxround THEN iround := mxround; END IF;
    IF iround = 17 THEN
      -- "%!.17g": use fewer digits when they round-trip (49.47 not 49.469999999999999)
      IF substr(z, 16, 1) = '9' AND substr(z, 15, 1) = '9' THEN
        jj := 14;
        WHILE jj > 0 AND substr(z, jj, 1) = '9' LOOP jj := jj - 1; END LOOP;
        v2 := CASE WHEN jj = 0 THEN 1 ELSE substr(z, 1, jj)::numeric + 1 END;
        IF r = (v2::text || 'e' || (idp - jj))::double precision THEN iround := jj + 1; END IF;
      ELSIF idp >= n OR substr(z, 14, 3) = '000' THEN
        jj := 13;
        WHILE substr(z, jj, 1) = '0' LOOP jj := jj - 1; END LOOP;
        v2 := substr(z, 1, jj)::numeric;
        IF r = (v2::text || 'e' || (idp - jj))::double precision THEN iround := jj + 1; END IF;
      END IF;
    END IF;
    n := iround;
    IF substr(z, iround + 1, 1) >= '5' THEN
      s := (substr(z, 1, iround)::numeric + 1)::text;
      IF length(s) > iround THEN idp := idp + 1; n := n + 1; z := s;
      ELSE z := lpad(s, iround, '0'); END IF;
    ELSE
      z := substr(z, 1, iround);
    END IF;
  END IF;
  z := rtrim(substr(z, 1, n), '0');
  IF z = '' THEN z := '0'; END IF;
END $$;

-- one float conversion of SQLite's printf; xtype is f, e, E, g or G
CREATE OR REPLACE FUNCTION pgplex._fmt_float(r double precision, xtype text, prec int, width int,
  fl_left boolean, fl_prefix text, fl_alt boolean, fl_alt2 boolean, fl_zero boolean, fl_comma boolean)
RETURNS text LANGUAGE plpgsql IMMUTABLE PARALLEL SAFE AS $$
DECLARE fp record; iround int; prefix text; ex int; e2 int; rtz boolean; dp boolean;
        buf text; j int; nn int; zn int; o text; echar text := 'e';
BEGIN
  IF r IS NULL THEN r := 0.0; END IF;
  IF prec < 0 THEN prec := 6; END IF;
  IF xtype = 'f' THEN iround := -prec;
  ELSIF xtype IN ('g', 'G') THEN
    IF prec = 0 THEN prec := 1; END IF;
    iround := prec;
  ELSE iround := prec + 1; END IF;
  IF xtype IN ('E', 'G') THEN echar := 'E'; END IF;
  fp := pgplex._fpdecode(r, iround, CASE WHEN fl_alt2 THEN 20 ELSE 16 END);
  IF fp.special = 2 THEN
    o := CASE WHEN fl_zero THEN 'null' ELSE 'NaN' END;
  ELSIF fp.special = 1 AND NOT fl_zero THEN
    o := CASE WHEN fp.neg THEN '-Inf' WHEN fl_prefix <> '' THEN fl_prefix || 'Inf' ELSE 'Inf' END;
  END IF;
  IF o IS NOT NULL THEN
    IF length(o) < width THEN
      o := CASE WHEN fl_left THEN rpad(o, width) ELSE lpad(o, width) END;
    END IF;
    RETURN o;
  END IF;
  IF fp.special = 1 THEN fp.z := '9'; fp.idp := 1000; END IF;
  IF fp.neg THEN
    prefix := CASE WHEN fl_alt AND fl_prefix = '' AND xtype = 'f' AND fp.idp <= iround THEN '' ELSE '-' END;
  ELSE
    prefix := fl_prefix;
  END IF;
  ex := fp.idp - 1;
  IF xtype IN ('g', 'G') THEN
    prec := prec - 1;
    rtz := NOT fl_alt;
    IF ex < -4 OR ex > prec THEN xtype := 'e';
    ELSE prec := prec - ex; xtype := 'f'; END IF;
  ELSE
    rtz := fl_alt2;
  END IF;
  e2 := CASE WHEN xtype IN ('e', 'E') THEN 0 ELSE fp.idp - 1 END;
  dp := prec > 0 OR fl_alt OR fl_alt2;
  zn := length(fp.z);
  j := 0;
  IF e2 < 0 THEN
    buf := '0';
  ELSIF fl_comma THEN
    buf := '';
    WHILE e2 >= 0 LOOP
      IF j < zn THEN buf := buf || substr(fp.z, j + 1, 1); j := j + 1; ELSE buf := buf || '0'; END IF;
      IF e2 % 3 = 0 AND e2 > 1 THEN buf := buf || ','; END IF;
      e2 := e2 - 1;
    END LOOP;
  ELSE
    j := least(e2 + 1, zn);
    buf := substr(fp.z, 1, j);
    e2 := e2 - j;
    IF e2 >= 0 THEN buf := buf || repeat('0', e2 + 1); e2 := -1; END IF;
  END IF;
  IF dp THEN buf := buf || '.'; END IF;
  IF e2 < -1 AND prec > 0 THEN
    nn := least(-1 - e2, prec);
    buf := buf || repeat('0', nn);
    prec := prec - nn;
  END IF;
  IF prec > 0 THEN
    nn := least(zn - j, prec);
    IF nn > 0 THEN buf := buf || substr(fp.z, j + 1, nn); prec := prec - nn; END IF;
    IF prec > 0 AND NOT rtz THEN buf := buf || repeat('0', prec); END IF;
  END IF;
  IF rtz AND dp THEN
    buf := rtrim(buf, '0');
    IF right(buf, 1) = '.' THEN
      buf := CASE WHEN fl_alt2 THEN buf || '0' ELSE left(buf, -1) END;
    END IF;
  END IF;
  IF xtype IN ('e', 'E') THEN
    ex := fp.idp - 1;
    buf := buf || echar || CASE WHEN ex < 0 THEN '-' ELSE '+' END
           || CASE WHEN abs(ex) >= 100 THEN (abs(ex) / 100)::text ELSE '' END
           || lpad((abs(ex) % 100)::text, 2, '0');
  END IF;
  o := prefix || buf;
  IF length(o) < width THEN
    IF fl_left THEN o := rpad(o, width);
    ELSIF NOT fl_zero THEN o := lpad(o, width);
    ELSE o := prefix || lpad(buf, width - length(prefix), '0');
    END IF;
  END IF;
  RETURN o;
END $$;

------------------------------------------------------------------------------------------------
-- sqlite_text: a value's SQLite text form (not in RUNTIME.md; used by the functions below and by
-- the translator for printf/concat_ws arguments)
------------------------------------------------------------------------------------------------

CREATE OR REPLACE FUNCTION pgplex.sqlite_text(text) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT $1 $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_text(bigint) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT $1::text $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_text(integer) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT $1::text $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_text(double precision) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT CASE WHEN $1 IS NOT NULL THEN pgplex._fmt_float($1, 'g', 17, 0, false, '', false, true, false, false) END $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_text(boolean) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT CASE $1 WHEN true THEN '1' WHEN false THEN '0' END $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_text(bytea) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT convert_from($1, 'UTF8') $$;

------------------------------------------------------------------------------------------------
-- truthiness, typeof, length, instr, substr, hex, cast_*
------------------------------------------------------------------------------------------------

CREATE OR REPLACE FUNCTION pgplex.sqlite_truthy(bigint) RETURNS boolean
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT $1 <> 0 $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_truthy(integer) RETURNS boolean
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT $1 <> 0 $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_truthy(double precision) RETURNS boolean
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT $1 <> 0 $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_truthy(boolean) RETURNS boolean
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT $1 $$;
-- numeric prefix is non-zero iff its mantissa has a non-zero digit; ascii() short-cuts the
-- common case. shortcut: '1e-400' (underflow to 0.0 in SQLite) counts as true.
CREATE OR REPLACE FUNCTION pgplex.sqlite_truthy(text) RETURNS boolean
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT CASE WHEN ascii($1) BETWEEN 49 AND 57 THEN true
               ELSE ($1 COLLATE "C") ~ '^[ \t\n\v\f\r]*[+-]?0*\.?0*[1-9]' END $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_truthy(bytea) RETURNS boolean
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT pgplex.sqlite_truthy(encode($1, 'escape')) $$;

CREATE OR REPLACE FUNCTION pgplex.sqlite_instr(text, text) RETURNS bigint
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT strpos($1 COLLATE "C", $2)::bigint $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_instr(bytea, bytea) RETURNS bigint
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT position($2 IN $1)::bigint $$;

CREATE OR REPLACE FUNCTION pgplex.sqlite_length(text) RETURNS bigint
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT char_length($1)::bigint $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_length(bytea) RETURNS bigint
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT octet_length($1)::bigint $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_length(boolean) RETURNS bigint
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT CASE WHEN $1 IS NOT NULL THEN 1::bigint END $$;

CREATE OR REPLACE FUNCTION pgplex.sqlite_typeof(bigint) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT CASE WHEN $1 IS NULL THEN 'null' ELSE 'integer' END $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_typeof(integer) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT CASE WHEN $1 IS NULL THEN 'null' ELSE 'integer' END $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_typeof(boolean) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT CASE WHEN $1 IS NULL THEN 'null' ELSE 'integer' END $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_typeof(double precision) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT CASE WHEN $1 IS NULL THEN 'null' ELSE 'real' END $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_typeof(text) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT CASE WHEN $1 IS NULL THEN 'null' ELSE 'text' END $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_typeof(bytea) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT CASE WHEN $1 IS NULL THEN 'null' ELSE 'blob' END $$;

-- substrFunc; p2 = 1000000000 (SQLITE_MAX_LENGTH) when absent
CREATE OR REPLACE FUNCTION pgplex._substr_bounds(len bigint, p1 bigint, p2 bigint, OUT st int, OUT cnt int)
LANGUAGE plpgsql IMMUTABLE STRICT PARALLEL SAFE AS $$
BEGIN
  IF p1 < 0 THEN
    p1 := p1 + len;
    IF p1 < 0 THEN
      IF p2 < 0 THEN p2 := 0; ELSE p2 := p2 + p1; END IF;
      p1 := 0;
    END IF;
  ELSIF p1 > 0 THEN p1 := p1 - 1;
  ELSIF p2 > 0 THEN p2 := p2 - 1;
  END IF;
  IF p2 < 0 THEN
    IF p2 < -p1 THEN p2 := p1; ELSE p2 := -p2; END IF;
    p1 := p1 - p2;
  END IF;
  st := least(p1 + 1, 2147483647)::int;
  cnt := least(greatest(p2, 0), 2147483647)::int;
END $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_substr(text, bigint, bigint) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT substr($1, b.st, b.cnt) FROM pgplex._substr_bounds(CASE WHEN $2 < 0 THEN char_length($1) ELSE 0 END, $2, $3) b $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_substr(text, bigint) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT pgplex.sqlite_substr($1, $2, 1000000000) $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_substr(bytea, bigint, bigint) RETURNS bytea
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT substr($1, b.st, b.cnt) FROM pgplex._substr_bounds(octet_length($1), $2, $3) b $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_substr(bytea, bigint) RETURNS bytea
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT pgplex.sqlite_substr($1, $2, 1000000000) $$;

CREATE OR REPLACE FUNCTION pgplex.sqlite_hex(text) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT coalesce(upper(encode(convert_to($1, 'UTF8'), 'hex')), '') $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_hex(bytea) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT coalesce(upper(encode($1, 'hex')), '') $$;

CREATE OR REPLACE FUNCTION pgplex.sqlite_cast_int(text) RETURNS bigint
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT pgplex._int($1) $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_cast_int(bytea) RETURNS bigint
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT pgplex._int(encode($1, 'escape')) $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_cast_int(bigint) RETURNS bigint
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT $1 $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_cast_int(integer) RETURNS bigint
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT $1::bigint $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_cast_int(boolean) RETURNS bigint
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT $1::int::bigint $$;
-- sqlite3RealToI64
CREATE OR REPLACE FUNCTION pgplex.sqlite_cast_int(double precision) RETURNS bigint
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT CASE WHEN $1 < -9223372036854774784.0 THEN -9223372036854775808
               WHEN $1 > 9223372036854774784.0 THEN 9223372036854775807
               ELSE trunc($1)::bigint END $$;

CREATE OR REPLACE FUNCTION pgplex.sqlite_cast_real(text) RETURNS double precision
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT pgplex._real($1) $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_cast_real(bytea) RETURNS double precision
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT pgplex._real(encode($1, 'escape')) $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_cast_real(bigint) RETURNS double precision
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT $1::double precision $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_cast_real(integer) RETURNS double precision
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT $1::double precision $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_cast_real(double precision) RETURNS double precision
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT $1 $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_cast_real(boolean) RETURNS double precision
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT $1::int::double precision $$;

CREATE OR REPLACE FUNCTION pgplex.sqlite_cast_blob(text) RETURNS bytea
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT convert_to($1, 'UTF8') $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_cast_blob(bytea) RETURNS bytea
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT $1 $$;

-- the remaining "any" overloads go through the SQLite text form of the value
DO $gen$
DECLARE t text;
BEGIN
  FOREACH t IN ARRAY ARRAY['bigint', 'integer', 'double precision', 'boolean'] LOOP
    EXECUTE format($f$CREATE OR REPLACE FUNCTION pgplex.sqlite_substr(%s, bigint, bigint) RETURNS text
      LANGUAGE sql IMMUTABLE PARALLEL SAFE AS 'SELECT pgplex.sqlite_substr(pgplex.sqlite_text($1), $2, $3)'$f$, t);
    EXECUTE format($f$CREATE OR REPLACE FUNCTION pgplex.sqlite_substr(%s, bigint) RETURNS text
      LANGUAGE sql IMMUTABLE PARALLEL SAFE AS 'SELECT pgplex.sqlite_substr(pgplex.sqlite_text($1), $2)'$f$, t);
    EXECUTE format($f$CREATE OR REPLACE FUNCTION pgplex.sqlite_hex(%s) RETURNS text
      LANGUAGE sql IMMUTABLE PARALLEL SAFE AS 'SELECT pgplex.sqlite_hex(pgplex.sqlite_text($1))'$f$, t);
    EXECUTE format($f$CREATE OR REPLACE FUNCTION pgplex.sqlite_cast_blob(%s) RETURNS bytea
      LANGUAGE sql IMMUTABLE PARALLEL SAFE AS 'SELECT convert_to(pgplex.sqlite_text($1), ''UTF8'')'$f$, t);
    EXECUTE format($f$CREATE OR REPLACE FUNCTION pgplex.sqlite_cast_numeric(%s) RETURNS double precision
      LANGUAGE sql IMMUTABLE PARALLEL SAFE AS 'SELECT pgplex.sqlite_cast_real($1)'$f$, t);
  END LOOP;
  FOREACH t IN ARRAY ARRAY['bigint', 'integer', 'double precision'] LOOP
    EXECUTE format($f$CREATE OR REPLACE FUNCTION pgplex.sqlite_length(%s) RETURNS bigint
      LANGUAGE sql IMMUTABLE PARALLEL SAFE AS 'SELECT char_length(pgplex.sqlite_text($1))::bigint'$f$, t);
  END LOOP;
  FOREACH t IN ARRAY ARRAY['text', 'bytea'] LOOP
    -- returned as double precision (RUNTIME.md): integral text values come back as REAL
    EXECUTE format($f$CREATE OR REPLACE FUNCTION pgplex.sqlite_cast_numeric(%s) RETURNS double precision
      LANGUAGE sql IMMUTABLE PARALLEL SAFE AS 'SELECT pgplex.sqlite_cast_real($1)'$f$, t);
  END LOOP;
END $gen$;

------------------------------------------------------------------------------------------------
-- round, random, unhex, char, unicode
------------------------------------------------------------------------------------------------

CREATE OR REPLACE FUNCTION pgplex.sqlite_round(double precision, bigint) RETURNS double precision
LANGUAGE plpgsql IMMUTABLE STRICT PARALLEL SAFE AS $$
DECLARE r double precision := $1; n bigint := least(greatest($2, 0), 30);
BEGIN
  IF r < -4503599627370496.0 OR r > 4503599627370496.0 THEN RETURN r; END IF;
  IF n = 0 THEN RETURN trunc(r + CASE WHEN r < 0 THEN -0.5 ELSE 0.5 END); END IF;
  RETURN pgplex._real(pgplex._fmt_float(r, 'f', n::int, 0, false, '', false, true, false, false));
END $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_round(double precision) RETURNS double precision
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT pgplex.sqlite_round($1, 0) $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_round(bigint, bigint) RETURNS double precision
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT pgplex.sqlite_round($1::double precision, $2) $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_round(bigint) RETURNS double precision
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT pgplex.sqlite_round($1::double precision, 0) $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_round(text, bigint) RETURNS double precision
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT pgplex.sqlite_round(pgplex._real($1), $2) $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_round(text) RETURNS double precision
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT pgplex.sqlite_round(pgplex._real($1), 0) $$;

CREATE OR REPLACE FUNCTION pgplex.sqlite_random() RETURNS bigint
LANGUAGE sql VOLATILE PARALLEL SAFE AS
$$ SELECT ((floor(random() * 4294967296)::bigint - 2147483648) << 32) | floor(random() * 4294967296)::bigint $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_randomblob(bigint) RETURNS bytea
LANGUAGE sql VOLATILE PARALLEL SAFE AS
$$ SELECT decode(string_agg(lpad(to_hex(floor(random() * 256)::int), 2, '0'), ''), 'hex')
   FROM generate_series(1, greatest(coalesce($1, 1), 1)) $$;

CREATE OR REPLACE FUNCTION pgplex.sqlite_unhex(text, text) RETURNS bytea
LANGUAGE plpgsql IMMUTABLE STRICT PARALLEL SAFE AS $$
DECLARE i int := 1; n int := length($1); c text; hex text := '';
BEGIN
  WHILE i <= n LOOP
    c := substr($1, i, 1);
    IF (c COLLATE "C") ~ '^[0-9a-fA-F]$' THEN
      IF (substr($1, i + 1, 1) COLLATE "C") !~ '^[0-9a-fA-F]$' THEN RETURN NULL; END IF;
      hex := hex || c || substr($1, i + 1, 1);
      i := i + 2;
    ELSIF strpos($2 COLLATE "C", c) > 0 THEN
      i := i + 1;
    ELSE
      RETURN NULL;
    END IF;
  END LOOP;
  RETURN decode(hex, 'hex');
END $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_unhex(text) RETURNS bytea
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT CASE WHEN ($1 COLLATE "C") ~ '^([0-9a-fA-F]{2})*$' THEN decode($1, 'hex') END $$;

-- shortcut: char(0) and surrogates cannot live in a PG text; they become U+FFFD / are dropped
CREATE OR REPLACE FUNCTION pgplex.sqlite_char(VARIADIC bigint[]) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT coalesce(string_agg(chr(CASE WHEN c < 0 OR c > 1114111 OR c BETWEEN 55296 AND 57343 THEN 65533
                                      ELSE c END::int), '' ORDER BY i), '')
   FROM unnest($1) WITH ORDINALITY u(c, i) WHERE coalesce(c, 0) <> 0 $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_char() RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT ''::text $$;

CREATE OR REPLACE FUNCTION pgplex.sqlite_unicode(text) RETURNS bigint
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT CASE WHEN octet_length($1) > 0 THEN ascii($1)::bigint END $$;

------------------------------------------------------------------------------------------------
-- printf / format. PostgreSQL cannot declare VARIADIC "any" outside C, so arguments are the
-- SQLite text form of the values (the translator wraps each one in sqlite_text()).
------------------------------------------------------------------------------------------------

-- A REAL argument arrives in sqlite_text() form; '1.0e+20' and 'Inf' must convert like the REAL.
-- shortcut: TEXT arguments spelled exactly like that convert as REAL too.
CREATE OR REPLACE FUNCTION pgplex._parg_real(a text) RETURNS double precision
LANGUAGE sql IMMUTABLE STRICT PARALLEL SAFE AS
$$ SELECT CASE a WHEN 'Inf' THEN 'Infinity'::double precision WHEN '-Inf' THEN '-Infinity'::double precision
                 ELSE pgplex._real(a) END $$;
CREATE OR REPLACE FUNCTION pgplex._parg_int(a text) RETURNS bigint
LANGUAGE sql IMMUTABLE STRICT PARALLEL SAFE AS
$$ SELECT CASE WHEN a IN ('Inf', '-Inf') OR (a COLLATE "C") ~ '^-?\d\.\d+e[+-]\d+$'
               THEN pgplex.sqlite_cast_int(pgplex._parg_real(a)) ELSE pgplex._int(a) END $$;

CREATE OR REPLACE FUNCTION pgplex._printf(fmt text, args text[]) RETURNS text
LANGUAGE plpgsql IMMUTABLE PARALLEL SAFE AS $$
DECLARE
  o text := ''; L int; i int := 1; k int; c text; na int := coalesce(cardinality(args), 0); ai int := 1;
  fl_left boolean; fl_prefix text; fl_alt boolean; fl_alt2 boolean; fl_zero boolean; fl_comma boolean;
  width int; prec int; done boolean; piece text; bylen boolean; iv bigint; lv numeric; neg boolean;
  digits text; base int; x int; arg text; q text; j int;
BEGIN
  IF fmt IS NULL THEN RETURN NULL; END IF;
  L := length(fmt);
  <<main>>
  WHILE i <= L LOOP
    k := strpos(substr(fmt, i), '%');
    IF k = 0 THEN o := o || substr(fmt, i); EXIT; END IF;
    o := o || substr(fmt, i, k - 1);
    i := i + k;
    IF i > L THEN o := o || '%'; EXIT; END IF;
    c := substr(fmt, i, 1);
    fl_left := false; fl_prefix := ''; fl_alt := false; fl_alt2 := false; fl_zero := false; fl_comma := false;
    width := 0; prec := -1; done := false;
    LOOP
      IF c = '-' THEN fl_left := true;
      ELSIF c = '+' THEN fl_prefix := '+';
      ELSIF c = ' ' THEN fl_prefix := ' ';
      ELSIF c = '#' THEN fl_alt := true;
      ELSIF c = '!' THEN fl_alt2 := true;
      ELSIF c = '0' THEN fl_zero := true;
      ELSIF c = ',' THEN fl_comma := true;
      ELSIF c = 'l' THEN
        i := i + 1; c := substr(fmt, i, 1);
        IF c = 'l' THEN i := i + 1; c := substr(fmt, i, 1); END IF;
        done := true;
      ELSIF ascii(c) BETWEEN 49 AND 57 THEN
        width := 0;
        WHILE ascii(c) BETWEEN 48 AND 57 LOOP
          width := least(width::bigint * 10 + c::int, 2147483647)::int; i := i + 1; c := substr(fmt, i, 1);
        END LOOP;
        IF c <> '.' AND c <> 'l' THEN done := true; ELSE i := i - 1; END IF;
      ELSIF c = '*' THEN
        width := CASE WHEN ai <= na THEN coalesce(pgplex._parg_int(args[ai]), 0) ELSE 0 END; ai := ai + 1;
        IF width < 0 THEN fl_left := true; width := -width; END IF;
        IF substr(fmt, i + 1, 1) <> '.' AND substr(fmt, i + 1, 1) <> 'l' THEN
          i := i + 1; c := substr(fmt, i, 1); done := true;
        END IF;
      ELSIF c = '.' THEN
        i := i + 1; c := substr(fmt, i, 1);
        IF c = '*' THEN
          prec := CASE WHEN ai <= na THEN coalesce(pgplex._parg_int(args[ai]), 0) ELSE 0 END; ai := ai + 1;
          IF prec < 0 THEN prec := -prec; END IF;
          i := i + 1; c := substr(fmt, i, 1);
        ELSE
          prec := 0;
          WHILE ascii(c) BETWEEN 48 AND 57 LOOP
            prec := least(prec::bigint * 10 + c::int, 2147483647)::int; i := i + 1; c := substr(fmt, i, 1);
          END LOOP;
        END IF;
        IF c = 'l' THEN i := i - 1; ELSE done := true; END IF;
      ELSE
        done := true;
      END IF;
      EXIT WHEN done;
      i := i + 1; c := substr(fmt, i, 1);
      EXIT WHEN c = '';
    END LOOP;
    -- c is the conversion character, i its position
    i := i + 1;
    bylen := true;
    IF c IN ('d', 'i', 'r', 'u', 'x', 'X', 'o', 'p') THEN
      iv := CASE WHEN ai <= na THEN coalesce(pgplex._parg_int(args[ai]), 0) ELSE 0 END; ai := ai + 1;
      IF c IN ('d', 'i', 'r') THEN
        neg := iv < 0; lv := abs(iv::numeric);
        q := CASE WHEN neg THEN '-' ELSE fl_prefix END;
      ELSE
        lv := CASE WHEN iv < 0 THEN iv::numeric + 18446744073709551616 ELSE iv END;
        q := '';
      END IF;
      IF c NOT IN ('d', 'i', 'u') THEN fl_comma := false; END IF;
      IF lv = 0 THEN fl_alt := false; END IF;
      IF fl_zero AND prec < width - length(q) THEN prec := width - length(q); END IF;
      base := CASE WHEN c IN ('x', 'X', 'p') THEN 16 WHEN c = 'o' THEN 8 ELSE 10 END;
      IF base = 10 THEN digits := lv::text;
      ELSIF base = 16 THEN digits := to_hex(iv);
      ELSE
        digits := '';
        LOOP digits := (lv % 8)::text || digits; lv := div(lv, 8); EXIT WHEN lv = 0; END LOOP;
      END IF;
      IF c IN ('X', 'p') THEN digits := upper(digits); END IF;
      IF c = 'r' THEN
        x := (lv % 10)::int;
        IF x >= 4 OR div(lv, 10) % 10 = 1 THEN x := 0; END IF;
        digits := digits || substr('thstndrd', x * 2 + 1, 2);
      END IF;
      IF prec > length(digits) THEN digits := lpad(digits, prec, '0'); END IF;
      IF fl_comma THEN
        digits := reverse(regexp_replace(reverse(digits), '(\d{3})(?=\d)', '\1,', 'g'));
      END IF;
      piece := q || digits;
      IF fl_alt THEN
        piece := CASE c WHEN 'x' THEN '0x' WHEN 'X' THEN '0X' WHEN 'o' THEN '0' WHEN 'p' THEN '0x' ELSE '' END || piece;
      END IF;
    ELSIF c IN ('f', 'e', 'E', 'g', 'G') THEN
      piece := pgplex._fmt_float(CASE WHEN ai <= na THEN coalesce(pgplex._parg_real(args[ai]), 0.0) ELSE 0.0 END,
                                 c, prec, width, fl_left, fl_prefix, fl_alt, fl_alt2, fl_zero, fl_comma);
      ai := ai + 1;
    ELSIF c = '%' THEN
      piece := '%';
    ELSIF c = 'n' THEN
      piece := ''; width := 0;
    ELSIF c = 'c' THEN
      arg := CASE WHEN ai <= na THEN args[ai] END; ai := ai + 1;
      piece := coalesce(left(arg, 1), '');
      IF prec > 1 THEN
        width := width - (prec - 1);
        IF width > 1 AND NOT fl_left THEN o := o || repeat(' ', width - 1); width := 0; END IF;
        o := o || repeat(piece, prec - 1);
      END IF;
      bylen := false;
    ELSIF c IN ('s', 'z') THEN
      arg := coalesce(CASE WHEN ai <= na THEN args[ai] END, ''); ai := ai + 1;
      -- shortcut: precision counts characters, SQLite counts bytes without the ! flag
      piece := CASE WHEN prec >= 0 THEN left(arg, prec) ELSE arg END;
      bylen := NOT fl_alt2;
    ELSIF c IN ('q', 'Q', 'w') THEN
      arg := CASE WHEN ai <= na THEN args[ai] END; ai := ai + 1;
      IF arg IS NULL THEN
        piece := CASE WHEN c = 'Q' THEN 'NULL' ELSE '(NULL)' END;
      ELSE
        q := CASE WHEN c = 'w' THEN '"' ELSE '''' END;
        piece := replace(CASE WHEN prec >= 0 THEN left(arg, prec) ELSE arg END, q, q || q);
        IF c = 'Q' THEN piece := '''' || piece || ''''; END IF;
      END IF;
      bylen := NOT fl_alt2;
    ELSE
      -- unknown conversion (or end of format): SQLite stops rendering here
      EXIT main;
    END IF;
    IF c NOT IN ('f', 'e', 'E', 'g', 'G') THEN
      j := width - CASE WHEN bylen THEN octet_length(piece) ELSE length(piece) END;
      IF j > 0 THEN
        piece := CASE WHEN fl_left THEN piece || repeat(' ', j) ELSE repeat(' ', j) || piece END;
      END IF;
    END IF;
    o := o || piece;
  END LOOP;
  RETURN o;
END $$;
-- binary comparisons inside, whatever the collation of the arguments
CREATE OR REPLACE FUNCTION pgplex.sqlite_printf(fmt text, VARIADIC args text[]) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT pgplex._printf($1 COLLATE "C", $2) $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_printf(text) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT pgplex.sqlite_printf($1, VARIADIC '{}'::text[]) $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_format(text, VARIADIC text[]) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT pgplex.sqlite_printf($1, VARIADIC $2) $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_format(text) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT pgplex.sqlite_printf($1, VARIADIC '{}'::text[]) $$;

------------------------------------------------------------------------------------------------
-- scalar max/min, aggregates
------------------------------------------------------------------------------------------------

-- shortcut: mixed bigint/double precision arguments come back as double precision (one result type)
CREATE OR REPLACE FUNCTION pgplex.sqlite_max(VARIADIC anycompatiblearray) RETURNS anycompatible
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT CASE WHEN array_position($1, NULL) IS NULL THEN (SELECT max(x) FROM unnest($1) x) END $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_min(VARIADIC anycompatiblearray) RETURNS anycompatible
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT CASE WHEN array_position($1, NULL) IS NULL THEN (SELECT min(x) FROM unnest($1) x) END $$;
-- text compares with BINARY collation, whatever the argument collations are
CREATE OR REPLACE FUNCTION pgplex.sqlite_max(VARIADIC text[]) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT CASE WHEN array_position($1, NULL) IS NULL THEN (SELECT max(x COLLATE "C") FROM unnest($1) x) END $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_min(VARIADIC text[]) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT CASE WHEN array_position($1, NULL) IS NULL THEN (SELECT min(x COLLATE "C") FROM unnest($1) x) END $$;

-- group_concat(x): the builtin array_append grows its state in place (an expanded array in the
-- aggregate context), so a group costs O(n); a text state is copied on every row (O(n^2)).
CREATE OR REPLACE FUNCTION pgplex._gc_final(s anyarray) RETURNS text
LANGUAGE sql IMMUTABLE STRICT PARALLEL SAFE AS
$$ SELECT string_agg(pgplex.sqlite_text(x), ',' ORDER BY i) FROM unnest(s) WITH ORDINALITY u(x, i) $$;

CREATE OR REPLACE FUNCTION pgplex._gc_join(s text, v text, sep text) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT CASE WHEN v IS NULL THEN s WHEN s IS NULL THEN v ELSE s || coalesce(sep, '') || v END $$;

CREATE OR REPLACE FUNCTION pgplex._total_step(double precision, text) RETURNS double precision
LANGUAGE sql IMMUTABLE STRICT PARALLEL SAFE AS $$ SELECT $1 + pgplex._real($2) $$;
CREATE OR REPLACE FUNCTION pgplex._total_step(double precision, bigint) RETURNS double precision
LANGUAGE sql IMMUTABLE STRICT PARALLEL SAFE AS $$ SELECT $1 + $2 $$;
CREATE OR REPLACE FUNCTION pgplex._total_step(double precision, integer) RETURNS double precision
LANGUAGE sql IMMUTABLE STRICT PARALLEL SAFE AS $$ SELECT $1 + $2 $$;

-- first non-NULL input becomes the state of a strict transition function without initcond
CREATE OR REPLACE FUNCTION pgplex._first(anyelement, anyelement) RETURNS anyelement
LANGUAGE sql IMMUTABLE STRICT PARALLEL SAFE AS $$ SELECT $1 $$;

DO $gen$
DECLARE t text;
BEGIN
  FOREACH t IN ARRAY ARRAY['text', 'bigint', 'integer', 'double precision', 'boolean', 'bytea'] LOOP
    EXECUTE format($f$CREATE OR REPLACE AGGREGATE pgplex.sqlite_group_concat(%1$s)
      (sfunc = array_append, stype = %1$s[], finalfunc = pgplex._gc_final, parallel = safe)$f$, t);
    -- shortcut: a 3-argument transition function cannot be a builtin, so this one is O(n^2) per
    -- group; string_agg(sqlite_text(x), sep) has the same semantics if the translator needs speed
    EXECUTE format($f$CREATE OR REPLACE FUNCTION pgplex._gc_step(text, %1$s, text) RETURNS text
      LANGUAGE sql IMMUTABLE PARALLEL SAFE AS 'SELECT pgplex._gc_join($1, pgplex.sqlite_text($2), $3)'$f$, t);
    EXECUTE format($f$CREATE OR REPLACE AGGREGATE pgplex.sqlite_group_concat(%1$s, text)
      (sfunc = pgplex._gc_step, stype = text, parallel = safe)$f$, t);
  END LOOP;
  FOREACH t IN ARRAY ARRAY['text', 'bigint', 'integer'] LOOP
    EXECUTE format($f$CREATE OR REPLACE AGGREGATE pgplex.sqlite_total(%1$s)
      (sfunc = pgplex._total_step, stype = double precision, initcond = '0', combinefunc = float8pl,
       parallel = safe)$f$, t);
  END LOOP;
END $gen$;
CREATE OR REPLACE AGGREGATE pgplex.sqlite_total(double precision)
  (sfunc = float8pl, stype = double precision, initcond = '0', combinefunc = float8pl, parallel = safe);
CREATE OR REPLACE AGGREGATE pgplex.sqlite_any_value(anyelement)
  (sfunc = pgplex._first, stype = anyelement, combinefunc = pgplex._first, parallel = safe);
-- untyped literals and parameters cannot resolve a polymorphic argument
CREATE OR REPLACE FUNCTION pgplex._first(text, text) RETURNS text
LANGUAGE sql IMMUTABLE STRICT PARALLEL SAFE AS $$ SELECT $1 $$;
CREATE OR REPLACE AGGREGATE pgplex.sqlite_any_value(text)
  (sfunc = pgplex._first, stype = text, combinefunc = pgplex._first, parallel = safe);

------------------------------------------------------------------------------------------------
-- division and remainder: NULL for a zero divisor; text operands get SQLite's numeric affinity.
-- Every combination of bigint/integer/double precision/text is declared so that an integer
-- literal never resolves to the double precision variant.
------------------------------------------------------------------------------------------------

-- shortcut: -9223372036854775808 / -1 raises "bigint out of range" (SQLite returns a REAL)
CREATE OR REPLACE FUNCTION pgplex.sqlite_div(bigint, bigint) RETURNS bigint
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT CASE WHEN $2 <> 0 THEN $1 / $2 END $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_div(double precision, double precision) RETURNS double precision
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT CASE WHEN $2 <> 0 THEN $1 / $2 END $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_mod(bigint, bigint) RETURNS bigint
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT CASE WHEN $2 <> 0 THEN $1 % $2 END $$;
-- REAL operands: both truncated to integers, result REAL
CREATE OR REPLACE FUNCTION pgplex.sqlite_mod(double precision, double precision) RETURNS double precision
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT CASE WHEN pgplex.sqlite_cast_int($2) <> 0
               THEN (pgplex.sqlite_cast_int($1) % pgplex.sqlite_cast_int($2))::double precision END $$;

-- results involving text are double precision; the value follows SQLite (integer division
-- when both operands are integers)
CREATE OR REPLACE FUNCTION pgplex.sqlite_div(text, text) RETURNS double precision
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT CASE WHEN pgplex._isint($1) AND pgplex._isint($2) THEN pgplex.sqlite_div(pgplex._int($1), pgplex._int($2))::double precision
               ELSE pgplex.sqlite_div(pgplex._real($1), pgplex._real($2)) END $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_div(bigint, text) RETURNS double precision
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT CASE WHEN pgplex._isint($2) THEN pgplex.sqlite_div($1, pgplex._int($2))::double precision
               ELSE pgplex.sqlite_div($1::double precision, pgplex._real($2)) END $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_div(text, bigint) RETURNS double precision
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT CASE WHEN pgplex._isint($1) THEN pgplex.sqlite_div(pgplex._int($1), $2)::double precision
               ELSE pgplex.sqlite_div(pgplex._real($1), $2::double precision) END $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_div(double precision, text) RETURNS double precision
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT pgplex.sqlite_div($1, pgplex._real($2)) $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_div(text, double precision) RETURNS double precision
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT pgplex.sqlite_div(pgplex._real($1), $2) $$;

CREATE OR REPLACE FUNCTION pgplex.sqlite_mod(text, text) RETURNS double precision
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT CASE WHEN pgplex._int($2) <> 0 THEN (pgplex._int($1) % pgplex._int($2))::double precision END $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_mod(bigint, text) RETURNS double precision
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT CASE WHEN pgplex._int($2) <> 0 THEN ($1 % pgplex._int($2))::double precision END $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_mod(text, bigint) RETURNS double precision
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT CASE WHEN $2 <> 0 THEN (pgplex._int($1) % $2)::double precision END $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_mod(double precision, text) RETURNS double precision
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT CASE WHEN pgplex._int($2) <> 0 THEN (pgplex.sqlite_cast_int($1) % pgplex._int($2))::double precision END $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_mod(text, double precision) RETURNS double precision
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT CASE WHEN pgplex.sqlite_cast_int($2) <> 0 THEN (pgplex._int($1) % pgplex.sqlite_cast_int($2))::double precision END $$;

DO $gen$
DECLARE f text; a text; b text; ca text; cb text; rt text;
BEGIN
  FOREACH f IN ARRAY ARRAY['sqlite_div', 'sqlite_mod'] LOOP
    -- bigint x double precision mixes: plain double precision arithmetic, as SQLite
    EXECUTE format($q$CREATE OR REPLACE FUNCTION pgplex.%1$s(bigint, double precision) RETURNS double precision
      LANGUAGE sql IMMUTABLE PARALLEL SAFE AS 'SELECT pgplex.%1$s($1::double precision, $2)'$q$, f);
    EXECUTE format($q$CREATE OR REPLACE FUNCTION pgplex.%1$s(double precision, bigint) RETURNS double precision
      LANGUAGE sql IMMUTABLE PARALLEL SAFE AS 'SELECT pgplex.%1$s($1, $2::double precision)'$q$, f);
    -- integer variants delegate to bigint
    FOREACH a IN ARRAY ARRAY['integer', 'bigint', 'double precision', 'text'] LOOP
      FOREACH b IN ARRAY ARRAY['integer', 'bigint', 'double precision', 'text'] LOOP
        CONTINUE WHEN a <> 'integer' AND b <> 'integer';
        ca := CASE WHEN a = 'integer' THEN '$1::bigint' ELSE '$1' END;
        cb := CASE WHEN b = 'integer' THEN '$2::bigint' ELSE '$2' END;
        rt := CASE WHEN a IN ('integer', 'bigint') AND b IN ('integer', 'bigint') THEN 'bigint'
                   ELSE 'double precision' END;
        EXECUTE format($q$CREATE OR REPLACE FUNCTION pgplex.%1$s(%2$s, %3$s) RETURNS %4$s
          LANGUAGE sql IMMUTABLE PARALLEL SAFE AS 'SELECT pgplex.%1$s(%5$s, %6$s)'$q$, f, a, b, rt, ca, cb);
      END LOOP;
    END LOOP;
  END LOOP;
END $gen$;

------------------------------------------------------------------------------------------------
-- GLOB and LIKE (patternCompare), compiled to regular expressions
------------------------------------------------------------------------------------------------

-- ASCII punctuation is escaped; anything else is literal in an ARE
CREATE OR REPLACE FUNCTION pgplex._re_lit(c text) RETURNS text
LANGUAGE sql IMMUTABLE STRICT PARALLEL SAFE AS
$$ SELECT CASE WHEN c ~ '^[\x21-\x2f\x3a-\x40\x5b-\x60\x7b-\x7e]$' THEN '\' || c ELSE c END $$;

CREATE OR REPLACE FUNCTION pgplex._glob_re(p text) RETURNS text
LANGUAGE plpgsql IMMUTABLE STRICT PARALLEL SAFE AS $$
DECLARE re text := '^'; i int := 1; n int := length(p); c text; c2 text; inv boolean; cls text; prior text;
BEGIN
  WHILE i <= n LOOP
    c := substr(p, i, 1); i := i + 1;
    IF c = '*' THEN re := re || '.*';
    ELSIF c = '?' THEN re := re || '.';
    ELSIF c = '[' THEN
      inv := false; cls := ''; prior := NULL;
      c2 := substr(p, i, 1); i := i + 1;
      IF c2 = '^' THEN inv := true; c2 := substr(p, i, 1); i := i + 1; END IF;
      IF c2 = ']' THEN cls := cls || '\]'; c2 := substr(p, i, 1); i := i + 1; END IF;
      WHILE c2 <> '' AND c2 <> ']' LOOP
        IF c2 = '-' AND substr(p, i, 1) NOT IN (']', '') AND prior IS NOT NULL THEN
          c2 := substr(p, i, 1); i := i + 1;
          cls := left(cls, -length(pgplex._re_lit(prior)));
          IF prior <= c2 COLLATE "C" THEN
            cls := cls || pgplex._re_lit(prior) || '-' || pgplex._re_lit(c2);
          END IF;
          prior := NULL;
        ELSE
          cls := cls || pgplex._re_lit(c2);
          prior := c2;
        END IF;
        c2 := substr(p, i, 1); i := i + 1;
      END LOOP;
      -- unterminated set: SQLite never matches
      IF c2 = '' THEN RETURN '.^'; END IF;
      IF cls = '' THEN
        re := re || CASE WHEN inv THEN '.' ELSE '.^' END;
      ELSE
        re := re || '[' || CASE WHEN inv THEN '^' ELSE '' END || cls || ']';
      END IF;
    ELSE
      re := re || pgplex._re_lit(c);
    END IF;
  END LOOP;
  RETURN re || '$';
END $$;

-- escape '' means none; ASCII letters match both cases, other characters exactly
CREATE OR REPLACE FUNCTION pgplex._like_re(p text, esc text) RETURNS text
LANGUAGE plpgsql IMMUTABLE STRICT PARALLEL SAFE AS $$
DECLARE re text := '^'; i int := 1; n int := length(p); c text;
BEGIN
  WHILE i <= n LOOP
    c := substr(p, i, 1); i := i + 1;
    IF c = esc THEN
      IF i > n THEN RETURN '.^'; END IF;
      c := substr(p, i, 1); i := i + 1;
      re := re || CASE WHEN c ~ '^[A-Za-z]$' THEN '[' || lower(c) || upper(c) || ']' ELSE pgplex._re_lit(c) END;
    ELSIF c = '%' THEN re := re || '.*';
    ELSIF c = '_' THEN re := re || '.';
    ELSIF c ~ '^[A-Za-z]$' THEN re := re || '[' || lower(c) || upper(c) || ']';
    ELSE re := re || pgplex._re_lit(c);
    END IF;
  END LOOP;
  RETURN re || '$';
END $$;

CREATE OR REPLACE FUNCTION pgplex.sqlite_glob(pattern text, value text) RETURNS boolean
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT ($2 COLLATE "C") ~ pgplex._glob_re($1 COLLATE "C") $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_like(pattern text, value text) RETURNS boolean
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT ($2 COLLATE "C") ~ pgplex._like_re($1 COLLATE "C", '') $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_like(pattern text, value text, escape text) RETURNS boolean
LANGUAGE plpgsql IMMUTABLE PARALLEL SAFE AS $$
BEGIN
  IF escape IS NULL THEN RETURN NULL; END IF;
  IF length(escape) <> 1 THEN RAISE EXCEPTION 'ESCAPE expression must be a single character'; END IF;
  RETURN (value COLLATE "C") ~ pgplex._like_re(pattern COLLATE "C", escape);
END $$;

------------------------------------------------------------------------------------------------
-- date and time (port of SQLite's date.c; 'localtime' and 'utc' behave as in a UTC process)
------------------------------------------------------------------------------------------------

CREATE OR REPLACE FUNCTION pgplex._dt_err() RETURNS pgplex._dtstate
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT ROW(0, 0, 0, 0, 0, 0, 0, 0, 0, false, false, false, false, true, false, false, false)::pgplex._dtstate $$;
CREATE OR REPLACE FUNCTION pgplex._dt_zero() RETURNS pgplex._dtstate
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT ROW(0, 0, 0, 0, 0, 0, 0, 0, 0, false, false, false, false, false, false, false, false)::pgplex._dtstate $$;

CREATE OR REPLACE FUNCTION pgplex._dt_jd(p pgplex._dtstate) RETURNS pgplex._dtstate
LANGUAGE plpgsql IMMUTABLE PARALLEL SAFE AS $$
DECLARE yy int; mm int; dd int; a int; b int; x1 int; x2 int;
BEGIN
  IF p.vjd THEN RETURN p; END IF;
  IF p.vymd THEN yy := p.y; mm := p.mo; dd := p.d; ELSE yy := 2000; mm := 1; dd := 1; END IF;
  IF yy < -4713 OR yy > 9999 OR p.raws THEN RETURN pgplex._dt_err(); END IF;
  IF mm <= 2 THEN yy := yy - 1; mm := mm + 12; END IF;
  a := (yy + 4800) / 100;
  b := 38 - a + (a / 4);
  x1 := 36525 * (yy + 4716) / 100;
  x2 := 306001 * (mm + 1) / 10000;
  p.ijd := trunc((x1 + x2 + dd + b - 1524.5) * 86400000)::bigint;
  p.vjd := true;
  IF p.vhms THEN
    p.ijd := p.ijd + p.h * 3600000 + p.mi * 60000 + trunc(p.s * 1000 + 0.5)::bigint;
    IF p.tz <> 0 THEN
      p.ijd := p.ijd - p.tz * 60000;
      p.vymd := false; p.vhms := false; p.tz := 0; p.isutc := true; p.islocal := false;
    END IF;
  END IF;
  RETURN p;
END $$;

CREATE OR REPLACE FUNCTION pgplex._dt_ymd(p pgplex._dtstate) RETURNS pgplex._dtstate
LANGUAGE plpgsql IMMUTABLE PARALLEL SAFE AS $$
DECLARE z int; alpha int; a int; b int; c int; dd int; e int; x1 int;
BEGIN
  IF p.vymd THEN RETURN p; END IF;
  IF NOT p.vjd THEN
    p.y := 2000; p.mo := 1; p.d := 1;
  ELSIF p.ijd < 0 OR p.ijd > 464269060799999 THEN
    RETURN pgplex._dt_err();
  ELSE
    z := ((p.ijd + 43200000) / 86400000)::int;
    alpha := trunc((z + 32044.75::double precision) / 36524.25::double precision)::int - 52;
    a := z + 1 + alpha - ((alpha + 100) / 4) + 25;
    b := a + 1524;
    c := trunc((b - 122.1::double precision) / 365.25::double precision)::int;
    dd := (36525 * (c & 32767)) / 100;
    e := trunc((b - dd) / 30.6001::double precision)::int;
    x1 := trunc(30.6001::double precision * e)::int;
    p.d := b - dd - x1;
    p.mo := CASE WHEN e < 14 THEN e - 1 ELSE e - 13 END;
    p.y := CASE WHEN p.mo > 2 THEN c - 4716 ELSE c - 4715 END;
  END IF;
  p.vymd := true;
  RETURN p;
END $$;

CREATE OR REPLACE FUNCTION pgplex._dt_hms(p pgplex._dtstate) RETURNS pgplex._dtstate
LANGUAGE plpgsql IMMUTABLE PARALLEL SAFE AS $$
DECLARE day_ms int; day_min int;
BEGIN
  IF p.vhms THEN RETURN p; END IF;
  p := pgplex._dt_jd(p);
  day_ms := ((p.ijd + 43200000) % 86400000)::int;
  p.s := (day_ms % 60000) / 1000.0::double precision;
  day_min := day_ms / 60000;
  p.mi := day_min % 60;
  p.h := day_min / 60;
  p.raws := false;
  p.vhms := true;
  RETURN p;
END $$;

CREATE OR REPLACE FUNCTION pgplex._dt_floor(p pgplex._dtstate) RETURNS pgplex._dtstate
LANGUAGE plpgsql IMMUTABLE PARALLEL SAFE AS $$
BEGIN
  IF p.d <= 28 OR ((1 << p.mo) & 5546) <> 0 THEN p.nfloor := 0;
  ELSIF p.mo <> 2 THEN p.nfloor := (p.d = 31)::int;
  ELSIF p.y % 4 <> 0 OR (p.y % 100 = 0 AND p.y % 400 <> 0) THEN p.nfloor := p.d - 28;
  ELSE p.nfloor := p.d - 29;
  END IF;
  RETURN p;
END $$;

CREATE OR REPLACE FUNCTION pgplex._dt_clear(p pgplex._dtstate) RETURNS pgplex._dtstate
LANGUAGE plpgsql IMMUTABLE PARALLEL SAFE AS $$
BEGIN p.vymd := false; p.vhms := false; p.tz := 0; RETURN p; END $$;

-- parseHhMmSs + parseTimezone; NULL when z is not a time
CREATE OR REPLACE FUNCTION pgplex._dt_parse_hms(z text, p pgplex._dtstate) RETURNS pgplex._dtstate
LANGUAGE plpgsql IMMUTABLE PARALLEL SAFE AS $$
DECLARE m text[]; ms double precision := 0; t text[];
BEGIN
  m := regexp_match(z, '^(\d\d):(\d\d)(?::(\d\d)(?:\.(\d+))?)?(.*)$');
  IF m IS NULL OR m[1]::int > 24 OR m[2]::int > 59 OR coalesce(m[3], '0')::int > 59 THEN RETURN NULL; END IF;
  IF m[3] IS NULL AND left(m[5], 1) = ':' THEN RETURN NULL; END IF;
  IF m[4] IS NOT NULL THEN
    ms := least(('0.' || m[4])::double precision, 0.999);
  END IF;
  p.vjd := false; p.raws := false; p.vhms := true;
  p.h := m[1]::int; p.mi := m[2]::int; p.s := coalesce(m[3], '0')::int + ms;
  p.tz := 0;
  t := regexp_match(m[5], '^[ \t\n\v\f\r]*(?:([+-])(\d\d):(\d\d)|([Zz]))?[ \t\n\v\f\r]*$');
  IF t IS NULL THEN RETURN NULL; END IF;
  IF t[4] IS NOT NULL THEN
    p.islocal := false; p.isutc := true;
  ELSIF t[1] IS NOT NULL THEN
    IF t[2]::int > 14 OR t[3]::int > 59 THEN RETURN NULL; END IF;
    p.tz := (CASE WHEN t[1] = '-' THEN -1 ELSE 1 END) * (t[3]::int + t[2]::int * 60);
    IF p.tz = 0 THEN p.islocal := false; p.isutc := true; END IF;
  ELSIF m[5] !~ '^[ \t\n\v\f\r]*$' THEN
    RETURN NULL;
  END IF;
  RETURN p;
END $$;

-- isDate(): time value plus modifiers -> state, NULL on any error
CREATE OR REPLACE FUNCTION pgplex._dt_eval(t text, tnum double precision, nargs int, mods text[])
RETURNS pgplex._dtstate LANGUAGE plpgsql STABLE PARALLEL SAFE AS $$
DECLARE
  p pgplex._dtstate := pgplex._dt_zero(); q pgplex._dtstate; m text[]; z text; lz text; r double precision;
  idx int; n int; zn int; x int; u text; rx double precision; lim double precision; rnd double precision;
  ok boolean; now_jd bigint; dms bigint; z0 text; yy int; mm int; dd int; i int;
BEGIN
  now_jd := (extract(epoch FROM statement_timestamp()) * 1000)::bigint + 210866760000000;
  IF nargs = 0 THEN
    p.ijd := now_jd; p.vjd := true; p.isutc := true;
  ELSIF tnum IS NOT NULL THEN
    p.s := tnum; p.raws := true;
    IF tnum >= 0 AND tnum < 5373484.5 THEN p.ijd := trunc(tnum * 86400000.0 + 0.5)::bigint; p.vjd := true; END IF;
  ELSIF t IS NULL THEN
    RETURN NULL;
  ELSE
    -- parseYyyyMmDd
    m := regexp_match(t, '^(-?)(\d{4})-(\d\d)-(\d\d)(.*)$');
    ok := false;
    IF m IS NOT NULL AND m[3]::int BETWEEN 1 AND 12 AND m[4]::int BETWEEN 1 AND 31 THEN
      z := regexp_replace(m[5], '^[ \t\n\v\f\r T]*', '');
      q := pgplex._dt_parse_hms(z, p);
      IF q IS NOT NULL THEN p := q; ok := true;
      ELSIF z = '' THEN p.vhms := false; ok := true;
      END IF;
      IF ok THEN
        p.vjd := false; p.vymd := true;
        p.y := CASE WHEN m[1] = '-' THEN -m[2]::int ELSE m[2]::int END;
        p.mo := m[3]::int; p.d := m[4]::int;
        p := pgplex._dt_floor(p);
        IF p.tz <> 0 THEN p := pgplex._dt_jd(p); END IF;
      END IF;
    END IF;
    IF NOT ok THEN
      q := pgplex._dt_parse_hms(t, p);
      IF q IS NOT NULL THEN
        p := q;
      ELSIF lower(t) = 'now' THEN
        p.ijd := now_jd; p.vjd := true; p.isutc := true;
      ELSIF t ~ '^[ \t\n\v\f\r]*[+-]?(\d+\.?\d*|\.\d+)([eE][+-]?\d+)?[ \t\n\v\f\r]*$' THEN
        r := pgplex._real(t);
        p.s := r; p.raws := true;
        IF r >= 0 AND r < 5373484.5 THEN p.ijd := trunc(r * 86400000.0 + 0.5)::bigint; p.vjd := true; END IF;
      ELSIF lower(t) IN ('subsec', 'subsecond') THEN
        p.subsec := true; p.ijd := now_jd; p.vjd := true; p.isutc := true;
      ELSE
        RETURN NULL;
      END IF;
    END IF;
  END IF;

  idx := 0;
  FOREACH z IN ARRAY coalesce(mods, '{}'::text[]) LOOP
    idx := idx + 1;
    IF z IS NULL THEN RETURN NULL; END IF;
    lz := lower(z);
    ok := false;
    IF lz = 'auto' THEN
      IF idx > 1 THEN RETURN NULL; END IF;
      IF NOT p.raws OR p.vjd THEN
        p.raws := false;
      ELSIF p.s >= -210866760000 AND p.s <= 253402300799 THEN
        p := pgplex._dt_clear(p);
        p.ijd := trunc(p.s * 1000.0 + 210866760000000.0 + 0.5)::bigint; p.vjd := true; p.raws := false;
      END IF;
      ok := true;
    ELSIF lz = 'ceiling' THEN
      p := pgplex._dt_clear(pgplex._dt_jd(p)); p.nfloor := 0; ok := true;
    ELSIF lz = 'floor' THEN
      p := pgplex._dt_jd(p); p.ijd := p.ijd - p.nfloor * 86400000::bigint; p := pgplex._dt_clear(p); ok := true;
    ELSIF lz = 'julianday' THEN
      IF idx > 1 THEN RETURN NULL; END IF;
      IF p.vjd AND p.raws THEN ok := true; p.raws := false; END IF;
    ELSIF lz = 'localtime' THEN
      IF NOT p.islocal THEN
        p := pgplex._dt_jd(p);
        IF p.vjd THEN
          q := p; q.vymd := false; q.vhms := false;
          q := pgplex._dt_hms(pgplex._dt_ymd(q));
          p.y := q.y; p.mo := q.mo; p.d := q.d; p.h := q.h; p.mi := q.mi;
          p.s := floor(q.s) + (p.ijd % 1000) * 0.001;
        ELSE
          p.y := 2000; p.mo := 1; p.d := 1; p.h := 0; p.mi := 0; p.s := 0;
        END IF;
        p.vymd := true; p.vhms := true; p.vjd := false; p.raws := false; p.tz := 0; p.iserr := false;
      END IF;
      p.isutc := false; p.islocal := true; ok := true;
    ELSIF lz = 'unixepoch' AND p.raws THEN
      IF idx > 1 THEN RETURN NULL; END IF;
      rx := p.s * 1000.0 + 210866760000000.0;
      IF rx >= 0.0 AND rx < 464269060800000.0 THEN
        p := pgplex._dt_clear(p); p.ijd := trunc(rx + 0.5)::bigint; p.vjd := true; p.raws := false; ok := true;
      END IF;
    ELSIF lz = 'utc' THEN
      IF NOT p.isutc THEN
        p := pgplex._dt_jd(p);
        q := pgplex._dt_zero(); q.ijd := p.ijd; q.vjd := true; q.isutc := true;
        p := q;
      END IF;
      ok := true;
    ELSIF lz ~ '^weekday ' THEN
      IF pgplex._real(substr(z, 9)) IS NOT NULL
         AND substr(z, 9) ~ '^[ \t\n\v\f\r]*[+-]?(\d+\.?\d*|\.\d+)([eE][+-]?\d+)?[ \t\n\v\f\r]*$' THEN
        r := pgplex._real(substr(z, 9));
        IF r >= 0 AND r < 7 AND r = trunc(r) THEN
          n := r::int;
          p := pgplex._dt_hms(pgplex._dt_ymd(p));
          p.tz := 0; p.vjd := false;
          p := pgplex._dt_jd(p);
          x := (((p.ijd + 129600000) / 86400000) % 7)::int;
          IF x > n THEN x := x - 7; END IF;
          p.ijd := p.ijd + (n - x) * 86400000::bigint;
          p := pgplex._dt_clear(p);
          ok := true;
        END IF;
      END IF;
    ELSIF lz IN ('subsec', 'subsecond') THEN
      p.subsec := true; ok := true;
    ELSIF lz ~ '^start of ' THEN
      IF p.vjd OR p.vymd OR p.vhms THEN
        p := pgplex._dt_ymd(p);
        p.vhms := true; p.h := 0; p.mi := 0; p.s := 0; p.raws := false; p.tz := 0; p.vjd := false;
        u := substr(lz, 10);
        IF u = 'month' THEN p.d := 1; ok := true;
        ELSIF u = 'year' THEN p.mo := 1; p.d := 1; ok := true;
        ELSIF u = 'day' THEN ok := true;
        END IF;
      END IF;
    ELSIF z ~ '^[-+0-9]' THEN
      z0 := left(z, 1);
      zn := length(z);
      n := 1;
      WHILE n < zn LOOP
        u := substr(z, n + 1, 1);
        EXIT WHEN u = ':' OR u ~ '^[ \t\n\v\f\r]$';
        EXIT WHEN u = '-' AND ((n = 5 AND substr(z, 2, 4) ~ '^\d{4}$') OR (n = 6 AND substr(z, 2, 5) ~ '^\d{5}$'));
        n := n + 1;
      END LOOP;
      IF left(z, n) ~ '^[ \t\n\v\f\r]*[+-]?(\d+\.?\d*|\.\d+)([eE][+-]?\d+)?[ \t\n\v\f\r]*$' THEN
        r := pgplex._real(left(z, n));
        u := substr(z, n + 1, 1);
        IF u = '-' THEN
          -- (+|-)YYYY-MM-DD[ HH:MM[:SS]]
          IF z0 IN ('+', '-') THEN
            m := regexp_match(substr(z, 2), '^(\d{4,5})-(\d\d)-(\d\d)(.*)$');
            IF m IS NOT NULL AND length(m[1]) = n - 1 AND m[2]::int < 12 AND m[3]::int < 31 THEN
              yy := m[1]::int; mm := m[2]::int; dd := m[3]::int;
              p := pgplex._dt_hms(pgplex._dt_ymd(p));
              p.vjd := false;
              IF z0 = '-' THEN p.y := p.y - yy; p.mo := p.mo - mm; dd := -dd;
              ELSE p.y := p.y + yy; p.mo := p.mo + mm; END IF;
              x := CASE WHEN p.mo > 0 THEN (p.mo - 1) / 12 ELSE (p.mo - 12) / 12 END;
              p.y := p.y + x; p.mo := p.mo - x * 12;
              p := pgplex._dt_jd(pgplex._dt_floor(p));
              p.vhms := false; p.vymd := false;
              p.ijd := p.ijd + dd * 86400000::bigint;
              IF m[4] = '' THEN
                ok := true;
              ELSIF m[4] ~ '^[ \t\n\v\f\r]\d\d:\d\d' THEN
                z := substr(m[4], 2); n := 2; u := ':';
              END IF;
            END IF;
          END IF;
          IF NOT ok AND u <> ':' THEN RETURN NULL; END IF;
        END IF;
        IF NOT ok AND u = ':' THEN
          -- (+|-)HH:MM[:SS[.FFF]]
          IF left(z, 1) !~ '^[0-9]$' THEN z := substr(z, 2); END IF;
          q := pgplex._dt_parse_hms(z, pgplex._dt_zero());
          IF q IS NULL THEN RETURN NULL; END IF;
          q := pgplex._dt_jd(q);
          dms := q.ijd - 43200000;
          dms := dms - (dms / 86400000) * 86400000;
          IF z0 = '-' THEN dms := -dms; END IF;
          p := pgplex._dt_clear(pgplex._dt_jd(p));
          p.ijd := p.ijd + dms;
          ok := true;
        ELSIF NOT ok THEN
          -- N units
          u := lower(regexp_replace(substr(z, n + 1), '^[ \t\n\v\f\r]*', ''));
          IF length(u) BETWEEN 3 AND 10 THEN
            IF right(u, 1) = 's' THEN u := left(u, -1); END IF;
            p := pgplex._dt_jd(p);
            rnd := CASE WHEN r < 0 THEN -0.5 ELSE 0.5 END;
            p.nfloor := 0;
            SELECT v.lim, v.xf INTO lim, rx FROM (VALUES ('second', 4.6427e+14::real, 1.0),
              ('minute', 7.7379e+12::real, 60.0), ('hour', 1.2897e+11::real, 3600.0),
              ('day', 5373485.0::real, 86400.0), ('month', 176546.0::real, 2592000.0),
              ('year', 14713.0::real, 31536000.0)) v(name, lim, xf) WHERE v.name = u;
            IF FOUND AND r > -lim AND r < lim THEN
              IF u = 'month' THEN
                p := pgplex._dt_hms(pgplex._dt_ymd(p));
                p.mo := p.mo + trunc(r)::int;
                x := CASE WHEN p.mo > 0 THEN (p.mo - 1) / 12 ELSE (p.mo - 12) / 12 END;
                p.y := p.y + x; p.mo := p.mo - x * 12;
                p := pgplex._dt_floor(p);
                p.vjd := false;
                r := r - trunc(r);
              ELSIF u = 'year' THEN
                p := pgplex._dt_hms(pgplex._dt_ymd(p));
                p.y := p.y + trunc(r)::int;
                p := pgplex._dt_floor(p);
                p.vjd := false;
                r := r - trunc(r);
              END IF;
              p := pgplex._dt_jd(p);
              p.ijd := p.ijd + trunc(r * 1000.0 * rx + rnd)::bigint;
              ok := true;
            END IF;
            p := pgplex._dt_clear(p);
          END IF;
        END IF;
      END IF;
    END IF;
    IF NOT ok THEN RETURN NULL; END IF;
  END LOOP;

  p := pgplex._dt_jd(p);
  IF p.iserr OR p.ijd < 0 OR p.ijd > 464269060799999 THEN RETURN NULL; END IF;
  IF nargs = 1 AND p.vymd AND p.d > 28 THEN p.vymd := false; END IF;
  RETURN p;
END $$;

-- Thursday of p's ISO week (for %G %g %V)
CREATE OR REPLACE FUNCTION pgplex._dt_thursday(p pgplex._dtstate) RETURNS pgplex._dtstate
LANGUAGE plpgsql IMMUTABLE PARALLEL SAFE AS $$
BEGIN
  p.ijd := p.ijd + (3 - ((p.ijd + 43200000) / 86400000) % 7) * 86400000;
  p.vymd := false;
  RETURN pgplex._dt_ymd(p);
END $$;
CREATE OR REPLACE FUNCTION pgplex._dt_yday(p pgplex._dtstate) RETURNS int
LANGUAGE plpgsql IMMUTABLE PARALLEL SAFE AS $$
DECLARE j pgplex._dtstate := p;
BEGIN
  j.vjd := false; j.mo := 1; j.d := 1;
  j := pgplex._dt_jd(j);
  RETURN ((p.ijd - j.ijd + 43200000) / 86400000)::int;
END $$;

-- C's "%0*d": lpad() would cut years like -4713 or -44
CREATE OR REPLACE FUNCTION pgplex._pad0(v int, w int) RETURNS text
LANGUAGE sql IMMUTABLE STRICT PARALLEL SAFE AS
$$ SELECT CASE WHEN v < 0 THEN '-' || lpad((-v)::text, greatest(w - 1, length((-v)::text)), '0')
               ELSE lpad(v::text, greatest(w, length(v::text)), '0') END $$;

-- kind: date, time, datetime, julianday, unixepoch, or a strftime format
CREATE OR REPLACE FUNCTION pgplex._dt_out(p pgplex._dtstate, kind text, fmt text) RETURNS text
LANGUAGE plpgsql IMMUTABLE PARALLEL SAFE AS $$
DECLARE o text := ''; i int := 1; n int; c text; k int; ys text; y4 text; sec text; v int;
BEGIN
  IF p IS NULL THEN RETURN NULL; END IF;
  p := pgplex._dt_hms(pgplex._dt_ymd(pgplex._dt_jd(p)));
  ys := CASE WHEN p.y < 0 THEN '-' ELSE '' END || lpad((abs(p.y) % 10000)::text, 4, '0');
  y4 := pgplex._pad0(p.y, 4);
  sec := CASE WHEN p.subsec
              THEN lpad((trunc(1000.0 * p.s + 0.5)::int / 1000 % 100)::text, 2, '0') || '.'
                   || lpad((trunc(1000.0 * p.s + 0.5)::int % 1000)::text, 3, '0')
              ELSE lpad((trunc(p.s)::int % 100)::text, 2, '0') END;
  IF kind = 'date' THEN RETURN ys || '-' || lpad(p.mo::text, 2, '0') || '-' || lpad(p.d::text, 2, '0'); END IF;
  IF kind = 'time' THEN RETURN lpad(p.h::text, 2, '0') || ':' || lpad(p.mi::text, 2, '0') || ':' || sec; END IF;
  IF kind = 'datetime' THEN
    RETURN ys || '-' || lpad(p.mo::text, 2, '0') || '-' || lpad(p.d::text, 2, '0') || ' '
      || lpad(p.h::text, 2, '0') || ':' || lpad(p.mi::text, 2, '0') || ':' || sec;
  END IF;
  IF kind = 'julianday' THEN RETURN (p.ijd / 86400000.0::double precision)::text; END IF;
  IF kind = 'unixepoch' THEN RETURN (p.ijd / 1000 - 210866760000)::text; END IF;
  IF fmt IS NULL THEN RETURN NULL; END IF;
  n := length(fmt);
  WHILE i <= n LOOP
    k := strpos(substr(fmt, i), '%');
    IF k = 0 THEN o := o || substr(fmt, i); EXIT; END IF;
    o := o || substr(fmt, i, k - 1);
    i := i + k;
    c := substr(fmt, i, 1);
    i := i + 1;
    CASE c
      WHEN 'd' THEN o := o || lpad(p.d::text, 2, '0');
      WHEN 'e' THEN o := o || lpad(p.d::text, 2, ' ');
      WHEN 'f' THEN o := o || pgplex._fmt_float(least(p.s, 59.999), 'f', 3, 6, false, '', false, false, true, false);
      WHEN 'F' THEN o := o || y4 || '-' || lpad(p.mo::text, 2, '0') || '-' || lpad(p.d::text, 2, '0');
      WHEN 'G' THEN o := o || pgplex._pad0((pgplex._dt_thursday(p)).y, 4);
      WHEN 'g' THEN o := o || pgplex._pad0((pgplex._dt_thursday(p)).y % 100, 2);
      WHEN 'H' THEN o := o || lpad(p.h::text, 2, '0');
      WHEN 'k' THEN o := o || lpad(p.h::text, 2, ' ');
      WHEN 'I', 'l' THEN
        v := CASE WHEN p.h > 12 THEN p.h - 12 WHEN p.h = 0 THEN 12 ELSE p.h END;
        o := o || lpad(v::text, 2, CASE WHEN c = 'I' THEN '0' ELSE ' ' END);
      WHEN 'j' THEN o := o || lpad((pgplex._dt_yday(p) + 1)::text, 3, '0');
      WHEN 'J' THEN o := o || pgplex._fmt_float(p.ijd / 86400000.0::double precision, 'g', 16, 0, false, '', false, false, false, false);
      WHEN 'm' THEN o := o || lpad(p.mo::text, 2, '0');
      WHEN 'M' THEN o := o || lpad(p.mi::text, 2, '0');
      WHEN 'p' THEN o := o || CASE WHEN p.h >= 12 THEN 'PM' ELSE 'AM' END;
      WHEN 'P' THEN o := o || CASE WHEN p.h >= 12 THEN 'pm' ELSE 'am' END;
      WHEN 'R' THEN o := o || lpad(p.h::text, 2, '0') || ':' || lpad(p.mi::text, 2, '0');
      WHEN 's' THEN
        o := o || CASE WHEN p.subsec
                       THEN pgplex._fmt_float((p.ijd - 210866760000000) / 1000.0::double precision, 'f', 3, 0, false, '', false, false, false, false)
                       ELSE (p.ijd / 1000 - 210866760000)::text END;
      WHEN 'S' THEN o := o || lpad(trunc(p.s)::int::text, 2, '0');
      WHEN 'T' THEN o := o || lpad(p.h::text, 2, '0') || ':' || lpad(p.mi::text, 2, '0') || ':' || lpad(trunc(p.s)::int::text, 2, '0');
      WHEN 'u', 'w' THEN
        v := (((p.ijd + 129600000) / 86400000) % 7)::int;
        IF v = 0 AND c = 'u' THEN v := 7; END IF;
        o := o || v::text;
      WHEN 'U' THEN o := o || lpad(((pgplex._dt_yday(p) - (((p.ijd + 129600000) / 86400000) % 7)::int + 7) / 7)::text, 2, '0');
      WHEN 'V' THEN o := o || lpad((pgplex._dt_yday(pgplex._dt_thursday(p)) / 7 + 1)::text, 2, '0');
      WHEN 'W' THEN o := o || lpad(((pgplex._dt_yday(p) - (((p.ijd + 43200000) / 86400000) % 7)::int + 7) / 7)::text, 2, '0');
      WHEN 'Y' THEN o := o || y4;
      WHEN '%' THEN o := o || '%';
      ELSE RETURN NULL;
    END CASE;
  END LOOP;
  RETURN o;
END $$;

-- time values: text (ISO-8601, 'now', a number) or a number (Julian day, or seconds with 'unixepoch')
DO $gen$
DECLARE k text; rt text; conv text;
BEGIN
  FOREACH k IN ARRAY ARRAY['date', 'time', 'datetime', 'julianday', 'unixepoch'] LOOP
    rt := CASE k WHEN 'julianday' THEN 'double precision' WHEN 'unixepoch' THEN 'bigint' ELSE 'text' END;
    conv := CASE k WHEN 'julianday' THEN '::double precision' WHEN 'unixepoch' THEN '::bigint' ELSE '' END;
    EXECUTE format($f$CREATE OR REPLACE FUNCTION pgplex.sqlite_%1$s(t text, VARIADIC mods text[] DEFAULT '{}')
      RETURNS %2$s LANGUAGE sql STABLE PARALLEL SAFE AS
      $b$SELECT pgplex._dt_out(pgplex._dt_eval($1 COLLATE "C", NULL, 1 + cardinality($2), $2 COLLATE "C"), %1$L, NULL)%3$s$b$$f$, k, rt, conv);
    EXECUTE format($f$CREATE OR REPLACE FUNCTION pgplex.sqlite_%1$s(t double precision, VARIADIC mods text[] DEFAULT '{}')
      RETURNS %2$s LANGUAGE sql STABLE PARALLEL SAFE AS
      $b$SELECT CASE WHEN $1 IS NOT NULL THEN pgplex._dt_out(pgplex._dt_eval(NULL, $1, 1 + cardinality($2), $2 COLLATE "C"), %1$L, NULL)%3$s END$b$$f$,
      k, rt, conv);
    EXECUTE format($f$CREATE OR REPLACE FUNCTION pgplex.sqlite_%1$s() RETURNS %2$s LANGUAGE sql STABLE PARALLEL SAFE AS
      $b$SELECT pgplex._dt_out(pgplex._dt_eval(NULL, NULL, 0, NULL), %1$L, NULL)%3$s$b$$f$, k, rt, conv);
  END LOOP;
END $gen$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_strftime(fmt text, t text, VARIADIC mods text[] DEFAULT '{}') RETURNS text
LANGUAGE sql STABLE PARALLEL SAFE AS
$$ SELECT pgplex._dt_out(pgplex._dt_eval($2 COLLATE "C", NULL, 1 + cardinality($3), $3 COLLATE "C"), 'strftime', $1 COLLATE "C") $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_strftime(fmt text, t double precision, VARIADIC mods text[] DEFAULT '{}') RETURNS text
LANGUAGE sql STABLE PARALLEL SAFE AS
$$ SELECT CASE WHEN $2 IS NOT NULL THEN pgplex._dt_out(pgplex._dt_eval(NULL, $2, 1 + cardinality($3), $3 COLLATE "C"), 'strftime', $1 COLLATE "C") END $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_strftime(fmt text) RETURNS text
LANGUAGE sql STABLE PARALLEL SAFE AS $$ SELECT pgplex._dt_out(pgplex._dt_eval(NULL, NULL, 0, NULL), 'strftime', $1 COLLATE "C") $$;

------------------------------------------------------------------------------------------------
-- JSON
------------------------------------------------------------------------------------------------

-- SQLite JSON path -> path array for json #>; raises on a malformed path like SQLite
CREATE OR REPLACE FUNCTION pgplex._json_path(p text) RETURNS text[]
LANGUAGE plpgsql IMMUTABLE STRICT PARALLEL SAFE AS $$
DECLARE res text[] := '{}'; i int := 2; n int := length(p); k int; key text; inner_ text;
BEGIN
  IF left(p, 1) <> '$' THEN RAISE EXCEPTION 'bad JSON path: ''%''', p; END IF;
  WHILE i <= n LOOP
    IF substr(p, i, 1) = '.' THEN
      i := i + 1;
      IF substr(p, i, 1) = '"' THEN
        k := strpos(substr(p, i + 1), '"');
        IF k = 0 THEN RAISE EXCEPTION 'bad JSON path: ''%''', p; END IF;
        key := substr(p, i + 1, k - 1); i := i + k + 1;
      ELSE
        key := substring(substr(p, i) COLLATE "C" FROM '^[^.\[]*');
        IF key = '' THEN RAISE EXCEPTION 'bad JSON path: ''%''', p; END IF;
        i := i + length(key);
      END IF;
      res := res || key;
    ELSIF substr(p, i, 1) = '[' THEN
      k := strpos(substr(p, i), ']');
      IF k = 0 THEN RAISE EXCEPTION 'bad JSON path: ''%''', p; END IF;
      inner_ := substr(p, i + 1, k - 2); i := i + k;
      IF (inner_ COLLATE "C") ~ '^\d+$' THEN res := res || ltrim(inner_, '0');
        IF res[cardinality(res)] = '' THEN res[cardinality(res)] := '0'; END IF;
      ELSIF (inner_ COLLATE "C") ~ '^#-\d+$' THEN res := res || ('-' || substr(inner_, 3));
      ELSIF inner_ = '#' THEN res := res || '2147483647'::text;
      ELSE RAISE EXCEPTION 'bad JSON path: ''%''', p;
      END IF;
    ELSE
      RAISE EXCEPTION 'bad JSON path: ''%''', p;
    END IF;
  END LOOP;
  RETURN res;
END $$;

-- SQLite emits JSON without insignificant whitespace
CREATE OR REPLACE FUNCTION pgplex._json_min(t text) RETURNS text
LANGUAGE sql IMMUTABLE STRICT PARALLEL SAFE AS
$$ SELECT regexp_replace(t, '("(?:[^"\\]|\\.)*")|[ \t\n\r]+', '\1', 'g') $$;

-- JSON number -> text of the SQLite INTEGER/REAL it becomes
CREATE OR REPLACE FUNCTION pgplex._json_num(t text) RETURNS text
LANGUAGE sql IMMUTABLE STRICT PARALLEL SAFE AS
$$ SELECT CASE WHEN t ~ '^-?\d+$' AND pgplex._isint(t) THEN t::bigint::text
               ELSE pgplex.sqlite_text(pgplex._real(t)) END $$;

-- json value -> SQL value as text (strings unquoted, true/false 1/0, containers minified)
CREATE OR REPLACE FUNCTION pgplex._json_sql(v json) RETURNS text
LANGUAGE sql IMMUTABLE STRICT PARALLEL SAFE AS
$$ SELECT CASE json_typeof(v) WHEN 'string' THEN v #>> '{}' WHEN 'number' THEN pgplex._json_num(v::text)
                              WHEN 'boolean' THEN CASE WHEN v::text = 'true' THEN '1' ELSE '0' END
                              WHEN 'null' THEN NULL ELSE pgplex._json_min(v::text) END $$;

-- path argument of -> and ->> (abbreviated forms allowed)
CREATE OR REPLACE FUNCTION pgplex._json_abpath(p text) RETURNS text
LANGUAGE sql IMMUTABLE STRICT PARALLEL SAFE AS
$$ SELECT CASE WHEN left(p, 1) = '$' THEN p
               WHEN (p COLLATE "C") ~ '^[A-Za-z0-9_]*$' THEN '$.' || p
               WHEN (p COLLATE "C") ~ '^\[.+\]$' THEN '$' || p
               ELSE '$."' || p || '"' END $$;

CREATE OR REPLACE FUNCTION pgplex.sqlite_json_extract(j text, VARIADIC paths text[]) RETURNS text
LANGUAGE plpgsql IMMUTABLE PARALLEL SAFE AS $$
DECLARE doc json; p text; parts text[] := '{}'; v json;
BEGIN
  IF j IS NULL THEN RETURN NULL; END IF;
  doc := j::json;
  IF cardinality(paths) = 1 THEN
    IF paths[1] IS NULL THEN RETURN NULL; END IF;
    RETURN pgplex._json_sql(doc #> pgplex._json_path(paths[1]));
  END IF;
  FOREACH p IN ARRAY paths LOOP
    IF p IS NULL THEN RETURN NULL; END IF;
    v := doc #> pgplex._json_path(p);
    parts := parts || coalesce(pgplex._json_min(v::text), 'null');
  END LOOP;
  RETURN '[' || array_to_string(parts, ',') || ']';
END $$;

CREATE OR REPLACE FUNCTION pgplex.sqlite_json_arrow(j text, p text) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT pgplex._json_min((j::json #> pgplex._json_path(pgplex._json_abpath(p)))::text) $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_json_arrow(j text, p bigint) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT pgplex.sqlite_json_arrow(j, CASE WHEN p < 0 THEN '$[#' || p || ']' ELSE '$[' || p || ']' END) $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_json_arrow2(j text, p text) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT pgplex._json_sql(j::json #> pgplex._json_path(pgplex._json_abpath(p))) $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_json_arrow2(j text, p bigint) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT pgplex.sqlite_json_arrow2(j, CASE WHEN p < 0 THEN '$[#' || p || ']' ELSE '$[' || p || ']' END) $$;

CREATE OR REPLACE FUNCTION pgplex.sqlite_json_valid(j text) RETURNS bigint
LANGUAGE plpgsql IMMUTABLE PARALLEL SAFE AS $$
BEGIN
  IF j IS NULL THEN RETURN NULL; END IF;
  PERFORM j::json;
  RETURN 1;
EXCEPTION WHEN others THEN
  RETURN 0;
END $$;

-- PostgreSQL 16+ checks without the subtransaction of an exception block
DO $gen$ BEGIN
  IF current_setting('server_version_num')::int >= 160000 THEN
    EXECUTE $f$CREATE OR REPLACE FUNCTION pgplex.sqlite_json_valid(j text) RETURNS bigint
      LANGUAGE sql IMMUTABLE PARALLEL SAFE AS 'SELECT CASE WHEN $1 IS JSON THEN 1 WHEN $1 IS NOT NULL THEN 0 END::bigint'$f$;
  END IF;
END $gen$;

CREATE OR REPLACE FUNCTION pgplex.sqlite_json_type(j text, p text) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT CASE json_typeof(v) WHEN 'string' THEN 'text' WHEN 'boolean' THEN v::text
                              WHEN 'number' THEN CASE WHEN v::text ~ '^-?\d+$' THEN 'integer' ELSE 'real' END
                              ELSE json_typeof(v) END
   FROM (SELECT j::json #> pgplex._json_path(p) AS v) s $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_json_type(j text) RETURNS text
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT pgplex.sqlite_json_type(j, '$') $$;

CREATE OR REPLACE FUNCTION pgplex.sqlite_json_array_length(j text, p text) RETURNS bigint
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT CASE WHEN json_typeof(v) = 'array' THEN json_array_length(v)::bigint WHEN v IS NOT NULL THEN 0 END
   FROM (SELECT j::json #> pgplex._json_path(p) AS v) s $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_json_array_length(j text) RETURNS bigint
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT pgplex.sqlite_json_array_length(j, '$') $$;

------------------------------------------------------------------------------------------------
-- concat_ws, edit distances, full-text MATCH
------------------------------------------------------------------------------------------------

-- arguments are text (the translator wraps non-text ones in sqlite_text()); STABLE like PG's own
CREATE OR REPLACE FUNCTION pgplex.sqlite_concat_ws(sep text, VARIADIC parts text[]) RETURNS text
LANGUAGE sql STABLE PARALLEL SAFE AS $$ SELECT array_to_string($2, $1) $$;

CREATE OR REPLACE FUNCTION pgplex._editdist(a text, b text, ci int, cd int, cs int) RETURNS bigint
LANGUAGE plpgsql IMMUTABLE STRICT PARALLEL SAFE AS $$
DECLARE ca text[] := string_to_array(a, NULL); cb text[] := string_to_array(b, NULL);
        la int := coalesce(cardinality(ca), 0); lb int := coalesce(cardinality(cb), 0);
        prev int[]; cur int[]; i int; j int;
BEGIN
  prev := ARRAY(SELECT g * ci FROM generate_series(0, lb) g);
  FOR i IN 1 .. la LOOP
    cur := ARRAY[i * cd];
    FOR j IN 1 .. lb LOOP
      cur := cur || least(prev[j + 1] + cd, cur[j] + ci, prev[j] + CASE WHEN ca[i] = cb[j] THEN 0 ELSE cs END);
    END LOOP;
    prev := cur;
  END LOOP;
  RETURN prev[lb + 1];
END $$;
CREATE OR REPLACE FUNCTION pgplex.sqlite_levenshtein(text, text) RETURNS bigint
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT pgplex._editdist($1 COLLATE "C", $2, 1, 1, 1) $$;
-- spellfix1 editdist3 without a cost table: insert 100, delete 100, substitute 150
CREATE OR REPLACE FUNCTION pgplex.sqlite_editdist3(text, text) RETURNS bigint
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS $$ SELECT pgplex._editdist($1 COLLATE "C", $2, 100, 100, 150) $$;

-- FTS token stream: accents stripped (NFD minus combining marks), ICU lower case, runs of
-- Unicode letters/digits
CREATE OR REPLACE FUNCTION pgplex._fts_norm(t text) RETURNS text
LANGUAGE sql IMMUTABLE STRICT PARALLEL SAFE AS
$$ SELECT regexp_replace(lower(regexp_replace(normalize(t, NFD) COLLATE "C", '[\u0300-\u036f]', '', 'g') COLLATE pgplex.icu_root),
                         '[^[:alnum:]]+', ' ', 'g') $$;

-- FTS4 query (enhanced syntax: AND, OR, NOT, parentheses, "phrase", prefix*) -> tsquery
CREATE OR REPLACE FUNCTION pgplex._fts_query(q text) RETURNS tsquery
LANGUAGE plpgsql IMMUTABLE STRICT PARALLEL SAFE AS $$
DECLARE tok text; res text := ''; need_op boolean := false; pend text; depth int := 0;
        toks text[]; body text; pre boolean; term text;
BEGIN
  FOR tok IN SELECT m[1] FROM regexp_matches(q, '("[^"]*"?|[()]|[^\s()"]+)', 'g') AS m LOOP
    -- shortcut: NEAR and NEAR/n act as AND (ignore the distance); exact needs token positions
    IF tok IN ('OR', 'AND', 'NOT') OR tok ~ '^NEAR(/\d+)?$' THEN
      IF need_op THEN pend := CASE tok WHEN 'OR' THEN ' | ' WHEN 'NOT' THEN ' & !' ELSE ' & ' END; END IF;
      CONTINUE;
    END IF;
    IF tok = ')' THEN
      IF depth > 0 AND need_op THEN res := res || ')'; depth := depth - 1; END IF;
      CONTINUE;
    END IF;
    IF tok = '(' THEN
      res := res || CASE WHEN need_op THEN coalesce(pend, ' & ') ELSE '' END || '(';
      depth := depth + 1; need_op := false; pend := NULL;
      CONTINUE;
    END IF;
    IF left(tok, 1) = '"' THEN
      body := trim(both '"' FROM tok);
    ELSE
      CONTINUE WHEN right(tok, 1) = ':';
      body := regexp_replace(tok, '^[^:]*:', '');
    END IF;
    pre := right(body, 1) = '*';
    toks := regexp_split_to_array(btrim(pgplex._fts_norm(body)), ' ');
    CONTINUE WHEN toks = '{""}' OR cardinality(toks) = 0;
    SELECT string_agg('''' || x || '''' || CASE WHEN pre AND i = cardinality(toks) THEN ':*' ELSE '' END, ' <-> ' ORDER BY i)
      INTO term FROM unnest(toks) WITH ORDINALITY u(x, i);
    res := res || CASE WHEN need_op THEN coalesce(pend, ' & ') ELSE '' END || '(' || term || ')';
    need_op := true; pend := NULL;
  END LOOP;
  IF res = '' THEN RETURN NULL; END IF;
  res := res || repeat(')', depth);
  -- a trailing "(" leaves an empty group
  res := replace(res, '()', '');
  RETURN res::tsquery;
END $$;

CREATE OR REPLACE FUNCTION pgplex.sqlite_fts_match(doc text, query text) RETURNS boolean
LANGUAGE sql IMMUTABLE PARALLEL SAFE AS
$$ SELECT coalesce(to_tsvector('pg_catalog.simple'::regconfig, pgplex._fts_norm($1)) @@ pgplex._fts_query($2 COLLATE "C"), false) $$;

INSERT INTO pgplex.meta (key, value) VALUES ('runtime_version', '1')
  ON CONFLICT (key) DO UPDATE SET value = EXCLUDED.value;
