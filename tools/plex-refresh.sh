#!/usr/bin/env bash
# Pins pgplex to a linuxserver Plex image: updates third_party/versions.env (image, digest,
# Plex version, matching SQLite amalgamation), third_party/plex/<version>/*.exports.txt and the
# Plex version named in README.md and docs/.
# Usage: tools/plex-refresh.sh lscr.io/linuxserver/plex:<tag>
# SPDX-License-Identifier: LGPL-3.0-only
set -euo pipefail
export MSYS_NO_PATHCONV=1
cd "$(dirname "$0")/.."
image=$1
tag=${image##*:}
plex_version=${tag%%-*}
docker pull -q --platform linux/amd64 "$image" >/dev/null
# the amd64 manifest, not the index: linuxserver re-pushes indexes (new attestations) for the same image
digest=$(docker buildx imagetools inspect --raw "$image" | python -c "import json,sys
m=json.load(sys.stdin)
print(next(x['digest'] for x in m['manifests'] if x.get('platform',{}).get('architecture')=='amd64'))")

read -r sqlite_version source_id < <(docker run --rm --platform linux/amd64 --entrypoint "" "$image" \
    "/usr/lib/plexmediaserver/Plex SQLite" :memory: "select sqlite_version() || ' ' || sqlite_source_id()" | tr -d '\r' |
    awk '{print $1, $2" "$3" "$4}')
IFS=. read -r ma mi pa <<<"$sqlite_version"
sqlite_num=$(printf '%d%02d%02d00' "$ma" "$mi" "$pa")
year=${source_id:0:4}
mkdir -p build && tmp=$(mktemp -d build/refresh.XXXXXX)   # relative: also right for Windows-native tools
trap 'rm -rf "$tmp"; docker rm -f pgplex-refresh >/dev/null 2>&1 || true' EXIT
curl -fsSL -o "$tmp/sqlite.zip" "https://sqlite.org/$year/sqlite-amalgamation-$sqlite_num.zip"
sqlite_sha=$(sha256sum "$tmp/sqlite.zip" | cut -d' ' -f1)

docker create --name pgplex-refresh --platform linux/amd64 "$image" >/dev/null
docker cp -L pgplex-refresh:/usr/lib/plexmediaserver/lib/libsqlite3.so "$tmp/libsqlite3.so"
docker cp -L pgplex-refresh:/usr/lib/plexmediaserver/lib/libc.so "$tmp/libc.so"
out=third_party/plex/$plex_version
mkdir -p "$out"
nm=nm; command -v nm >/dev/null || nm="tools/dev.sh nm"   # Windows hosts: binutils from the dev image
$nm -D --defined-only "$tmp/libsqlite3.so" | awk '{print $3}' | grep -v '^_' | sort -u > "$out/libsqlite3.exports.txt"
$nm -D --defined-only "$tmp/libc.so" | awk '{print $3}' | sed 's/@.*//' | sort -u > "$out/libc.exports.txt"

# the docs name the pinned Plex: move them along. Lines about plex-postgresql keep their version
# (it runs its own Plex): keep such a version on the same line as the word plex-postgresql.
old_version=$(sed -n 's/^PLEX_VERSION=//p' third_party/versions.env)
old_tag=$(sed -n 's/^PLEX_IMAGE=.*://p' third_party/versions.env)
if [ "$old_version" != "$plex_version" ] || [ "$old_tag" != "$tag" ]; then
    { git grep -lF -e "$old_version" -e "$old_tag" -- README.md docs || true; } | while read -r f; do
        sed -i "s|${old_tag//./\\.}|$tag|g; /plex-postgresql/!s|${old_version//./\\.}|$plex_version|g" "$f"
    done
    git grep -n -F "$old_version" -- README.md docs | sed 's/^/left as is: /' || true
fi

set_var() { sed -i "s|^$1=.*|$1=$2|" third_party/versions.env; }
set_var PLEX_VERSION "$plex_version"
set_var PLEX_IMAGE "$image"
set_var PLEX_IMAGE_DIGEST "$digest"
set_var SQLITE_VERSION "$sqlite_num"
set_var SQLITE_YEAR "$year"
set_var SQLITE_SHA256 "$sqlite_sha"
set_var SQLITE_SOURCE_ID "\"$source_id\""
echo "pinned Plex $plex_version ($digest), SQLite $sqlite_version"
