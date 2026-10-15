# ZoneGraph test inventory

`ctest` labels:

| Label | Contents | Run with |
|---|---|---|
| `unit` | geometry, zone, store, service, topology, mission | `ctest -LE "soak\|bench"` |
| `soak` | 16-thread concurrency soak | `ctest -L soak` |
| `bench` | path-query scaling benchmark | `ctest -L bench` |

Parameterized tests are instantiated once per backend (`memory`, `sqlite`), so
each row below contributes two ctest entries.

## `tests/geo_test.cc`

| Test | Invariant protected |
|---|---|
| `HaversineTest.KnownCityPairsWithinOnePercent` | the distance function matches three published great-circle distances (SF–NYC, London–Paris, Sydney–Melbourne) within 1% |
| `HaversineTest.ZeroAndSymmetric` | `d(p,p) == 0` and `d(a,b) == d(b,a)` |
| `GeoValidationTest.AcceptsRangeAndRejectsOutOfRange` | lat/lon range edges (±90/±180) accepted, just outside rejected |
| `GeoValidationTest.RejectsNaN` | NaN and ±∞ rejected |
| `PolygonBoundsTest.ComputesBoxAndRadiusBox` | polygon bounding box is exact; radius box contains every point within the radius |
| `PolygonContainsTest.ConvexSquare` | ray casting on a convex polygon |
| `PolygonContainsTest.ConcaveLShape` | ray casting on a concave polygon (notch is outside) |
| `SegmentIntersectTest.DetectsCrossingAndInteriorPoints` | crossing, one-endpoint-inside, fully-inside and fully-outside segments |
| `SegmentIntersectTest.CornerGrazingIsClearButClippingIsNot` | a segment that only grazes a corner is clear; one that clips the corner is a violation |
| `SegmentIntersectTest.SegmentBoundingBoxRejection` | bbox prefilter rejects far segments |

## `tests/zone_test.cc`

| Test | Invariant protected |
|---|---|
| `ZoneTypeTest.NamesRoundTrip` | `DELIVERY`/`CHARGE`/`PICKUP` name round trip |
| `ValidateZoneTest.*` | id syntax (empty, illegal chars, >128), coordinate ranges, NaN, negative counters, CHARGE requires ≥1 slot, non-CHARGE forbids slots |
| `StatusTest.ToStringAndComparison` | `Status` codes and `"CODE: message"` rendering |
| `StatusOrTest.ValueAndError` | `StatusOr` value / error paths and `ValueOr` |

## `tests/zone_store_test.cc` (`memory` + `sqlite`)

| Test | Invariant protected |
|---|---|
| `CrudRoundTrip` | create → get → update → get reflects every field |
| `DuplicateCreateIsRejected` | unique zone ids (`kAlreadyExists`) |
| `DuplicateAfterSoftDeleteStillRejected` | a soft-deleted row still owns its id |
| `GetMissingIsNotFound` / `UpdateMissingIsNotFound` / `DeleteMissingIsNotFound` | `kNotFound` on every missing-id path |
| `SoftDeleteHidesFromListsButGetStillWorks` | soft delete + `include_inactive` filtering |
| `ListByTypeFilters` | type filtering |
| `RadiusQueryMatchesHandComputedSet` | radius query returns exactly the hand-computed set at 0/111/556/880/2226 m offsets |
| `RadiusQueryExcludesDistantZones` | bbox prefilter + haversine filter excludes a far zone |
| `NoFlyPolygonUpsertListDelete` | polygon upsert replaces geometry; delete returns `kNotFound` the second time |

## `tests/zone_service_test.cc` (`memory` + `sqlite`)

| Test | Invariant protected |
|---|---|
| `CreateZoneValidatesAndStores` | validation passes then the value round-trips |
| `BadCoordinatesReturnInvalidArgument` | bad lat → `kInvalidArgument` mentioning "lat" |
| `DuplicateIdReturnsAlreadyExists` | duplicate id → `kAlreadyExists` |
| `GetMissingReturnsNotFound` / `GetEmptyIdReturnsInvalidArgument` | not-found vs. malformed |
| `UpdateMissingReturnsNotFound` / `UpdateInvalidReturnsInvalidArgument` | update error paths |
| `DeleteMissingReturnsNotFound` / `DeleteSoftDeletes` | soft delete semantics through the service |
| `QueryRadiusValidatesInputs` | bad center / non-positive radius → `kInvalidArgument` |
| `QueryRadiusFiltersByType` | radius + type filter composition |
| `UpsertNoFlyZoneValidation` | empty id, <3 vertices and out-of-range vertices rejected |

## `tests/topology_test.cc`

