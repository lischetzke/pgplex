#!/usr/bin/env bash
# End-to-end tests: real Plex (stock linuxserver image) on pgplex + PostgreSQL.
#   test/e2e.sh fresh     Plex creates its databases from scratch on PostgreSQL
#   test/e2e.sh migrate   seed SQLite -> pgplex -> Plex runs on it -> back to SQLite -> stock Plex
#   test/e2e.sh plexpg    plex-postgresql fixture -> pgplex -> back to plex-postgresql
#   test/e2e.sh all
# Needs: ./build.sh output in dist/, the seed config from test/compose.seed.yml in
# test/data/seed/config (claimed server), media in MEDIA_DIR (default D:/media).
# The Plex token is read from the seed's Preferences.xml and never printed.
# SPDX-License-Identifier: LGPL-3.0-only
set -euo pipefail
export MSYS_NO_PATHCONV=1 MSYS2_ARG_CONV_EXCL='*'
cd "$(dirname "$0")"
set -a; . ../third_party/versions.env; set +a   # compose files take PLEX_IMAGE from here
ROOT=$(cd .. && pwd)
SEED=data/seed/config
CFG=data/e2e/config
DBDIR="Library/Application Support/Plex Media Server/Plug-in Support/Databases"
PLEX_SQLITE="/usr/lib/plexmediaserver/Plex SQLite"
URL=http://localhost:32411
DC=(docker compose -f compose.pg.yml)
EXPECT_EPISODES=${EXPECT_EPISODES:-4}
fails=0

log() { printf '\n=== %s\n' "$*"; }
ok() { printf '  ok   %s\n' "$*"; }
bad() { printf '  FAIL %s\n' "$*"; fails=$((fails + 1)); }
check() { local what=$1; shift; if "$@"; then ok "$what"; else bad "$what"; fi; }

token() { sed -n 's/.*PlexOnlineToken="\([^"]*\)".*/\1/p' "$CFG/Library/Application Support/Plex Media Server/Preferences.xml"; }
api() { curl -fsS -H "X-Plex-Token: $TOKEN" -H 'Accept: application/json' "$@"; }
jq_() { python -c "import json,sys; d=json.load(sys.stdin); print($1)"; }
# "mode uid:gid name" of the library files, as a container sees them
dbstat() { docker run --rm --network none --entrypoint "" -v "$PWD/$CFG/$DBDIR:/d" "$PLEX_IMAGE@$PLEX_IMAGE_DIGEST" sh -c 'cd /d && stat -c "%a %u:%g %n" com.plexapp.plugins.library*'; }
dbown() { docker run --rm --network none --entrypoint "" -v "$PWD/$CFG/$DBDIR:/d" "$PLEX_IMAGE@$PLEX_IMAGE_DIGEST" sh -c 'cd /d && chown 911:911 com.plexapp.plugins.library* && chmod 600 com.plexapp.plugins.library*.db'; }

wait_up() {
    for _ in $(seq 1 120); do
        if curl -fsS "$URL/identity" >/dev/null 2>&1; then return 0; fi
        sleep 2
    done
    echo "Plex did not come up" >&2
    return 1
}

reset() {
    "${DC[@]}" --profile stock --profile plexpg down -v --remove-orphans >/dev/null 2>&1 || true
    rm -rf data/e2e
    mkdir -p data/e2e data/logs
    : > data/logs/pgplex.log
}

copy_seed() {
    cp -r "$SEED" "$CFG"
    # cached metadata and logs are not part of the test
    rm -rf "$CFG/Library/Application Support/Plex Media Server/Logs"
}

episodes() { api "$URL/library/sections/1/all?type=4" | jq_ "len(d['MediaContainer'].get('Metadata', []))"; }
first_episode() { api "$URL/library/sections/1/all?type=4&sort=index" | jq_ "d['MediaContainer']['Metadata'][0]['ratingKey']"; }
view_count() { api "$URL/library/metadata/$1" | jq_ "d['MediaContainer']['Metadata'][0].get('viewCount', 0)"; }
search_hits() { api "$URL/hubs/search?query=assassin&limit=10" | jq_ "sum(h.get('size', 0) for h in d['MediaContainer'].get('Hub', []))"; }

wait_episodes() {
    for _ in $(seq 1 90); do
        [ "$(episodes 2>/dev/null || echo 0)" -ge "$EXPECT_EPISODES" ] && return 0
        sleep 2
    done
    return 1
}

