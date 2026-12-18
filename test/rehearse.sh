#!/usr/bin/env bash
# Rehearses a migration to pgplex on a copy of production data, without ever running Plex Media
# Server on that data: it carries the real library, and a running server would talk to plex.tv.
#
#   test/rehearse.sh plexpg DUMP [--keep]  plex-postgresql -> pgplex. DUMP: pg_dump -Fc, or plain SQL
#                                          from pg_dump/pg_dumpall (optionally .gz); of a cluster
#                                          dump only database "plex" is restored, roles never are
#   test/rehearse.sh sqlite DIR [--keep]   SQLite -> pgplex. DIR: library.db and blobs.db of a
#                                          stopped stock Plex, with their -wal files if any
#   test/rehearse.sh --clean               remove what a kept (or failed) run left behind
#
# Safety:
#   - Every container that sees the data is on an internal Docker network (no internet) or on
#     none at all. The script checks that the network is internal before it starts.
#   - Plex Media Server never runs on the data. For plexpg, pgplex-migrate starts this image's Plex
#     once on an empty temporary directory to get Plex's own schema (no data, offline).
#   - The input is only read: SQLite files are copied before anything opens them.
#   - Reads through pgplex run with default_transaction_read_only=on and a read-only shadow file.
#   - Data stays under test/data/rehearsal (gitignored) and in the compose volume. Both are removed
#     after a successful run unless --keep; after a failure they are kept for analysis.
#   - Output is counts and check results; pgplex logs no bound values (PGPLEX_LOG_BINDS is off).
#     Error excerpts are shown with quoted values and key values masked; the logs stay local.
#   - The compose project name is fixed with -p, and PGPLEX_PG_*/PLEX_PG_* settings of the calling
#     shell are dropped, so nothing here can point at another stack or a production server.
#
# Checks: the migration's own verification (row counts for plexpg, content hashes for sqlite);
# plexpg: every copied column compared value by value with plex-postgresql's schema, full-text
# content; integrity_check through pgplex; Plex's recorded SELECT statements replayed on the data
# (sqlite: none may fail that runs on the original); aggregates through pgplex equal to the source;
# export back to SQLite verified by hashes, Plex SQLite's integrity_check and DBRepair (local only).
# SPDX-License-Identifier: LGPL-3.0-only
set -euo pipefail
export MSYS_NO_PATHCONV=1 MSYS2_ARG_CONV_EXCL='*'
# settings of the calling shell must not redirect any step (run_migrate passes these through)
unset $(compgen -v | grep -E '^(PGPLEX_PG|PLEX_PG)_' || true) COMPOSE_PROJECT_NAME COMPOSE_FILE
CALLER=$PWD
SELF=$(cd "$(dirname "$0")" && pwd)/$(basename "$0")
cd "$(dirname "$0")"
ROOT=$(cd .. && pwd)
. ../third_party/versions.env
IMG="$PLEX_IMAGE@$PLEX_IMAGE_DIGEST"
W=data/rehearsal
CFG=$W/config
DBDIR="Library/Application Support/Plex Media Server/Plug-in Support/Databases"
LIBF=com.plexapp.plugins.library.db
BLOBF=com.plexapp.plugins.library.blobs.db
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
die() { echo "$*" >&2; exit 2; }
psql_() { "${DC[@]}" exec -T postgres psql -U plex -d plex -v ON_ERROR_STOP=1 -tAq "$@" | tr -d '\r'; }
# error text can quote a value (invalid input "...", Key (x)=(...)): show it masked, without DETAIL/CONTEXT
redact() {
    { grep -vE '^[[:space:]]*(DETAIL|CONTEXT|HINT|LINE [0-9]+|\^|Command was)' || true; } | sed -E \
        -e 's/"[^"]*"/"…"/g' -e "s/'[^']*'/'…'/g" -e 's/=\([^)]*\)/=(…)/g' | cut -c1-240
}
# removes everything that holds production data; fails if any of it is still there
clean() {
    # labelled ones (Plex SQLite runs) and anything else on the network (pgplex-migrate runs)
    { docker ps -aq --filter "label=$PROJECT"; docker ps -aq --filter "network=$NET"; } | sort -u | xargs -r docker rm -f >/dev/null 2>&1 || true
    "${DC[@]}" down -v --remove-orphans >/dev/null 2>&1 || true
    docker volume rm "$VOLUME" >/dev/null 2>&1 || true
    rm -rf "$W" 2>/dev/null || true
    local left=
    docker volume inspect "$VOLUME" >/dev/null 2>&1 && left="docker volume $VOLUME"
    docker network inspect "$NET" >/dev/null 2>&1 && left="${left:+$left and }docker network $NET"
    [ -e "$W" ] && left="${left:+$left and }$PWD/$W"
    [ -z "$left" ] || { echo "NOT removed (holds production data): $left" >&2; return 1; }
}
secs() { echo $(( $(date +%s) - $1 )); }

