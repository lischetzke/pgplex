/* SPDX-License-Identifier: LGPL-3.0-only */
#include "common/config.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <strings.h>

static pgplex_config cfg;
static pthread_once_t once = PTHREAD_ONCE_INIT;

static char *env_str(const char *name, const char *def)
{
    const char *v = getenv(name);
    if (v && *v) return strdup(v);
    return def ? strdup(def) : NULL;
}

/* PGPLEX_PG_X falls back to PLEX_PG_X, the names cgnl/plex-postgresql uses, so its env block keeps working. */
static char *env_pg(const char *suffix, const char *def)
{
    char a[64], b[64];
    snprintf(a, sizeof a, "PGPLEX_PG_%s", suffix);
    snprintf(b, sizeof b, "PLEX_PG_%s", suffix);
    const char *v = getenv(a);
    if (!v || !*v) v = getenv(b);
    if (v && *v) return strdup(v);
    return def ? strdup(def) : NULL;
}

static long env_long(const char *name, long def, long min, long max)
{
    const char *v = getenv(name);
    if (!v || !*v) return def;
    char *end;
    long r = strtol(v, &end, 10);
    if (*end || r < min || r > max) return def;
    return r;
}

static int env_bool(const char *name)
{
    const char *v = getenv(name);
    return v && (!strcmp(v, "1") || !strcasecmp(v, "true") || !strcasecmp(v, "yes") || !strcasecmp(v, "on"));
}

static int parse_level(const char *v)
{
    if (!v) return 2;
    static const char *names[] = {"error", "warn", "info", "debug", "trace"};
    for (int i = 0; i < 5; i++)
        if (!strcasecmp(v, names[i])) return i;
    if (!strcasecmp(v, "warning")) return 1;
    if (v[0] >= '0' && v[0] <= '4' && !v[1]) return v[0] - '0';
    return 2;
}

static void load(void)
{
    cfg.log_level = parse_level(getenv("PGPLEX_LOG_LEVEL"));
    cfg.log_file = env_str("PGPLEX_LOG_FILE", "/config/pgplex/pgplex.log");
    cfg.syslog_url = env_str("PGPLEX_SYSLOG", NULL);
    cfg.log_max_bytes = env_long("PGPLEX_LOG_MAX_MB", 50, 1, 100000) * 1024L * 1024L;
    cfg.log_keep = (int)env_long("PGPLEX_LOG_KEEP", 5, 0, 100);
    cfg.log_binds = env_bool("PGPLEX_LOG_BINDS");
    cfg.trace_sqlite = env_bool("PGPLEX_TRACE_SQLITE");

    cfg.pg_dsn = env_pg("DSN", NULL);
    cfg.pg_host = env_pg("HOST", NULL);
    cfg.pg_port = env_pg("PORT", "5432");
    cfg.pg_database = env_pg("DATABASE", "plex");
    cfg.pg_user = env_pg("USER", "plex");
    cfg.pg_password = env_pg("PASSWORD", NULL);
    cfg.pg_schema = env_str("PGPLEX_PG_SCHEMA", "plex");   /* no PLEX_PG_ alias: plex-postgresql data must never be opened by accident */
    cfg.pg_blobs_schema = env_str("PGPLEX_PG_BLOBS_SCHEMA", "plex_blobs");
    cfg.pg_connect_timeout = (int)env_long("PGPLEX_PG_CONNECT_TIMEOUT", 10, 1, 3600);

    cfg.influx_url = env_str("PGPLEX_INFLUX_URL", NULL);
    cfg.influx_org = env_str("PGPLEX_INFLUX_ORG", NULL);
    cfg.influx_bucket = env_str("PGPLEX_INFLUX_BUCKET", NULL);
    cfg.influx_token = env_str("PGPLEX_INFLUX_TOKEN", NULL);
    cfg.influx_ca = env_str("PGPLEX_INFLUX_CA", "/etc/ssl/certs/ca-certificates.crt");
    cfg.influx_interval = (int)env_long("PGPLEX_INFLUX_INTERVAL", 10, 1, 3600);
}

const pgplex_config *pgplex_cfg(void)
{
    pthread_once(&once, load);
    return &cfg;
}

int pgplex_pg_enabled(void)
{
    const pgplex_config *c = pgplex_cfg();
    return (c->pg_dsn && *c->pg_dsn) || (c->pg_host && *c->pg_host);
}