plex_sqlite() { # db-file sql  (inside the running container, through whatever libsqlite3.so it has)
    "${DC[@]}" exec -T "$SVC" "$PLEX_SQLITE" "/config/$DBDIR/$1" "$2"
}

integrity() {
    check "library integrity_check" test "$(plex_sqlite com.plexapp.plugins.library.db 'PRAGMA integrity_check' | tr -d '\r')" = ok
    check "blobs integrity_check" test "$(plex_sqlite com.plexapp.plugins.library.blobs.db 'PRAGMA integrity_check' | tr -d '\r')" = ok
}

log_errors() {
    local n
    n=$(grep -c '"lvl":"error"' data/logs/pgplex.log || true)
    if [ "$n" = 0 ]; then ok "no errors in pgplex.log"; else
        bad "$n errors in pgplex.log"
        grep '"lvl":"error"' data/logs/pgplex.log | cut -c1-400 | sort | uniq -c | sort -rn | head -15
    fi
    local pms="$CFG/Library/Application Support/Plex Media Server/Logs/Plex Media Server.log"
    if [ -f "$pms" ]; then
        n=$(grep -c ' ERROR - ' "$pms" || true)
        printf '  info %s ERROR lines in Plex Media Server.log\n' "$n"
        grep ' ERROR - ' "$pms" | sed 's/X-Plex-Token=[^& ]*/X-Plex-Token=***/g' | cut -c1-300 | head -10 || true
    fi
}

exercise() { # scan state, watched state, search, restart persistence
    check "library has $EXPECT_EPISODES episodes" wait_episodes
    local key
    key=$(first_episode)
    check "search finds the show" test "$(search_hits)" -ge 1
    api "$URL/:/scrobble?key=$key&identifier=com.plexapp.plugins.library" >/dev/null
    check "episode $key marked watched" test "$(view_count "$key")" -ge 1
    "${DC[@]}" restart "$SVC" >/dev/null
    wait_up
    check "watched state survives a restart" test "$(view_count "$key")" -ge 1
    check "still $EXPECT_EPISODES episodes after restart" test "$(episodes)" -eq "$EXPECT_EPISODES"
}

# ChuckPa's DBRepair: local runs only. Its license forbids redistribution, so it is downloaded
# (pinned by hash) into test/.cache and never committed or put into an image. Skipped in CI.
DBREPAIR_VERSION=26.11.01
DBREPAIR_SHA256=ab560e4c51a35914a640c98677c1a3c2bc825c9b7c1e2c76bf6462f455344354
dbrepair() { # label: DBRepair "check" on $CFG's databases, Plex stopped
    [ -z "${CI:-}" ] || { printf '  skip DBRepair (CI)\n'; return 0; }
    local dir=.cache/dbrepair-$DBREPAIR_VERSION
    if [ ! -x "$dir/DBRepair" ]; then
        mkdir -p "$dir"
        curl -fsSL -o "$dir/DBRepair.zip" \
            "https://github.com/ChuckPa/DBRepair/releases/download/v$DBREPAIR_VERSION/DBRepair-$DBREPAIR_VERSION-Linux-x86_64.zip"
        echo "$DBREPAIR_SHA256  $dir/DBRepair.zip" | sha256sum -c --quiet -
        (cd "$dir" && unzip -oq DBRepair.zip DBRepair && rm DBRepair.zip)
    fi
    local out
    out=$(docker run --rm --entrypoint "" -v "$PWD/$CFG/$DBDIR:/db" -v "$PWD/$dir:/dbrepair:ro" \
        "$PLEX_IMAGE@$PLEX_IMAGE_DIGEST" \
        sh -c 'cd /tmp && /dbrepair/DBRepair --databases /db --notrunning check exit' 2>&1)
    check "DBRepair check ($1): main" grep -q 'Main  DB is OK' <<<"$out"
    check "DBRepair check ($1): blobs" grep -q 'Blobs DB is OK' <<<"$out"
}

migrate_direct() { # pgplex-migrate CMD, without the script's container check
    docker run --rm --entrypoint "" -v "$PWD/$CFG:/config" -v "$ROOT/dist/pgplex-migrate:/usr/local/bin/pgplex-migrate:ro" \
        --network pgplex-e2e_default -e PLEX_PG_HOST=postgres -e PLEX_PG_PASSWORD=plex-test "$PLEX_IMAGE" /usr/local/bin/pgplex-migrate "$@"
}
psql_() { "${DC[@]}" exec -T postgres psql -U plex -d plex -tAc "$1" | tr -d '\r'; }

