#!/bin/sh
# Runs pgplex-migrate inside the pinned Plex image (it needs Plex's loader, ICU and "Plex SQLite").
# Sourced by the migrate-*.sh scripts. Stop Plex before running any of them.
# SPDX-License-Identifier: LGPL-3.0-only
set -eu

here=$(cd "$(dirname "$0")" && pwd)
. "$here/../third_party/versions.env"

usage() {
    cat >&2 <<USAGE
usage: $(basename "$0") --config DIR [--env-file FILE] [--network NET] [--migrate PATH] [-- pgplex-migrate options]
  --config DIR     Plex's /config directory on the host (holds Library/Application Support/...)
  --env-file FILE  file with PGPLEX_PG_* (or PLEX_PG_*) settings, passed to the container
  --network NET    docker network to reach PostgreSQL (e.g. the one of your compose project)
  --migrate PATH   pgplex-migrate binary (default: dist/pgplex-migrate)
options after -- go to pgplex-migrate (e.g. --only library, --force, --coerce, --verbose)
Every PGPLEX_PG_* / PLEX_PG_* variable set in this shell is passed through as well.
USAGE
    exit 1
}

run_migrate() {
    cmd=$1
    shift
    config= envfile= network= bin="$here/../dist/pgplex-migrate"
    while [ $# -gt 0 ]; do
        case $1 in
        --config) config=$2; shift 2 ;;
        --env-file) envfile=$2; shift 2 ;;
        --network) network=$2; shift 2 ;;
        --migrate) bin=$2; shift 2 ;;
        --) shift; break ;;
        -h|--help) usage ;;
        *) echo "unknown option $1" >&2; usage ;;
        esac
    done
    [ -n "$config" ] && [ -d "$config" ] || usage
    [ -x "$bin" ] || { echo "pgplex-migrate not found at $bin (run ./build.sh)" >&2; exit 1; }
    # remaining "$@" are pgplex-migrate options; docker options are collected in a string of
    # -e NAME flags (names only: values stay in the environment, never on the command line)
    passenv=$(env | sed -n 's/^\(PGPLEX_PG_[A-Z_]*\|PLEX_PG_[A-Z_]*\)=.*/-e \1/p' | tr '\n' ' ')
    # shellcheck disable=SC2086
    docker run --rm --entrypoint "" \
        -v "$config:/config" -v "$bin:/usr/local/bin/pgplex-migrate:ro" \
        ${envfile:+--env-file "$envfile"} ${network:+--network "$network"} $passenv \
        "$PLEX_IMAGE" /usr/local/bin/pgplex-migrate "$cmd" "$@"
}
