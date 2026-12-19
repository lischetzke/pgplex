#!/usr/bin/env bash
# Start (or reuse) a throwaway PostgreSQL for tests on the docker network pgplex-dev.
# Prints the env to use:  eval "$(tools/test-pg.sh)"  then  tools/dev.sh make test
set -euo pipefail
img=${PGPLEX_TEST_PG_IMAGE:-postgres:18-alpine}
name=${PGPLEX_TEST_PG_NAME:-pgplex-test-pg}
port=${PGPLEX_TEST_PG_PORT:-55432}  # host port; a second instance needs its own
docker network inspect pgplex-dev >/dev/null 2>&1 || docker network create pgplex-dev >/dev/null
if [ "$(docker inspect -f '{{.State.Running}}' "$name" 2>/dev/null)" != "true" ]; then
  docker rm -f "$name" >/dev/null 2>&1 || true
  docker run -d --name "$name" --network pgplex-dev -e POSTGRES_PASSWORD=postgres -p "127.0.0.1:$port:5432" "$img" \
    -c fsync=off -c synchronous_commit=off -c full_page_writes=off >/dev/null
fi
for _ in $(seq 60); do docker exec "$name" pg_isready -U postgres -q && break; sleep 1; done
echo "export PGPLEX_DEV_NETWORK=pgplex-dev"
echo "export PGPLEX_TEST_PG='host=$name port=5432 user=postgres password=postgres dbname=postgres'"
