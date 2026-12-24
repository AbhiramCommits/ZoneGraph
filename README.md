# ZoneGraph

A C++17 service that plans delivery-drone missions. It keeps delivery, pickup and charging zones, builds a graph of
the hops a drone may fly around no-fly zones, and reserves a drone and a charging slot for each order. It speaks gRPC
and stores zones in memory, SQLite or PostgreSQL with PostGIS.

Builds with GCC or Clang on Ubuntu 24.04 and macOS. The numbers below come from Docker (8 CPUs) on an Apple M3 laptop.

![Deliveries in central Berlin](docs/berlin.svg)

## Results

### Deliveries in Berlin

The map above is a real part of Berlin from OpenStreetMap: 906 residential, commercial and retail areas as delivery zones,
161 supermarkets as pickup zones, 270 car charging stations with 545 places as chargers, and the outlines of
196 schools, kindergartens and hospitals as no-fly zones. 100 drones with a range of 4 km fly hops of up to 1 km and
keep 200 m in reserve. `tools/city.sh` sends 2,000 random orders to the server with PostGIS.

| | |
|---|---:|
| Possible hops, without and with the no-fly zones | 163,266 and 110,218 |
| Orders completed | 1,914 |
| Orders with no legal route | 86 |
| Completed orders that needed a refill on the way | 525 (27%) |
| Route compared with a straight line, median / p99 | +0.3% / +11% |
| Time to plan and reserve, median / p99 | 0.3 / 26 ms |

The slowest answers are the orders without a route, because the search has to try everything first. All 100 drones and
545 charging places were free again at the end. ([file](results/city/berlin.json))

### Load test

Requests per second on 1,000 zones, with 1 to 128 clients that send without a pause. The server has 3 CPUs, ghz 3 and
PostgreSQL 2. Each number is the middle one of three 3-second runs. ([all numbers](results/load/methods.json),
`tools/load_test.py`)

| Call | Zones in | 1 client | 8 | 32 | 128 | Median / p99 at 8, ms | At 128, ms |
|---|---|---:|---:|---:|---:|---:|---:|
| Plan and reserve a mission | memory | 3,375 | 10,147 | 9,810 | 9,297 | 0.6 / 3.2 | 12 / 50 |
| Plan and reserve a mission | SQLite | 2,489 | 4,583 | 3,977 | 3,953 | 1.5 / 5.6 | 32 / 82 |
| Plan and reserve a mission | PostgreSQL | 2,523 | 4,296 | 3,804 | 3,712 | 1.6 / 5.8 | 34 / 83 |
| Read one zone | memory | 9,886 | 27,205 | 37,227 | 37,358 | 0.2 / 0.7 | 1.9 / 7.7 |
| Read one zone | SQLite | 9,568 | 28,799 | 33,364 | 35,019 | 0.2 / 0.7 | 2.1 / 13 |
| Read one zone | PostgreSQL | 6,896 | 14,954 | 12,973 | 12,934 | 0.4 / 1.6 | 9.6 / 29 |
| Zones within 1 km | memory | 6,416 | 21,287 | 21,401 | 22,223 | 0.3 / 0.9 | 4.7 / 20 |
| Zones within 1 km | SQLite | 6,248 | 18,145 | 18,488 | 18,087 | 0.3 / 1.1 | 6.1 / 26 |
| Zones within 1 km | PostgreSQL | 4,458 | 9,781 | 9,061 | 8,888 | 0.8 / 1.7 | 14 / 33 |
| Plan a route | graph only | 3,537 | 10,630 | 10,366 | 10,134 | 0.6 / 2.6 | 12 / 27 |
| Read a mission | memory | 9,266 | 27,719 | 36,584 | 38,732 | 0.2 / 0.7 | 1.9 / 7.7 |
| Counters | memory | 9,338 | 30,059 | 38,950 | 42,118 | 0.2 / 0.6 | 1.8 / 7.3 |
| Graph summary | graph only | 436 | 1,158 | 976 | 1,076 | 6.0 / 15 | 116 / 226 |

Throughput stops growing at 8 to 32 clients, when the CPUs are busy, and more clients only wait longer. PostgreSQL is
behind because every call is a trip to the database, over one shared connection. The "graph summary" counts the whole graph on every call.

### Before and after

The first load test crashed the server: 8 clients creating zones at once ended the process in 5 of 5 tries, because the
graph had no lock. The fixed server passed 5 of 5. It also showed that a mission took 170 ms at 8 clients, nearly all of
it spent searching for a route while every other mission waited.

| Missions per second, 8 clients | Before | After |
|---|---:|---:|
| In memory | 46 | 9,935 |
| SQLite | 38 | 4,838 |

| Route with refills, median / p99 ms | Before | After |
|---|---:|---:|
| 1,000 zones | 0.510 / 1.350 | 0.065 / 0.774 |
| 10,000 zones | 8.792 / 18.713 | 0.990 / 9.512 |
| 50,000 zones | 56.819 / 124.320 | 5.381 / 59.414 |

