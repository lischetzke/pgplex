#!/usr/bin/env bash
# Builds the plex-postgresql fixture used by `e2e.sh plexpg`: the seed library migrated by
# plex-postgresql's own entrypoint, one episode marked watched through it, then saved as
# data/fixtures/plexpg-<tag>/{plex.pgdump,Databases/}.
# SPDX-License-Identifier: LGPL-3.0-only
set -euo pipefail
export MSYS_NO_PATHCONV=1 MSYS2_ARG_CONV_EXCL='*'
cd "$(dirname "$0")"
set -a; . ../third_party/versions.env; set +a   # compose.pg.yml needs PLEX_IMAGE
TAG=${PLEXPG_TAG:-v1.3.27}
export PLEXPG_IMAGE=ghcr.io/cgnl/plex-postgresql-linuxserver:$TAG
DC=(docker compose -f compose.pg.yml)
DBDIR="Library/Application Support/Plex Media Server/Plug-in Support/Databases"
F=data/fixtures/plexpg-$TAG

"${DC[@]}" --profile '*' down -v --remove-orphans >/dev/null 2>&1 || true
rm -rf data/e2e && mkdir -p data/e2e/source-db
cp -r data/seed/config data/e2e/config
mv "data/e2e/config/$DBDIR"/com.plexapp.plugins.library* data/e2e/source-db/
PLEXPG_SOURCE=/source-db/com.plexapp.plugins.library.db "${DC[@]}" --profile plexpg up -d plexpg
for _ in $(seq 1 90); do curl -fsS -o /dev/null http://localhost:32411/identity 2>/dev/null && break; sleep 2; done
TOKEN=$(sed -n 's/.*PlexOnlineToken="\([^"]*\)".*/\1/p' "data/e2e/config/Library/Application Support/Plex Media Server/Preferences.xml")
key=$(curl -fsS -H "X-Plex-Token: $TOKEN" -H 'Accept: application/json' "http://localhost:32411/library/sections/1/all?type=4&sort=index" |
    python -c "import json,sys; print(json.load(sys.stdin)['MediaContainer']['Metadata'][1]['ratingKey'])")
curl -fsS -o /dev/null -H "X-Plex-Token: $TOKEN" "http://localhost:32411/:/scrobble?key=$key&identifier=com.plexapp.plugins.library"
echo "marked $key watched"
"${DC[@]}" stop plexpg
rm -rf "$F" && mkdir -p "$F"
"${DC[@]}" exec -T postgres pg_dump -U plex -d plex -n plex -Fc > "$F/plex.pgdump"
cp -r "data/e2e/config/$DBDIR" "$F/Databases"
echo "$key" > "$F/watched-key"
echo "fixture in $F"
