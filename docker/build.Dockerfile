# syntax=docker/dockerfile:1.7
# Builds libsqlite3.so (pgplex) for Plex Media Server, linux/amd64.
# Use ./build.sh, which passes the pinned versions from third_party/versions.env.

ARG PLEX_IMAGE
ARG PLEX_IMAGE_DIGEST
FROM ${PLEX_IMAGE}@${PLEX_IMAGE_DIGEST} AS plex

FROM alpine:3.21 AS toolchain
RUN apk add --no-cache make perl bison flex curl xz bzip2 python3 binutils unzip file
ARG ZIG_VERSION
ARG ZIG_SHA256
RUN curl -fsSL -o /tmp/zig.tar.xz "https://ziglang.org/download/${ZIG_VERSION}/zig-x86_64-linux-${ZIG_VERSION}.tar.xz" \
 && echo "${ZIG_SHA256}  /tmp/zig.tar.xz" | sha256sum -c - \
 && mkdir -p /opt/zig && tar -xJf /tmp/zig.tar.xz -C /opt/zig --strip-components=1 && rm /tmp/zig.tar.xz
ENV PATH=/opt/zig:$PATH \
    ZIG_GLOBAL_CACHE_DIR=/zigcache \
    CC="zig cc -target x86_64-linux-musl" \
    AR="zig ar" RANLIB="zig ranlib"

FROM toolchain AS deps
ARG SQLITE_VERSION
ARG SQLITE_YEAR
ARG SQLITE_SHA256
ARG SQLITE_SOURCE_ID
ARG PG_VERSION
ARG PG_SHA256
ARG MBEDTLS_VERSION
ARG MBEDTLS_SHA256
ARG ICU_VERSION
ARG ICU_SHA256
WORKDIR /src
RUN curl -fsSL -o sqlite.zip "https://sqlite.org/${SQLITE_YEAR}/sqlite-amalgamation-${SQLITE_VERSION}.zip" \
 && echo "${SQLITE_SHA256}  sqlite.zip" | sha256sum -c - \
 && unzip -q sqlite.zip && mv sqlite-amalgamation-${SQLITE_VERSION} sqlite \
 && grep -q "#define SQLITE_SOURCE_ID      \"${SQLITE_SOURCE_ID}\"" sqlite/sqlite3.h
RUN curl -fsSL -o icu.tgz "https://github.com/unicode-org/icu/releases/download/release-$(echo ${ICU_VERSION} | tr _ -)/icu4c-${ICU_VERSION}-src.tgz" \
 && echo "${ICU_SHA256}  icu.tgz" | sha256sum -c - \
 && mkdir -p /deps/icu/include \
 && tar -xzf icu.tgz icu/source/common/unicode icu/source/i18n/unicode \
 && cp -r icu/source/common/unicode icu/source/i18n/unicode /deps/icu/include/ \
 && rm -rf icu icu.tgz
# libpq without OpenSSL: SCRAM uses PostgreSQL's built-in SHA-2. No TLS to PostgreSQL (LAN / unix socket).
RUN curl -fsSL -o pg.tar.bz2 "https://ftp.postgresql.org/pub/source/v${PG_VERSION}/postgresql-${PG_VERSION}.tar.bz2" \
 && echo "${PG_SHA256}  pg.tar.bz2" | sha256sum -c - \
 && tar -xjf pg.tar.bz2 && mv postgresql-${PG_VERSION} pg && rm pg.tar.bz2 \
 && cd pg && CFLAGS="-O2 -fPIC" ./configure --prefix=/deps/pg --without-readline --without-zlib \
      --without-icu --without-openssl --without-gssapi --without-ldap --without-llvm >/tmp/pg-configure.log \
 && make -s -C src/include install \
 && make -s -C src/common libpgcommon_shlib.a && make -s -C src/port libpgport_shlib.a \
 && make -s -C src/interfaces/libpq libpq.a \
 && mkdir -p /deps/pg/lib && cp src/interfaces/libpq/libpq.a src/common/libpgcommon_shlib.a src/port/libpgport_shlib.a /deps/pg/lib/ \
 && cp src/interfaces/libpq/libpq-fe.h src/interfaces/libpq/libpq-events.h src/include/postgres_ext.h /deps/pg/include/ \
 && cp src/include/pg_config_ext.h /deps/pg/include/ 2>/dev/null || true
RUN curl -fsSL -o mbedtls.tar.bz2 "https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-${MBEDTLS_VERSION}/mbedtls-${MBEDTLS_VERSION}.tar.bz2" \
 && echo "${MBEDTLS_SHA256}  mbedtls.tar.bz2" | sha256sum -c - \
 && tar -xjf mbedtls.tar.bz2 && mv mbedtls-${MBEDTLS_VERSION} mbedtls && rm mbedtls.tar.bz2 \
 && make -s -C mbedtls/library CFLAGS="-O2 -fPIC" libmbedtls.a libmbedx509.a libmbedcrypto.a \
 && mkdir -p /deps/mbedtls/lib && cp mbedtls/library/*.a /deps/mbedtls/lib/ && cp -r mbedtls/include /deps/mbedtls/

# sdk: everything needed to build and test; also the dev image (tools/dev.sh).
FROM deps AS sdk
# Plex's own libs: link against ICU, check our undefined symbols against Plex's musl.
COPY --from=plex /usr/lib/plexmediaserver/lib/libicuucplex.so.69 /usr/lib/plexmediaserver/lib/libicui18nplex.so.69 \
     /usr/lib/plexmediaserver/lib/libicudataplex.so.69 /usr/lib/plexmediaserver/lib/libc.so /sdk/
COPY --from=plex ["/usr/lib/plexmediaserver/lib/libsqlite3.so", "/sdk/plex-libsqlite3.so"]
RUN cd /sdk && ln -s libicuucplex.so.69 libicuucplex.so && ln -s libicui18nplex.so.69 libicui18nplex.so \
 && ln -s libicudataplex.so.69 libicudataplex.so
WORKDIR /work

FROM sdk AS build
COPY Makefile ./
COPY src ./src
COPY tools ./tools
COPY third_party/plex ./third_party/plex
COPY sql ./sql
ARG PLEX_VERSION
ARG PGPLEX_VERSION=dev
RUN make -j"$(nproc)" PLEX_VERSION=${PLEX_VERSION} PGPLEX_VERSION=${PGPLEX_VERSION} all check-abi

FROM scratch AS artifact
COPY --from=build /work/build/out/ /