What changed: the search aims at the destination (A*) and drops hopeless branches earlier, it runs outside the lock, and
a mission writes only its own drone and charger to the database, not the whole fleet.
([missions](results/load/missions_before_after.json), [routes](results/routing))

### Which zone store

Median time in microseconds, called from C++ without gRPC. Zones have the same density at every size, so "within 1 km"
always finds about 12. ([files](results/stores), `tools/bench_stores.sh`)

| Zones | Within 1 km: memory | SQLite | PostgreSQL | Within 5 km: memory | SQLite | PostgreSQL | Plan and reserve a mission |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1,000 | 5.5 | 17 | 71 | 15 | 143 | 502 | 47 |
| 2,000 | 12 | 20 | 72 | 26 | 180 | 596 | 51 |
| 5,000 | 32 | 25 | 73 | 52 | 224 | 675 | 61 |
| 10,000 | 65 | 31 | 75 | 92 | 258 | 698 | 58 |
| 20,000 | 136 | 39 | 80 | 175 | 299 | 589 | 64 |
| 50,000 | 350 | 59 | 81 | 409 | 418 | 610 | 78 |
| 100,000 | 735 | 82 | 82 | 797 | 560 | 645 | 98 |

- **Memory** checks every zone, so its time grows with the number of zones. It is the fastest up to a few thousand.
- **SQLite** with its R-tree index is the best choice from about 5,000 zones, or 50,000 for the wider search.
- **PostgreSQL** hardly slows down as zones are added, but each question costs at least 40 µs for the trip to the server.
  It beats memory from about 12,000 zones (1 km) or 80,000 (5 km), and never beats SQLite here. Its advantage is that
  other programs can use the data.
- **Missions** take the same time with any zone store, because routes come from the graph in memory. At 100,000 zones the
  graph has 5 million links, takes 1.3 s to build and 190 MB of memory.

## What is tested

- **Every store gives the same answers.** The same 25 tests run on memory, SQLite and a real PostgreSQL.
- **Every gRPC method** is called through a real server and client on all three stores.
- **Routes are the shortest possible.** 54,374 routes in 60 random networks match a second, independent calculation.
- **Threads.** Missions and graph changes run in parallel under ThreadSanitizer.
- **Failures.** Lost database connections, failed writes, and restarts in the middle of a mission.

CI runs all of this, the address and undefined-behaviour sanitizers, and the Docker stack.

**Not tested:** real drones, several servers sharing one database, and running for days. The sanitizers cover everything
below the gRPC layer; the packaged gRPC library does not work with them.

## Run it

```bash
docker compose up -d --build --wait     # PostGIS, and the server on port 50051 with 1,000 made-up zones
```

Without Docker (needs CMake, gRPC, SQLite and, for PostgreSQL, libpq):

```bash
cmake -S . -B build && cmake --build build -j
./build/zonegraph_server --db zones.db --vehicles 50        # --help lists every option
./build/zonegraph_cli --server localhost:50051 --command demo
```

Tests and measurements:

```bash
docker compose up -d --wait db
export ZONEGRAPH_TEST_POSTGRES=postgres://zonegraph:zonegraph@127.0.0.1:55432/zonegraph
ctest --test-dir build -LE bench

docker build -t zonegraph . && tools/load_test.py           # results/load
tools/bench_stores.sh                                       # results/stores
tools/city.sh                                               # results/city and the map
```

[proto/zonegraph.proto](proto/zonegraph.proto) is the API, [docs/design.md](docs/design.md) explains the graph, the
route search and the reservation rules.

## Limitations

- A mission reserves one charging slot, at its first refill, even when the route has several.
- Zone changes go to one server's memory. A second server on the same database would not see them until it restarts.
- Missions are kept in memory or SQLite, also when zones are in PostgreSQL.
- `capacity` only closes a zone when it is 0. The number of drones at a zone is not counted.
- No-fly checks treat the map as flat, which is fine for a city but not across a continent or the date line.
- The server has no sign-in and no encryption, so it belongs on a private network.

## What I learned

- Code that was never run against the real thing is a guess. The PostgreSQL store compiled and had tests, but it cut
  coordinates to six decimals and measured distances on a different Earth than the router did.
- A passing concurrency test only covers what it runs in parallel. Mine stressed the allocator, and the crash was in the
  graph next to it.
- Before looking for a faster lock, look at what happens inside it. Moving the route search out and making it aim at the
  goal gained far more than any database setting.
- A spatial index doesn't make a database fast by itself. PostgreSQL ran the radius query in 0.05 ms and then spent 0.5 ms
  planning it again on every call. Preparing each statement once made it eight times faster at 100,000 zones.

## Data

Map data © OpenStreetMap contributors, under the [Open Database License](https://opendatacommons.org/licenses/odbl/1-0/).
See [data/berlin](data/berlin/README.md).
