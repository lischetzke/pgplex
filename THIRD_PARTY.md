# Third-party software in pgplex builds

| Component | Version | License | Use |
|---|---|---|---|
| SQLite amalgamation | 3.53.3 | Public domain | Compiled into `libsqlite3.so` (local databases and the schema shadow) |
| PostgreSQL libpq, libpgcommon, libpgport | 18.7 | PostgreSQL License | Statically linked client library |
| Mbed TLS | 3.6 LTS | Apache-2.0 | Statically linked, HTTPS to InfluxDB |
| ICU headers | 69.1 | Unicode License | Headers only; pgplex links Plex's own ICU at runtime |
| Zig | see `third_party/versions.env` | MIT | Build toolchain only, not distributed |

Exact versions and SHA-256 sums: `third_party/versions.env`. Downloads are verified at build time.

Not distributed and not part of the repository:

- Plex Media Server (proprietary, Plex Inc.). pgplex only replaces `libsqlite3.so` in your own
  installation; the prebuilt images are built from `lscr.io/linuxserver/plex`, pinned by digest.
- ChuckPa DBRepair (proprietary). The local test suite downloads it at test time when you run it
  on your own machine; it is never committed, bundled or published.

Reference, not copied: [cgnl/plex-postgresql](https://github.com/cgnl/plex-postgresql) (MIT) was
studied for how Plex uses SQLite. pgplex shares no code with it.
