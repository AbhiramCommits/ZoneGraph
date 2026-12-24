#!/usr/bin/env bash
# Runs 2,000 deliveries on the Berlin map against the server and PostGIS in
# Docker. Writes results/city/berlin.json and docs/berlin.svg.
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p results/city
docker build -q --target builder -t zonegraph-build . >/dev/null

cleanup() {
  docker rm -fv zg-city zg-city-db >/dev/null 2>&1 || true
  docker network rm zg-city >/dev/null 2>&1 || true
}
trap cleanup EXIT
cleanup
docker network create zg-city >/dev/null
docker run -d --name zg-city-db --network zg-city \
  -e POSTGRES_PASSWORD=city imresamu/postgis:16-3.5 >/dev/null
until docker exec zg-city-db psql -h 127.0.0.1 -tAc 'select 1' \
  postgres://postgres:city@127.0.0.1/postgres >/dev/null 2>&1; do
  sleep 0.5
done
docker run -d --name zg-city --network zg-city \
  -e ZONEGRAPH_POSTGRES=postgres://postgres:city@zg-city-db/postgres \
  zonegraph-build /src/build/zonegraph_server --vehicles 100 \
  --max-range-m 1000 --reserve-margin-m 200 >/dev/null
until docker exec zg-city bash -c 'exec 3<>/dev/tcp/127.0.0.1/50051' \
  2>/dev/null; do
  sleep 0.2
done
docker run --rm --network zg-city -v "$PWD/data/berlin:/city:ro" \
  zonegraph-build /src/build/city zg-city:50051 /city/zones.csv \
  /city/no_fly.csv --orders 2000 --in-flight 100 --range 4000 \
  > results/city/berlin.json
tools/city_map.py results/city/berlin.json data/berlin docs/berlin.svg