case ${1:-} in
--clean) clean && echo "removed $W and the volume $VOLUME"; exit ;;
plexpg|sqlite) MODE=$1 ;;
*) sed -n '2,11p' "$SELF" >&2; exit 2 ;;
esac
[ -n "${2:-}" ] || die "missing input: see test/rehearse.sh --help"
case $2 in /*|[A-Za-z]:[/\\]*) IN=$2 ;; *) IN=$CALLER/$2 ;; esac
[ -e "$IN" ] || die "no such input: $2"
IN=$(cd "$(dirname "$IN")" && pwd -P)/$(basename "$IN")
case $IN in
"$PWD/$W"|"$PWD/$W"/*) die "the input must not live under $W (each run deletes that directory)" ;;
"$ROOT"/*) (cd "$ROOT" && git check-ignore -q "${IN#"$ROOT"/}") || die "the input is inside the repository but not gitignored: move it" ;;
esac
if [ "$MODE" = plexpg ]; then
    [ -f "$IN" ] || die "plexpg needs a dump file"
else
    [ -f "$IN/$LIBF" ] && [ -f "$IN/$BLOBF" ] || die "sqlite needs a directory with $LIBF and $BLOBF"
fi
[ "${3:-}" = --keep ] && keep=1
[ -f ../dist/libsqlite3.so ] && [ -f ../dist/pgplex-migrate ] || die "run ./build.sh first"

finish() {
    local rc=$?
    if [ "$rc" = 0 ] && [ "$fails" = 0 ] && [ "$keep" = 0 ]; then
        clean || exit 1
        echo "rehearsal data removed (volume $VOLUME and $W)"
        echo "the input itself is still at $IN"
    else
        echo "kept $W and the volume of compose project $PROJECT: they hold production data." >&2
        echo "remove them with: test/rehearse.sh --clean" >&2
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
        -e "PGOPTIONS=-c default_transaction_read_only=on -c statement_timeout=1800000")
    for e in "$@"; do args+=(-e "$e"); done
    docker run "${args[@]}" "$IMG" "$PLEX_SQLITE" -readonly "$file"
}
migrate() { # SCRIPT CONFIG LOG
    PLEX_PG_HOST=postgres PLEX_PG_PASSWORD=plex-rehearsal "$ROOT/scripts/$1" --config "$PWD/$2" --network "$NET" > "$3" 2>&1
}

# ---------------------------------------------------------------------------------------------
log "isolated environment"
clean
mkdir -p "$CFG/$DBDIR" "$W/logs"
"${DC[@]}" up -d --wait postgres >/dev/null
check "network $NET has no internet access (internal)" test "$(docker network inspect -f '{{.Internal}}' "$NET")" = true
[ "$fails" = 0 ] || exit 1

if [ "$MODE" = plexpg ]; then
    log "restore plex-postgresql dump ($(du -h "$IN" | cut -f1))"
    t0=$(date +%s)
    magic=$(head -c 5 "$IN" | od -An -tx1 | tr -d ' \n')
    case $magic in 1f8b*) reader=(gzip -dc) ;; *) reader=(cat) ;; esac
    hdr=$("${reader[@]}" "$IN" 2>/dev/null | head -c 4096 || true)   # SIGPIPE: status means nothing here
    if [ "${hdr:0:5}" = PGDMP ]; then   # custom format (pg_dump -Fc), maybe compressed again
        psql_ -c "CREATE SCHEMA plex; CREATE EXTENSION pg_trgm WITH SCHEMA plex" >/dev/null
        { "${reader[@]}" "$IN" | "${DC[@]}" exec -T postgres pg_restore -U plex -d plex --no-owner --no-acl; } > "$W/logs/restore.log" 2>&1 || true
        # the schema and pg_trgm were created above; any other error means a table is missing or incomplete
        rerr=$({ grep -E '^pg_restore: error' "$W/logs/restore.log" || true; } | grep -vE 'schema "plex" already exists|extension "pg_trgm" already exists' || true)
    elif printf '%s' "$hdr" | head -c 512 | LC_ALL=C grep -qa '^--'; then   # plain SQL
        # Of a cluster dump (pg_dumpall) only database "plex" is restored: its section starts at
        # "\connect plex" and ends at the next database's header or \connect. Outside COPY data,
        # role, database, ownership and privilege statements are dropped, like pg_restore
        # --no-owner --no-acl: roles carry password hashes, and only role plex exists here.
        cluster=0
        grep -q 'PostgreSQL database cluster dump' <<<"$hdr" && cluster=1
        section=(awk -v cluster=$cluster '
            BEGIN { ins = !cluster; seen = !cluster }
            { sub(/\r$/, "") }
            copy { print; if ($0 == "\\.") copy = 0; next }
            /^-- Database ".*" dump$/ { if (cluster) ins = 0 }
            /^\\connect / { if (cluster) { ins = ($2 == "plex"); seen += ins }; next }
            !ins { next }
            /^(CREATE|ALTER) ROLE |^(CREATE|ALTER) DATABASE |^COMMENT ON DATABASE |^(GRANT|REVOKE) |^ALTER DEFAULT PRIVILEGES |^ALTER .* OWNER TO / { next }
            /^COPY .* FROM stdin;$/ { copy = 1 }
            { print }
            END { if (!seen) { print "no database plex in this cluster dump" > "/dev/stderr"; exit 1 } }')
        if { "${reader[@]}" "$IN" | "${section[@]}" | "${DC[@]}" exec -T postgres psql -U plex -d plex -v ON_ERROR_STOP=1 -q; } \
            > "$W/logs/restore.log" 2>&1; then rerr=
        else rerr=$({ grep -E 'ERROR|FATAL|error|no database' "$W/logs/restore.log" || true; } | head -5); rerr=${rerr:-restore failed}; fi
    else
        die "unknown dump format (expected pg_dump -Fc, or plain SQL from pg_dump/pg_dumpall, optionally gzipped)"
    fi
    check "dump restored without errors" test -z "$rerr"
    [ -z "$rerr" ] || { printf '%s\n' "$rerr" | redact | head -10 | sed 's/^/    /'; exit 1; }
    psql_ -c "ANALYZE" >/dev/null
    ntab=$(psql_ -c "select count(*) from information_schema.tables where table_schema = 'plex'")
    check "dump restored: $ntab tables in schema plex ($(secs "$t0") s)" test "$ntab" -gt 50
    [ "$fails" = 0 ] || exit 1
    psql_ -c "select 'rows in plex-postgresql: ' || sum(n_live_tup) from pg_stat_user_tables where schemaname = 'plex'"
    # plex-postgresql's SQLite files are replaced by the migration; empty stand-ins are enough here
    : > "$CFG/$DBDIR/$LIBF"
    : > "$CFG/$DBDIR/$BLOBF"

    log "migrate plex-postgresql -> pgplex"
    t0=$(date +%s)
    if migrate migrate-plexpg-to-pgplex.sh "$CFG" "$W/logs/migrate.log"; then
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
        plex_sqlite none 0 "/w/config/$DBDIR/$LIBF" 2>&1 | tr -d '\r' | tr '\n' ' ')
    types=$(printf '%s' "$trig" | grep -oiE 'tag_type[[:space:]]+in[[:space:]]*\([0-9, ]+\)' | head -1 | grep -oE '\([0-9, ]+\)' || true)
    check "tag types of the full-text trigger found in Plex's schema ${types:-none}" test -n "$types"
    if [ -n "$types" ]; then
        n=$(both "select docid, tag$C from plex.fts4_tag_titles_icu" \
                  "select id, tag$C from plex_plexpg.tags where tag_type in $types")
        check "full-text index of tags matches plex-postgresql's tags" test "$n" = 0
    fi
else
    log "copy the SQLite files ($(du -ch "$IN"/com.plexapp.plugins.library*.db* | tail -1 | cut -f1))"
    t0=$(date +%s)
    # the -shm is per host and rebuilt from the -wal; the input itself is never opened
    for f in "$LIBF" "$LIBF-wal" "$BLOBF" "$BLOBF-wal"; do
        if [ -f "$IN/$f" ]; then cp "$IN/$f" "$CFG/$DBDIR/$f"; fi
    done
    ok "copied ($(secs "$t0") s)"

    log "migrate SQLite -> pgplex"
    t0=$(date +%s)
    if migrate migrate-sqlite-to-pgplex.sh "$CFG" "$W/logs/migrate.log"; then
        ok "pgplex-migrate sqlite-to-pgplex, every table verified by content hash ($(secs "$t0") s)"
    else
        bad "pgplex-migrate sqlite-to-pgplex"
        grep -v '^NOTICE' "$W/logs/migrate.log" | redact | tail -8 | sed 's/^/    /'
        exit 1
    fi
    grep -E 'copied|verified|rows$|MISMATCH|coerce' "$W/logs/migrate.log" | sed 's/^/  /'
    # the originals, kept by the migration, are the reference from here on
    REF_LIB=$(cd "$CFG/$DBDIR" && ls -d "$LIBF".pre-pgplex-* 2>/dev/null | grep -vE -- '-(wal|shm)$' | head -1 || true)
    REF_BLOB=$(cd "$CFG/$DBDIR" && ls -d "$BLOBF".pre-pgplex-* 2>/dev/null | grep -vE -- '-(wal|shm)$' | head -1 || true)
    check "originals kept as ${REF_LIB:-?} and ${REF_BLOB:-?}" test -n "$REF_LIB" -a -n "$REF_BLOB"
    [ "$fails" = 0 ] || exit 1
fi

log "through pgplex (read-only, offline): integrity and Plex's own queries"
for f in library blobs; do
    file=/w/config/$DBDIR/$([ $f = library ] && echo $LIBF || echo $BLOBF)
    t0=$(date +%s)
    res=$(echo "PRAGMA integrity_check;" | plex_sqlite "$NET" 1 "$file" 2>&1 | tr -d '\r') || true
    check "$f: integrity_check through pgplex ($(secs "$t0") s)" test "$res" = ok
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
failed_lines() { grep -iE '^(parse|runtime) error|^error' "$1" | grep -oE 'line [0-9]+' | sort -u || true; }
for f in library blobs; do
    file=/w/config/$DBDIR/$([ $f = library ] && echo $LIBF || echo $BLOBF)
    n=$(($(grep -c ';$' "$W/replay-$f.sql") - 1))
    t0=$(date +%s)
    plex_sqlite "$NET" 1 "$file" < "$W/replay-$f.sql" > "$W/logs/replay-$f.out" 2>&1 || true
    check "$f: replay of $n recorded statements ran to the end ($(secs "$t0") s)" grep -q '^replay-complete' "$W/logs/replay-$f.out"
    if [ "$MODE" = sqlite ]; then
        # an older library can lack what Plex 1.43.5 queries: only failures new with pgplex count
        ref=/w/config/$DBDIR/$([ $f = library ] && echo "$REF_LIB" || echo "$REF_BLOB")
        plex_sqlite none 0 "$ref" < "$W/replay-$f.sql" > "$W/logs/replay-$f.ref.out" 2>&1 || true
        check "$f: replay on the original SQLite ran to the end" grep -q '^replay-complete' "$W/logs/replay-$f.ref.out"
        new=$(comm -13 <(failed_lines "$W/logs/replay-$f.ref.out") <(failed_lines "$W/logs/replay-$f.out") | wc -l)
        nref=$(failed_lines "$W/logs/replay-$f.ref.out" | wc -l)
        check "$f: no statement fails through pgplex that runs on the original ($nref fail on both)" test "$new" = 0
    else
        errs=$(failed_lines "$W/logs/replay-$f.out" | wc -l)
        check "$f: no statement failed on the data" test "$errs" = 0
    fi
    grep -iE '^(parse|runtime) error|^error' "$W/logs/replay-$f.out" | sed 's/^.*error[^:]*: //I' |
        redact | sort | uniq -c | sort -rn | head -10 || true
done

# the same aggregates read by Plex (through pgplex) and from the source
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
via=$(printf '%s' "$sq" | plex_sqlite "$NET" 1 "/w/config/$DBDIR/$LIBF" 2>&1 | tr -d '\r') || true
refv=
if [ "$MODE" = sqlite ]; then refv=$(printf '%s' "$sq" | plex_sqlite none 0 "/w/config/$DBDIR/$REF_LIB" 2>&1 | tr -d '\r') || true; fi
for i in "${!AGG[@]}"; do
    q=${AGG[$i]}
    v=$(printf '%s\n' "$via" | sed -n "s/^AGG$i=//p" | head -1)
    if [ "$MODE" = sqlite ]; then
        s=$(printf '%s\n' "$refv" | sed -n "s/^AGG$i=//p" | head -1)
        [ -n "$s" ] || { printf '  skip %s: the original cannot answer it\n' "$q"; continue; }
    else
        s=$(psql_ -c "set search_path = plex_plexpg; $q")
    fi
    check "same answer through pgplex: $q (${v:-no answer})" test -n "$v" -a "$v" = "$s"
done

log "export pgplex -> SQLite (copy of the shadows; PostgreSQL untouched)"
mkdir -p "$W/export/config/$DBDIR"
cp "$CFG/$DBDIR/$LIBF" "$CFG/$DBDIR/$BLOBF" "$W/export/config/$DBDIR/"
t0=$(date +%s)
if migrate migrate-pgplex-to-sqlite.sh "$W/export/config" "$W/logs/export.log"; then
    ok "pgplex-migrate pgplex-to-sqlite, hashes verified ($(secs "$t0") s)"
else
    bad "pgplex-migrate pgplex-to-sqlite"
    grep -v '^NOTICE' "$W/logs/export.log" | redact | tail -8 | sed 's/^/    /'
fi
for f in library blobs; do
    file=/w/export/config/$DBDIR/$([ $f = library ] && echo $LIBF || echo $BLOBF)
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
