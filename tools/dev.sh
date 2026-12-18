#!/usr/bin/env bash
# Run a command in the build SDK (zig, SQLite, libpq, mbedTLS, Plex libs) with the repo at /work.
#   tools/dev.sh make test          tools/dev.sh sh
# The image is built once per change of third_party/versions.env.
set -euo pipefail
cd "$(dirname "$0")/.."
set -a; . third_party/versions.env; set +a
tag="pgplex-sdk:$(sha256sum third_party/versions.env docker/build.Dockerfile | sha256sum | cut -c1-12)"
if ! docker image inspect "$tag" >/dev/null 2>&1; then
  args=()
  for v in ZIG_VERSION ZIG_SHA256 SQLITE_VERSION SQLITE_YEAR SQLITE_SHA256 SQLITE_SOURCE_ID PG_VERSION PG_SHA256 \
           MBEDTLS_VERSION MBEDTLS_SHA256 ICU_VERSION ICU_SHA256 PLEX_VERSION PLEX_IMAGE PLEX_IMAGE_DIGEST; do
    args+=(--build-arg "$v=${!v}")
  done
  docker build -q --platform linux/amd64 -f docker/build.Dockerfile "${args[@]}" --target sdk -t "$tag" . >/dev/null
fi
tty=(); [ -t 0 ] && tty=(-it)
MSYS_NO_PATHCONV=1 exec docker run --rm "${tty[@]}" --platform linux/amd64 --network "${PGPLEX_DEV_NETWORK:-bridge}" \
  -e PGPLEX_TEST_PG -v "$(pwd -W 2>/dev/null || pwd):/work" -v pgplex-zigcache:/zigcache -w /work "$tag" "$@"