| Test | Invariant protected |
|---|---|
| `KnownShortestPathsOnEightZoneFixture` | hand-computed shortest paths (`A→G = A,F,G`; `A→H = A,E,H`), neighbor lists, components |
| `NoFlyPolygonForcesDetour` | a polygon on the direct segment forces the detour and removing it restores the shorter route |
| `NoRouteReasonNamesTheBlockingPolygon` | `kNotFound` message names the blocking polygon |
| `DisconnectedGraphReturnsNotFound` | `ComponentCount() == 2` and unreachable pair → `kNotFound` |
| `DestinationWithoutCapacityIsUnreachable` | destination capacity 0 removes the edge ("no partial reservation" at the graph level) |
| `VehicleRangeRequiresChargeStops` | 8000 m → 0 stops, 5000 m → 1 stop, 4000 m → 2 stops (C1 then C2), 2000 m → `kNotFound` |
| `ChargeStopsAreRequiredOnlyWhenChargeZonesExist` | the same chain without CHARGE zones is unroutable |
| `InvalidVehicleRangeIsRejected` | zero/negative range → `kInvalidArgument`; unknown zone → `kNotFound` |
| `IncrementalZoneMutationsMatchRebuild` | add/update-flag/remove followed by full rebuild is structurally identical |
| `IncrementalMatchesRebuildOverRandomMutations` | 200 seeded random mutations, `graph == rebuild(graph)` after each one |
| `NoFlyEdgeCasesAndMissingZones` | every missing-id error path |

## `tests/mission_test.cc`

| Test | Invariant protected |
|---|---|
| `HappyPathLifecycle` | RESERVED → EXECUTING → COMPLETE; the vehicle and charge slot are returned |
| `EveryIllegalTransitionIsRejected` | every illegal transition (including cancel-while-executing and anything out of a terminal state) is `kFailedPrecondition` |
| `CancelReleasesReservation` | cancel frees the vehicle and slot |
| `ConflictWhenVehiclesExhausted` | exhaustion → `kConflict` naming the resource; completing frees it again |
| `ChargeSlotConflictDoesNotConsumeVehicle` | **no partial reservation**: slot conflict leaves the vehicle pool and mission count untouched |
| `IdempotentReplayReturnsIdenticalMission` | replay returns the same mission id with no second allocation |
| `SameKeyDifferentPayloadIsInvalid` | key reuse with a different payload → `kInvalidArgument` |
| `InvalidRequestsAreRejected` | empty key, missing endpoints, non-positive range, unroutable pair, non-CHARGE charge zone, unknown mission |
| `ReaperReleasesStrandedReservation` | fake clock: not reaped before the TTL, reaped after, resource allocatable again, second tick reaps nothing |
| `ReaperReleasesStrandedExecution` | execution TTL path |
| `StatsTrackEveryCounter` | every counter and gauge |
| `MissionStateMachineTest.TransitionTableIsExplicit` | the full transition table, both directions |

## `tests/mission_store_test.cc` (`memory` + `sqlite`)

| Test | Invariant protected |
|---|---|
| `MissionPutGetList` | record round trip incl. path, flags and upsert |
| `IdempotencyAndInventory` | idempotency hash (64-bit), vehicle availability and slot counts survive a round trip |
| `AllocatorReloadsItsEntireState` | a second allocator sharing the store reconstructs inventory, missions, held resources and idempotency; replaying the key after reload returns the original mission |

## `tests/postgres_store_test.cc` (only when libpq was found)

| Test | Invariant protected |
|---|---|
| `UnreachableServerFailsCleanly` | connecting to a closed port yields `kInternal` with a libpq message, no crash and no leak |
| `InvalidHostFailsCleanly` | an unresolvable host yields `kInternal` |

The PostGIS query paths (`ST_DWithin`, GiST indexes) need a live server and are
therefore not covered here; they are compile-verified only. See the README's
limitations section.

## `tests/soak_test.cc` (label `soak`)

`ConcurrentAllocationPreservesResourceAccounting` — 16 threads × 400 ops over a
hub-and-ring topology where every delivery→delivery trip needs a charge slot;
one op in eight releases a random in-flight mission. Asserts:

* `vehicles_available + active_missions == vehicles_total` at every sample;
* `active_missions <= 50` (pool size) and at most 30 charge slots held;
* no vehicle id is ever held by two missions at once;
* every rejection is `kConflict` (never `kInternal`/`kNotFound`);
* every idempotency key maps to exactly one mission id across all replays;
* after completing everything, `vehicles_available == 50` and
  `charge_slots_available == 30`.

## `tests/path_benchmark.cc` (label `bench`)

`Scaling` — builds synthetic graphs at 100 / 1 000 / 10 000 / 50 000 zones and
measures build time, edge and component counts, peak-RSS delta and
p50/p95/p99 latency over 1000 randomized queries for both `ShortestPath` and
`FeasiblePathWithCharging`. Writes `docs/benchmarks.md`.
