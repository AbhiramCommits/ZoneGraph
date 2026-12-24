# ZoneGraph design

## 1. Data model

```
Zone(id, type, location, capacity, charge_slots, active)
  type          DELIVERY | CHARGE | PICKUP
  location      LatLon(lat, lon)          lat in [-90,90], lon in [-180,180]
  capacity      concurrent missions the zone can receive (>= 0)
  charge_slots  physical charge bays (>= 1 for CHARGE zones, 0 otherwise)
  active        false means soft-deleted; kept for history and routing

NoFlyPolygon(id, vertices[LatLon])        >= 3 vertices, simple polygon

EdgeConstraints(max_range_m, reserve_margin_m)

Path(zone_ids[], total_distance_m, charge_stops, charge_zone_ids[])

Mission(id, idempotency_key, state, vehicle_id, charge_zone_id,
        from_zone_id, to_zone_id, vehicle_range_m, path,
        created_at, updated_at, deadline, payload_hash,
        vehicle_held, charge_slot_held)
```

### Persistence

`ZoneStore` is a pure-virtual interface with three implementations:

| Backend | Storage | Notes |
|---|---|---|
| `MemoryZoneStore` | `std::map` behind a mutex | used by tests and by `--db=:memory:` |
| `SqliteZoneStore` | SQLite file or `:memory:` | schema migration on open, IMMEDIATE transactions, lat/lon index for radius prefilters |
| `PostgresZoneStore` | PostgreSQL with PostGIS | compiled when libpq is present, chosen with `--postgres`; one connection, reconnects by itself |

`MissionStore` has `MemoryMissionStore` and `SqliteMissionStore`. Missions stay
in one of these also when zones are in PostgreSQL.

Radius queries always do a **bounding-box prefilter followed by exact
haversine filtering**. The box is computed by `BoundingBoxAround()`, which uses
the same sphere radius as `HaversineMeters()` plus a 0.1% margin, so the
prefilter can never drop a point that is exactly at the radius. The PostgreSQL
store finds candidates with `ST_DWithin` on a GiST index, 1% wider than asked,
and then applies the same haversine test, so all stores return the same zones.

`ZoneStore::Delete` is a **soft delete** (`active = false`). Listings hide
inactive rows unless `ListOptions::include_inactive` is set; `Get` still returns
them. The reason is that the topology graph keeps history and the flight-plan
audit trail must not lose a zone that a past mission referenced.

## 2. Geometry

Everything is evaluated on a sphere of radius 6 371 000 m.

* `HaversineMeters` — standard haversine; validated against three published
  city-pair distances to within 1%.
* `Contains` — ray casting (even-odd rule) in the (lon, lat) plane. Valid for
  city-scale extents; documented trade-off.
* `SegmentIntersects` — true when either endpoint is inside the polygon, or the
  segment *properly* crosses an edge (interior-to-interior crossing).
  A segment that only **grazes a single corner vertex** without entering the
  interior is deliberately reported as clear: the drone flies along the
  boundary, it does not enter the restricted volume. A segment that clips the
  corner and enters the interior *is* reported. Both cases are pinned by
  `SegmentIntersectTest.CornerGrazingIsClearButClippingIsNot`.

## 3. Topology graph

An edge `a -> b` exists iff:

1. `a != b`;
2. both zones are `active`;
3. `b.capacity > 0` (destination can still take traffic);
4. `HaversineMeters(a, b) <= EdgeConstraints::max_range_m`;
5. the `a -> b` segment does not enter any no-fly polygon.

Edges are **directed**, because rule 3 is asymmetric: a full zone can be
departed but not entered. `ComponentCount()` ignores direction (union-find over
the underlying undirected graph).

### Construction (`RebuildAll`)

Naive construction is O(n²); 50 000 zones is 2.5 billion pairs, which is not
viable. `Build()` buckets zones into a uniform lat/lon grid whose cell edge is
sized so that it spans at least `max_range_m` metres at **every** latitude in the
data set (`cell_deg = 1.05 * max_range_m / (R_deg * min|cos(lat)|)`). Any two
points within `max_range_m` are therefore guaranteed to be in the same or an
adjacent cell, so a 3×3 neighbourhood scan is exact — no edges are missed. This
makes construction roughly O(n · k) where `k` is the average degree.

### Incremental maintenance

The graph can be mutated without a full rebuild:

| Operation | Effect | Why it is exact |
|---|---|---|
| `AddZone` | adds the node, evaluates edges between it and every existing zone | only pairs involving the new zone can change |
| `RemoveZone` | drops the node and every edge touching it | removing a node cannot create edges |
| `UpdateZone` | drops the touching edges, stores the new zone, re-evaluates them | only pairs involving the zone can change |
| `AddNoFlyPolygon` | removes existing edges whose segment intersects the polygon; if the id exists, removes the old polygon first | a new polygon can only block; a replaced one can also unblock |
| `RemoveNoFlyPolygon` | re-evaluates every ordered pair whose endpoints lie in the polygon's bounding box padded by `max_range_m` | a blocked segment that passes through the box has both endpoints within one hop of it |

`TopologyGraph::Equals` compares zones, polygons, constraints and adjacency
lists, and `TopologyTest.IncrementalMatchesRebuildOverRandomMutations` asserts
`graph == rebuild(graph)` after each of 200 randomized mutations on a fixed
seed.

### Path queries

`ShortestPath` is Dijkstra over distance with a binary heap.

`FeasiblePathWithCharging` is a **state-space search over
`(zone, remaining_range)`** — chosen over a layered graph because the number of
distinct remaining-range values is data-dependent and a layered graph would need
an arbitrary bucketing parameter. Implementation:

* the search is A*: labels are expanded by `cost` plus the straight line to the
  destination, which is never longer than the route;
