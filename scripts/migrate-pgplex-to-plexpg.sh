#!/bin/sh
# pgplex -> plex-postgresql: writes complete SQLite files back (pgplex-to-sqlite) and moves the
# pgplex schemas out of the way (--park). plex-postgresql imports a SQLite library from a separate
# source mount into an empty schema: move both files out of the Databases directory, mount that
# directory at /source-db and start the plex-postgresql image. Stop Plex first.
# SPDX-License-Identifier: LGPL-3.0-only
. "$(cd "$(dirname "$0")" && pwd)/migrate-common.sh"
case " $* " in *" -- "*) run_migrate pgplex-to-sqlite "$@" --park ;; *) run_migrate pgplex-to-sqlite "$@" -- --park ;; esac
echo "Done. Move com.plexapp.plugins.library.db and .blobs.db out of the Databases directory, mount that" >&2
echo "directory at /source-db and start plex-postgresql: it imports them into its empty schema." >&2
echo "The mount must be there on that first start. If the files stay here, plex-postgresql refuses" >&2
echo "('SQLite source is the shadow destination') and Plex does not start." >&2
