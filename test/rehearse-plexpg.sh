#!/usr/bin/env bash
# Rehearses the plex-postgresql -> pgplex migration on a dump of a production database, without
# ever running Plex Media Server on that data: the dump carries the real library, and a running
# server would talk to plex.tv about it.
#
#   test/rehearse-plexpg.sh DUMP [--keep]     DUMP: pg_dump -Fc of plex-postgresql's schema "plex"
#   test/rehearse-plexpg.sh --clean           remove what a kept (or failed) run left behind
#
# Safety:
#   - Every container that sees the data is on an internal Docker network (no internet) or on
#     none at all. The script checks that the network is internal before it starts.
#   - Plex Media Server never runs on the data. pgplex-migrate starts this image's Plex once on an
#     empty temporary directory to get Plex's own schema (no data, a throwaway identity, offline).
#   - Reads through pgplex run with default_transaction_read_only=on and a read-only shadow file.
#   - Data stays under test/data/rehearsal (gitignored) and in the compose volume. Both are removed
#     after a successful run unless --keep; after a failure they are kept for analysis.
#   - Output is counts and check results; pgplex logs no bound values (PGPLEX_LOG_BINDS is off).
#     Error excerpts are shown with quoted values and key values masked; the logs stay local.
#   - The compose project name is fixed with -p, and PGPLEX_PG_*/PLEX_PG_* settings of the calling
#     shell are dropped, so nothing here can point at another stack or a production server.
#
# Checks: migration's own row counts; every copied column compared value by value between the
# plex-postgresql schema and pgplex's (EXCEPT ALL, both directions); full-text tables complete;
# integrity_check through pgplex; Plex's recorded SELECT statements replayed on the data;
# aggregates through pgplex equal to plex-postgresql's; export back to SQLite verified by
# pgplex-migrate's hashes, Plex SQLite's integrity_check and DBRepair (local runs only).
# SPDX-License-Identifier: LGPL-3.0-only
set -euo pipefail
export MSYS_NO_PATHCONV=1 MSYS2_ARG_CONV_EXCL='*'
# settings of the calling shell must not redirect any step (run_migrate passes these through)
unset $(compgen -v | grep -E '^(PGPLEX_PG|PLEX_PG)_' || true) COMPOSE_PROJECT_NAME COMPOSE_FILE
CALLER=$PWD
cd "$(dirname "$0")"
ROOT=$(cd .. && pwd)
. ../third_party/versions.env
IMG="$PLEX_IMAGE@$PLEX_IMAGE_DIGEST"
W=data/rehearsal
CFG=$W/config
DBDIR="Library/Application Support/Plex Media Server/Plug-in Support/Databases"
PLEX_SQLITE="/usr/lib/plexmediaserver/Plex SQLite"
NET=pgplex-rehearsal_isolated
PROJECT=pgplex-rehearsal
VOLUME=${PROJECT}_pgdata
DC=(docker compose -p "$PROJECT" -f compose.rehearsal.yml)
DBREPAIR_VERSION=26.11.01
DBREPAIR_SHA256=ab560e4c51a35914a640c98677c1a3c2bc825c9b7c1e2c76bf6462f455344354
fails=0
keep=0