* each label carries `(cost, distance, remaining, stops, parent)`;
* `cost = distance + 1e-6 * stops`, so the primary objective is distance and
  the tie-break is fewer charge stops (1 µs of "distance" is far below any
  physical resolution);
* a hop is allowed iff `remaining >= hop_distance + reserve_margin_m`;
* arriving at a CHARGE zone emits **two** labels: the raw arrival (no refill)
  and a refilled label with `remaining = vehicle_range_m` and `stops + 1`;
* a label is discarded, before it is queued, when another label at the same zone
  has `cost <=` and `remaining >=` (Pareto dominance);
* the first label popped at the destination is optimal, because no label still
  in the queue can lead to a cheaper one;
* the parent chain records which labels were refills, which is how
  `Path::charge_zone_ids` is filled in.

`TopologyTest.ChargeAwareRoutesMatchAnIndependentCalculation` compares every
route in 60 random networks with a second method: shortest distances between all
zones, then shortest distances over start, chargers and destination.

Failure returns `kNotFound` with a reason string built by `ExplainNoRoute`,
e.g. `no route from 'A' to 'Z': direct segment blocked by no-fly polygon NF-7`.

## 4. Mission allocation

### State machine

```
                 +---------------------+
                 v                     |
 kRequested --> kReserved --> kExecuting --> kComplete
      |              |              |
      |              |              +--> kFailed   (reaper / failure)
      +--> kFailed   +--> kFailed
      +--> kCancelled+--> kCancelled
```

* `kComplete`, `kFailed`, `kCancelled` are terminal.
* `kExecuting -> kCancelled` is **not** allowed: an aircraft already in the air
  is ended by completing the mission or by the execution-TTL reaper.
* Every other transition returns `kFailedPrecondition` with both state names in
  the message.

### Critical section and the "no partial reservation" invariant

`Allocator` owns a single `std::mutex`. `AllocateMission` holds it for steps 1
and 2, computes the path without it, and holds it again from step 4 to the end,
where it first repeats step 2 in case the same request won in the meantime:

1. validate the request;
2. resolve idempotency (`kInvalidArgument` if the key is reused with a
   different payload, otherwise return the stored mission);
3. compute the charge-aware path;
4. determine the required charge zone;
5. **check** that a vehicle *and* (if required) a charge slot are free —
   returning `kConflict` naming the exhausted resource **before touching
   anything**;
6. apply the reservation to memory, then write mission + idempotency +
   inventory through `MissionStore` in **one transaction**; if the write fails
   the in-memory reservation is rolled back.

Step 6 writes only the vehicle and the charge zone that changed. State changes
follow the same rule: if the write fails, memory goes back to what it was.

Because steps 5 and 6 are in the same critical section, and step 5 performs no
mutation, a conflict can never consume a resource. `MissionTest.ChargeSlotConflictDoesNotConsumeVehicle`
asserts this directly (vehicle count unchanged, no mission row written).

### Idempotency

The key is `idempotency_key`; the payload is hashed with FNV-1a over
`from | to | vehicle_range_m | charge_zone_id` (17 significant digits). Replay
of the identical payload returns the original mission (same id, same
reservations) and increments `idempotent_hits`; reuse with a different payload
is `kInvalidArgument`. Both the mission row and the idempotency row are written
in the same transaction, so a crash cannot leave a key pointing at a mission
that does not exist.

### Reaper and the injectable clock

`ReaperTick(now)` makes time an explicit argument, and `Allocator` takes a
`std::function<TimePoint()>` clock. Reasons:

* TTL behaviour becomes deterministic and testable without `sleep`;
* the server can call `ReaperTick()` from a background thread while tests call
  `ReaperTick(fake_now)`;
* there is exactly one notion of "now" per tick, so a scan cannot straddle a
  clock change.

A `kReserved` mission past `reservation_ttl` or a `kExecuting` mission past
`execution_ttl` transitions to `kFailed` and returns its vehicle and charge
slot. The reaper looks only at missions that are not finished.

Deadlines are stored as milliseconds since 1970 and turned back into steady-clock
times on load, so they keep running while the server is down.

### Metrics

Counters are maintained under the same mutex: `requested`, `allocated`,
`rejected_conflict`, `rejected_invalid`, `reaped`, `idempotent_hits`,
`completed`, `cancelled`, plus derived gauges (`vehicles_available`,
`charge_slots_available`, `active_missions`). `GetStats` exposes them.

## 5. Service layer

```
gRPC (ZoneService / TopologyService / MissionService)
        |
        v
ZoneService (validation)      TopologyGraph        Allocator
        |                          ^                   |
        v                          |                   v
   ZoneStore  <---- rebuild/update -+            MissionStore
   (Memory | SQLite | PostGIS)
```

The gRPC layer is a thin translation layer (`src/grpc_service.cc`). Zone
mutations are mirrored into the live `TopologyGraph` and, for CHARGE zones, into
the allocator's slot inventory, so the in-process graph never drifts from the
store. Domain `StatusCode` maps to gRPC codes as follows: `kInvalidArgument ->
INVALID_ARGUMENT`, `kNotFound -> NOT_FOUND`, `kAlreadyExists -> ALREADY_EXISTS`,
`kConflict -> ABORTED`, `kFailedPrecondition -> FAILED_PRECONDITION`,
`kInternal -> INTERNAL`.

## 6. Threading model

* `ZoneStore` / `MissionStore` implementations guard their own state.
* `TopologyGraph` has a reader/writer lock: route queries run side by side,
  changes run alone.
* The gRPC layer lets one zone change through at a time, so the store and the
  graph see changes in the same order.
* `Allocator` is synchronised by one mutex; that mutex is the serialisation
  point for reservations and is what makes the allocation atomic.
