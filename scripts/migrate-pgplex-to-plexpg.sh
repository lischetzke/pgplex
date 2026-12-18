#!/bin/sh
# pgplex -> plex-postgresql: writes complete SQLite files back (pgplex-to-sqlite) and moves the
# pgplex schemas out of the way (--park). plex-postgresql then imports library.db into its empty
# schema on its first start, as it does for any SQLite install. Stop Plex first.
# SPDX-License-Identifier: LGPL-3.0-only
. "$(cd "$(dirname "$0")" && pwd)/migrate-common.sh"
case " $* " in *" -- "*) run_migrate pgplex-to-sqlite "$@" --park ;; *) run_migrate pgplex-to-sqlite "$@" -- --park ;; esac
echo "Done. Start the plex-postgresql image with the same /config: it imports library.db on its first start." >&2
