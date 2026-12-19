# Migrate an existing Plex (SQLite) to pgplex

> **Status: in development.** Do not use pgplex on a library you care about yet. The migration
> keeps your original files, and pgplex never deletes PostgreSQL data without `--force`.

This guide moves a stock Plex Media Server that stores its library in SQLite onto pgplex.
`scripts/migrate-sqlite-to-pgplex.sh` copies both databases (`com.plexapp.plugins.library.db` and
`com.plexapp.plugins.library.blobs.db`) into PostgreSQL, checks every table by content hash, and
replaces each file with a schema-only "shadow". You then start Plex with pgplex. Use this guide if
your server already has a library. For a new server, see [fresh-install.md](fresh-install.md).
If you run plex-postgresql today, see [plexpg-to-pgplex.md](plexpg-to-pgplex.md) instead.

The examples use these names. Change them to match your setup:

| Example | Meaning |
|---|---|
| `/srv/plex` | directory with your compose file (compose project `plex`, network `plex_default`) |
| `/srv/plex/config` | mounted as `/config` in the `plex` service |
| `/srv/plex/plex.env` | connection settings, including `PLEX_PG_PASSWORD` |
| `postgres` | the PostgreSQL service in the same compose project |
| `~/pgplex` | a checkout of the pgplex repository |

## Before you start

- **amd64 only, one Plex version.** This pgplex release is built for Plex `1.43.6.11212`
  (`lscr.io/linuxserver/plex:1.43.6.11212-fa660d0cd-ls338`). Check the version in Plex Web under
  Settings > General. Do not migrate a server that runs a different version.
- **PostgreSQL** runs as service `postgres` with a database `plex` and a user `plex` that may
  create schemas. It must be PostgreSQL 15 or newer, built with ICU (the official `postgres`
  images are). The tests use `postgres:18-alpine`. It needs the `pg_isready` healthcheck from
  [fresh-install.md](fresh-install.md), which shows how to add it.
- **A checkout of the repository** on the Docker host, at the tag of the
  [release](https://github.com/lischetzke/pgplex/releases) that matches the image you run (the
  newest one, unless you pin the image). Then `scripts/` and `third_party/versions.env` match the
  binaries:

  ```sh
  git clone https://github.com/lischetzke/pgplex.git ~/pgplex
  cd ~/pgplex && git checkout <release tag>
  ```

- **`libsqlite3.so` and `pgplex-migrate`** from the same release. Check them and put them where
  the scripts look:

  ```sh
  mkdir -p ~/pgplex/dist && cd ~/pgplex/dist
  for f in libsqlite3.so pgplex-migrate SHA256SUMS; do
      curl -fLO "https://github.com/lischetzke/pgplex/releases/download/<release tag>/$f"
  done
  sha256sum -c SHA256SUMS && chmod +x pgplex-migrate
  sudo mkdir -p /srv/plex/pgplex && sudo cp libsqlite3.so /srv/plex/pgplex/libsqlite3.so
  ```

  Or build both into `~/pgplex/dist/` with `./build.sh`. The scripts look for
  `~/pgplex/dist/pgplex-migrate`; pass another one with `--migrate /absolute/path`. The
  `--config` path must also be absolute.
- **Disk space.** The migration writes a full copy of each database next to it before it empties
  that copy into a shadow. PostgreSQL needs room for the whole library as well.
- **Time.** As a rough guide, a 3.3 GB library (with its WAL) took about 16 minutes on Docker
  Desktop. A Linux host is usually faster.

Create `/srv/plex/plex.env`, owned by the user who runs the scripts, with mode 600. Write the
values without quotes, because `docker run --env-file` keeps quotes as part of the value:

```sh
PLEX_PG_HOST=postgres
PLEX_PG_PORT=5432
PLEX_PG_DATABASE=plex
PLEX_PG_USER=plex
PLEX_PG_PASSWORD=change-me
```

## Steps

1. Stop Plex. Leave PostgreSQL running.

   ```sh
   cd /srv/plex
   docker compose stop plex
   docker compose up -d --wait postgres
   ```

   The backup in step 2 needs Plex stopped, so stop it here. The script option `--stop-plex`
   (step 4) would stop every container that can write the `Databases` directory, too late for it.

2. Back up the databases while Plex is stopped:

   ```sh
   sudo cp -a "/srv/plex/config/Library/Application Support/Plex Media Server/Plug-in Support/Databases" \
       /srv/plex/backup-before-pgplex
   ```