# ---------------------------------------------------------------------------------------------

test_fresh() {
    log "fresh install on PostgreSQL"
    reset
    copy_seed
    rm -f "$CFG/$DBDIR"/com.plexapp.plugins.library*.db*
    SVC=plex
    "${DC[@]}" up -d plex
    wait_up
    TOKEN=$(token)
    check "schemas created" test "$(psql_ "select count(*) from information_schema.tables where table_schema in ('plex','plex_blobs')")" -gt 100
    # Plex answers 400 "still starting up" for a while after /identity is up
    local i
    for i in $(seq 1 60); do
        api -X POST "$URL/library/sections?name=TV&type=show&agent=tv.plex.agents.series&scanner=Plex%20TV%20Series&language=en-US&location=%2Fdata%2Ftv" >/dev/null 2>&1 && break
        sleep 2
    done
    check "library section created" test "$i" -lt 60
    exercise
    check "episodes are in PostgreSQL" test "$(psql_ "select count(*) from plex.metadata_items where metadata_type = 4")" -eq "$EXPECT_EPISODES"
    integrity
    log_errors

    log "the migration tools refuse a running Plex; --stop-plex"
    local net=pgplex-e2e_default out before
    out=$(PLEX_PG_HOST=postgres PLEX_PG_PASSWORD=plex-test "$ROOT/scripts/migrate-pgplex-to-sqlite.sh" --config "$PWD/$CFG" --network $net 2>&1) || true
    check "the script refuses while Plex's container is running" grep -q 'pgplex-e2e-plex-1 can write' <<<"$out"
    # without the script (Plex on another host): pgplex's shadow has no WAL, Plex is seen by its PostgreSQL connections
    out=$(migrate_direct pgplex-to-sqlite 2>&1) || true
    check "pgplex-migrate refuses while Plex is connected" grep -q 'other connection(s) to this database.*stop Plex first' <<<"$out"
    before=$(dbstat | grep -E 'library(\.blobs)?\.db$')
    out=$(PLEX_PG_HOST=postgres PLEX_PG_PASSWORD=plex-test "$ROOT/scripts/migrate-pgplex-to-sqlite.sh" --config "$PWD/$CFG" --network $net --stop-plex 2>&1)
    printf '%s\n' "$out"
    check "--stop-plex stopped Plex's container" grep -q 'stopping container pgplex-e2e-plex-1' <<<"$out"
    check "Plex's container is stopped" test -z "$(docker ps -q --filter name=pgplex-e2e-plex-1)"
    check "exported databases keep the mode and owner of the files they replace" test "$(dbstat | grep -E 'library(\.blobs)?\.db$')" = "$before"
}

test_migrate() {
    log "seed SQLite -> pgplex -> SQLite"
    reset
    copy_seed
    SVC=plex
    "${DC[@]}" up -d postgres
    "${DC[@]}" up --wait postgres >/dev/null
    local net=pgplex-e2e_default
    PLEX_PG_HOST=postgres PLEX_PG_PASSWORD=plex-test "$ROOT/scripts/migrate-sqlite-to-pgplex.sh" --config "$PWD/$CFG" --network $net
    check "originals kept" ls "$CFG/$DBDIR"/com.plexapp.plugins.library.db.pre-pgplex-* >/dev/null
    "${DC[@]}" up -d plex
    wait_up
    TOKEN=$(token)
    exercise
    integrity
    log_errors
    "${DC[@]}" stop plex >/dev/null
    dbrepair "pgplex shadow"

    log "pgplex -> SQLite, then stock Plex"
    PLEX_PG_HOST=postgres PLEX_PG_PASSWORD=plex-test "$ROOT/scripts/migrate-pgplex-to-sqlite.sh" --config "$PWD/$CFG" --network $net
    dbrepair "migrated back to SQLite"
    SVC=plex-stock
    "${DC[@]}" --profile stock up -d plex-stock
    wait_up
    local key
    key=$(first_episode)
    check "stock Plex sees $EXPECT_EPISODES episodes" test "$(episodes)" -eq "$EXPECT_EPISODES"
    check "watched state came back" test "$(view_count "$key")" -ge 1
    check "search works on SQLite" test "$(search_hits)" -ge 1
    integrity
    "${DC[@]}" --profile stock stop plex-stock >/dev/null
}

