#!/usr/bin/env bash
# Build pgplex in Docker. Output: dist/libsqlite3.so (+ tools).
set -euo pipefail
cd "$(dirname "$0")"
set -a; . third_party/versions.env; set +a
args=()
for v in ZIG_VERSION ZIG_SHA256 SQLITE_VERSION SQLITE_YEAR SQLITE_SHA256 SQLITE_SOURCE_ID PG_VERSION PG_SHA256 \
         MBEDTLS_VERSION MBEDTLS_SHA256 ICU_VERSION ICU_SHA256 PLEX_VERSION PLEX_IMAGE PLEX_IMAGE_DIGEST; do
  args+=(--build-arg "$v=${!v}")
done
args+=(--build-arg "PGPLEX_VERSION=${PGPLEX_VERSION:-$(git describe --tags --always --dirty 2>/dev/null || echo dev)}")
DOCKER_BUILDKIT=1 docker build --platform linux/amd64 -f docker/build.Dockerfile "${args[@]}" \
  --target "${TARGET:-artifact}" -o "type=local,dest=${OUT:-dist}" "$@" .
ls -la "${OUT:-dist}"
