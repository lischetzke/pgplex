#!/bin/sh
# Usage: check_abi.sh <our libsqlite3.so> <third_party/plex/VERSION dir> <dir with Plex libs>
# Fails if we export less than Plex's libsqlite3, or need a symbol Plex's musl/ICU cannot provide.
set -eu
lib=$1; ref=$2; sdk=$3
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
nm -D --defined-only "$lib" | awk '{print $3}' | grep -v '^_' | sort -u > "$tmp/ours"
missing=$(comm -23 "$ref/libsqlite3.exports.txt" "$tmp/ours")
[ -z "$missing" ] || { echo "ABI: missing exports:"; echo "$missing"; exit 1; }
extra=$(grep -v '^sqlite3_' "$tmp/ours" || true)
[ -z "$extra" ] || { echo "ABI: unexpected exports:"; echo "$extra"; exit 1; }
for f in libicuucplex.so.69 libicui18nplex.so.69 libicudataplex.so.69; do
  nm -D --defined-only "$sdk/$f" | awk '{print $3}'
done | cat - "$ref/libc.exports.txt" | sed 's/@.*//' | sort -u > "$tmp/avail"
nm -D --undefined-only "$lib" | awk '{print $2}' | sed 's/@.*//' | grep -v '^_ITM_\|^__gmon_start__$\|^_Jv_' | sort -u > "$tmp/need"
unres=$(comm -23 "$tmp/need" "$tmp/avail")
[ -z "$unres" ] || { echo "ABI: symbols not provided by Plex's musl/ICU:"; echo "$unres"; exit 1; }
needed=$(readelf -d "$lib" | sed -n 's/.*NEEDED.*\[\(.*\)\]/\1/p' | tr '\n' ' ')
for n in $needed; do
  case "$n" in libc.so|libicuucplex.so.69|libicui18nplex.so.69|libicudataplex.so.69) ;;
    *) echo "ABI: unexpected NEEDED $n"; exit 1;; esac
done
readelf -d "$lib" | grep -q 'SONAME.*\[libsqlite3.so\]' || { echo "ABI: wrong SONAME"; exit 1; }
echo "ABI OK: $(wc -l < "$tmp/ours") exports, NEEDED: $needed"
