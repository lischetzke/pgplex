# pgplex

pgplex stores Plex Media Server's databases in PostgreSQL. It is a drop-in `libsqlite3.so` for Plex:
SQLite stays in charge of the files on disk, and every statement on Plex's two databases
(`com.plexapp.plugins.library.db` and `com.plexapp.plugins.library.blobs.db`) is translated to
PostgreSQL and run there.

> **Status: in development.** Do not point it at a library you care about yet. The migration
> tools keep every original file, and nothing is ever deleted from PostgreSQL without `--force`.

- **Small and fast.** It is written in C11 and built with `zig cc` against Plex's own musl and ICU,
  and it links SQLite at the exact version Plex ships.
- **Works with the stock image.** It runs in linuxserver's Plex image with one bind mount and a few
  environment variables. It needs no `LD_PRELOAD`, no custom entrypoint and no s6 changes.
- **Covers the helpers too.** "Plex SQLite", the scanner and the transcoder load the same file.
- **Uses a real schema.** Both databases go to PostgreSQL: the library in schema `plex`, blobs in
  `plex_blobs` as `bytea`. Plex's full-text search, `rtree` and collations are emulated in the
  `pgplex` schema.
- **Checks itself.** `PRAGMA integrity_check` checks the PostgreSQL side as well, so Plex's own
  database checks keep working.

## Quick start (stock linuxserver image, amd64)

