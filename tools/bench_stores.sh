#!/usr/bin/env bash
# Compares the zone stores from 1,000 to 100,000 zones, in Docker, and writes
# results/stores/*.json. Takes about five minutes.
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p results/stores
docker build -q --target builder -t zonegraph-build . >/dev/null

cleanup() {
  docker rm -fv zg-bench-db >/dev/null 2>&1 || true
  docker network rm zg-bench >/dev/null 2>&1 || true
}
trap cleanup EXIT
cleanup
docker network create zg-bench >/dev/null

bench() {
  docker run --rm --network zg-bench --cpuset-cpus 0-2 -v /data \
    zonegraph-build /src/build/bench_stores "$@"
}
bench memory > results/stores/memory.json
bench sqlite /data/zones.db > results/stores/sqlite.json
bench allocate > results/stores/allocate.json

docker run -d --name zg-bench-db --network zg-bench --cpuset-cpus 3-5 \
  -e POSTGRES_PASSWORD=bench imresamu/postgis:16-3.5 >/dev/null
until docker exec zg-bench-db psql -h 127.0.0.1 -tAc 'select 1' \
  postgres://postgres:bench@127.0.0.1/postgres >/dev/null 2>&1; do
  sleep 0.5
done
bench postgres postgres://postgres:bench@zg-bench-db/postgres \
  > results/stores/postgres.json
