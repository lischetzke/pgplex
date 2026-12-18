# Fresh Plex instance on pgplex

> **Status: in development.** Do not point pgplex at a library you care about yet. See the
> [README](../../README.md).

This guide sets up a new Plex Media Server whose databases live in PostgreSQL from the very first
start. Use it when you have no Plex library yet, or when you want to start over with an empty
one. Plex creates its databases through pgplex: the library goes to schema `plex`, the blobs
database to `plex_blobs`, and pgplex's own helper functions to `pgplex`. On disk, Plex keeps only
two small "shadow" files that hold the schema; the data is in PostgreSQL.

If you already have a library, do not use this guide. Use
[Migrate Plex SQLite to pgplex](sqlite-to-pgplex.md) or
[Migrate plex-postgresql to pgplex](plexpg-to-pgplex.md) instead.

## Before you start

- An amd64 host with Docker and Docker Compose.
- pgplex is built for exactly one Plex version. This guide uses Plex `1.43.5.11079`, image
  `lscr.io/linuxserver/plex:1.43.5.11079-b3b13e506-ls335` (see `third_party/versions.env`).
  Other Plex versions are not supported.
- An empty Plex config directory, here `/srv/plex/config`. `/srv` belongs to root, so first run
  `sudo mkdir -p /srv/plex && sudo chown "$USER" /srv/plex`. A database file with more than 10,000
  rows is refused (see [If something goes wrong](#if-something-goes-wrong)). A smaller one is
  imported as it is, without `pgplex-migrate`'s checks and without a backup copy. If the directory
  holds any library you want to keep, even a small one, use
  [Migrate Plex SQLite to pgplex](sqlite-to-pgplex.md) instead.
- PostgreSQL 15 or newer, built with ICU. The official `postgres` images have ICU. The tests use
  `postgres:18-alpine`.
- Give Plex its own database. The migration tools later refuse to run while any other client is
  connected to it.
- Use a new, empty database. `\dn` must not list `plex` or `plex_blobs`. If they exist from an
  earlier pgplex install, pgplex finds its existing schemas and uses them, so your "fresh" server
  shows the old library. To start over, create a new database
  (`docker compose exec postgres psql -U plex -d plex -c 'CREATE DATABASE plex2'`) and set
  `PLEX_PG_DATABASE=plex2`, or back up the old schemas with `pg_dump` and rename them first
  (`ALTER SCHEMA plex RENAME TO plex_old;`, same for `plex_blobs`).

## Steps

### 1. Choose how to run pgplex

There are two ways. Both use the same environment variables.

- **(a) Stock linuxserver image plus one bind mount.** Put `libsqlite3.so` at
  `/srv/plex/pgplex/libsqlite3.so`. It is mounted read-only over Plex's own SQLite library.
- **(b) Prebuilt image** `ghcr.io/lischetzke/pgplex:1.43.5.11079`. It is the pinned linuxserver
  image with `libsqlite3.so` already in place and `pgplex-migrate` in `/usr/local/bin`. It follows
  the newest pgplex release for this Plex. To pin one release, use
  `:1.43.5.11079-<release tag>`. Do not use the `latest` tag: it moves to the next Plex version.

For option (a), download `libsqlite3.so` from the newest
[release](https://github.com/lischetzke/pgplex/releases) for Plex 1.43.5.11079 and check it. The
release title names the Plex version it is built for:

```sh
mkdir -p /srv/plex/pgplex && cd /srv/plex/pgplex
base=https://github.com/lischetzke/pgplex/releases/download/<release tag>
curl -fL -O "$base/libsqlite3.so" -O "$base/SHA256SUMS"
sha256sum -c --ignore-missing SHA256SUMS
```

Or build them yourself (needs Docker). Check out the same release tag, then run `./build.sh`; it
writes `dist/libsqlite3.so` and `dist/pgplex-migrate`:

```sh
git clone https://github.com/lischetzke/pgplex && cd pgplex && git checkout <release tag>
./build.sh
mkdir -p /srv/plex/pgplex && cp dist/libsqlite3.so /srv/plex/pgplex/
```

Always keep `VERSION=docker`. With `VERSION=latest`, linuxserver's image updates Plex at start-up,
and a Plex that pgplex was not built for can break it. The prebuilt image sets `VERSION=docker`
for you.

### 2. Create the password file

```sh
mkdir -p /srv/plex/config /srv/plex/pgplex
cd /srv/plex
pw=$(tr -dc 'A-Za-z0-9' </dev/urandom | head -c 32)
printf 'PLEX_PG_PASSWORD=%s\nPOSTGRES_PASSWORD=%s\n' "$pw" "$pw" > plex.env
chmod 600 plex.env
```

`PLEX_PG_PASSWORD` is read by pgplex. `POSTGRES_PASSWORD` is read by the `postgres` image the
first time it creates its data directory.

### 3. Write `compose.yml`

```yaml
services:
  postgres:
    image: postgres:18-alpine
    restart: unless-stopped
    env_file: plex.env
    environment:
      - POSTGRES_USER=plex
      - POSTGRES_DB=plex
    volumes:
      - ./pgdata:/var/lib/postgresql
    healthcheck:
      test: ["CMD", "pg_isready", "-h", "127.0.0.1", "-U", "plex", "-d", "plex"]
      interval: 2s
      retries: 30

  plex:
    image: lscr.io/linuxserver/plex:1.43.5.11079-b3b13e506-ls335   # (b): ghcr.io/lischetzke/pgplex:1.43.5.11079
    restart: unless-stopped
    depends_on:
      postgres:
        condition: service_healthy
    env_file: plex.env
    environment:
      - PUID=1000
      - PGID=1000
      - TZ=Etc/UTC
      - VERSION=docker
      - PLEX_PG_HOST=postgres
      - PLEX_PG_PORT=5432
      - PLEX_PG_DATABASE=plex
      - PLEX_PG_USER=plex
    ports:
      - "32400:32400"
    volumes:
      - ./config:/config
      - /srv/media:/data/media:ro
      - ./pgplex/libsqlite3.so:/usr/lib/plexmediaserver/lib/libsqlite3.so:ro   # (a) only
```

For option (b), change the image and remove the last volume line.

Notes:

- `PLEX_PG_HOST` turns PostgreSQL on. Without it (and without `PGPLEX_PG_DSN`), pgplex behaves
  exactly like Plex's own SQLite and your data stays in files.
- The connection settings (`HOST`, `PORT`, `DATABASE`, `USER`, `PASSWORD`, `DSN`) work as
  `PLEX_PG_*` or `PGPLEX_PG_*`. `PLEX_PG_SCHEMA` is not read. All settings are listed in the
  [README](../../README.md#configuration).
- If you run Plex with `network_mode: host`, the name `postgres` does not resolve. Publish
  PostgreSQL on the host instead (`ports: ["127.0.0.1:5432:5432"]`) and set
  `PLEX_PG_HOST=127.0.0.1`.

### 4. Using an existing PostgreSQL server instead

Remove the `postgres` service and the plex service's `depends_on` block, and skip
`docker compose up -d postgres` in step 5. Set `PLEX_PG_HOST` and `PLEX_PG_PORT` to your server.
Create a role and a database, using the password from `plex.env`:

```sql
CREATE ROLE plex LOGIN PASSWORD '<value of PLEX_PG_PASSWORD in plex.env>';
CREATE DATABASE plex OWNER plex;
```

`pg_hba.conf` must allow the Plex host. pgplex needs no superuser and no extension, only the right
to create schemas in its database (`pgplex`, `plex`, `plex_blobs`). The database owner has it.

### 5. Start PostgreSQL, then Plex

For option (a), first check that the library is a file. If it is missing when compose starts,
Docker creates a directory with that name and the mount fails:

```sh
test -f /srv/plex/pgplex/libsqlite3.so && echo ok
```

```sh
docker compose up -d postgres
docker compose up -d plex
```

What happens on the first start:

1. Plex finds no database and copies its small starter database into place.
2. pgplex sees an empty PostgreSQL schema. It installs its helper functions in schema `pgplex`,
   creates the tables in `plex` and `plex_blobs`, and imports the starter rows.
3. Plex and its scanner may start at the same time. One of them creates the schemas; the other
   waits.

### 6. Claim the server

With the bridge networking above, Plex often treats your browser as remote and does not offer the
claim. Get a token from `https://plex.tv/claim` (it expires after a few minutes), add
`- PLEX_CLAIM=claim-xxxx` to the plex `environment`, and run `docker compose up -d plex`. Remove
it once the server is claimed. With `network_mode: host`, you can instead open
`http://<your-host>:32400/web` from the same network and sign in.

Then add a library in the web app and let it scan.

## Check that it worked

**1. pgplex is loaded and routing to PostgreSQL.** The log file is `/config/pgplex/pgplex.log`
(JSON lines; on the host, `/srv/plex/config/pgplex/pgplex.log`):

```sh
docker compose exec plex grep -E 'loaded|installing runtime|connected (library|blobs)|created PostgreSQL schema|imported .* rows' /config/pgplex/pgplex.log
```

You should see messages like these:

```
pgplex <version> loaded (SQLite 3.53.3, built for Plex 1.43.5.11079, PostgreSQL routing on)
connected library schema=plex server=<n> in <n> ms
installing runtime library <hash>
imported <n> rows of the new library database into PostgreSQL
created PostgreSQL schema plex for library
connected blobs schema=plex_blobs server=<n> in <n> ms
created PostgreSQL schema plex_blobs for blobs
```

The library and blobs lines may come in another order. The `connected` lines appear on every
start. The `installing runtime`, `imported` and `created` lines appear only on the first. If the first line says `PostgreSQL routing off`, Plex is running on
plain SQLite: check `PLEX_PG_HOST`.

**2. The schemas exist:**

```sh
docker compose exec postgres psql -U plex -d plex -c '\dn'
docker compose exec postgres psql -U plex -d plex -tAc \
  "select count(*) from information_schema.tables where table_schema in ('plex','plex_blobs')"
```

The list shows `pgplex`, `plex` and `plex_blobs`. The count is well over 100.

**3. A library scan lands in PostgreSQL.** After the scan, count the items:

```sh
docker compose exec postgres psql -U plex -d plex -tAc "select count(*) from plex.metadata_items"
```

Restart Plex (`docker compose restart plex`) and check that the library and watched state are
still there.

**4. Plex's own integrity check passes.** It checks the PostgreSQL side too:

```sh
docker compose exec plex "/usr/lib/plexmediaserver/Plex SQLite" \
  "/config/Library/Application Support/Plex Media Server/Plug-in Support/Databases/com.plexapp.plugins.library.db" \
  "PRAGMA integrity_check"
```

It prints `ok`. Do the same for `com.plexapp.plugins.library.blobs.db`. With the prebuilt image (b)
you can also run `docker compose exec plex pgplex-migrate check`; it prints `library: ok` and
`blobs: ok`.

**5. No errors in the logs.** pgplex copies every error to stderr with the prefix `pgplex: `:

```sh
docker compose logs plex | grep 'pgplex: '
docker compose exec plex grep -c '"lvl":"error"' /config/pgplex/pgplex.log
```

## Backups

Plex's scheduled backup copies only the shadow files, and pgplex logs
`backup of routed database ... copies only the schema shadow; back up PostgreSQL instead`.
Back up PostgreSQL yourself, plus the config directory:

```sh
docker compose exec -T postgres pg_dump -U plex -d plex -Fc -n pgplex -n plex -n plex_blobs > plex-$(date +%F).pgdump
```

To restore, stop Plex first:

```sh
docker compose stop plex
docker compose exec -T postgres pg_restore -U plex -d plex --clean --if-exists < plex-<date>.pgdump
docker compose start plex
```

Never start Plex against an empty or new database when you mean to restore. pgplex sees an empty
schema and silently creates a new library from Plex's starter database. A later restore
then collides with it.

## Logs, metrics and syslog

- Log level: `PGPLEX_LOG_LEVEL` (`error`, `warn`, `info`, `debug`, `trace`; default `info`).
  The file rotates at `PGPLEX_LOG_MAX_MB` (50) and keeps `PGPLEX_LOG_KEEP` (5) files.
- `PGPLEX_LOG_BINDS=1` adds bound values and PostgreSQL error details. They can contain personal
  data; use it only while debugging.
- To send logs to syslog or Logstash instead of the file, set `PGPLEX_SYSLOG`. See
  [Logstash](../../README.md#logstash).
- To send metrics to InfluxDB, set `PGPLEX_INFLUX_URL` and friends. See
  [Metrics](../../README.md#metrics).

## If something goes wrong

All messages are in `/config/pgplex/pgplex.log`. Only errors are also copied to
`docker compose logs plex`, as `pgplex: ` followed by the whole JSON record, for example
`pgplex: {"ts":...,"lvl":"error",...,"msg":"pgplex: ..."}`. Quotes inside the message are escaped
there (`schema \"plex\"`), so search for a short part without quotes. Info and warn lines, such
as `PostgreSQL routing off`, are only in the log file.

- **`pgplex: cannot connect to PostgreSQL: ...`**
  Plex cannot reach PostgreSQL. Check `PLEX_PG_HOST`, the port, the password in `plex.env` and
  that both containers share a network. `PGPLEX_PG_CONNECT_TIMEOUT` (default 10 seconds) sets how
  long pgplex waits.

- **`pgplex: com.plexapp.plugins.library.db contains data (<n> rows, table <t>) but PostgreSQL schema "plex" is empty. Run pgplex-migrate sqlite-to-pgplex first.`**
  The config directory already holds a real library (more than 10,000 rows). pgplex will not import
  it on its own. Either migrate it with [Migrate Plex SQLite to pgplex](sqlite-to-pgplex.md), or
  start with an empty config directory.

- **`pgplex: PostgreSQL schema "plex" holds <n> tables that pgplex did not create (plex-postgresql?). Migrate them with pgplex-migrate plexpg-to-pgplex or choose another PGPLEX_PG_SCHEMA`**
  The database already holds a plex-postgresql library or other tables. Follow
  [Migrate plex-postgresql to pgplex](plexpg-to-pgplex.md), or use another database. pgplex never
  writes into a schema it did not create.

- **A `pg_error` line with `"sqlstate":"42501"` (permission denied)**
  The role may not create schemas. Make it the owner of the database (step 4).

- **A `pg_error` line with `"what":"install runtime"`**
  pgplex could not create its helper schema `pgplex`. Read `pg_message`. A collation error means
  PostgreSQL was built without ICU. pgplex needs PostgreSQL 15 or newer with ICU; use an official
  `postgres` image.

- **The log says `PostgreSQL routing off`**
  `PLEX_PG_HOST` (or `PGPLEX_PG_DSN`) is not set, so Plex writes plain SQLite files. If Plex
  already scanned a library, do not just restart: stop Plex and follow
  [Migrate Plex SQLite to pgplex](sqlite-to-pgplex.md). Otherwise add `PLEX_PG_HOST` and restart.

## Undo

Do not just remove the mount or the `PLEX_PG_*` settings. The files on disk are only
shadows: stock Plex would start with an empty library.

To go back to Plex's own SQLite and keep everything you added, follow
[Migrate pgplex back to SQLite](pgplex-to-sqlite.md). It writes complete SQLite files and keeps
the PostgreSQL data. To move to plex-postgresql instead, see
[Migrate pgplex to plex-postgresql](pgplex-to-plexpg.md).
