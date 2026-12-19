# Migrate from plex-postgresql to pgplex

> **Status: in development.** Do not point pgplex at a library you care about yet. The migration
> keeps every original file and plex-postgresql's whole schema, and nothing is ever deleted from
> PostgreSQL without `--force`.

This guide moves an existing [plex-postgresql](https://github.com/cgnl/plex-postgresql) server
to pgplex. plex-postgresql keeps both of Plex's databases in one PostgreSQL schema.
`scripts/migrate-plexpg-to-pgplex.sh` copies that schema into pgplex's two schemas (`plex` for
the library, `plex_blobs` for blobs) and replaces plex-postgresql's files in the Databases
directory with pgplex shadows. plex-postgresql's schema stays in PostgreSQL as a backup. Use this
guide if your Plex runs today on `ghcr.io/cgnl/plex-postgresql-linuxserver`. On a SQLite library,
use [sqlite-to-pgplex.md](sqlite-to-pgplex.md) instead.

## Before you start

- **amd64 only.** pgplex supports one Plex version per release. This guide uses Plex
  `1.43.6.11212` (linuxserver tag `1.43.6.11212-fa660d0cd-ls338`), as pinned in
  `third_party/versions.env`.
- **Both Plex versions must match.** Your plex-postgresql server must already run the Plex
  version that pgplex was built for. The migration compares Plex's schema migrations on both sides
  and refuses when they differ (see [If something goes wrong](#if-something-goes-wrong)). If your
  plex-postgresql runs an older Plex, update it to that version with plex-postgresql first and
  let Plex start once. If plex-postgresql has no image for that Plex yet, use the pgplex release
  built for the Plex your plex-postgresql runs, and the guide in that release's tag. Each release
  names its Plex version in its title.
  On 2026-12-19, plex-postgresql v1.3.28 (its newest release) runs Plex 1.43.5.11079.
- **Later Plex updates close the way back.** Once on pgplex, you can move to a newer pgplex
  release with its Plex like any Plex update: Plex brings its database up to date when it starts.
  After that, [going back to plex-postgresql with your changes](pgplex-to-plexpg.md) needs a
  plex-postgresql that runs the same newer Plex. Plex databases cannot be downgraded. Stay on the
  matching release while you may still want to go back.
- **PostgreSQL 15 or newer, built with ICU** (the official `postgres` images are).
- **Disk space.** PostgreSQL needs room for a second copy of the library while the old schema is
  kept.
- **A checkout of this repository** in `~/pgplex`, at the tag of the release you use, so
  `scripts/` and `third_party/versions.env` match the binaries:

  ```sh
  git clone https://github.com/lischetzke/pgplex.git ~/pgplex
  git -C ~/pgplex checkout <release tag>
  ```

- **`pgplex-migrate` and `libsqlite3.so`** from the
  [release](https://github.com/lischetzke/pgplex/releases) that matches the image you run.
  Download them with `SHA256SUMS` into `dist/` in the checkout and check them:

  ```sh
  mkdir -p ~/pgplex/dist && cd ~/pgplex/dist
  for f in libsqlite3.so pgplex-migrate SHA256SUMS; do
    curl -fLO "https://github.com/lischetzke/pgplex/releases/download/<release tag>/$f"
  done
  sha256sum -c SHA256SUMS && chmod +x pgplex-migrate
  sudo mkdir -p /srv/plex/pgplex && sudo cp libsqlite3.so /srv/plex/pgplex/libsqlite3.so
  ```

  Or run `./build.sh` in the checkout: it writes both to `dist/`. The script looks for
  `dist/pgplex-migrate`; pass another one with `--migrate /absolute/path`. Any path works for
  `libsqlite3.so`; use the same one in the compose mount in step 4.
- **Docker** on the host that runs Plex. The script runs `pgplex-migrate` in the pinned Plex image.
- **The same PostgreSQL user** that plex-postgresql uses. The migration renames its schema and
  creates new ones.
- **Time.** About 2.3 million rows took a little over a minute in our tests. Plan for minutes,
  not hours.

The examples use `/srv/plex/config` as Plex's `/config` directory, a compose project in
`/srv/plex` with a service `plex` and a service `postgres`, and an env file `/srv/plex/plex.env`:

```sh
# /srv/plex/plex.env (the PLEX_PG_* names plex-postgresql uses work for pgplex too)
PLEX_PG_HOST=postgres
PLEX_PG_PORT=5432
PLEX_PG_DATABASE=plex
PLEX_PG_USER=plex
PLEX_PG_PASSWORD=change-me
```

pgplex does not read `PLEX_PG_SCHEMA`. If your plex-postgresql used a schema other than `plex`,
pass its name with `--src-schema` (step 3). That schema is then kept as it is, not renamed: use
`-n NAME` in the backup below and expect no `plex_plexpg` afterwards.

### Make a backup

Stop Plex, then save plex-postgresql's schema and its files:

```sh
cd /srv/plex
docker compose stop plex
docker compose exec -T postgres pg_dump -U plex -d plex -n plex -Fc | sudo tee /srv/plex/plexpg-backup.dump >/dev/null
sudo cp -a "/srv/plex/config/Library/Application Support/Plex Media Server/Plug-in Support/Databases" \
  /srv/plex/databases-backup
```

The dump does not hold the `pg_trgm` extension. To restore it into an empty database, create the
schema and the extension first:

```sh
docker compose exec -T postgres psql -U plex -d plex -c 'CREATE SCHEMA plex; CREATE EXTENSION pg_trgm WITH SCHEMA plex'
docker compose exec -T postgres pg_restore -U plex -d plex --no-owner < /srv/plex/plexpg-backup.dump
```

pg_restore then reports `schema "plex" already exists`. That error is expected; any other error
is not.

### Optional: rehearse on a copy

`test/rehearse.sh` runs the whole migration on a copy of your data in an isolated Docker network.
Plex Media Server never runs on that data. It needs bash, a `python` command (Python 3), curl,
unzip, sha256sum, and `dist/libsqlite3.so` plus `dist/pgplex-migrate` in the checkout. Unless you
run it with `CI=1`, it downloads a pinned check tool from GitHub. The dump from the backup step
works as input. Keep it outside the repository:

```sh
cd ~/pgplex
test/rehearse.sh plexpg /srv/plex/plexpg-backup.dump
CI=1 test/rehearse.sh plexpg /srv/plex/plexpg-backup.dump   # without the download
```

It compares every copied column with plex-postgresql's, runs `integrity_check` and Plex's
recorded queries through pgplex, and exports back to SQLite. It ends with `0 failure(s)` and
removes its data. With `--keep` the data stays; `test/rehearse.sh --clean` removes it.

## Steps

1. **Stop Plex and keep PostgreSQL running.**

   ```sh
   cd /srv/plex
   docker compose stop plex
   docker compose up -d postgres
   ```

   Also close other connections to the database, such as an open `psql` or an admin tool.
   The migration refuses while any other client is connected.

2. **Find the Docker network** that reaches PostgreSQL. For compose it is usually
   `<project>_default`:

   ```sh
   docker network ls
   ```

3. **Run the migration** from the repository checkout:

   ```sh
   cd ~/pgplex
   scripts/migrate-plexpg-to-pgplex.sh --config /srv/plex/config --env-file /srv/plex/plex.env --network plex_default
   ```

   Give `--config` as an absolute path: the script mounts it into the container.

   - If Plex is still running, the script stops. Add `--stop-plex` to let it stop the containers
     that can write Plex's Databases directory. They stay stopped.
   - Options after `--` go to `pgplex-migrate`. For a plex-postgresql schema with another name:
     `... --network plex_default -- --src-schema myschema`. Add `--verbose` for more output.

   The tool first starts this image's Plex once on an empty temporary directory (no user data) to
   get Plex's own table layout. Then it checks the versions, copies the data, and checks the row
   counts.

4. **Switch the compose service to pgplex.** Use the stock linuxserver image with the library
   mounted over Plex's own:

   ```yaml
   services:
     plex:
       image: lscr.io/linuxserver/plex:1.43.6.11212-fa660d0cd-ls338
       env_file: plex.env
       environment:
         - VERSION=docker
       volumes:
         - /srv/plex/config:/config
         - /srv/plex/pgplex/libsqlite3.so:/usr/lib/plexmediaserver/lib/libsqlite3.so:ro
   ```

   Or use the prebuilt image `ghcr.io/lischetzke/pgplex:1.43.6.11212` without the extra mount. It
   follows the newest release for this Plex; to pin one, use `:1.43.6.11212-<release tag>`.
   Keep your other settings (`PUID`, `PGID`, `TZ`, media mounts, ports).
   - Remove the `/source-db` mount and `PLEX_SQLITE_SOURCE`. They belong to plex-postgresql.
   - `PLEX_PG_SCHEMA` can stay. pgplex ignores it.
   - Keep `VERSION=docker`. Never use `VERSION=latest`: a Plex update that pgplex was not built
     for can break it.

5. **Start Plex.**

   ```sh
   cd /srv/plex
   docker compose up -d plex
   ```

   If the log in [Check that it worked](#check-that-it-worked) has no `PostgreSQL routing on`
   line (it says `off`, or the log is missing), stop Plex at once. Check the `libsqlite3.so`
   mount and the `PLEX_PG_*` settings before you open Plex Web.

## Check that it worked

The migration output (each line starts with the elapsed time) should contain:

```
renamed plex-postgresql's schema plex to plex_plexpg (kept as a backup)
library: plex-postgresql schema plex_plexpg -> schema plex
  verified: row counts match
  kept the previous file as .../com.plexapp.plugins.library.db.plexpg-<time>
blobs: plex-postgresql schema plex_plexpg -> schema plex_blobs
  verified: row counts match
  kept the previous file as .../com.plexapp.plugins.library.blobs.db.plexpg-<time>
done
```

A long-lived library may also show `N older migration(s) only in the source: Plex no longer
creates them, they are kept`. That is fine.

The Databases directory now holds, for both files:

- `com.plexapp.plugins.library.db`: the new pgplex shadow
- `com.plexapp.plugins.library.db.plexpg-<time>`: plex-postgresql's file
- `com.plexapp.plugins.library.db.plexpg-<time>.plex-pg-shadow`: its marker, moved along with it

`<time>` is UTC, like `20261219T101500Z`. The library and blobs files can differ by a few seconds.

In PostgreSQL, `\dn` lists `plex`, `plex_blobs`, `pgplex` (pgplex's runtime functions) and
`plex_plexpg`:

```sh
docker compose exec postgres psql -U plex -d plex -c '\dn'
```

After Plex starts, pgplex's log shows that it routes to PostgreSQL and has no errors:

```sh
sudo grep -E 'PostgreSQL routing on|connected library schema=plex' /srv/plex/config/pgplex/pgplex.log
sudo grep -c '"lvl":"error"' /srv/plex/config/pgplex/pgplex.log
docker compose exec plex "/usr/lib/plexmediaserver/Plex SQLite" \
  "/config/Library/Application Support/Plex Media Server/Plug-in Support/Databases/com.plexapp.plugins.library.db" \
  "PRAGMA integrity_check"
```

The last command checks the PostgreSQL side as well and prints `ok`. Then open Plex Web: your
libraries, watched states and search should be as before.

## If something goes wrong

If an earlier run printed `done`, or a `com.plexapp.plugins.library.db.plexpg-<time>` file exists
in the Databases directory, the migration is finished. Do not run it again and never use
`--force`: it drops schema `plex` and every change made under pgplex.

| Message | What to do |
|---|---|
| `Plex is running: container(s) NAME can write its database directory.` | Stop Plex, or run again with `--stop-plex`. |
| `N other connection(s) to this database (NAMES): stop Plex first` | Something still uses the database: Plex on another host, `psql`, an admin tool. Stop it. |
| `... is in use (its -wal file stays after closing): stop Plex first` | A process still has the file open. Stop Plex. |
| `pgplex-migrate not found at ...` | Put it at `dist/pgplex-migrate` or pass `--migrate PATH`. |
| `plex-postgresql's database lacks N migration(s) of this image's Plex VERSION (...): run this Plex version with plex-postgresql first, or use the matching pgplex release` | Your plex-postgresql runs an older Plex than this pgplex. Use the pgplex release built for the Plex your plex-postgresql runs (the release title names it), with the guide in that release's tag. Or, once plex-postgresql has an image with this Plex version, update it, start it once, stop it, and run again. |
| `plex-postgresql's database comes from a Plex newer than this image's VERSION (N newer or unknown migration(s): ...): use the matching pgplex release` | Your Plex is newer than this pgplex. Wait for a pgplex release for your Plex version. Do not downgrade. |
| `schema plex has no plex-postgresql tables` | If `\dn` shows `plex_plexpg`, an earlier run renamed it: run again with `-- --src-schema plex_plexpg` (see below the table for `--only` and `--force`). Otherwise it is the wrong database or schema: check `PLEX_PG_DATABASE`, or pass `-- --src-schema NAME`. |
| `schema plex_plexpg already exists; drop it or pass --src-schema plex_plexpg` | A `plex_plexpg` from an earlier migration still exists. Rename it aside, for example `ALTER SCHEMA plex_plexpg RENAME TO plex_plexpg_old`, and run again. Do not pass `--src-schema plex_plexpg`: that would migrate the old backup. |
| `schema plex already holds pgplex data; --force replaces it` | Only if no `com.plexapp.plugins.library.db.plexpg-*` file exists: run again with `-- --src-schema plex_plexpg --force`. |
| `schema plex_blobs already holds pgplex data; --force replaces it` | Only if no `com.plexapp.plugins.library.blobs.db.plexpg-*` file exists: run again with `-- --src-schema plex_plexpg --only blobs --force`. |
| `schema plex holds tables that pgplex did not create; choose another PGPLEX_PG_SCHEMA` | You passed `--src-schema NAME`, but a schema `plex` with other tables exists. Rename that `plex` aside first. |
| `verification failed` (after `MISMATCH` lines) | Nothing was swapped for that file. Keep the output and open an issue. |

The version checks run before anything is renamed or copied. Each file is swapped only after its
data was copied and the row counts match. If the library finished (`kept the previous file as ...`)
and blobs failed, fix the cause and run only blobs:
`... -- --src-schema plex_plexpg --only blobs` (with `--force` only as the table says).

### Never start the old plex-postgresql image on the migrated files

The Databases directory now holds pgplex shadows, and plex-postgresql's markers moved with its
old files. If you start the plex-postgresql image again, it stops before it touches PostgreSQL. Its
log says `SQLite source is the shadow destination`. The container keeps running, but Plex does not
start. Nothing has changed: stop it and start the pgplex image. To go back for real, see
[Undo](#undo).

### The `pg_trgm` extension

plex-postgresql created the `pg_trgm` extension in its own schema, so it now lives in
`plex_plexpg`. pgplex does not need it. If you remove `plex_plexpg` later, do not run
`DROP SCHEMA plex_plexpg CASCADE` first: that drops the extension together with every index that
uses it. Move it out first:

```sh
docker compose exec postgres psql -U plex -d plex -c 'ALTER EXTENSION pg_trgm SET SCHEMA public'
```

## Undo

- **Keep what changed under pgplex:** follow [pgplex-to-plexpg.md](pgplex-to-plexpg.md).
- **Throw away what changed under pgplex:** follow
  [Way 2](pgplex-to-plexpg.md#way-2-throw-away-what-changed-under-pgplex).

To use SQLite instead of either, see [pgplex-to-sqlite.md](pgplex-to-sqlite.md).
