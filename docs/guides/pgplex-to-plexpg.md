# Move pgplex back to plex-postgresql

Use this guide to run your library on [plex-postgresql](https://github.com/cgnl/plex-postgresql)
again after running it on pgplex. There are two ways:

- **Keep what changed under pgplex** (watched state, new items, settings). pgplex writes your data
  back into complete SQLite files, and plex-postgresql imports them into an empty schema.
  This works whether you came to pgplex from plex-postgresql or from plain SQLite.
- **Throw away what changed under pgplex.** You go back to the plex-postgresql schema and files that
  [plexpg-to-pgplex](plexpg-to-pgplex.md) kept. This only works if you came from plex-postgresql.

> **Status: in development.** Do not point pgplex at a library you care about yet. Every step
> below keeps the previous data, and pgplex never deletes PostgreSQL data without `--force`.

> [!WARNING]
> plex-postgresql imports a SQLite library only from a separate mount at `/source-db`, and only
> into an empty schema. **That mount must be there on the first start of the plex-postgresql
> image.** If the SQLite files stay in Plex's Databases directory, plex-postgresql logs
> `SQLite source is the shadow destination` and Plex does not start.

## Before you start

- Docker compose, with a PostgreSQL service `postgres` and a Plex service `plex` that runs pgplex
  (the stock linuxserver image with the `libsqlite3.so` mount, or `ghcr.io/lischetzke/pgplex:1.43.6.11212`).
- The examples use `/srv/plex/config` as Plex's `/config` and an env file `/srv/plex/plex.env`
  next to the compose file:

  ```sh
  PLEX_PG_HOST=postgres
  PLEX_PG_DATABASE=plex
  PLEX_PG_USER=plex
  PLEX_PG_PASSWORD=change-me
  ```

- For the "keep" way: `git clone https://github.com/lischetzke/pgplex.git ~/pgplex` and check out the tag of
  the release your image comes from, so `scripts/` and `third_party/versions.env` match the binaries.
  Download `libsqlite3.so`, `pgplex-migrate` and `SHA256SUMS` from that
  [release](https://github.com/lischetzke/pgplex/releases) into `dist/` in the checkout, check them
  with `sha256sum -c SHA256SUMS` and make the tool executable (`chmod +x pgplex-migrate`). Or run
  `./build.sh`: it writes `dist/`. To keep `pgplex-migrate` elsewhere, pass its absolute path with
  `--migrate /path/to/pgplex-migrate`.
- For the "keep" way: a plex-postgresql image that runs the same Plex version as your pgplex
  (1.43.6.11212 for this guide). Plex databases cannot be downgraded, and the migration does not
  check this for you. Once your library has run on a Plex that no plex-postgresql image has, you
  cannot take it back to plex-postgresql with your changes; use the "throw away" way or
  [pgplex-to-sqlite.md](pgplex-to-sqlite.md) instead. If you never updated Plex after moving to
  pgplex, follow this guide in the tag of the pgplex release you run.
  On 2026-12-19, plex-postgresql v1.3.28 (its newest release) runs Plex 1.43.5.11079.
- Make a backup. Stop Plex, then:

  ```sh
  cd /srv/plex
  docker compose stop plex
  docker compose exec -T postgres pg_dump -U plex -d plex -Fc > plex-before-plexpg.pgdump
  sudo tar -C "/srv/plex/config/Library/Application Support/Plex Media Server/Plug-in Support" \
      -czf databases-before-plexpg.tgz Databases
  ```

- Write down a number to compare later:

  ```sh
  docker compose exec -T postgres psql -U plex -d plex -tAc "SELECT count(*) FROM plex.metadata_items"
  ```

## Way 1: keep what changed under pgplex

### 1. Export and park the pgplex schemas

```sh
cd ~/pgplex
scripts/migrate-pgplex-to-plexpg.sh --config /srv/plex/config --env-file /srv/plex/plex.env \
    --network plex_default --stop-plex
```

- `--config`, `--env-file` and `--migrate` must be absolute paths on the Docker host. Docker takes a
  relative `--config` or `--migrate` as a volume name, and reads `--env-file` relative to the checkout.
- `--network` is the Docker network that reaches `postgres` (`<compose project>_default`).
- `--stop-plex` stops every running container that can write Plex's Databases directory. They stay
  stopped. Leave it out if you stopped Plex yourself.

The script runs `pgplex-migrate pgplex-to-sqlite --park`. For each database it:

1. writes the PostgreSQL data into a new SQLite file and checks every table by content hash,
2. lets Plex's own SQLite rebuild the full-text indexes and run `integrity_check`,
3. keeps the pgplex shadow as `com.plexapp.plugins.library.db.pgplex-shadow-<time>` (and the same
   for `.blobs.db`) and puts the complete file in its place,
4. renames the schemas: `plex` to `plex_pgplex_<time>` and `plex_blobs` to `plex_blobs_pgplex_<time>`.
   The library and blobs times differ by as long as the blobs export took. A file's
   `.pgplex-shadow-<time>` and its schema's `_pgplex_<time>` can also differ by a second. Read
   each one from `ls` and the schema list.

A 3.3 GB library took about 12 minutes on Docker Desktop. Expect minutes, not seconds.

### 2. Move the two files into a source directory

Move only the two `.db` files. Leave everything else where it is.

```sh
DB="/srv/plex/config/Library/Application Support/Plex Media Server/Plug-in Support/Databases"
sudo mkdir -p /srv/plex/source-db
sudo mv "$DB/com.plexapp.plugins.library.db" "$DB/com.plexapp.plugins.library.blobs.db" /srv/plex/source-db/
```

### 3. Make sure plex-postgresql's schema name is free

plex-postgresql reads its schema from `PLEX_PG_SCHEMA` (pgplex never reads that variable). The
schema it names must not exist yet. List the schemas:

```sh
cd /srv/plex
docker compose exec -T postgres psql -U plex -d plex -tAc \
    "SELECT nspname FROM pg_namespace WHERE nspname LIKE 'plex%' ORDER BY 1"
```

With `PLEX_PG_SCHEMA=plex`, `plex` must not be in the list. After step 1 it is gone: pgplex's data is
now in `plex_pgplex_<time>`. If you came from plex-postgresql, its old schema is still there as
`plex_plexpg`. That is fine: it is a backup and plex-postgresql does not read it.

If you use another `PLEX_PG_SCHEMA` and that schema still exists, rename it aside first, for
example `ALTER SCHEMA myschema RENAME TO myschema_old`.

### 4. Switch the compose service to plex-postgresql

Remove the `libsqlite3.so` mount (or the pgplex image), add the `/source-db` mount and set
`PLEX_SQLITE_SOURCE`. Change only these keys; keep your ports, media volumes and other settings:

```yaml
services:
  plex:
    image: ghcr.io/cgnl/plex-postgresql-linuxserver:<tag>   # the plex-postgresql release with your Plex version
    env_file: /srv/plex/plex.env
    # ... your ports, media volumes and other settings
    environment:
      - PUID=1000
      - PGID=1000
      - VERSION=docker
      - PLEX_PG_PORT=5432
      - PLEX_PG_SCHEMA=plex
      - PLEX_SQLITE_SOURCE=/source-db/com.plexapp.plugins.library.db
    volumes:
      - /srv/plex/config:/config
      - /srv/plex/source-db:/source-db   # must be there on the first start
```

Check plex-postgresql's own documentation on whether to keep `PLEX_SQLITE_SOURCE` after the import.

### 5. Start it

```sh
cd /srv/plex
docker compose up -d plex
docker compose logs -f plex
```

plex-postgresql imports both files into the empty schema, then starts Plex.

## Way 2: throw away what changed under pgplex

This follows [Going back to plex-postgresql](../../README.md#going-back-to-plex-postgresql). It needs
what [plexpg-to-pgplex](plexpg-to-pgplex.md) kept: the schema `plex_plexpg` and, in the Databases
directory, `com.plexapp.plugins.library.db.plexpg-<time>` and
`com.plexapp.plugins.library.db.plexpg-<time>.plex-pg-shadow` (and the same for `.blobs.db`).

If plexpg-to-pgplex did not log `renamed plex-postgresql's schema plex to plex_plexpg`, your
plex-postgresql schema had another name and is still there unchanged: skip the last rename below.

1. Stop Plex: `cd /srv/plex && docker compose stop plex`.
2. Rename the schemas. Pick any `<time>`; lower case, like pgplex's own names:

   ```sh
   docker compose exec -T postgres psql -U plex -d plex -v ON_ERROR_STOP=1 <<'SQL'
   BEGIN;
   ALTER SCHEMA plex RENAME TO plex_pgplex_20261219t120000z;
   ALTER SCHEMA plex_blobs RENAME TO plex_blobs_pgplex_20261219t120000z;
   ALTER SCHEMA plex_plexpg RENAME TO plex;
   COMMIT;
   SQL
   ```

   If `pg_trgm` is still in `plex_plexpg`, the rename moves it back to `plex`. If you moved it to
   `public` (as [plexpg-to-pgplex](plexpg-to-pgplex.md#the-pg_trgm-extension) suggests), move it
   back, then check with `\dx pg_trgm`:

   ```sh
   docker compose exec -T postgres psql -U plex -d plex -c "ALTER EXTENSION pg_trgm SET SCHEMA plex"
   docker compose exec -T postgres psql -U plex -d plex -c '\dx pg_trgm'
   ```
3. Put plex-postgresql's files and markers back. The library and blobs `<time>` values can differ:
   check with `ls`.

   ```sh
   cd "/srv/plex/config/Library/Application Support/Plex Media Server/Plug-in Support/Databases"
   ls -l com.plexapp.plugins.library*
   NOW=$(date -u +%Y%m%dT%H%M%SZ)
   for pair in com.plexapp.plugins.library.db:20261201T100000Z com.plexapp.plugins.library.blobs.db:20261201T100001Z; do
       db=${pair%%:*} t=${pair#*:}
       [ -e "$db.plexpg-$t" ] && [ -e "$db.plexpg-$t.plex-pg-shadow" ] || { echo "missing $db.plexpg-$t"; break; }
       sudo mv "$db" "$db.pgplex-shadow-$NOW" &&    # pgplex's shadow, kept
       sudo mv "$db.plexpg-$t" "$db" &&
       sudo mv "$db.plexpg-$t.plex-pg-shadow" "$db.plex-pg-shadow" || break
   done
   ```

4. Switch the image back to plex-postgresql with your old settings (no `/source-db` needed here),
   and start it: `cd /srv/plex && docker compose up -d plex`.

## Check that it worked

- Way 1 only: for each database, pgplex-migrate logs `renamed schema plex to plex_pgplex_<time>`
  (and `plex_blobs` to `plex_blobs_pgplex_<time>`) and
  `... is a complete SQLite database again; the PostgreSQL data was kept`. It then logs `done`,
  and the script prints
  `Done. Move com.plexapp.plugins.library.db and .blobs.db out of the Databases directory, ...`.
- `docker compose logs plex` does **not** contain `SQLite source is the shadow destination`, and
  Plex answers on port 32400.
- Way 1: the count matches the one you wrote down. Way 2: it can be lower by the items added under
  pgplex.

  ```sh
  docker compose exec -T postgres psql -U plex -d plex -tAc "SELECT count(*) FROM plex.metadata_items"
  ```

- In the Plex web app, your libraries, watched state and search are there.

## If something goes wrong

| Message | What to do |
|---|---|
| `Plex is running: container(s) ... can write its database directory.` | Stop Plex, or run the script again with `--stop-plex`. |
| `still running after docker stop: ...` | Stop that container by hand, then run the script again. |
| `pgplex-migrate not found at ... (run ./build.sh)` | Put `pgplex-migrate` at `dist/pgplex-migrate`, or pass its absolute path with `--migrate`. |
| `N other connection(s) to this database (...): stop Plex first` | Something is still connected: Plex on another host, or an open `psql`. Close it. |
| `... is in use (its -wal file stays after closing): stop Plex first` | A Plex process still has the file open. Stop it. |
| `schema plex holds no pgplex data` | The schema was already parked (the script ran before) or `PGPLEX_PG_SCHEMA` points elsewhere. Check the schema list. If only blobs is left, run the script again with `-- --only blobs`. |
| `... (the pgplex shadow) not found` | `--config` points to the wrong directory, or step 2 already moved the files to `/srv/plex/source-db`: the export is done, go on with step 3. |
| `verification failed: ... was left unchanged` / `... fails integrity_check after the rebuild` | Nothing was swapped. Run again with `-- --verbose` and report the output. |
| plex-postgresql logs `SQLite source is the shadow destination` | The files were not moved, or `/source-db` was not mounted on that start. Stop the container, do steps 2 to 4 of Way 1, start again. Nothing has changed in PostgreSQL. |

To check the files and schemas without changing anything, run `pgplex-migrate check` in the
pinned Plex image, from the repository checkout:

```sh
docker run --rm --entrypoint "" -v /srv/plex/config:/config \
    -v "$PWD/dist/pgplex-migrate:/usr/local/bin/pgplex-migrate:ro" \
    --env-file /srv/plex/plex.env --network plex_default \
    lscr.io/linuxserver/plex:1.43.6.11212-fa660d0cd-ls338 /usr/local/bin/pgplex-migrate check
```

It prints `library: ok` and `blobs: ok`, or `PROBLEMS FOUND`. It only checks files still in the
Databases directory and schemas still named `plex` and `plex_blobs`. Run it before step 2: after
that it checks nothing and still prints `ok`. See also
[Migration](../../README.md#migration).

## Undo

**Before plex-postgresql has started** (Way 1): put the pgplex files and schemas back.

Replace the example times with yours. File and schema times can differ by a second, so read the
file times from `ls` and the schema times from the schema list:

```sh
DB="/srv/plex/config/Library/Application Support/Plex Media Server/Plug-in Support/Databases"
( for pair in com.plexapp.plugins.library.db:20261219T120000Z com.plexapp.plugins.library.blobs.db:20261219T120400Z; do
    db=${pair%%:*} t=${pair#*:}
    [ -e "$DB/$db.pgplex-shadow-$t" ] || { echo "missing $db.pgplex-shadow-$t"; exit 1; }
    sudo mv "/srv/plex/source-db/$db" "$DB/$db.exported" &&    # the complete SQLite copy, kept
    sudo mv "$DB/$db.pgplex-shadow-$t" "$DB/$db" || exit 1
done ) &&
docker compose exec -T postgres psql -U plex -d plex -1 -v ON_ERROR_STOP=1 \
    -c "ALTER SCHEMA plex_pgplex_20261219t120001z RENAME TO plex" \
    -c "ALTER SCHEMA plex_blobs_pgplex_20261219t120400z RENAME TO plex_blobs"
```

Then switch the compose service back to pgplex.

**Way 2:** reverse the renames and file moves.

1. Stop Plex: `docker compose stop plex`.
2. Rename the schemas back (use your times from step 2 of Way 2). If you skipped the last rename
   there, skip the first one here:

   ```sh
   docker compose exec -T postgres psql -U plex -d plex -v ON_ERROR_STOP=1 <<'SQL'
   BEGIN;
   ALTER SCHEMA plex RENAME TO plex_plexpg;
   ALTER SCHEMA plex_pgplex_20261219t120000z RENAME TO plex;
   ALTER SCHEMA plex_blobs_pgplex_20261219t120000z RENAME TO plex_blobs;
   COMMIT;
   SQL
   ```

3. Reverse the three file moves from step 3 of Way 2 (same `<time>` values, and `$NOW` as `ls`
   shows it):

   ```sh
   cd "/srv/plex/config/Library/Application Support/Plex Media Server/Plug-in Support/Databases"
   NOW=20261219T120500Z
   for pair in com.plexapp.plugins.library.db:20261201T100000Z com.plexapp.plugins.library.blobs.db:20261201T100001Z; do
       db=${pair%%:*} t=${pair#*:}
       [ -e "$db.pgplex-shadow-$NOW" ] || { echo "missing $db.pgplex-shadow-$NOW"; break; }
       sudo mv "$db.plex-pg-shadow" "$db.plexpg-$t.plex-pg-shadow" &&
       sudo mv "$db" "$db.plexpg-$t" &&
       sudo mv "$db.pgplex-shadow-$NOW" "$db" || break
   done
   ```

4. Switch the compose service back to pgplex and start it.

Anything Plex changed while it ran on plex-postgresql stays in `plex_plexpg` and is not in pgplex.
To keep those changes, use the next paragraph instead.

**After plex-postgresql has run on the data:** use [plexpg-to-pgplex](plexpg-to-pgplex.md) again. It
renames plex-postgresql's schema to `plex_plexpg`. If an older `plex_plexpg` exists, it stops with
`schema plex_plexpg already exists; drop it or pass --src-schema plex_plexpg`. **Do not follow the
hint `--src-schema plex_plexpg` here:** that schema holds your old pre-pgplex data, not what
plex-postgresql just ran on. Rename the old one aside instead of dropping it (for example
`ALTER SCHEMA plex_plexpg RENAME TO plex_plexpg_old`), then run plexpg-to-pgplex again without
`--src-schema`.

**Cleaning up old schemas:** the parked `*_pgplex_<time>` schemas and `plex_plexpg` stay until you
drop them. Do not run `DROP SCHEMA plex_plexpg CASCADE` while `pg_trgm` lives there: that drops the
extension together with every index that uses it. Check where it lives, and if that is
`plex_plexpg`, move it to plex-postgresql's schema first (back on pgplex after Undo: `public`
instead of `plex`):

```sh
docker compose exec -T postgres psql -U plex -d plex -c '\dx pg_trgm'
docker compose exec -T postgres psql -U plex -d plex -c "ALTER EXTENSION pg_trgm SET SCHEMA plex"
```

See also: [pgplex back to SQLite](pgplex-to-sqlite.md), [SQLite to pgplex](sqlite-to-pgplex.md),
[fresh install](fresh-install.md).
