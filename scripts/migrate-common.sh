#!/bin/sh
# Runs pgplex-migrate inside the pinned Plex image (it needs Plex's loader, ICU and "Plex SQLite").
# Sourced by the migrate-*.sh scripts. Plex must be stopped: they refuse while a container on this
# Docker host can write Plex's database directory (--stop-plex stops it), and pgplex-migrate refuses
# while the database is in use (a -wal file stays open, or PostgreSQL has other clients).
# SPDX-License-Identifier: LGPL-3.0-only
set -eu

here=$(cd "$(dirname "$0")" && pwd)
. "$here/../third_party/versions.env"

usage() {
    cat >&2 <<USAGE
usage: $(basename "$0") --config DIR [--env-file FILE] [--network NET] [--migrate PATH] [--stop-plex] [-- pgplex-migrate options]
  --config DIR     Plex's /config directory on the host (holds Library/Application Support/...)
  --stop-plex      stop the running containers that can write Plex's database directory (they stay
                   stopped: start Plex again with the image that matches the result)
  --env-file FILE  file with PGPLEX_PG_* (or PLEX_PG_*) settings, passed to the container
  --network NET    docker network to reach PostgreSQL (e.g. the one of your compose project)
  --migrate PATH   pgplex-migrate binary (default: dist/pgplex-migrate)
options after -- go to pgplex-migrate (e.g. --only library, --force, --coerce, --verbose)
Every PGPLEX_PG_* / PLEX_PG_* variable set in this shell is passed through as well.
USAGE
    exit 1
}

# Names of the running containers with a read-write mount of Plex's database directory, of a
# directory above it or of a file in it. Read-only mounts (log readers, backups) do not count.
# shortcut: sees containers of this Docker host only (Plex on another host is caught by pgplex-migrate)
db_writers() {
    dbdir=$(cd "$config/Library/Application Support/Plex Media Server/Plug-in Support/Databases" 2>/dev/null && pwd -P) || return 0
    ids=$(docker ps -q)
    [ -n "$ids" ] || return 0
    tab=$(printf '\t')
    # shellcheck disable=SC2086
    docker inspect --format '{{$n := .Name}}{{range .Mounts}}{{$n}}'"$tab"'{{.RW}}'"$tab"'{{.Source}}{{"\n"}}{{end}}' $ids |
        while IFS="$tab" read -r name rw src; do
            [ "$rw" = true ] && [ -n "$src" ] || continue
            if [ -d "$src" ]; then
                s=$(cd "$src" 2>/dev/null && pwd -P) || continue
            else
                s=$(cd "$(dirname "$src")" 2>/dev/null && pwd -P) || continue
                s="$s/$(basename "$src")"
            fi
            # the mount holds the directory, or lies inside it
            case "$dbdir/" in "$s"/*) ;; *) case "$s" in "$dbdir"/*) ;; *) continue ;; esac ;; esac
            echo "${name#/}"
        done | sort -u
}

run_migrate() {
    cmd=$1
    shift
    config= envfile= network= bin="$here/../dist/pgplex-migrate" stop=
    while [ $# -gt 0 ]; do
        case $1 in
        --config) config=$2; shift 2 ;;
        --env-file) envfile=$2; shift 2 ;;
        --network) network=$2; shift 2 ;;
        --migrate) bin=$2; shift 2 ;;
        --stop-plex) stop=1; shift ;;
        --) shift; break ;;
        -h|--help) usage ;;
        *) echo "unknown option $1" >&2; usage ;;
        esac
    done
    [ -n "$config" ] && [ -d "$config" ] || usage
    [ -f "$bin" ] || { echo "pgplex-migrate not found at $bin (run ./build.sh)" >&2; exit 1; }
    running=$(db_writers)
    if [ -n "$running" ]; then
        if [ -z "$stop" ]; then
            echo "Plex is running: container(s) $(echo $running) can write its database directory." >&2
            echo "stop Plex first, or pass --stop-plex to have this script stop them" >&2
            exit 1
        fi
        for c in $running; do
            echo "stopping container $c (it stays stopped: start Plex again with the image that matches the result)" >&2
            docker stop -t 300 "$c" >/dev/null
        done
        running=$(db_writers)
        [ -z "$running" ] || { echo "still running after docker stop: $(echo $running)" >&2; exit 1; }
    fi
    # remaining "$@" are pgplex-migrate options; docker options are collected in a string of
    # -e NAME flags (names only: values stay in the environment, never on the command line)
    passenv=$(env | sed -n 's/^\(PGPLEX_PG_[A-Z_]*\|PLEX_PG_[A-Z_]*\)=.*/-e \1/p' | tr '\n' ' ')
    # shellcheck disable=SC2086
    docker run --rm --entrypoint "" \
        -v "$config:/config" -v "$bin:/usr/local/bin/pgplex-migrate:ro" \
        ${envfile:+--env-file "$envfile"} ${network:+--network "$network"} $passenv \
        "$PLEX_IMAGE" /usr/local/bin/pgplex-migrate "$cmd" "$@"
}
