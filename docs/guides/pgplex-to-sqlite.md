# Move pgplex back to Plex's own SQLite

Use this guide to leave pgplex and run stock Plex on SQLite again. You stop Plex, run
`scripts/migrate-pgplex-to-sqlite.sh`, then start Plex without pgplex. The script writes everything
from PostgreSQL back into two complete SQLite files: `com.plexapp.plugins.library.db` and
`com.plexapp.plugins.library.blobs.db`. It checks every table against PostgreSQL. Plex's own SQLite
then rebuilds the full-text indexes and runs `integrity_check`. Nothing in PostgreSQL is changed or
deleted, and the pgplex shadow files are kept.

> **Status: in development.** pgplex is not ready for a library you care about yet. See the
> [README](../../README.md).

To move to plex-postgresql instead, use [pgplex-to-plexpg.md](pgplex-to-plexpg.md).

## Before you start

You need:

- A Linux amd64 Docker host. The script runs `pgplex-migrate` in the pinned Plex image
  (`lscr.io/linuxserver/plex:1.43.6.11212-fa660d0cd-ls338`, from `third_party/versions.env`).
- A checkout of the pgplex repository at the tag of the release you run. The script needs
  `scripts/` and `third_party/versions.env`.
- The `pgplex-migrate` binary at `dist/pgplex-migrate` in the checkout (step 1), or pass
  `--migrate /absolute/path`. `--migrate` and `--config` need absolute paths.
- The connection settings that your `plex` service uses, in an env file. This guide uses
  `/srv/plex/plex.env`:

  ```sh
  PLEX_PG_HOST=postgres
  PLEX_PG_PORT=5432
  PLEX_PG_DATABASE=plex
  PLEX_PG_USER=plex
  PLEX_PG_PASSWORD=change-me
  ```

  Write the values without quotes, because `docker run --env-file` keeps quotes as part of the
  value. If you set `PGPLEX_PG_SCHEMA` or `PGPLEX_PG_BLOBS_SCHEMA`, add them here too. Otherwise the
  script reads the default schemas `plex` and `plex_blobs`.
- The Docker network on which `postgres` can be reached, usually `<compose project>_default`.
  `docker network ls` shows it. This guide uses `plex_default`.
- Free disk space in Plex's `Databases` directory. The new files are written there first, and they
  are about as large as your library was before pgplex.

The run takes a while. On a real 3.3 GB library it took about 12 minutes (Docker Desktop with a
bind mount; a Linux host is faster). Plex is down for the whole run.

### Back up first

The script keeps the old files and the PostgreSQL data. Take your own backup anyway:

```sh
cd /srv/plex
docker compose stop plex
docker compose exec -T postgres pg_dump -U plex -Fc plex > pgplex-backup.dump
sudo cp -a "config/Library/Application Support/Plex Media Server/Plug-in Support/Databases" databases-backup
```

Plex's own scheduled database backups made while pgplex was in use hold only the empty shadow
files. Do not restore one of them on SQLite.

## Steps

1. Get the script and the binary (skip this if you already have them). Use the release that
   matches the image you run:

   ```sh
   git clone https://github.com/lischetzke/pgplex.git ~/pgplex
   cd ~/pgplex
   git checkout <release tag>
   mkdir -p dist && cd dist
   for f in libsqlite3.so pgplex-migrate SHA256SUMS; do
       curl -fLO "https://github.com/lischetzke/pgplex/releases/download/<release tag>/$f"
   done
   sha256sum -c SHA256SUMS && chmod +x pgplex-migrate
   ```

   Or build it instead: `./build.sh` needs Docker and writes `dist/pgplex-migrate`.

2. Stop Plex. Leave `postgres` running.

   ```sh
   cd /srv/plex
   docker compose stop plex
   ```

   You can skip this and pass `--stop-plex` to the script instead. The script then stops every
   running container that can write Plex's `Databases` directory. They stay stopped.

3. Run the migration:

   ```sh
   cd ~/pgplex
   scripts/migrate-pgplex-to-sqlite.sh --config /srv/plex/config \
       --env-file /srv/plex/plex.env --network plex_default
   ```

   Options after `--` go to `pgplex-migrate`. For example, `-- --only blobs` runs only the blobs
   database, and `-- --verbose` prints every table.

