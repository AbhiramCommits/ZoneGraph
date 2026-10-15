# ZoneGraph

ZoneGraph is a C++17 geospatial topology and mission-allocation backend for an
autonomous delivery network. It models a drone delivery area as a set of typed
**zones** (DELIVERY, CHARGE, PICKUP) with validated latitude/longitude
coordinates, derives a routable **topology graph** in which an edge exists only
when a hop is within range, clear of every no-fly polygon and lands on a zone
that still has capacity, and serves a **mission allocation** API that atomically
reserves one vehicle plus one charge slot per request. Missions are idempotent
on a client-supplied key and are driven through an explicit state machine by a
timeout reaper, so a crashed client can never strand a vehicle forever.

Everything in this document was measured on the machine described in
`docs/results.txt`; no figure is estimated.

---

## Contents

- [Quick start](#quick-start)
- [Architecture](#architecture)
- [Repository layout](#repository-layout)
- [API reference](#api-reference)
- [How to run](#how-to-run)
- [Design decisions and trade-offs](#design-decisions-and-trade-offs)
- [Results](#results)
- [Known limitations and next steps](#known-limitations-and-next-steps)

---

## Quick start

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -j
ctest --test-dir build --output-on-failure
```

That configures, compiles and runs the whole suite — including the 16-thread
soak test and the 50 000-zone benchmark — with no external services and no
network access beyond the one-time GoogleTest download.

```bash
make build test soak bench     # same thing, split by concern
make run                       # start the gRPC server on :50051
make results                   # full pipeline -> docs/results.txt
```

---

## Architecture

```
                      gRPC (proto/zonegraph.proto)
      +-----------------------+------------------------+
      |                       |                        |
 ZoneService           TopologyService           MissionService
 (validation)          (routing)                 (allocation)
      |                       |                        |
      v                       v                        v
  ZoneService  -------->  TopologyGraph  <------->   Allocator
      |                   (zones, no-fly,            (vehicles,
      |                    EdgeConstraints)           charge slots,
      |                                                state machine,
      |                                                reaper)
      v                       ^                        v
  ZoneStore  <------ zone + polygon mutations     MissionStore
  +---------------+                               +----------------+
  | MemoryZoneStore|                              | MemoryMission  |
  | SqliteZoneStore|  (default)                   | SqliteMission  |
  | PostgresZone   |  (optional, libpq/PostGIS)   +----------------+
  +---------------+
```

* **`zonegraph_core`** — geometry, zone/status types, the in-memory stores, the
  zone service, the topology graph and the allocator. No gRPC, no SQLite.
* **`zonegraph_sqlite`** — `SqliteZoneStore` + `SqliteMissionStore`.
* **`zonegraph_proto`** — generated protobuf/gRPC bindings.
* **`zonegraph_grpc`** / **`zonegraph_server`** — the transport layer and binary.

### Mission state machine

```
                        reserve vehicle + slot
   kRequested  ------------------------------> kReserved
        |                                        |      |
        | cancel / fail                          |      | reservation TTL expires
        v                                        |      | (reaper)
   kCancelled  <---- cancel                      |      v
                                                 |   kFailed   (terminal)
        kReserved --- start ---> kExecuting -----+
                                     |      |
                                     |      | execution TTL expires (reaper)
                                     |      v
                                     |   kFailed   (terminal)
                                     |
                                     +------> kComplete  (terminal)
```

Legal transitions are exactly those drawn above.
`kExecuting -> kCancelled` is deliberately **not** legal: an aircraft already in
the air is ended by completing the mission or by the execution-TTL reaper.
`kComplete`, `kFailed` and `kCancelled` are terminal. Anything else returns
`FAILED_PRECONDITION` and names both states in the message.

### Concurrency model

`Allocator` owns **one** `std::mutex`. The whole of `AllocateMission` —
idempotency lookup, path computation, availability check, reservation and the
persistence write — runs inside that single critical section. Crucially the
availability check performs **no mutation**, so a conflict cannot leave a
half-taken resource behind: if a vehicle *or* the required charge slot is
unavailable, both are left untouched and the call returns `ABORTED` naming the
exhausted resource. The reservation is applied to memory and written through
`MissionStore` in a single transaction; if the write fails the in-memory
reservation is rolled back. `MissionTest.ChargeSlotConflictDoesNotConsumeVehicle`
asserts this directly, and the soak test re-asserts the invariant
`vehicles_available + active_missions == vehicles_total` from 16 threads.

`ZoneStore` / `MissionStore` guard their own state. `TopologyGraph` is **not**
internally synchronised — see [limitations](#known-limitations-and-next-steps).

---

## Repository layout

```
CMakeLists.txt            build definition (FetchContent for GoogleTest)
include/zonegraph/        public headers (geo, zone, status, stores,
                          zone_service, topology, mission, mission_store,
                          synthetic, postgres_zone_store, grpc_service)
src/                      implementations + server_main.cc
proto/zonegraph.proto     the entire network contract
tests/                    GoogleTest suites (unit / soak / bench)
tools/                    gen_zones, zonegraph_cli, format.sh, lint.sh,
                          run_results.sh
docs/                     design.md, testing.md, benchmarks.md, results.txt
Dockerfile                multi-stage build (see "Docker" below)
.github/workflows/ci.yml  build+test matrix, sanitizers, format+clang-tidy
Makefile                  build/test/soak/bench/fmt/lint/run/results
```

---

## API reference

All RPCs live in `proto/zonegraph.proto`. Domain error codes map to gRPC codes
as: `kInvalidArgument -> INVALID_ARGUMENT`, `kNotFound -> NOT_FOUND`,
`kAlreadyExists -> ALREADY_EXISTS`, `kConflict -> ABORTED`,
`kFailedPrecondition -> FAILED_PRECONDITION`, `kInternal -> INTERNAL`.

### `ZoneService`

| RPC | Request → Response | Errors |
|---|---|---|
| `CreateZone` | `{Zone}` → `{Zone}` | `INVALID_ARGUMENT` (id syntax, lat/lon out of range or NaN, negative counters, CHARGE zone with 0 slots, non-CHARGE zone with slots) · `ALREADY_EXISTS` (id taken, even by a soft-deleted row) · `INTERNAL` |
| `GetZone` | `{id}` → `{Zone}` | `INVALID_ARGUMENT` (empty id) · `NOT_FOUND` |
| `UpdateZone` | `{Zone}` → `{Zone}` | `INVALID_ARGUMENT` (as CreateZone) · `NOT_FOUND` · `INTERNAL` |
| `DeleteZone` | `{id}` → `{}` | `INVALID_ARGUMENT` (empty id) · `NOT_FOUND` · `INTERNAL`. **Soft delete**: sets `active = false` |
| `ListZones` | `{type?, include_inactive, center?, radius_m?}` → `{Zone[]}` | `INVALID_ARGUMENT` (bad center, `radius_m <= 0`, unknown type) |
| `UpsertNoFlyZone` | `{NoFlyZone}` → `{}` | `INVALID_ARGUMENT` (empty id, <3 vertices, out-of-range vertex) |
| `ListNoFlyZones` | `{}` → `{NoFlyZone[]}` | `INTERNAL` |

When `center` is present `ListZones` becomes a radius query: a bounding-box
prefilter on a lat/lon index followed by exact haversine filtering.

### `TopologyService`

| RPC | Request → Response | Errors |
|---|---|---|
| `GetPath` | `{from_zone_id, to_zone_id, vehicle_range_m?}` → `{Path}` | `INVALID_ARGUMENT` (non-positive `vehicle_range_m`) · `NOT_FOUND` (unknown zone, or the reason string for an unreachable pair) |
| `GetTopologySummary` | `{}` → counts/constraints | `FAILED_PRECONDITION` (topology not attached — never happens in `zonegraph_server`) |

`Path { zone_ids[], total_distance_m, charge_stops, charge_zone_ids[] }`.
`vehicle_range_m` absent means plain shortest path; present means charge-aware
routing and `charge_zone_ids` lists the zones where the vehicle actually
refilled.

### `MissionService`

| RPC | Request → Response | Errors |
|---|---|---|
| `RequestMission` | `{idempotency_key, from_zone_id, to_zone_id, vehicle_range_m, charge_zone_id?}` → `{Mission}` | `INVALID_ARGUMENT` (empty key/endpoints, non-positive range, key reused with a different payload, pinned charge zone not on the path or not a CHARGE zone) · `NOT_FOUND` (no feasible path) · `ABORTED` (no vehicle, or no charge slot at the required zone) · `INTERNAL` (persistence) |
| `StartExecution` | `{mission_id}` → `{Mission}` | `NOT_FOUND` · `FAILED_PRECONDITION` (illegal transition) |
| `CompleteMission` | `{mission_id}` → `{Mission}` | `NOT_FOUND` · `FAILED_PRECONDITION` |
| `CancelMission` | `{mission_id}` → `{Mission}` | `NOT_FOUND` · `FAILED_PRECONDITION` |
| `GetMission` | `{mission_id}` → `{Mission}` | `NOT_FOUND` |
| `GetStats` | `{}` → counters + gauges | — |

`RequestMission` is idempotent on `idempotency_key`. Replaying the identical
payload returns the original mission (same id, same reservations) and never
double-allocates; reusing the key with a different payload is
`INVALID_ARGUMENT`.

---

## How to run

### Configure, build, test

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -j
ctest --test-dir build --output-on-failure          # unit + integration + soak + bench
ctest --test-dir build -LE "soak|bench"             # unit + integration only
ctest --test-dir build -L soak                      # concurrency soak only
ctest --test-dir build -L bench                     # benchmark only (writes docs/benchmarks.md)
```

### Useful CMake options

| Option | Default | Effect |
|---|---|---|
| `ZONEGRAPH_BUILD_TESTS` | `ON` | build the GoogleTest suite |
| `ZONEGRAPH_WARNINGS_AS_ERRORS` | `ON` | `-Wall -Wextra -Wpedantic -Wshadow ... -Werror` |
| `ZONEGRAPH_ENABLE_ASAN` | `OFF` | `-fsanitize=address,undefined` |
| `ZONEGRAPH_ENABLE_TSAN` | `OFF` | `-fsanitize=thread` |
| `ZONEGRAPH_ENABLE_GRPC` | `ON` | build the API layer when gRPC/Protobuf are found |
| `ZONEGRAPH_ENABLE_POSTGRES` | `ON` | compile the PostGIS store when libpq is present |

### Server

```bash
./build/zonegraph_server --port 50051 --vehicles 50 --db :memory: \
    --reservation_ttl_ms 30000 --execution_ttl_ms 300000 --max-range-m 3000
```

| Flag | Default | Meaning |
|---|---|---|
| `--port` | `50051` | gRPC listen port |
| `--db` | `:memory:` | SQLite path, or `:memory:` for an ephemeral store |
| `--vehicles` | `50` | size of the vehicle pool |
| `--reservation_ttl_ms` | `30000` | RESERVED → FAILED timeout |
| `--execution_ttl_ms` | `300000` | EXECUTING → FAILED timeout |
| `--max-range-m` | `3000` | topology hop limit |
| `--reserve-margin-m` | `0` | extra range the vehicle must keep in hand |
| `--seed-zones` / `--seed-polygons` / `--seed` | `0 / 0 / 1` | preload a deterministic synthetic network |
| `--reaper-interval-ms` | `500` | background reaper period |

`SIGINT`/`SIGTERM` trigger a graceful shutdown.

### Worked example: create zones, then request a mission

Real output from `tools/zonegraph_cli` against a server started with the
defaults (this exact block is also in `docs/results.txt`):

```
$ ./build/zonegraph_server --port 50999 --vehicles 3
$ ./build/zonegraph_cli --server localhost:50999 --command demo
== Creating zones ==
  P0 created at (37.000000, -122.000000)
  C1 created at (37.017986, -122.000000)
  C2 created at (37.035973, -122.000000)
  C3 created at (37.053959, -122.000000)
  D0 created at (37.071946, -122.000000)

== Listing zones ==
  C1   type=2 capacity=3 charge_slots=2
  C2   type=2 capacity=3 charge_slots=2
  C3   type=2 capacity=3 charge_slots=2
  D0   type=1 capacity=3 charge_slots=0
  P0   type=3 capacity=3 charge_slots=0

== Topology summary ==
  zones=5 edges=8 components=1 no_fly_polygons=0 avg_degree=1.60

== Feasible path P0 -> D0 (vehicle_range=4500 m) ==
  P0 -> C1 -> C2 -> C3 -> D0
  total_distance_m=8000.0 charge_stops=1

== Requesting a mission ==
  mission-1 state=RESERVED vehicle=vehicle-1 charge_zone=C2 path=P0->C1->C2->C3->D0

== Idempotent replay of the same request ==
  replayed -> mission-1 (same mission: yes)

== Starting execution ==
  mission-1 state=EXECUTING

== Completing mission ==
  mission-1 state=COMPLETE

== Allocator stats ==
  requested=2 allocated=1 completed=1 conflict=0 invalid=0 idempotent_hits=1
  vehicles=3/3 charge_slots=6/6
```

The 8000 m chain cannot be flown on a 4500 m battery without a refill, and the
only single refill that works is at **C2** — the allocator reserves that slot,
not merely the first CHARGE zone on the path.

### Docker

```bash
docker build -t zonegraph .
docker run --rm -p 50051:50051 zonegraph
```

**Docker was not available in the environment this project was built in.** The
Docker CLI is installed but no daemon is running
(`Cannot connect to the Docker daemon`), so `Dockerfile` was never built and no
container result is claimed anywhere in this README. The file is a standard
multi-stage build: an Ubuntu 24.04 builder stage compiles with CMake/Ninja using
the distribution's gRPC and protobuf packages, the runtime shared objects are
collected with `ldd`, and a slim Ubuntu 24.04 runtime stage carries only
`zonegraph_server` plus those libraries.

---

## Design decisions and trade-offs

### SQLite by default, PostgreSQL/PostGIS optional

The brief requires that the build run and be tested without a live database.
SQLite (embedded, zero configuration, ACID, in-process) satisfies that and still
exercises real persistence: schema migration on open, unique zone ids,
`IMMEDIATE` transactions around every mutation, an index-backed bounding-box
prefilter for radius queries and a `:memory:` mode for tests. `libpq` is probed
at configure time and the PostgreSQL/PostGIS implementation compiles only when
it is present, so a developer without a database server still gets a fully
working build. `docs/design.md` carries the full comparison.

### State-space charge routing instead of a layered graph

`FeasiblePathWithCharging` searches the state space `(zone, remaining_range)`
with Pareto dominance on `(cost, remaining)`. The alternative — a layered graph
with one layer per battery state — requires choosing a discretisation step, and
the "right" step is data-dependent (it decides which routes exist at all). The
state-space formulation has no such parameter: remaining range is exact, and
dominance keeps the label set small. The cost is that the search is a
multi-label Dijkstra rather than a plain one, which is why charge-aware queries
are visibly slower than `ShortestPath` in the results below. A tiny per-stop
penalty (`1e-6` m) breaks distance ties in favour of fewer charge stops without
affecting any physical comparison.

### Idempotency key semantics

The key is opaque and client-supplied; the server never invents one. The payload
that must stay identical is `(from_zone_id, to_zone_id, vehicle_range_m,
charge_zone_id)`, hashed with FNV-1a. Same key + same payload returns the
original mission unchanged and counts an `idempotent_hits`. Same key + different
payload is rejected with `INVALID_ARGUMENT` rather than silently honoured,
because that pattern almost always means a client bug and quietly returning the
old mission would hide it. The mission row and the idempotency row are written
in the same transaction, so a key can never point at a mission that does not
exist.

### Why the reaper's clock is injectable

* TTL behaviour becomes deterministic: the tests advance a fake clock instead of
  sleeping, so `ReaperReleasesStrandedReservation` runs in microseconds and can
  assert "not reaped at TTL-1 ms, reaped at TTL+1 ms".
* Production code calls `ReaperTick()` (which reads the injected system clock)
  from a background thread while tests call `ReaperTick(fake_now)` explicitly.
* One `now` per tick means a single scan cannot straddle a clock change.

### Soft delete

`DeleteZone` flips `active` rather than removing the row. Missions and the
topology keep history; an audit of a past flight plan must not lose the zone it
referenced. Listings hide inactive zones unless `include_inactive` is set, and a
soft-deleted id still collides on `CreateZone` so an id can never be recycled
underneath historical data.

### Directed edges

Rules 3 and 4 of the edge predicate are asymmetric (destination capacity is a
one-way constraint), so the graph is directed. `ComponentCount()` deliberately
ignores direction so that "is this network one piece?" has the intuitive answer.

### Planar geometry for polygons

Distances use haversine on a sphere; point-in-polygon and segment intersection
work in the (lon, lat) plane. Over the city-scale extents no-fly polygons
actually occupy, the planar error is far below the coordinate precision of the
data. A segment that only grazes a polygon corner without entering the interior
is treated as clear; one that clips the corner is a violation. Both cases are
pinned by tests.

---

## Results

Every number below is copied from `docs/results.txt` (the transcript of
`tools/run_results.sh`) and `docs/benchmarks.md`. The transcript header records
the git revision and a `git status` line showing that the run was made from the
working tree that became this commit.

### Test suite

| Configuration | ctest entries | Passed | Failed |
|---|---:|---:|---:|
| `RelWithDebInfo`, unit + integration (`-LE "soak\|bench"`) | 98 | 98 | 0 |
| `RelWithDebInfo`, soak (`-L soak`) | 1 | 1 | 0 |
| `RelWithDebInfo`, benchmark (`-L bench`) | 1 | 1 | 0 |
| ASan + UBSan (`-LE bench`) | 99 | 99 | 0 |
| ThreadSanitizer (`-LE bench`) | 99 | 99 | 0 |

Pass rate: **100%** in every configuration, with **zero** compiler warnings
(the build uses `-Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor
-Wold-style-cast -Wcast-align -Wunused -Woverloaded-virtual -Wnull-dereference
-Wdouble-promotion -Wformat=2 -Werror`) and **zero** sanitizer reports.

### Topology scaling and path-query latency

Synthetic network: square box of side `0.5 * sqrt(zone_count)` km,
`max_range_m = 700`, `reserve_margin_m = 50`, 10 no-fly polygons, 10% CHARGE /
10% PICKUP / 80% DELIVERY, 2% inactive. 1000 uniformly random zone pairs per
scale per algorithm; charge-aware vehicle range 5000 m.

| Zones | Edges | Components | Build (ms) | Peak RSS Δ (MB) | ShortestPath p50 / p95 / p99 (ms) | found | Charge-aware p50 / p95 / p99 (ms) | found |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 100 | 276 | 25 | 0.39 | 0.1 | 0.007 / 0.019 / 0.034 | 231/1000 | 0.019 / 0.073 / 0.139 | 216/1000 |
| 1000 | 5412 | 50 | 5.44 | 0.5 | 0.304 / 0.761 / 1.253 | 709/1000 | 1.487 / 4.200 / 7.062 | 696/1000 |
| 10000 | 57984 | 281 | 92.32 | 5.0 | 5.297 / 15.466 / 25.584 | 926/1000 | 33.446 / 83.411 / 121.532 | 924/1000 |
| 50000 | 294014 | 1287 | 531.41 | 23.1 | 32.496 / 87.497 / 129.628 | 940/1000 | 239.240 / 611.063 / 769.587 | 920/1000 |

Mean latencies (ms):

| Zones | ShortestPath mean | Charge-aware mean |
|---:|---:|---:|
| 100 | 0.009 | 0.029 |
| 1000 | 0.333 | 1.757 |
| 10000 | 6.211 | 37.133 |
| 50000 | 37.837 | 268.036 |

Reading these honestly: building 50 000 zones with 294 014 edges takes 531 ms and
about 23 MB of peak-RSS headroom. A plain shortest-path query settles in tens of
milliseconds even at 50 000 zones, but the Pareto label-setting charge-aware
search is roughly an order of magnitude more expensive at that scale
(239 ms p50). At 50 000 zones the synthetic graph is also genuinely fragmented
(1287 components) and 60 of the 1000 sampled pairs have no route at all, which
is why the `found` column is not 1000. Latency on this laptop varies noticeably
between runs (earlier runs of the same benchmark measured a 124 ms build and a
11 ms ShortestPath p50 at 50 000 zones); the table above is the run recorded in
`docs/benchmarks.md`.

### Concurrency soak

16 threads × 400 operations = 6400 requests against a pool of 50 vehicles and
30 charge slots on a hub-and-ring topology where every delivery→delivery trip
must take a slot at the hub. One operation in eight releases a random in-flight
mission, so reserve and release run concurrently. Deliberate idempotency-key
collisions: 32 shared keys, each reused by every thread.

| Configuration | Threads | Requests | OK | Conflict | Invalid | Other errors | Max concurrent active | Wall time (ms) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `RelWithDebInfo` | 16 | 6400 | 1561 | 4039 | 0 | 0 | 50 | 83 |
| ASan + UBSan | 16 | 6400 | 1333 | 4267 | 0 | 0 | 50 | 371 |
| ThreadSanitizer | 16 | 6400 | 1597 | 4003 | 0 | 0 | 50 | 1153 |

Resource reconciliation and idempotency, same runs:

| Configuration | Missions created | Completed during drain | Allocated | Idempotent hits | Vehicles free | Charge slots free |
|---|---:|---:|---:|---:|---:|---:|
| `RelWithDebInfo` | 160 | 50 | 160 | 1401 | 50/50 | 30/30 |
| ASan + UBSan | 166 | 49 | 166 | 1167 | 50/50 | 30/30 |
| ThreadSanitizer | 173 | 50 | 173 | 1424 | 50/50 | 30/30 |

In all three runs: `active_missions` never exceeded the 50-vehicle pool,
`vehicles_available + active_missions == vehicles_total` held at every sample,
no vehicle id was ever held by two missions at once, no more than 30 charge
slots were held, every rejection was `ABORTED` (zero `INTERNAL`, zero
`NOT_FOUND`), every shared idempotency key resolved to exactly one mission id
across all 16 threads, and after draining, both pools returned to their exact
starting counts (50 and 30).

### Sanitizers

* **AddressSanitizer + UndefinedBehaviorSanitizer** — 99/99 tests passed, no
  leak, no out-of-bounds and no UB diagnostic was emitted.
* **ThreadSanitizer** — 99/99 tests passed, and the soak test produced no data
  race report. The transcript contains the soak counters and exit code 0 for the
  TSan soak run; there is no TSan warning block anywhere in the file.

### Docker

Not measured. The Docker CLI is installed on this machine but the daemon is not
running (`Cannot connect to the Docker daemon at
unix:///Users/abhiramkasireddi/.docker/run/docker.sock`), so `docker build .`
was never attempted and no image size, start-up time or container result is
claimed. `Dockerfile` is provided but unverified.

---

## Known limitations and next steps

**Concurrency**

* `TopologyGraph` is not internally synchronised. In `zonegraph_server` it is
  mutated only from gRPC handler threads, so a `CreateZone` racing a `GetPath`
  is undefined. A reader/writer lock around the graph (or an immutable
  copy-on-write snapshot swapped under a mutex) is the right fix.
* `AllocateMission` serialises on one mutex. That is what makes reservations
  atomic and it is fine at the measured rates, but it is a single-core ceiling;
  sharding by charge zone or per-resource queues would scale further.

**Time and recovery**

* `Allocator` uses `steady_clock`, and persisted deadlines are milliseconds
  relative to a per-process epoch. Reloading a SQLite file in a new process
  therefore reinterprets existing deadlines. Wall-clock timestamps (or storing
  the epoch) are needed for correct cross-restart TTLs.
* The reaper only runs while the process is alive. A crash leaves RESERVED rows
  behind until the next boot reaps them via `LoadFromStore` + `ReaperTick`.

**Allocation semantics**

* Even when the chosen path refills more than once, the allocator reserves a
  single charge slot (at the first refill zone). A production system would
  either reserve every refill stop or model charge bays as a queue with arrival
  times.
* Vehicle selection is "lowest free id": deterministic and easy to test, but not
  load-aware.
* `Zone.capacity` gates incoming edges as a static `> 0` test. There is no
  runtime occupancy accounting, so a popular zone can be oversubscribed.

**Geometry and data**

* Point-in-polygon and segment intersection are planar in (lon, lat). That is
  accurate for city-scale no-fly volumes, not for continent-scale ones, and
  antimeridian-crossing radius queries are not handled.
* The PostgreSQL/PostGIS store is compile-verified only: libpq was present so
  the code builds and its failure paths are tested, but no live server was
  available, so `ST_DWithin`/GiST behaviour is untested.
  `tests/postgres_store_test.cc` covers connection failure only.
* The benchmark uses a synthetic uniform network. Real zone distributions are
  clustered, which changes both edge counts and query cost.

**Operations**

* The gRPC server is plaintext with no authentication, authorisation, rate
  limiting or TLS.
* Metrics are in-process counters exposed by `GetStats`; there is no exporter.

**Next steps**, roughly in priority order:

1. Wall-clock deadlines plus a boot-time reap pass, so TTLs survive restarts.
2. Reader/writer protection for `TopologyGraph` and a snapshot-swap query path.
3. Reserve every refill stop on a path, and model charge bays as a queue.
4. PostGIS integration tests against a containerised PostgreSQL in CI.
5. Streaming mission updates (`SubscribeMission`) and an OpenTelemetry exporter.
6. Replace the uniform grid edge builder with a static geospatial index for
   very large, unevenly distributed networks.

