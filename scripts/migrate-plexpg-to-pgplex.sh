#!/bin/sh
# Stop Plex first. See scripts/migrate-common.sh for options.
# SPDX-License-Identifier: LGPL-3.0-only
. "$(cd "$(dirname "$0")" && pwd)/migrate-common.sh"
run_migrate plexpg-to-pgplex "$@"
