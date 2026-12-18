/* Minimal test helpers. SPDX-License-Identifier: LGPL-3.0-only */
#ifndef PGPLEX_TEST_H
#define PGPLEX_TEST_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int t_failed, t_run;
#define CHECK(cond) do { t_run++; if (!(cond)) { t_failed++; fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_STR(a, b) do { const char *_a = (a), *_b = (b); t_run++; \
    if (!_a || !_b || strcmp(_a, _b)) { t_failed++; fprintf(stderr, "%s:%d: got\n  %s\nexpected\n  %s\n", __FILE__, __LINE__, _a ? _a : "(null)", _b ? _b : "(null)"); } } while (0)
#define TEST_DONE() do { fprintf(stderr, "%d checks, %d failed\n", t_run, t_failed); return t_failed ? 1 : 0; } while (0)
/* conninfo of a scratch PostgreSQL, or NULL: tests that need one skip themselves */
static inline const char *test_pg(void) { const char *c = getenv("PGPLEX_TEST_PG"); return c && *c ? c : NULL; }
#endif
