/* Internal interface of src/telemetry, shared by metrics.c, influx.c and tests/unit/metrics_test.c.
 * SPDX-License-Identifier: LGPL-3.0-only */
#ifndef PGPLEX_METRICS_INTERNAL_H
#define PGPLEX_METRICS_INTERNAL_H
#include <stddef.h>
#include <stdint.h>
#include "common/jbuf.h"

#define PGX_HBUCKETS 40   /* log2 buckets of microseconds: 0, [1,1], [2,3], [4,7], ... */

typedef struct {
    char url[512], org[256], bucket[256], token[512], ca[512];
    int  interval_s;
} pgx_influx_cfg;

/* POSTs one line-protocol body to {url}/api/v2/write. Returns the HTTP status, or -1 when no
 * response was received (DNS, connect, TLS or I/O failure). Called by the sender thread only. */
int  pgx_influx_write(const pgx_influx_cfg *c, const char *body, size_t len);
/* Closes the keep-alive connection. after_fork (from the fork child handler): the TLS state belongs
 * to the parent, abandon it. */
void pgx_influx_reset(int after_fork);

/* Line protocol tag key/value escaping (also replaces control characters, which it cannot carry). */
void     pgx_lp_escape(jbuf *b, const char *s);
/* Percentile p (0..1) of a log2 histogram, interpolated inside the bucket, clamped to [min, max]. */
uint64_t pgx_hist_pct(const uint32_t *h, uint64_t count, uint64_t min, uint64_t max, double p);
/* Moves everything recorded since the last call into line protocol lines stamped ts_ns. */
void     pgx_metrics_build(jbuf *out, uint64_t ts_ns);

/* Test hook: replaces the environment configuration (c NULL or c->url empty: disabled) and the
 * host/proc tags (NULL: keep). */
void pgx_metrics_configure_for_test(const pgx_influx_cfg *c, const char *host, const char *proc);
typedef struct { uint64_t sent, failed, dropped; } pgx_metrics_stats;
void pgx_metrics_get_stats(pgx_metrics_stats *s);

#endif