log() { printf '\n=== %s\n' "$*"; }
ok() { printf '  ok   %s\n' "$*"; }
bad() { printf '  FAIL %s\n' "$*"; fails=$((fails + 1)); }
check() { local what=$1; shift; if "$@"; then ok "$what"; else bad "$what"; fi; }
psql_() { "${DC[@]}" exec -T postgres psql -U plex -d plex -v ON_ERROR_STOP=1 -tAq "$@" | tr -d '\r'; }
# error text can quote a value (invalid input "...", Key (x)=(...)): show it masked, without DETAIL/CONTEXT
redact() {
    { grep -vE '^[[:space:]]*(DETAIL|CONTEXT|HINT|LINE [0-9]+|\^|Command was)' || true; } | sed -E \
        -e 's/"[^"]*"/"…"/g' -e "s/'[^']*'/'…'/g" -e 's/=\([^)]*\)/=(…)/g' | cut -c1-240
}
# removes everything that holds production data; fails if any of it is still there
clean() {
    docker ps -aq --filter "label=$PROJECT" | xargs -r docker rm -f >/dev/null 2>&1 || true
    "${DC[@]}" down -v --remove-orphans >/dev/null 2>&1 || true
    docker volume rm "$VOLUME" >/dev/null 2>&1 || true
    rm -rf "$W" 2>/dev/null || true
    local left=
    docker volume inspect "$VOLUME" >/dev/null 2>&1 && left="docker volume $VOLUME"
    [ -e "$W" ] && left="${left:+$left and }$PWD/$W"
    [ -z "$left" ] || { echo "NOT removed (holds production data): $left" >&2; return 1; }
}
secs() { echo $(( $(date +%s) - $1 )); }