1. Clone this repository and check out the release tag that matches your Plex version, so that
   `scripts/` fits the binaries. Download `libsqlite3.so`, `pgplex-migrate` and `SHA256SUMS` from
   that [release](https://github.com/lischetzke/pgplex/releases) into `dist/`, then run
   `cd dist && sha256sum -c SHA256SUMS && chmod +x pgplex-migrate`. Or run `./build.sh`, which
   writes `dist/`. Each release is built for one Plex version. Use `VERSION=docker` and never `VERSION=latest`:
   a Plex update that pgplex was not built for can break it.
2. Stop Plex and move the existing databases: `scripts/migrate-sqlite-to-pgplex.sh` (see
   [Migration](#migration)). A new server needs no migration: on its first start Plex copies its
   small starter database, and pgplex imports those rows into PostgreSQL by itself. A file with
   more than 10,000 rows is never imported automatically; Plex then refuses to start until it has
   been migrated.
3. Add the mount and the connection settings:

```yaml
services:
  plex:
    image: lscr.io/linuxserver/plex:1.43.6.11212-fa660d0cd-ls338
    environment:
      - VERSION=docker
      - PLEX_PG_HOST=postgres          # or PGPLEX_PG_HOST; a socket directory works too
      - PLEX_PG_PORT=5432
      - PLEX_PG_DATABASE=plex
      - PLEX_PG_USER=plex
      - PLEX_PG_PASSWORD=${PLEX_PG_PASSWORD}
    volumes:
      - ./config:/config
      - ./pgplex/libsqlite3.so:/usr/lib/plexmediaserver/lib/libsqlite3.so:ro
```

Prebuilt images with the library already in place are published as
`ghcr.io/lischetzke/pgplex:<plex-version>`. They use the same environment variables.

If no PostgreSQL host is set, the library behaves exactly like Plex's own SQLite (passthrough).

## Configuration

| Variable | Default | |
|---|---|---|
| `PGPLEX_PG_HOST` / `PLEX_PG_HOST` | – | Host name or socket directory. Setting this (or the DSN) turns PostgreSQL on. |
| `PGPLEX_PG_PORT` / `PLEX_PG_PORT` | 5432 | |
| `PGPLEX_PG_DATABASE` / `PLEX_PG_DATABASE` | plex | |
| `PGPLEX_PG_USER` / `PLEX_PG_USER` | plex | |
| `PGPLEX_PG_PASSWORD` / `PLEX_PG_PASSWORD` | – | |
| `PGPLEX_PG_DSN` / `PLEX_PG_DSN` | – | Full libpq connection string. It overrides the five settings above. |
| `PGPLEX_PG_SCHEMA` | plex | Schema for the library. |
| `PGPLEX_PG_BLOBS_SCHEMA` | plex_blobs | Schema for blobs.db. |
| `PGPLEX_PG_CONNECT_TIMEOUT` | 10 | Seconds. |
| `PGPLEX_LOG_LEVEL` | info | One of error, warn, info, debug, trace. |
| `PGPLEX_LOG_FILE` | /config/pgplex/pgplex.log | JSON lines, used when no syslog target is set. |
| `PGPLEX_LOG_MAX_MB` / `PGPLEX_LOG_KEEP` | 50 / 5 | Log rotation. |
| `PGPLEX_SYSLOG` | – | `tcp://host:port` or `udp://host:port` (RFC 5424). Replaces the log file. |
| `PGPLEX_LOG_BINDS` | 0 | Set to 1 to include bound values and PostgreSQL error details in logs. They may contain personal data. |
| `PGPLEX_TRACE_SQLITE` | 0 | Set to 1 to also log statements on databases that stay in SQLite. |
| `PGPLEX_INFLUX_URL` | – | InfluxDB v2 base URL, for example `https://influx.example:8086`. Setting it turns metrics on. |
| `PGPLEX_INFLUX_ORG` / `_BUCKET` / `_TOKEN` | – | |
| `PGPLEX_INFLUX_CA` | system CAs | PEM file. Certificates are always verified. |
| `PGPLEX_INFLUX_INTERVAL` | 10 | Seconds between metric flushes. |

`PLEX_PG_*` names are accepted so that an existing plex-postgresql setup can switch with its
settings unchanged. `PLEX_PG_SCHEMA` is deliberately *not* read: pgplex never writes into a
plex-postgresql schema.

Errors are always written to stderr as well, so they show up in `docker logs`. Tokens
(`X-Plex-Token`) are masked and bound values are redacted unless `PGPLEX_LOG_BINDS=1`.

### Logstash

pgplex sends RFC 5424 lines whose message part is a JSON object, one per line over TCP and one
per datagram over UDP:

```
input {
  tcp { port => 5049 type => "pgplex" }
  udp { port => 5049 type => "pgplex" }
}
filter {
  if [type] == "pgplex" {
    dissect { mapping => { "message" => "<%{pri}>1 %{ts} %{logsource} %{program} %{pid} %{event} - %{json}" } }
    json { source => "json" target => "pgplex" remove_field => ["json"] }
  }
}
```

Use `PGPLEX_SYSLOG=tcp://logstash:5049`. UDP datagrams are cut at 65000 bytes; TCP has no limit.

### Metrics

Metrics are sent to InfluxDB with the line protocol, once per interval:

- statement counts and latency percentiles per route and kind
- translation time, typed retries and lock waits
- connections, open transactions and blob bytes

## Migration

Step-by-step guides: [fresh install](docs/guides/fresh-install.md),
[SQLite to pgplex](docs/guides/sqlite-to-pgplex.md), [plex-postgresql to pgplex](docs/guides/plexpg-to-pgplex.md),
[pgplex back to SQLite](docs/guides/pgplex-to-sqlite.md), [pgplex back to plex-postgresql](docs/guides/pgplex-to-plexpg.md).

All scripts run `pgplex-migrate` inside the pinned Plex image. They need Plex's loader, its ICU
and the "Plex SQLite" shell. **Stop Plex first.** A script refuses to run while a container on the
same Docker host can write Plex's database directory; `--stop-plex` stops those containers for you
and leaves them stopped, so you start Plex again with the image that fits the result. `pgplex-migrate`
itself refuses while a SQLite file is still in use or any other client is connected to the
database, which also catches a Plex on another host: a running pgplex or plex-postgresql leaves no
other trace.
Files written along the way are readable by root only. The results get the owner and mode of the
files they replace.

| Script | What it does |
|---|---|
| `scripts/migrate-sqlite-to-pgplex.sh` | Copies both SQLite files into PostgreSQL and verifies every table by content hash. The files are then emptied into schema-only "shadows". The originals are kept as `*.pre-pgplex-<time>`. |
| `scripts/migrate-plexpg-to-pgplex.sh` | Splits plex-postgresql's schema, which holds both databases, into pgplex's two schemas. The table layout comes from a fresh database that the image's own Plex creates, and the full-text tables are rebuilt from the data. Both Plex versions must match. plex-postgresql's schema is kept, renamed to `plex_plexpg` when the names clash. |
| `scripts/migrate-pgplex-to-sqlite.sh` | Writes the PostgreSQL data back into complete SQLite files and verifies them. Plex's own SQLite then rebuilds the full-text indexes and runs `integrity_check`. The PostgreSQL data stays. |
| `scripts/migrate-pgplex-to-plexpg.sh` | Same as above, then moves the pgplex schemas aside. To finish, move the two files into a directory that plex-postgresql mounts at `/source-db`; it imports them into its empty schema on its next start. |

```sh
scripts/migrate-sqlite-to-pgplex.sh --config /srv/plex/config --env-file /srv/plex/plex.env --network plex_default
```

Options after `--` go to `pgplex-migrate`:

- `--only library|blobs`
- `--force`: replaces an existing pgplex schema.
- `--coerce`: converts values that do not fit their column type and reports each one.
- `--verbose`

`pgplex-migrate check` runs the integrity checks without changing anything.

### Going back to plex-postgresql

plex-postgresql pairs each of its files with a marker (`*.plex-pg-shadow`). `migrate-plexpg-to-pgplex.sh`
moves each marker along with the file it belongs to, as `*.plexpg-<time>.plex-pg-shadow`.

- If you only switch the image back, plex-postgresql stops before it touches PostgreSQL. Its log
  says `SQLite source is the shadow destination`. The container keeps running, but Plex does not
  start, and nothing has changed.
- To go back and keep what changed under pgplex, use `migrate-pgplex-to-plexpg.sh`. This needs a
  plex-postgresql that runs the same Plex version as pgplex: Plex databases cannot be downgraded.
- To go back and throw away what changed under pgplex:
  1. Stop Plex.
  2. Rename the schemas: `plex` to `plex_pgplex_<time>`, `plex_blobs` to `plex_blobs_pgplex_<time>`, then
     `plex_plexpg` to `plex`.
  3. Move each pgplex shadow aside (`*.pgplex-shadow-<now>`), then rename both `*.plexpg-<time>`
     files and their markers back to their original names.
  4. Switch the image back.
- plex-postgresql created the `pg_trgm` extension in its own schema, and the rename moves it to
  `plex_plexpg`. Do not run `DROP SCHEMA plex_plexpg CASCADE`: that drops the extension, together with
  every index that uses it. First move it with `ALTER EXTENSION pg_trgm SET SCHEMA ...`: to `plex`
  if you are back on plex-postgresql, otherwise to `public`.

## Building

```sh
./build.sh                 # dist/libsqlite3.so and dist/pgplex-migrate, plus the ABI check
tools/dev.sh make test     # unit tests (set PGPLEX_TEST_PG via tools/test-pg.sh for the PostgreSQL ones)
```

Everything is built in Docker: Alpine with Zig, and SQLite, libpq and mbedTLS pinned by hash in
`third_party/versions.env`. The ABI check fails the build in any of these cases:

- the library exports anything other than Plex's exact set of `sqlite3_*` symbols
- it needs a symbol that Plex's musl and ICU do not provide

See [docs/DESIGN.md](docs/DESIGN.md) for how translation, transactions and locking work.

## Limitations

- Only amd64 is supported, and each release only the Plex version it was built for (named in the
  release title; `master` follows the newest public Plex). To move a library between
  plex-postgresql and pgplex, both must run the same Plex version.
  On 2026-12-19, plex-postgresql v1.3.28 runs Plex 1.43.5.11079: use the pgplex release for it.
- A few statements read PostgreSQL tables but write local SQLite tables (the spellfix rebuild).
  They run on the local shadow for now, so the spell-correction index can be incomplete.
- Backups: use `pg_dump` for the schemas plus a copy of the shadow files. Plex's own scheduled
  backup copies only the shadow files.

## License

pgplex is licensed under the GNU Lesser General Public License v3.0 only. See `COPYING.LESSER` and
`COPYING`. You may use it for anything. Changes to pgplex itself must stay open source under the
same license, and copies must credit this project. Third-party components are listed in
[THIRD_PARTY.md](THIRD_PARTY.md).

pgplex shares no code with [plex-postgresql](https://github.com/cgnl/plex-postgresql). Its
approach was studied while designing pgplex. Plex is a trademark of Plex, Inc.; this project is
not affiliated with Plex.
