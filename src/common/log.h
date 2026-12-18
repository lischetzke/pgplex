/* pgplex logging: JSON lines to a file or RFC 5424 syslog (udp/tcp), written by a background thread.
 * Producers never block on I/O: when the queue is full, records are dropped and counted.
 * SPDX-License-Identifier: LGPL-3.0-only */
#ifndef PGPLEX_LOG_H
#define PGPLEX_LOG_H
#include <stdint.h>

enum { PGL_ERROR = 0, PGL_WARN = 1, PGL_INFO = 2, PGL_DEBUG = 3, PGL_TRACE = 4 };

extern volatile int pgplex_log_level;   /* -1 until initialised */
int pgplex_log_on(int level);           /* initialises lazily */

void pgplex_logf(int level, const char *comp, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
/* fields: JSON members without braces, e.g. "\"sql\":\"...\",\"rows\":3" (may be NULL). */
void pgplex_log_event(int level, const char *comp, const char *event, const char *msg, const char *fields);

uint64_t pgplex_log_dropped(void);
uint64_t pgplex_log_written(void);
void pgplex_log_flush(int timeout_ms);
uint64_t pgplex_now_us(void);           /* CLOCK_MONOTONIC in microseconds */

#define PGLOG(level, comp, ...) do { if (pgplex_log_on(level)) pgplex_logf(level, comp, __VA_ARGS__); } while (0)

#endif