case ${1:-} in
--clean) clean && echo "removed $W and the volume $VOLUME"; exit ;;
""|-h|--help) sed -n '2,9p' "$0" >&2; exit 2 ;;
esac
case $1 in /*|[A-Za-z]:[/\\]*) DUMP=$1 ;; *) DUMP=$CALLER/$1 ;; esac
[ -f "$DUMP" ] || { echo "no such dump: $1" >&2; exit 2; }
DUMP=$(cd "$(dirname "$DUMP")" && pwd -P)/$(basename "$DUMP")
case $DUMP in
"$PWD/$W"/*) echo "the dump must not live under $W (each run deletes that directory)" >&2; exit 2 ;;
"$PWD/data"/*) ;;   # gitignored
"$ROOT"/*) echo "the dump is inside the repository but not under test/data (gitignored): move it there or outside" >&2; exit 2 ;;
esac
[ "${2:-}" = --keep ] && keep=1
[ -f ../dist/libsqlite3.so ] && [ -f ../dist/pgplex-migrate ] || { echo "run ./build.sh first" >&2; exit 2; }

finish() {
    local rc=$?
    if [ "$rc" = 0 ] && [ "$fails" = 0 ] && [ "$keep" = 0 ]; then
        clean && echo "rehearsal data removed (volume $VOLUME and $W)"
        echo "the dump itself is still at $DUMP"
    else
        echo "kept $W and the volume of compose project pgplex-rehearsal: they hold production data." >&2
        echo "remove them with: test/rehearse-plexpg.sh --clean" >&2
    fi
}
trap finish EXIT

# shell -> container: run "Plex SQLite" (with or without pgplex) on the rehearsal files
plex_sqlite() { # NETWORK LIB(0|1) FILE [ENV...] < script
    local net=$1 lib=$2 file=$3
    shift 3
    local args=(--rm -i --label "$PROJECT" --network "$net" --entrypoint "" -v "$PWD/$W:/w")
    [ "$lib" = 1 ] && args+=(-v "$ROOT/dist/libsqlite3.so:/usr/lib/plexmediaserver/lib/libsqlite3.so:ro"
        -e PLEX_PG_HOST=postgres -e PLEX_PG_PASSWORD=plex-rehearsal -e PGPLEX_LOG_LEVEL=warn
        -e PGPLEX_LOG_FILE=/w/logs/pgplex.log
        -e "PGOPTIONS=-c default_transaction_read_only=on -c statement_timeout=300000")
    for e in "$@"; do args+=(-e "$e"); done
    docker run "${args[@]}" "$IMG" "$PLEX_SQLITE" -readonly "$file"
}

# ---------------------------------------------------------------------------------------------
log "isolated environment"
clean
mkdir -p "$CFG/$DBDIR" "$W/logs"
"${DC[@]}" up -d --wait postgres >/dev/null
check "network $NET has no internet access (internal)" test "$(docker network inspect -f '{{.Internal}}' "$NET")" = true
[ "$fails" = 0 ] || exit 1

log "restore plex-postgresql dump ($(du -h "$DUMP" | cut -f1))"
t0=$(date +%s)
psql_ -c "CREATE SCHEMA plex; CREATE EXTENSION pg_trgm WITH SCHEMA plex" >/dev/null
"${DC[@]}" exec -T postgres pg_restore -U plex -d plex --no-owner --no-acl < "$DUMP" > "$W/logs/restore.log" 2>&1 || true
# the schema and pg_trgm were created above; any other error means a table is missing or incomplete
rerr=$(grep -E '^pg_restore: error' "$W/logs/restore.log" | grep -vE 'schema "plex" already exists|extension "pg_trgm" already exists' || true)
check "dump restored without errors" test -z "$rerr"
[ -z "$rerr" ] || { printf '%s\n' "$rerr" | redact | head -10 | sed 's/^/    /'; exit 1; }
ntab=$(psql_ -c "select count(*) from information_schema.tables where table_schema = 'plex'")
check "dump restored: $ntab tables in schema plex ($(secs "$t0") s)" test "$ntab" -gt 50
psql_ -c "select 'rows in plex-postgresql: ' || sum(n_live_tup) from pg_stat_user_tables where schemaname = 'plex'"
# plex-postgresql's SQLite files are replaced by the migration; empty stand-ins are enough here
: > "$CFG/$DBDIR/com.plexapp.plugins.library.db"
: > "$CFG/$DBDIR/com.plexapp.plugins.library.blobs.db"

log "migrate plex-postgresql -> pgplex"
t0=$(date +%s)
if PLEX_PG_HOST=postgres PLEX_PG_PASSWORD=plex-rehearsal \
    "$ROOT/scripts/migrate-plexpg-to-pgplex.sh" --config "$PWD/$CFG" --network "$NET" > "$W/logs/migrate.log" 2>&1; then
    ok "pgplex-migrate plexpg-to-pgplex ($(secs "$t0") s)"
else
    bad "pgplex-migrate plexpg-to-pgplex"
    grep -v '^NOTICE' "$W/logs/migrate.log" | redact | tail -8 | sed 's/^/    /'
    exit 1
fi
grep -E 'copied|verified|skipped|MISMATCH|not in' "$W/logs/migrate.log" | sed 's/^/  /'

log "values: plex-postgresql vs pgplex, column by column"
cat > "$W/compare.sql" <<'SQL'
-- rows only in one side, per table, over the columns both have (source cast like pgplex-migrate)
CREATE FUNCTION pg_temp.cmp(src text, dst text, only_tables text[], skip_tables text[])
RETURNS TABLE(tbl text, ncols int, only_src bigint, only_dst bigint) LANGUAGE plpgsql AS $$
DECLARE t text; dcols text; scols text;
BEGIN
  FOR t IN SELECT x.table_name FROM information_schema.tables x
           WHERE x.table_schema = dst AND x.table_type = 'BASE TABLE'
             AND x.table_name NOT LIKE 'fts4%' AND x.table_name <> 'pgplex_schema_objects'
             AND (only_tables IS NULL OR x.table_name = ANY (only_tables))
             AND NOT (x.table_name = ANY (skip_tables))
             AND EXISTS (SELECT 1 FROM information_schema.tables y WHERE y.table_schema = src AND y.table_name = x.table_name)
           ORDER BY 1
  LOOP
    SELECT count(*),
           string_agg(CASE WHEN d.data_type = 'text' THEN format('%I::text COLLATE "C"', d.column_name)
                           ELSE format('%I', d.column_name) END, ', ' ORDER BY d.ordinal_position),
           string_agg(CASE WHEN s.data_type = 'boolean' AND d.data_type = 'bigint' THEN format('(%I)::int::bigint', d.column_name)
                           WHEN s.data_type = 'boolean' THEN format('(%I)::int::text COLLATE "C"', d.column_name)
                           WHEN d.data_type = 'text' THEN format('(%I)::text COLLATE "C"', d.column_name)
                           ELSE format('(%I)::%s', d.column_name, d.data_type) END, ', ' ORDER BY d.ordinal_position)
      INTO ncols, dcols, scols
      FROM information_schema.columns d
      JOIN information_schema.columns s ON s.table_schema = src AND s.table_name = d.table_name AND s.column_name = d.column_name
     WHERE d.table_schema = dst AND d.table_name = t;
    tbl := t;
    IF ncols = 0 THEN only_src := -1; only_dst := -1; RETURN NEXT; CONTINUE; END IF;
    EXECUTE format('SELECT count(*) FROM (SELECT %s FROM %I.%I EXCEPT ALL SELECT %s FROM %I.%I) z', scols, src, t, dcols, dst, t) INTO only_src;
    EXECUTE format('SELECT count(*) FROM (SELECT %s FROM %I.%I EXCEPT ALL SELECT %s FROM %I.%I) z', dcols, dst, t, scols, src, t) INTO only_dst;
    RETURN NEXT;
  END LOOP;
END $$;
CREATE TEMP TABLE r AS
  SELECT 'library' AS db, * FROM pg_temp.cmp('plex_plexpg', 'plex', NULL, ARRAY['blobs'])
  UNION ALL SELECT 'blobs', * FROM pg_temp.cmp('plex_plexpg', 'plex_blobs', ARRAY['blobs'], ARRAY[]::text[]);
SELECT format('%s tables compared, %s columns', count(*), sum(ncols)) FROM r;
SELECT format('DIFF %s.%s: %s rows only in plex-postgresql, %s only in pgplex', db, tbl, only_src, only_dst)
  FROM r WHERE only_src <> 0 OR only_dst <> 0 ORDER BY 1;
-- both sides are cast the same way above, so a lossy cast would compare equal: list every
-- column whose source type does not map without loss onto pgplex's type
SELECT format('CAST %s.%s: %s -> %s', d.table_name, d.column_name, s.data_type, d.data_type)
  FROM information_schema.columns d
  JOIN information_schema.columns s ON s.table_schema = 'plex_plexpg' AND s.table_name = d.table_name AND s.column_name = d.column_name
 WHERE d.table_schema IN ('plex', 'plex_blobs') AND d.table_name NOT LIKE 'fts4%'
   AND NOT ((d.data_type = 'bigint' AND s.data_type IN ('bigint', 'integer', 'smallint', 'boolean'))
         OR (d.data_type = 'double precision' AND s.data_type IN ('double precision', 'real'))
         OR (d.data_type = 'text' AND s.data_type IN ('text', 'character varying', 'character'))
         OR (d.data_type = 'bytea' AND s.data_type = 'bytea'))
 GROUP BY 1 ORDER BY 1;
SQL
t0=$(date +%s)
if out=$(psql_ < "$W/compare.sql" 2>"$W/logs/compare.err"); then
    printf '%s\n' "$out" | sed 's/^/  /'
    check "every compared table holds the same values ($(secs "$t0") s)" test -z "$(printf '%s\n' "$out" | grep '^DIFF')"
    check "every source column type maps onto pgplex's without loss" test -z "$(printf '%s\n' "$out" | grep '^CAST')"
else
    bad "value comparison did not run"
    redact < "$W/logs/compare.err" | head -5 | sed 's/^/    /'
fi
# plex-postgresql's own bookkeeping, and the rtree's index tables (rebuilt from `locations`)
DERIVED="'maintenance_control','sqlite_column_types','locations_node','locations_parent','locations_rowid'"
LEFT="from information_schema.tables where table_schema = 'plex_plexpg' and table_type = 'BASE TABLE'
      and table_name not in (select table_name from information_schema.tables where table_schema = 'plex')"
psql_ -c "select '  not needed: ' || string_agg(table_name, ', ' order by table_name) $LEFT and table_name in ($DERIVED)"
nsrc=$(psql_ -c "select count(*) $LEFT and table_name not in ($DERIVED) and table_name not like 'plex_pg%'")
check "no plex-postgresql table with data left behind" test "$nsrc" = 0
[ "$nsrc" = 0 ] || psql_ -c "select '  not migrated: ' || table_name $LEFT and table_name not in ($DERIVED)" || true
# full-text content against plex-postgresql's rows, with the tag types taken from Plex's own trigger
both() { # SQL_A SQL_B: rows in either one and not the other
    psql_ -c "select (select count(*) from ($1 except all $2) x) + (select count(*) from ($2 except all $1) y)"
}
C='::text collate "C"'
n=$(both "select docid, title$C, title_sort$C, original_title$C from plex.fts4_metadata_titles_icu" \
          "select id, title$C, title_sort$C, original_title$C from plex_plexpg.metadata_items")
check "full-text index of titles matches plex-postgresql's metadata_items" test "$n" = 0
trig=$(echo "SELECT sql FROM sqlite_master WHERE type = 'trigger' AND sql LIKE '%insert%fts4_tag_titles_icu%';" |
    plex_sqlite none 0 "/w/config/$DBDIR/com.plexapp.plugins.library.db" 2>&1 | tr -d '\r' | tr '\n' ' ')
types=$(printf '%s' "$trig" | grep -oiE 'tag_type[[:space:]]+in[[:space:]]*\([0-9, ]+\)' | head -1 | grep -oE '\([0-9, ]+\)' || true)
check "tag types of the full-text trigger found in Plex's schema ${types:-none}" test -n "$types"
if [ -n "$types" ]; then
    n=$(both "select docid, tag$C from plex.fts4_tag_titles_icu" \
              "select id, tag$C from plex_plexpg.tags where tag_type in $types")
    check "full-text index of tags matches plex-postgresql's tags" test "$n" = 0
fi

log "through pgplex (read-only, offline): integrity and Plex's own queries"
for f in library blobs; do
    file=/w/config/$DBDIR/com.plexapp.plugins.$([ $f = library ] && echo library.db || echo library.blobs.db)
    res=$(echo "PRAGMA integrity_check;" | plex_sqlite "$NET" 1 "$file" 2>&1 | tr -d '\r') || true
    check "$f: integrity_check through pgplex" test "$res" = ok
    [ "$res" = ok ] || printf '%s\n' "$res" | redact | head -10 | sed 's/^/    /' || true
done
python -I - corpus/plex-1.43.5.11079.jsonl "$W" <<'PY'   # relative: native Windows python
import json, sys
out = {"library": [], "blobs": []}
for line in open(sys.argv[1], encoding="utf-8"):
    d = json.loads(line)
    s = d["sql"].strip().rstrip(";")
    # connection setup (tokenizer and collation registration) is not a query on the data
    if "fts3_tokenizer" in s or "icu_load_collation" in s:
        continue
    if d["db"] in out and s.lower().startswith(("select", "with")):
        out[d["db"]].append(s)
for db, stmts in out.items():
    with open(f"{sys.argv[2]}/replay-{db}.sql", "w", encoding="utf-8", newline="\n") as f:
        f.write(".output /dev/null\n")
        for s in stmts:
            f.write(s + ";\n")
        f.write(".output stdout\nselect 'replay-complete';\n")   # proves the shell got to the end
    print(f"  {db}: {len(stmts)} recorded SELECT statements")
PY
for f in library blobs; do
    file=/w/config/$DBDIR/com.plexapp.plugins.$([ $f = library ] && echo library.db || echo library.blobs.db)
    n=$(($(grep -c ';$' "$W/replay-$f.sql") - 1))
    t0=$(date +%s)
    plex_sqlite "$NET" 1 "$file" < "$W/replay-$f.sql" > "$W/logs/replay-$f.out" 2>&1 || true
    errs=$(grep -ciE '^(parse|runtime) error|^error' "$W/logs/replay-$f.out" || true)
    check "$f: replay of $n recorded statements ran to the end ($(secs "$t0") s)" grep -q '^replay-complete' "$W/logs/replay-$f.out"
    check "$f: no statement failed on the data" test "$errs" = 0
    [ "$errs" = 0 ] || grep -iE '^(parse|runtime) error|^error' "$W/logs/replay-$f.out" | sed 's/^.*error[^:]*: //I' |
        redact | sort | uniq -c | sort -rn | head -10 || true
done

# the same aggregates read by Plex (through pgplex) and straight from plex-postgresql
AGG=(
  "select count(*) from metadata_items"
  "select count(*) from metadata_items where metadata_type = 4"
  "select count(*) from media_parts"
  "select count(*) from library_sections"
  "select count(*) from metadata_item_settings where view_count > 0"
  "select coalesce(sum(view_count), 0) from metadata_item_settings"
  "select count(*) from metadata_item_views"
  "select count(*) from tags"
  "select count(distinct account_id) from metadata_item_settings"
)
sq=""; for i in "${!AGG[@]}"; do sq+="select 'AGG$i=' || (${AGG[$i]});"$'\n'; done
via=$(printf '%s' "$sq" | plex_sqlite "$NET" 1 "/w/config/$DBDIR/com.plexapp.plugins.library.db" 2>&1 | tr -d '\r') || true
for i in "${!AGG[@]}"; do
    q=${AGG[$i]}
    v=$(printf '%s\n' "$via" | sed -n "s/^AGG$i=//p" | head -1)
    s=$(psql_ -c "set search_path = plex_plexpg; $q")
    check "same answer through pgplex: $q (${v:-no answer})" test -n "$v" -a "$v" = "$s"
done

log "export pgplex -> SQLite (copy of the files; PostgreSQL untouched)"
mkdir -p "$W/export"
cp -r "$CFG" "$W/export/config"
t0=$(date +%s)
if PLEX_PG_HOST=postgres PLEX_PG_PASSWORD=plex-rehearsal \
    "$ROOT/scripts/migrate-pgplex-to-sqlite.sh" --config "$PWD/$W/export/config" --network "$NET" > "$W/logs/export.log" 2>&1; then
    ok "pgplex-migrate pgplex-to-sqlite, hashes verified ($(secs "$t0") s)"
else
    bad "pgplex-migrate pgplex-to-sqlite"
    grep -v '^NOTICE' "$W/logs/export.log" | redact | tail -8 | sed 's/^/    /'
fi
for f in library blobs; do
    file=/w/export/config/$DBDIR/com.plexapp.plugins.$([ $f = library ] && echo library.db || echo library.blobs.db)
    res=$(echo "PRAGMA integrity_check;" | plex_sqlite none 0 "$file" 2>&1 | tr -d '\r') || true
    check "exported $f: Plex SQLite integrity_check" test "$res" = ok
done
if [ -n "${CI:-}" ]; then
    printf '  skip DBRepair (CI)\n'
else
    dir=.cache/dbrepair-$DBREPAIR_VERSION
    if [ ! -f "$dir/DBRepair" ]; then
        mkdir -p "$dir"
        curl -fsSL "https://github.com/ChuckPa/DBRepair/releases/download/v$DBREPAIR_VERSION/DBRepair-$DBREPAIR_VERSION-Linux-x86_64.zip" > "$dir/DBRepair.zip"
        echo "$DBREPAIR_SHA256  $dir/DBRepair.zip" | sha256sum -c --quiet -
        (cd "$dir" && unzip -oq DBRepair.zip DBRepair && rm DBRepair.zip)
    fi
    out=$(docker run --rm --label "$PROJECT" --network none --entrypoint "" -v "$PWD/$W/export/config/$DBDIR:/db" -v "$PWD/$dir:/dbrepair:ro" "$IMG" \
        sh -c 'cd /tmp && /dbrepair/DBRepair --databases /db --notrunning check exit' 2>&1) || true
    check "DBRepair: exported main DB is OK" grep -q 'Main  DB is OK' <<<"$out"
    check "DBRepair: exported blobs DB is OK" grep -q 'Blobs DB is OK' <<<"$out"
fi

log "$fails failure(s)"
[ "$fails" = 0 ]
