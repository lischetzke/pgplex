/* Include this instead of sqlite3.h in pgplex sources.
 * It declares the real SQLite entry points as pgplex_real_<name>() and lets the including file
 * define the public sqlite3_<name>() with exactly the prototype from sqlite3.h:
 *
 *     PGPLEX_API(sqlite3_step)
 *     int sqlite3_step(sqlite3_stmt *s) { ... pgplex_real_sqlite3_step(s) ... }
 *
 * SPDX-License-Identifier: LGPL-3.0-only */
#ifndef PGPLEX_REAL_H
#define PGPLEX_REAL_H
#include "real_rename.h"
#include "sqlite3.h"
#include "real_unrename.h"

#define PGPLEX_API(name) extern __typeof__(pgplex_real_##name) name __attribute__((visibility("default")));

#endif
