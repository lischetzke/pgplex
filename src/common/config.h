/* pgplex runtime configuration, read once from the environment.
 * SPDX-License-Identifier: LGPL-3.0-only */
#ifndef PGPLEX_CONFIG_H
#define PGPLEX_CONFIG_H

typedef struct {
    /* logging */
    int   log_level;          /* PGPLEX_LOG_LEVEL: error|warn|info|debug|trace (0..4), default info */
    char *log_file;           /* PGPLEX_LOG_FILE, default /config/pgplex/pgplex.log; used when no syslog */
    char *syslog_url;         /* PGPLEX_SYSLOG=udp://host:port | tcp://host:port */
    long  log_max_bytes;      /* PGPLEX_LOG_MAX_MB (50) */
    int   log_keep;           /* PGPLEX_LOG_KEEP (5) */
    int   log_binds;          /* PGPLEX_LOG_BINDS=1: include bound values in statement logs */
    int   trace_sqlite;       /* PGPLEX_TRACE_SQLITE=1: log statements on plain SQLite databases too */

    /* PostgreSQL backend: enabled when pg_host or pg_dsn is set */
    char *pg_dsn;             /* PGPLEX_PG_DSN: full libpq conninfo, overrides the fields below */
    char *pg_host, *pg_port, *pg_database, *pg_user, *pg_password;
    char *pg_schema;          /* PGPLEX_PG_SCHEMA, default plex */
    char *pg_blobs_schema;    /* PGPLEX_PG_BLOBS_SCHEMA, default plex_blobs */
    int   pg_connect_timeout; /* PGPLEX_PG_CONNECT_TIMEOUT seconds (10) */

    /* metrics */
    char *influx_url, *influx_org, *influx_bucket, *influx_token, *influx_ca;
    int   influx_interval;    /* seconds (10) */
} pgplex_config;

/* Always returns the same, fully initialised config (thread-safe, lazy). */
const pgplex_config *pgplex_cfg(void);
int pgplex_pg_enabled(void);

#endif
