/* pgplex metrics: cheap counters/histograms on the hot path, shipped to InfluxDB v2 by a
 * background thread (line protocol over HTTPS, see docs/DESIGN.md "Telemetry").
 * All functions are safe to call from any thread, before or without configuration (no-ops
 * when PGPLEX_INFLUX_URL is unset), and never block on I/O.
 * SPDX-License-Identifier: LGPL-3.0-only */
#ifndef PGPLEX_METRICS_H
#define PGPLEX_METRICS_H
#include <stdint.h>

/* Statement executed. verb: select|insert|update|delete|ddl|txn|pragma|other.
 * route: pg|local|both|mixed. db: library|blobs. us: wall time in microseconds.
 * rows: rows returned or changed. sqlstate: NULL on success, else the 5-char SQLSTATE
 * (or "sqlite" for local errors). */
void pgx_metric_stmt(const char *db, const char *verb, const char *route, uint64_t us, int64_t rows,
                     const char *sqlstate);
/* Translation outcome: ok=1 translated, ok=0 failed (error returned to Plex). */
void pgx_metric_translate(const char *db, int ok, uint64_t us);
/* Statement re-prepared with typed parameters after PG could not infer them. */
void pgx_metric_retyped(const char *db);
/* PG connection events: kind = connect|connect_fail|reconnect|close. */
void pgx_metric_conn(const char *db, const char *kind);
/* Waited for the writer lock; busy=1 when it gave up with SQLITE_BUSY. */
void pgx_metric_lock_wait(const char *db, uint64_t us, int busy);
/* Bytes of bytea sent or received. */
void pgx_metric_blob_bytes(const char *db, int64_t sent, int64_t received);
/* Gauges sampled when a report is built. */
void pgx_metric_gauge_conns(int delta);      /* open PG connections in this process */
void pgx_metric_gauge_txns(int delta);       /* open PG transactions in this process */

/* Starts the sender thread if PGPLEX_INFLUX_URL is set (idempotent, fork-aware). */
void pgx_metrics_start(void);
/* Final flush, used at exit (bounded by timeout_ms). */
void pgx_metrics_flush(int timeout_ms);

#endif
