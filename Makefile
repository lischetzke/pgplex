# pgplex build. Runs inside docker/build.Dockerfile (see ./build.sh); paths below are container paths.
PLEX_VERSION   ?= $(shell sed -n "s/^PLEX_VERSION=//p" third_party/versions.env)
PGPLEX_VERSION ?= dev

SQLITE_DIR  ?= /src/sqlite
PG_DIR      ?= /deps/pg
MBEDTLS_DIR ?= /deps/mbedtls
ICU_DIR     ?= /deps/icu
SDK_DIR     ?= /sdk

CC ?= zig cc -target x86_64-linux-musl
B  := build
G  := $(B)/gen

# Same feature set as Plex's own libsqlite3 (PRAGMA compile_options of Plex 1.43.5).
SQLITE_DEFS := -DSQLITE_THREADSAFE=1 -DSQLITE_DEFAULT_AUTOVACUUM=0 -DSQLITE_DEFAULT_CACHE_SIZE=-2000 \
  -DSQLITE_DEFAULT_FILE_FORMAT=4 -DSQLITE_DEFAULT_JOURNAL_SIZE_LIMIT=-1 -DSQLITE_DEFAULT_MMAP_SIZE=0 \
  -DSQLITE_DEFAULT_PAGE_SIZE=4096 -DSQLITE_DEFAULT_PCACHE_INITSZ=20 -DSQLITE_DEFAULT_RECURSIVE_TRIGGERS=0 \
  -DSQLITE_DEFAULT_SECTOR_SIZE=4096 -DSQLITE_DEFAULT_SYNCHRONOUS=2 -DSQLITE_DEFAULT_WAL_AUTOCHECKPOINT=1000 \
  -DSQLITE_DEFAULT_WAL_SYNCHRONOUS=2 -DSQLITE_DEFAULT_WORKER_THREADS=0 -DSQLITE_DIRECT_OVERFLOW_READ \
  -DSQLITE_ENABLE_COLUMN_METADATA -DSQLITE_ENABLE_DBPAGE_VTAB -DSQLITE_ENABLE_EXPLAIN_COMMENTS \
  -DSQLITE_ENABLE_FTS3 -DSQLITE_ENABLE_FTS3_PARENTHESIS -DSQLITE_ENABLE_ICU -DSQLITE_ENABLE_RTREE \
  -DSQLITE_ENABLE_UNLOCK_NOTIFY -DSQLITE_MALLOC_SOFT_LIMIT=1024 -DSQLITE_MAX_ATTACHED=10 -DSQLITE_MAX_COLUMN=2000 \
  -DSQLITE_MAX_COMPOUND_SELECT=500 -DSQLITE_MAX_DEFAULT_PAGE_SIZE=8192 -DSQLITE_MAX_EXPR_DEPTH=2048 \
  -DSQLITE_MAX_FUNCTION_ARG=1000 -DSQLITE_MAX_LENGTH=1000000000 -DSQLITE_MAX_LIKE_PATTERN_LENGTH=50000 \
  -DSQLITE_MAX_MMAP_SIZE=0x7fff0000 -DSQLITE_MAX_PAGE_COUNT=0xfffffffe -DSQLITE_MAX_PAGE_SIZE=65536 \
  -DSQLITE_MAX_SQL_LENGTH=1000000000 -DSQLITE_MAX_TRIGGER_DEPTH=1000 -DSQLITE_MAX_VARIABLE_NUMBER=32766 \
  -DSQLITE_MAX_VDBE_OP=250000000 -DSQLITE_MAX_WORKER_THREADS=8 -DSQLITE_OMIT_DEPRECATED -DSQLITE_SYSTEM_MALLOC \
  -DSQLITE_TEMP_STORE=1 \
  -DU_LIB_SUFFIX_C_NAME=_plex

CFLAGS_COMMON := -O2 -g -fPIC -fno-omit-frame-pointer -D_GNU_SOURCE -DPGPLEX_VERSION=\"$(PGPLEX_VERSION)\" \
  -DPGPLEX_PLEX_VERSION=\"$(PLEX_VERSION)\"
CFLAGS_OWN := $(CFLAGS_COMMON) -std=c11 -Wall -Wextra -Wno-unused-parameter -Werror=implicit-function-declaration \
  -Werror=incompatible-pointer-types -Werror=int-conversion -Isrc -I$(G) -I$(SQLITE_DIR) -I$(PG_DIR)/include \
  -I$(MBEDTLS_DIR)/include -fvisibility=hidden