4. Remove pgplex from your compose file. Do one of these:
   - On the stock image: delete the `libsqlite3.so` volume line.
   - On the prebuilt image: change `image: ghcr.io/lischetzke/pgplex:1.43.6.11212` to
     `image: lscr.io/linuxserver/plex:1.43.6.11212-fa660d0cd-ls338`.

   Also remove the `PLEX_PG_*` and `PGPLEX_*` environment variables (or `env_file: plex.env`).
   Keep everything else (PUID, PGID, TZ, ports, media volumes) unchanged. The service then looks
   like this:

   ```yaml
   services:
     plex:
       image: lscr.io/linuxserver/plex:1.43.6.11212-fa660d0cd-ls338
       environment:
         - VERSION=docker
         # ...your other settings (PUID, PGID, TZ) stay as they are
       # ...your ports stay as they are
       volumes:
         - /srv/plex/config:/config
         # ...your media volumes stay as they are
   ```

   Start on this same Plex version first. Update Plex only after you have checked the library.

5. Start Plex:

   ```sh
   cd /srv/plex
   docker compose up -d plex
   ```

Do not start pgplex again on these files. pgplex would read the old data in PostgreSQL and
ignore the rows in the files, so every change you made on SQLite would be invisible. To move to
pgplex again later, see [Go back to pgplex](#go-back-to-pgplex).

## Check that it worked

The script prints these lines for each database:

```
[   ...s]   verified: every table matches
[   ...s]   kept the previous file as .../com.plexapp.plugins.library.db.pgplex-shadow-<time>
[   ...s]   .../com.plexapp.plugins.library.db is a complete SQLite database again; the PostgreSQL data was kept
```

The last line is `done`. `<time>` is the UTC time at which that file was swapped, for example
`20261219T101500Z`. The library and blobs files usually get different times.

Then check:

1. The `Databases` directory holds the new files and the kept shadows:

   ```sh
   ls -l "/srv/plex/config/Library/Application Support/Plex Media Server/Plug-in Support/Databases"
   ```

   You should see `com.plexapp.plugins.library.db`, `com.plexapp.plugins.library.blobs.db`, and
   one `*.pgplex-shadow-<time>` file for each. The new files have the owner and mode of the old
   ones. No `*.pgplex-export` file is left.

2. SQLite's own check passes. Each command prints `ok`:

   ```sh
   cd /srv/plex
   db="/config/Library/Application Support/Plex Media Server/Plug-in Support/Databases"
   docker compose exec plex "/usr/lib/plexmediaserver/Plex SQLite" "$db/com.plexapp.plugins.library.db" "PRAGMA integrity_check"
   docker compose exec plex "/usr/lib/plexmediaserver/Plex SQLite" "$db/com.plexapp.plugins.library.blobs.db" "PRAGMA integrity_check"
   ```

3. Plex no longer talks to PostgreSQL. This query returns no rows:

   ```sh
   docker compose exec postgres psql -U plex -d plex -c \
     "SELECT application_name FROM pg_stat_activity WHERE application_name LIKE 'pgplex/%'"
   ```

4. In the Plex web app, check:
   - every library is there, with the right number of items
   - watched state and "continue watching" came back
   - search finds titles
   - posters and artwork show up
   - a restart of the `plex` service keeps all of this

## If something goes wrong

The script stops at the first error. If it fails before a file is swapped, that file is unchanged.

| Message | What to do |
|---|---|
| `Plex is running: container(s) ... can write its database directory.` | Stop Plex (`docker compose stop plex`), or pass `--stop-plex`. |
| `... other connection(s) to this database (...): stop Plex first` | Something is still connected to PostgreSQL. The names in parentheses show who: `pgplex/...` is Plex with pgplex (possibly on another host). Anything else, such as `psql` or a monitoring tool, must be closed too. Stop them and run again. |
| `... is in use (its -wal file stays after closing): stop Plex first` | A process still has the file open. Stop Plex and run again. |
| `pgplex-migrate not found at ... (run ./build.sh)` | Put the binary at `dist/pgplex-migrate`, or pass `--migrate` with an absolute path. |
| `no PostgreSQL configured: set PGPLEX_PG_HOST ...` | Your env file has no `PLEX_PG_HOST`. Check `--env-file`. |
| `cannot connect to PostgreSQL: ...` | Check the host name, the password and `--network`. |
| `schema plex holds no pgplex data` | The schema name is wrong, or this library is not on pgplex. Check `PGPLEX_PG_SCHEMA` / `PGPLEX_PG_BLOBS_SCHEMA`. |
| `... (the pgplex shadow) not found` | `--config` does not point at Plex's `/config` directory. |
| `verification failed: ... was left unchanged` | The copy does not match PostgreSQL. The `MISMATCH` lines above it name the tables. Nothing was swapped. Open an issue with those lines. |
| `... fails integrity_check after the rebuild` or `Plex SQLite failed on ...` | Nothing was swapped. Open an issue with the output. |

A failed run can leave a `*.pgplex-export` file in the `Databases` directory. It is a scratch
file. The next run replaces it, or you can delete it.

If the library database was swapped and the blobs database failed, run only the blobs part again:

```sh
scripts/migrate-pgplex-to-sqlite.sh --config /srv/plex/config \
    --env-file /srv/plex/plex.env --network plex_default -- --only blobs
```

## Undo

### Go back to pgplex as it was

This throws away everything that changed while Plex ran on SQLite. It works because the script
leaves PostgreSQL untouched.

1. `docker compose stop plex`
2. In the `Databases` directory, move each SQLite file aside, with its `-wal`, `-shm` and
   `-journal` files, and rename its kept shadow back. The two shadows have different times. Take
   each one from the `kept the previous file as ...` lines of the script output, or list them:

   ```sh
   cd "/srv/plex/config/Library/Application Support/Plex Media Server/Plug-in Support/Databases"
   ls -1 *.pgplex-shadow-*
   ```

   If a database has several, use its oldest one (the earliest time). The newer ones are complete
   SQLite copies from a repeated run. Then, for the library:

   ```sh
   f=com.plexapp.plugins.library.db
   sudo mv "$f" "$f.sqlite-backup"
   for s in -wal -shm -journal; do [ ! -e "$f$s" ] || sudo mv "$f$s" "$f.sqlite-backup$s"; done
   sudo mv "$f.pgplex-shadow-<library time>" "$f"
   ```

   And the same for the blobs:

   ```sh
   f=com.plexapp.plugins.library.blobs.db
   sudo mv "$f" "$f.sqlite-backup"
   for s in -wal -shm -journal; do [ ! -e "$f$s" ] || sudo mv "$f$s" "$f.sqlite-backup$s"; done
   sudo mv "$f.pgplex-shadow-<blobs time>" "$f"
   ```

   No file named `com.plexapp.plugins.library*.db-wal`, `-shm` or `-journal` may be left beside
   the renamed shadows. SQLite would replay it into the shadow and damage it.
3. Put back the exact image you used before, with `VERSION=docker`: the stock
   `lscr.io/linuxserver/plex:1.43.6.11212-fa660d0cd-ls338` with the pgplex mount, or
   `ghcr.io/lischetzke/pgplex:1.43.6.11212`. Put the `PLEX_PG_*` settings back. Start Plex. If you
   updated Plex while on SQLite, do not use this undo.

### Go back to pgplex

To move to pgplex and keep the changes you made on SQLite, follow
[sqlite-to-pgplex.md](sqlite-to-pgplex.md) and pass `-- --force`. Without `--force` it refuses,
because the old pgplex schemas are still there. `--force` drops them first, so take a `pg_dump`.

## Clean up PostgreSQL later

The pgplex data stays in PostgreSQL until you remove it. Wait until you are sure you will not go
back. Run Plex on SQLite for a while, and keep a `pg_dump`.

Dropping a schema cannot be undone. List the schemas first:

```sh
docker compose exec postgres psql -U plex -d plex -c '\dn'
```

pgplex uses `plex` (library), `plex_blobs` (blobs) and `pgplex` (its runtime functions). Drop
`pgplex` last, and only when no other pgplex schema is left (for example a `plex_pgplex_<time>`
schema that `--park` made). If you came from plex-postgresql and a `plex_plexpg` schema exists,
read [Going back to plex-postgresql](../../README.md#going-back-to-plex-postgresql) first: it
holds the `pg_trgm` extension.

If you set `PGPLEX_PG_SCHEMA` or `PGPLEX_PG_BLOBS_SCHEMA`, use those names instead of `plex` and
`plex_blobs`. Never drop a schema that pgplex did not create.

```sh
docker compose exec postgres psql -U plex -d plex -c \
  'DROP SCHEMA plex CASCADE; DROP SCHEMA plex_blobs CASCADE; DROP SCHEMA pgplex CASCADE;'
```

You can delete the `*.pgplex-shadow-<time>` files after that. They are only useful together with
the PostgreSQL data.