3. Optional: rehearse the migration on that copy first. See [Rehearse offline](#rehearse-offline-optional).

4. Run the migration:

   ```sh
   cd ~/pgplex
   scripts/migrate-sqlite-to-pgplex.sh --config /srv/plex/config \
       --env-file /srv/plex/plex.env --network plex_default
   ```

   The script runs `pgplex-migrate` inside the pinned Plex image, so the first run pulls that
   image. If your compose network has another name, find it with `docker network ls`.

   Options added after `--` at the end of that command go to `pgplex-migrate`, for example `-- --verbose`:

   - `--only library` or `--only blobs`: migrate one of the two files.
   - `--coerce`: convert values that do not fit their column type, and report them.
   - `--force`: replace a schema that already holds pgplex data. Read the warning below first.
   - `--verbose`: print the row count of every table.

5. Switch the `plex` service to pgplex. Keep your other settings (`PUID`, `PGID`, `TZ`, media
   mounts). Either keep the stock image and mount the library:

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
       depends_on:
         postgres:
           condition: service_healthy
   ```

   or use the prebuilt image, which already contains the library and sets `VERSION=docker`:

   ```yaml
   services:
     plex:
       image: ghcr.io/lischetzke/pgplex:1.43.6.11212
       env_file: plex.env
       volumes:
         - /srv/plex/config:/config
       depends_on:
         postgres:
           condition: service_healthy
   ```

   That tag follows the newest release for this Plex. To stay on one release, use
   `:1.43.6.11212-<release tag>` instead.

   Never use `VERSION=latest`. A Plex update that pgplex was not built for can break it.

6. Start Plex:

   ```sh
   cd /srv/plex
   docker compose up -d plex
   ```

## What the migration leaves behind

In the `Databases` directory:

- `com.plexapp.plugins.library.db` and `com.plexapp.plugins.library.blobs.db` are now **shadows**.
  They hold Plex's schema and a few local tables, but none of the library rows. The rows are in
  PostgreSQL. A shadow is much smaller than the original. Do not run Plex on a shadow without pgplex.
- `com.plexapp.plugins.library.db.pre-pgplex-<time>` and
  `com.plexapp.plugins.library.blobs.db.pre-pgplex-<time>` are your **original files**, unchanged.
  `<time>` is UTC, for example `20261219T101500Z`. Their `-wal` and `-shm` files, if any, were
  moved along as `...pre-pgplex-<time>-wal` and `...pre-pgplex-<time>-shm`.

In PostgreSQL: schema `plex` (library), schema `plex_blobs` (blobs) and schema `pgplex` (helper
functions).

Plex's own scheduled backup now copies only the shadows. Back up PostgreSQL with `pg_dump`:

```sh
docker compose exec -T postgres pg_dump -U plex -Fc plex | sudo tee /srv/plex/plex-pg.dump >/dev/null
```

Also copy the two shadow files from the `Databases` directory while Plex is stopped. They hold
local tables that are not in PostgreSQL.

## Check that it worked

1. The script prints no `ERROR:` and none of the refusals listed under
   [If something goes wrong](#if-something-goes-wrong). For each database it prints
   `verified: every table matches` and `kept the previous file as ...pre-pgplex-<time>`. The last
   line ends in `done`.
2. The kept originals are there:

   ```sh
   ls "/srv/plex/config/Library/Application Support/Plex Media Server/Plug-in Support/Databases"
   ```

3. The schemas exist:

   ```sh
   docker compose exec postgres psql -U plex -d plex -c '\dn'
   ```

4. pgplex logs to `/srv/plex/config/pgplex/pgplex.log` (JSON lines). After Plex starts, look for
   `PostgreSQL routing on` and `connected library schema=plex`:

   ```sh
   sudo grep -E 'PostgreSQL routing|connected (library|blobs)' /srv/plex/config/pgplex/pgplex.log | tail -5
   ```

   Errors also appear in `docker compose logs plex`.
5. Plex's integrity check covers the PostgreSQL side too. Both commands must print `ok`:

   ```sh
   D="/config/Library/Application Support/Plex Media Server/Plug-in Support/Databases"
   docker compose exec plex "/usr/lib/plexmediaserver/Plex SQLite" "$D/com.plexapp.plugins.library.db" 'PRAGMA integrity_check'
   docker compose exec plex "/usr/lib/plexmediaserver/Plex SQLite" "$D/com.plexapp.plugins.library.blobs.db" 'PRAGMA integrity_check'
   ```

6. Open Plex Web. Your libraries, watched state and search work as before.

## Rehearse offline (optional)

`test/rehearse.sh` runs the same migration on a copy of your files, with its own PostgreSQL on an
internal Docker network without internet access. It never starts Plex Media Server on the data and
never writes to the input. It then replays Plex's recorded queries through pgplex, compares the
answers with the original, and exports back to SQLite.

It needs bash, Docker compose, a `python` command (Python 3), and both release files in
`~/pgplex/dist/`. The input directory must hold `com.plexapp.plugins.library.db` and
`com.plexapp.plugins.library.blobs.db` (with their `-wal` files, if any) of a stopped Plex. You
must be able to read them, and it must not be inside the checkout:

```sh
sudo cp -r /srv/plex/backup-before-pgplex ~/plex-rehearsal && sudo chown -R "$USER" ~/plex-rehearsal
cd ~/pgplex
test/rehearse.sh sqlite ~/plex-rehearsal
```

When all checks pass it prints `=== 0 failure(s)`, then removes its copy. Add `--keep` at the end
to keep it. After a failure the copy is kept; remove it with `test/rehearse.sh --clean`.
Its last check downloads an external tool with `curl`, `sha256sum` and `unzip`; set `CI=1` before
the command to skip that check.

## If something goes wrong

The migration works in one transaction per database. A file is replaced only after its data has
been verified. Each line from `pgplex-migrate` starts with a time stamp such as `[   12.34s]`;
its errors carry `ERROR:` after it. The script's own refusals (the first and fourth rows below)
have no `ERROR:`.

| Message | What to do |
|---|---|
| `Plex is running: container(s) NAME can write its database directory.` | Stop those containers, or rerun with `--stop-plex`. Read-only mounts do not count. |
| `... is in use (its -wal file stays after closing): stop Plex first` | Something still has the file open, for example Plex on another host. Stop it. |
| `N other connection(s) to this database (NAMES): stop Plex first` | Close every other client of database `plex`: Plex, `psql`, admin tools. |
| `pgplex-migrate not found at PATH (run ./build.sh)` | Put the release's `pgplex-migrate` at `dist/pgplex-migrate`, or pass `--migrate PATH`. |
| `no PostgreSQL configured: set PGPLEX_PG_HOST ...` | Pass `--env-file`, or check that the file sets `PLEX_PG_HOST`. |
| `cannot connect to PostgreSQL: ...` | Check `--network`, the password, and that `postgres` is running. |
| `... is a plex-postgresql shadow, not the library: use plexpg-to-pgplex` | These files belong to plex-postgresql. Follow [plexpg-to-pgplex.md](plexpg-to-pgplex.md). |
| `schema plex holds tables that pgplex did not create; choose another PGPLEX_PG_SCHEMA` | Another tool (often plex-postgresql) uses that schema. Use another database, or see [plexpg-to-pgplex.md](plexpg-to-pgplex.md). |
| `... fails integrity_check: repair it first` | The SQLite file is damaged. Repair it or restore a Plex backup, then run again. Nothing was changed. |
| `N value(s) in TABLE do not fit their PostgreSQL column type; rerun with --coerce ...` | The lines `BAD VALUE table.column (rowid N): ...` show them. Rerun with `-- --coerce`. Non-numbers in number columns become NULL and fractions are rounded. Only the first 50 values are logged, as `BAD VALUE ...` or `coerced ...`. If the other database already finished, see [Only one database finished](#only-one-database-finished). |
| `schema plex already holds pgplex data; --force replaces it` | See below. |
| `verification failed: PATH was left unchanged` | The file was not replaced. Keep the output and report it. A rerun needs `--force`. If the other database already finished, see [Only one database finished](#only-one-database-finished). |

### Only one database finished

The library is migrated first, then blobs. If blobs failed, the library file is already a shadow
and schema `plex` holds its data. Rerun for the failed one only, for example `-- --only blobs`,
`-- --only blobs --force` or `-- --only blobs --coerce`. Never use `--force` on a file that is
already a shadow.

### `--force` warning

`--force` drops the existing pgplex schema and copies whatever file is in
place now. If that file is already a shadow, PostgreSQL ends up empty. Use `--force` only when the
file in place is a complete SQLite library, for example after you restored the originals.

### Plex does not start after the switch

If `docker compose logs plex` shows
`pgplex: com.plexapp.plugins.library.db contains data (... rows, table ...) but PostgreSQL schema "plex" is empty. Run pgplex-migrate sqlite-to-pgplex first.`,
Plex was started with pgplex before the migration. Stop Plex and run step 4.

## Undo

**Keep what changed under pgplex.** Write the PostgreSQL data back into complete SQLite files with
`scripts/migrate-pgplex-to-sqlite.sh`, then switch back to the stock image. See
[pgplex-to-sqlite.md](pgplex-to-sqlite.md).

**Throw away what changed under pgplex.** Put the originals back:

1. Stop Plex: `docker compose stop plex`.
2. Look at the kept files first. The library and the blobs file have different `<time>` values,
   because each is kept when its own migration finishes:

   ```sh
   cd "/srv/plex/config/Library/Application Support/Plex Media Server/Plug-in Support/Databases"
   ls *.pre-pgplex-*
   ```

   Then move the shadows aside and rename the newest original of each file. The loop stops if an
   original is missing (repeat by hand for `-wal` and `-shm` files if present):

   ```sh
   for f in com.plexapp.plugins.library.db com.plexapp.plugins.library.blobs.db; do
       k=$(ls "$f".pre-pgplex-* | grep -v -- '-wal$\|-shm$' | tail -1)
       [ -f "$k" ] || { echo "no kept original for $f"; break; }
       sudo mv "$f" "$f.pgplex-shadow-unused" && sudo mv "$k" "$f"
   done
   ```

3. In your compose file, go back to the stock image without the `libsqlite3.so` mount and without
   `env_file: plex.env`. Then `docker compose up -d plex`.

The PostgreSQL schemas stay. Do not start Plex with pgplex again until you have run step 4 with
`-- --force` on the restored SQLite files. Otherwise pgplex uses the old PostgreSQL data and
ignores the restored files.