restore_plexpg() { # fixture from fixture-plexpg.sh into a fresh environment
    local f=data/fixtures/plexpg-${PLEXPG_TAG:-v1.3.27}
    [ -f "$f/plex.pgdump" ] || { echo "run test/fixture-plexpg.sh first" >&2; exit 1; }
    reset
    copy_seed
    rm -f "$CFG/$DBDIR"/com.plexapp.plugins.library*
    cp "$f/Databases"/* "$CFG/$DBDIR/"
    dbown   # as in production: 0600 databases owned by the container user
    "${DC[@]}" up -d --wait postgres >/dev/null
    psql_ "CREATE SCHEMA plex; CREATE EXTENSION pg_trgm WITH SCHEMA plex" >/dev/null
    "${DC[@]}" exec -T postgres pg_restore -U plex -d plex --no-owner < "$f/plex.pgdump" 2>&1 | grep -v 'already exists' || true
    # a real library has ratings: plex-postgresql's computed column metadata_items.subtype is then set
    psql_ "UPDATE plex.metadata_items SET rating_count = 1234 WHERE id = (SELECT min(id) FROM plex.metadata_items)" >/dev/null
    WATCHED=$(cat "$f/watched-key")
}

test_plexpg() {
    log "plex-postgresql -> pgplex"
    restore_plexpg
    local net=pgplex-e2e_default
    # plex-postgresql's files are shadows: the SQLite route must refuse them
    out=$(PLEX_PG_HOST=postgres PLEX_PG_PASSWORD=plex-test "$ROOT/scripts/migrate-sqlite-to-pgplex.sh" --config "$PWD/$CFG" --network $net 2>&1) || true
    check "sqlite-to-pgplex refuses plex-postgresql's shadow" grep -q 'is a plex-postgresql shadow' <<<"$out"
    # a library moves between plex-postgresql and pgplex only at the same Plex version
    local img=ghcr.io/cgnl/plex-postgresql-linuxserver:${PLEXPG_TAG:-v1.3.27} pg_plex
    docker image inspect "$img" >/dev/null 2>&1 || docker pull -q "$img" >/dev/null
    pg_plex=$(docker image inspect --format '{{index .Config.Labels "org.opencontainers.image.version"}}' "$img")
    pg_plex=${pg_plex%%-*}
    if [ "$pg_plex" != "$PLEX_VERSION" ]; then
        out=$(PLEX_PG_HOST=postgres PLEX_PG_PASSWORD=plex-test "$ROOT/scripts/migrate-plexpg-to-pgplex.sh" --config "$PWD/$CFG" --network $net 2>&1) || true
        check "plexpg-to-pgplex refuses plex-postgresql's Plex $pg_plex (pgplex: $PLEX_VERSION)" grep -q 'use the matching pgplex release' <<<"$out"
        printf '  skip the plex-postgresql round trip: %s runs Plex %s, pgplex is pinned to %s\n' "$img" "$pg_plex" "$PLEX_VERSION"
        return
    fi
    # a migration newer than this Plex is refused; an old one Plex no longer creates (as in a long-lived
    # library) is kept
    psql_ "INSERT INTO plex.schema_migrations (version, rollback_sql) VALUES ('600000000000', 'select 1')" >/dev/null
    out=$(PLEX_PG_HOST=postgres PLEX_PG_PASSWORD=plex-test "$ROOT/scripts/migrate-plexpg-to-pgplex.sh" --config "$PWD/$CFG" --network $net 2>&1) || true
    check "plexpg-to-pgplex refuses a database from a newer Plex" grep -q 'comes from a Plex newer' <<<"$out"
    psql_ "UPDATE plex.schema_migrations SET version = 'v2-0001' WHERE version = '600000000000'" >/dev/null
    out=$(PLEX_PG_HOST=postgres PLEX_PG_PASSWORD=plex-test "$ROOT/scripts/migrate-plexpg-to-pgplex.sh" --config "$PWD/$CFG" --network $net 2>&1) || true
    check "plexpg-to-pgplex refuses a migration of unknown form" grep -q 'newer or unknown' <<<"$out"
    # the three forms, as found in a long-lived production library
    psql_ "UPDATE plex.schema_migrations SET version = '20210207150000' WHERE version = 'v2-0001';
           INSERT INTO plex.schema_migrations (version, rollback_sql) VALUES ('202302020000', 'select 1'), ('202505261219', 'select 1')" >/dev/null
    out=$(PLEX_PG_HOST=postgres PLEX_PG_PASSWORD=plex-test "$ROOT/scripts/migrate-plexpg-to-pgplex.sh" --config "$PWD/$CFG" --network $net 2>&1)
    printf '%s\n' "$out"
    check "plexpg-to-pgplex keeps old migrations Plex no longer creates" grep -q '3 older migration' <<<"$out"
    st=$(dbstat)
    check "new databases keep mode 600 and owner 911" test "$(grep -cE '^600 911:911 com\.plexapp\.plugins\.library(\.blobs)?\.db$' <<<"$st")" = 2
    check "kept plex-postgresql files keep mode 600 and owner 911" test "$(grep -cE '^600 911:911 .*\.db\.plexpg-[0-9TZ]+$' <<<"$st")" = 2
    check "plex-postgresql's 2 markers moved with the kept files" test "$(grep -c 'plex-pg-shadow$' <<<"$st") $(grep -cE '\.plexpg-[0-9TZ]+\.plex-pg-shadow$' <<<"$st")" = "2 2"
    check "no intermediate file left" test -z "$(grep -E 'pgplex-(new|export)' <<<"$st")"
    check "plex-postgresql schema kept as plex_plexpg" test "$(psql_ "select count(*) from pg_namespace where nspname = 'plex_plexpg'")" = 1
    SVC=plex
    "${DC[@]}" up -d plex
    wait_up
    TOKEN=$(token)
    check "watched state from plex-postgresql" test "$(view_count "$WATCHED")" -ge 1
    exercise
    integrity
    log_errors
    out=$(PLEX_PG_HOST=postgres PLEX_PG_PASSWORD=plex-test "$ROOT/scripts/migrate-pgplex-to-sqlite.sh" --config "$PWD/$CFG" --network $net 2>&1) || true
    check "the script refuses while Plex's container is running" grep -q 'pgplex-e2e-plex-1 can write' <<<"$out"
    # without the script (Plex on another host): pgplex's shadow has no WAL, Plex is seen by its PostgreSQL connections
    out=$(migrate_direct pgplex-to-sqlite 2>&1) || true
    check "pgplex-migrate refuses while Plex is connected" grep -q 'other connection(s) to this database.*stop Plex first' <<<"$out"

    log "pgplex -> plex-postgresql"
    local before
    before=$(dbstat | grep -E 'library(\.blobs)?\.db$')
    out=$(PLEX_PG_HOST=postgres PLEX_PG_PASSWORD=plex-test "$ROOT/scripts/migrate-pgplex-to-plexpg.sh" --config "$PWD/$CFG" --network $net --stop-plex 2>&1)
    printf '%s\n' "$out"
    check "--stop-plex stopped Plex's container" grep -q 'stopping container pgplex-e2e-plex-1' <<<"$out"
    check "Plex's container is stopped" test -z "$(docker ps -q --filter name=pgplex-e2e-plex-1)"
    check "exported databases keep the mode and owner of the files they replace" test "$(dbstat | grep -E 'library(\.blobs)?\.db$')" = "$before"
    # plex-postgresql imports a SQLite library only from a separate source and into an empty schema
    mkdir -p data/e2e/source-db
    mv "$CFG/$DBDIR"/com.plexapp.plugins.library.db "$CFG/$DBDIR"/com.plexapp.plugins.library.blobs.db data/e2e/source-db/
    SVC=plexpg
    PLEXPG_SOURCE=/source-db/com.plexapp.plugins.library.db "${DC[@]}" --profile plexpg up -d plexpg
    wait_up
    check "plex-postgresql sees $EXPECT_EPISODES episodes" test "$(episodes)" -eq "$EXPECT_EPISODES"
    check "watched state back in plex-postgresql" test "$(view_count "$WATCHED")" -ge 1
    "${DC[@]}" --profile plexpg stop plexpg >/dev/null
}

case ${1:-all} in
fresh) test_fresh ;;
migrate) test_migrate ;;
plexpg) test_plexpg ;;
all) test_fresh; test_migrate; test_plexpg ;;
*) echo "usage: $0 fresh|migrate|all" >&2; exit 2 ;;
esac
log "$fails failure(s)"
[ "$fails" = 0 ]