WRAPPED := $(shell sed -e 's/\#.*//' -e '/^[[:space:]]*$$/d' src/shim/wrapped.list)
OWN_SRC := $(wildcard src/common/*.c src/shim/*.c src/pg/*.c src/translate/*.c src/telemetry/*.c)
OWN_OBJ := $(patsubst src/%.c,$(B)/obj/%.o,$(OWN_SRC))
# SQL files shipped inside the library (sql/foo.sql -> const char pgplex_sql_foo[])
SQL_SRC := $(wildcard sql/*.sql)
SQL_OBJ := $(patsubst sql/%.sql,$(B)/obj/sql/%.o,$(SQL_SRC))

LIBS := $(PG_DIR)/lib/libpq.a $(PG_DIR)/lib/libpgcommon_shlib.a $(PG_DIR)/lib/libpgport_shlib.a \
  $(MBEDTLS_DIR)/lib/libmbedtls.a $(MBEDTLS_DIR)/lib/libmbedx509.a $(MBEDTLS_DIR)/lib/libmbedcrypto.a \
  -L$(SDK_DIR) -licui18nplex -licuucplex -lpthread

.PHONY: all check-abi clean
all: $(B)/out/libsqlite3.so $(B)/out/pgplex-migrate

$(G)/real_rename.h: src/shim/wrapped.list
	@mkdir -p $(G)
	@{ echo '/* generated: real SQLite entry points that pgplex wraps */'; \
	   for f in $(WRAPPED); do echo "#define $$f pgplex_real_$$f"; done; } > $@
	@{ echo '/* generated: public names of the wrapped functions, same prototypes as the real ones */'; \
	   for f in $(WRAPPED); do echo "#undef $$f"; echo "extern __typeof__(pgplex_real_$$f) $$f;"; done; } > $(G)/real_unrename.h

$(B)/obj/sqlite3.o: $(SQLITE_DIR)/sqlite3.c $(G)/real_rename.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_COMMON) $(SQLITE_DEFS) -I$(ICU_DIR)/include -include $(G)/real_rename.h -c $< -o $@

$(B)/obj/%.o: src/%.c $(G)/real_rename.h $(wildcard src/*/*.h)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_OWN) -c $< -o $@

$(B)/obj/sql/%.o: sql/%.sql tools/embed.sh
	@mkdir -p $(dir $@)
	sh tools/embed.sh pgplex_sql_$(subst -,_,$*) $< > $(B)/obj/sql/$*.c
	$(CC) $(CFLAGS_COMMON) -c $(B)/obj/sql/$*.c -o $@

$(B)/out/libsqlite3.so: $(B)/obj/sqlite3.o $(OWN_OBJ) $(SQL_OBJ) src/shim/exports.map
	@mkdir -p $(dir $@)
	$(CC) -shared -o $@ -Wl,-soname,libsqlite3.so -Wl,--version-script=src/shim/exports.map \
	  -Wl,-rpath,'$$ORIGIN:$$ORIGIN/../lib' -Wl,-z,now -Wl,--build-id \
	  $(B)/obj/sqlite3.o $(OWN_OBJ) $(SQL_OBJ) $(LIBS)

# pgplex-migrate runs inside the Plex image: Plex's musl loader and ICU, the real SQLite linked in.
MIGRATE_SRC := $(wildcard src/migrate/*.c)
MIGRATE_OBJ := $(patsubst src/%.c,$(B)/obj/%.o,$(MIGRATE_SRC)) \
  $(patsubst src/%.c,$(B)/obj/%.o,$(wildcard src/common/*.c src/translate/*.c))
PLEX_LIB := /usr/lib/plexmediaserver/lib

$(B)/out/pgplex-migrate: $(B)/obj/sqlite3.o $(MIGRATE_OBJ) $(SQL_OBJ)
	@mkdir -p $(dir $@)
	$(CC) -o $@ -Wl,--dynamic-linker=$(PLEX_LIB)/ld-musl-x86_64.so.1 -Wl,-rpath,$(PLEX_LIB) -Wl,-z,now \
	  $(B)/obj/sqlite3.o $(MIGRATE_OBJ) $(SQL_OBJ) $(LIBS)

# ABI gate: same exports as Plex's libsqlite3, every undefined symbol resolvable inside Plex's own lib dir.
check-abi: $(B)/out/libsqlite3.so
	sh tools/check_abi.sh $< third_party/plex/$(PLEX_VERSION) $(SDK_DIR)

# ---- tests: static musl executables, run inside tools/dev.sh ----
# SQLite for tests is built without ICU so the binaries need none of Plex's shared libraries.
TEST_SRC := $(wildcard tests/unit/*_test.c)
TEST_BIN := $(patsubst tests/unit/%.c,$(B)/tests/%,$(TEST_SRC))
TEST_LIBS := $(PG_DIR)/lib/libpq.a $(PG_DIR)/lib/libpgcommon_shlib.a $(PG_DIR)/lib/libpgport_shlib.a \
  $(MBEDTLS_DIR)/lib/libmbedtls.a $(MBEDTLS_DIR)/lib/libmbedx509.a $(MBEDTLS_DIR)/lib/libmbedcrypto.a -lpthread -lm

$(B)/obj/sqlite3_noicu.o: $(SQLITE_DIR)/sqlite3.c $(G)/real_rename.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_COMMON) $(filter-out -DSQLITE_ENABLE_ICU,$(SQLITE_DEFS)) -include $(G)/real_rename.h -c $< -o $@

$(B)/tests/%: tests/unit/%.c tests/unit/test.h $(OWN_OBJ) $(SQL_OBJ) $(B)/obj/sqlite3_noicu.o
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS_OWN) -Itests/unit -fvisibility=default -static -o $@ $< $(OWN_OBJ) $(SQL_OBJ) $(B)/obj/sqlite3_noicu.o $(TEST_LIBS)

.PHONY: test
test: $(TEST_BIN)
	@set -e; for t in $(TEST_BIN); do echo "== $$t"; $$t; done

clean:
	rm -rf $(B)
