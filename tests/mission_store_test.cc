// Copyright 2026 ZoneGraph Authors
//
// MissionStore contract tests. The same body runs against the in-memory and
// SQLite implementations, plus an end-to-end check that an Allocator can
// reload its entire state (inventory, missions, idempotency) from the store.

#include "zonegraph/mission_store.h"

#include <gtest/gtest.h>

#include <cmath>
#include <functional>
#include <memory>
#include <ostream>
#include <string>
#include <vector>

#include "zonegraph/mission.h"
#include "zonegraph/sqlite_mission_store.h"
#include "zonegraph/topology.h"

namespace zonegraph {
namespace {

constexpr double kPi = 3.14159265358979323846;

struct Backend {
  std::string name;
  std::function<std::unique_ptr<MissionStore>()> make;
};

void PrintTo(const Backend& backend, std::ostream* os) {
  *os << backend.name;
}

std::string BackendName(const ::testing::TestParamInfo<Backend>& info) {
  return info.param.name;
}

std::unique_ptr<MissionStore> MakeMemory() {
  return std::make_unique<MemoryMissionStore>();
}

std::unique_ptr<MissionStore> MakeSqlite() {
  auto store = SqliteMissionStore::Open(":memory:");
  EXPECT_TRUE(store.ok()) << store.status().ToString();
  return std::unique_ptr<MissionStore>(std::move(store).value().release());
}

class MissionStoreTest : public ::testing::TestWithParam<Backend> {
 protected:
  void SetUp() override { store_ = GetParam().make(); }
  std::unique_ptr<MissionStore> store_;
};

INSTANTIATE_TEST_SUITE_P(Backends, MissionStoreTest,
                         ::testing::Values(Backend{"memory", MakeMemory},
                                           Backend{"sqlite", MakeSqlite}),
                         BackendName);

MissionRecord MakeRecord(const std::string& id) {
  MissionRecord record;
  record.id = id;
  record.idempotency_key = "key-" + id;
  record.state = static_cast<int>(MissionState::kReserved);
  record.vehicle_id = "v1";
  record.charge_zone_id = "C1";
  record.from_zone_id = "P0";
  record.to_zone_id = "D0";
  record.vehicle_range_m = 4000.0;
  record.path_zone_ids = {"P0", "C1", "C2", "D0"};
  record.path_distance_m = 7500.0;
  record.path_charge_stops = 1;
  record.deadline_ms = 12345;
  record.updated_at_ms = 99;
  record.vehicle_held = true;
  record.charge_slot_held = true;
  return record;
}

TEST_P(MissionStoreTest, MissionPutGetList) {
  ASSERT_TRUE(store_->BeginTransaction().ok());
  ASSERT_TRUE(store_->PutMission(MakeRecord("m1")).ok());
  ASSERT_TRUE(store_->CommitTransaction().ok());
  ASSERT_TRUE(store_->PutMission(MakeRecord("m2")).ok());

  auto got = store_->GetMission("m1");
  ASSERT_TRUE(got.ok());
  EXPECT_EQ(got->id, "m1");
  EXPECT_EQ(got->charge_zone_id, "C1");
  EXPECT_EQ(got->path_zone_ids.size(), 4u);
  EXPECT_NEAR(got->path_distance_m, 7500.0, 1e-9);
  EXPECT_TRUE(got->charge_slot_held);

  // Upsert replaces.
  MissionRecord updated = MakeRecord("m1");
  updated.state = static_cast<int>(MissionState::kComplete);
  updated.charge_slot_held = false;
  ASSERT_TRUE(store_->PutMission(updated).ok());
  auto after = store_->GetMission("m1");
  ASSERT_TRUE(after.ok());
  EXPECT_EQ(after->state, static_cast<int>(MissionState::kComplete));
  EXPECT_FALSE(after->charge_slot_held);

  auto all = store_->ListMissions();
  ASSERT_TRUE(all.ok());
  EXPECT_EQ(all->size(), 2u);

  EXPECT_EQ(store_->GetMission("missing").code(), StatusCode::kNotFound);
}

TEST_P(MissionStoreTest, IdempotencyAndInventory) {
  IdempotencyEntry entry;
  entry.key = "abc";
  entry.mission_id = "m1";
  entry.payload_hash = 0xDEADBEEFCAFEF00DULL;
  ASSERT_TRUE(store_->PutIdempotency(entry).ok());
  auto entries = store_->ListIdempotency();
  ASSERT_TRUE(entries.ok());
  ASSERT_EQ(entries->size(), 1u);
  EXPECT_EQ(entries->front().payload_hash, 0xDEADBEEFCAFEF00DULL);

  VehicleRecord vehicle;
  vehicle.id = "v1";
  vehicle.available = false;
  ASSERT_TRUE(store_->PutVehicle(vehicle).ok());
  auto vehicles = store_->ListVehicles();
  ASSERT_TRUE(vehicles.ok());
  ASSERT_EQ(vehicles->size(), 1u);
  EXPECT_FALSE(vehicles->front().available);

  ChargeSlotRecord slots;
  slots.zone_id = "C1";
  slots.total = 3;
  slots.free = 2;
  ASSERT_TRUE(store_->PutChargeSlots(slots).ok());
  auto listed = store_->ListChargeSlots();
  ASSERT_TRUE(listed.ok());
  ASSERT_EQ(listed->size(), 1u);
  EXPECT_EQ(listed->front().total, 3);
  EXPECT_EQ(listed->front().free, 2);
}

// ---------------------------------------------------------------------------
// Allocator <-> store integration
// ---------------------------------------------------------------------------

Zone MakeChainZone(const std::string& id, double north_m, ZoneType type) {
  const double meters_per_degree = 6371000.0 * kPi / 180.0;
  Zone zone;
  zone.id = id;
  zone.type = type;
  zone.location = {37.0 + north_m / meters_per_degree, -122.0};
  zone.capacity = 3;
  zone.charge_slots = type == ZoneType::kCharge ? 2 : 0;
  return zone;
}

TopologyGraph MakeChain() {
  std::vector<Zone> zones = {
      MakeChainZone("P0", 0, ZoneType::kPickup),
      MakeChainZone("C1", 2500, ZoneType::kCharge),
      MakeChainZone("C2", 5000, ZoneType::kCharge),
      MakeChainZone("D0", 7500, ZoneType::kDelivery),
  };
  return TopologyGraph(zones, std::vector<NoFlyPolygon>{},
                       EdgeConstraints{3000.0, 0.0});
}

TEST_P(MissionStoreTest, AllocatorReloadsItsEntireState) {
  TopologyGraph graph = MakeChain();
  Allocator allocator(&graph, Allocator::SystemClock(), store_.get());
  allocator.AddVehicle("v1");
  allocator.AddVehicle("v2");
  allocator.SetChargeSlots("C1", 2);

  MissionRequest request;
  request.idempotency_key = "reload-key";
  request.from_zone_id = "P0";
  request.to_zone_id = "D0";
  request.vehicle_range_m = 4000.0;
  auto mission = allocator.AllocateMission(request);
  ASSERT_TRUE(mission.ok()) << mission.status().ToString();

  // A second allocator sharing the store reconstructs everything.
  Allocator reloaded(&graph, Allocator::SystemClock(), store_.get());
  ASSERT_TRUE(reloaded.LoadFromStore().ok());
  const MissionStats stats = reloaded.Stats();
  EXPECT_EQ(stats.vehicles_total, 2u);
  EXPECT_EQ(stats.vehicles_available, 1u);
  EXPECT_EQ(stats.charge_slots_total, 2u);
  EXPECT_EQ(stats.charge_slots_available, 1u);
  EXPECT_EQ(stats.missions, 1u);

  auto restored = reloaded.GetMission(mission->id);
  ASSERT_TRUE(restored.ok());
  EXPECT_EQ(restored->state, MissionState::kReserved);
  EXPECT_EQ(restored->vehicle_id, "v1");
  EXPECT_EQ(restored->path.zone_ids.size(), 4u);

  // Idempotency survives the reload: no second allocation, same mission id.
  auto replay = reloaded.AllocateMission(request);
  ASSERT_TRUE(replay.ok());
  EXPECT_EQ(replay->id, mission->id);
  EXPECT_EQ(reloaded.Stats().idempotent_hits, 1u);
  // No second mission row was created; `allocated` is a per-process counter.
  EXPECT_EQ(reloaded.Stats().missions, 1u);
}

MissionRequest ChainRequest(const std::string& key) {
  MissionRequest request;
  request.idempotency_key = key;
  request.from_zone_id = "P0";
  request.to_zone_id = "D0";
  request.vehicle_range_m = 4000.0;
  return request;
}

TEST_P(MissionStoreTest, ReplayStillWorksAfterRestartAndAStateChange) {
  TopologyGraph graph = MakeChain();
  Allocator first(&graph, Allocator::SystemClock(), store_.get());
  first.AddVehicle("v1");
  first.SetChargeSlots("C1", 2);
  first.SetChargeSlots("C2", 2);
  auto mission = first.AllocateMission(ChainRequest("key"));
  ASSERT_TRUE(mission.ok()) << mission.status().ToString();

  Allocator second(&graph, Allocator::SystemClock(), store_.get());
  ASSERT_TRUE(second.LoadFromStore().ok());
  EXPECT_EQ(second.GetMission(mission->id)->path, mission->path);
  ASSERT_TRUE(second.StartExecution(mission->id).ok());

  Allocator third(&graph, Allocator::SystemClock(), store_.get());
  ASSERT_TRUE(third.LoadFromStore().ok());
  auto replay = third.AllocateMission(ChainRequest("key"));
  ASSERT_TRUE(replay.ok()) << replay.status().ToString();
  EXPECT_EQ(replay->id, mission->id);
}

// The steady clock starts anywhere, for example at zero after a reboot.
TEST_P(MissionStoreTest, DeadlineKeepsCountingWhileTheServerIsDown) {
  using std::chrono::milliseconds;
  TopologyGraph graph = MakeChain();
  Allocator before(
      &graph, [] { return TimePoint(milliseconds(9000000)); }, store_.get(),
      [] { return std::int64_t{1000000}; });
  before.set_reservation_ttl(milliseconds(5000));
  before.AddVehicle("v1");
  before.SetChargeSlots("C1", 2);
  before.SetChargeSlots("C2", 2);
  ASSERT_TRUE(before.AllocateMission(ChainRequest("key")).ok());

  // Back after 4 seconds: one second is left.
  Allocator after(
      &graph, [] { return TimePoint(milliseconds(50)); }, store_.get(),
      [] { return std::int64_t{1004000}; });
  ASSERT_TRUE(after.LoadFromStore().ok());
  EXPECT_EQ(after.ReaperTick(TimePoint(milliseconds(50 + 999))), 0);
  EXPECT_EQ(after.ReaperTick(TimePoint(milliseconds(50 + 1000))), 1);
  EXPECT_EQ(after.AvailableVehicles(), 1);
}

class FailingStore : public MemoryMissionStore {
 public:
  bool fail = false;
  Status CommitTransaction() override {
    return fail ? Status::Internal("disk full") : Status::Ok();
  }
};

TEST(AllocatorStoreFailureTest, AFailedWriteChangesNothing) {
  TopologyGraph graph = MakeChain();
  FailingStore store;
  Allocator allocator(&graph, Allocator::SystemClock(), &store);
  allocator.AddVehicle("v1");
  allocator.SetChargeSlots("C1", 1);
  allocator.SetChargeSlots("C2", 1);
  auto mission = allocator.AllocateMission(ChainRequest("key"));
  ASSERT_TRUE(mission.ok());
  ASSERT_TRUE(allocator.StartExecution(mission->id).ok());

  store.fail = true;
  EXPECT_EQ(allocator.CompleteMission(mission->id).code(),
            StatusCode::kInternal);
  EXPECT_EQ(allocator.GetMission(mission->id)->state, MissionState::kExecuting);
  EXPECT_EQ(allocator.AvailableVehicles(), 0);
  EXPECT_EQ(allocator.Stats().completed, 0u);

  store.fail = false;
  EXPECT_TRUE(allocator.CompleteMission(mission->id).ok());
  EXPECT_EQ(allocator.AvailableVehicles(), 1);
  EXPECT_EQ(allocator.AvailableChargeSlots(mission->charge_zone_id), 1);
}

TEST(AllocatorSlotsTest, ShrinkingAZoneInUseDoesNotCreateSlots) {
  TopologyGraph graph = MakeChain();
  Allocator allocator(&graph);
  for (const char* id : {"v1", "v2"})
    allocator.AddVehicle(id);
  allocator.SetChargeSlots("C1", 2);
  allocator.SetChargeSlots("C2", 2);
  auto one = allocator.AllocateMission(ChainRequest("one"));
  auto two = allocator.AllocateMission(ChainRequest("two"));
  ASSERT_TRUE(one.ok() && two.ok());
  const std::string zone = one->charge_zone_id;
  ASSERT_EQ(two->charge_zone_id, zone);

  allocator.SetChargeSlots(zone, 1);
  EXPECT_EQ(allocator.AvailableChargeSlots(zone), 0);
  ASSERT_TRUE(allocator.CancelMission(one->id).ok());
  EXPECT_EQ(allocator.AvailableChargeSlots(zone), 0);
  ASSERT_TRUE(allocator.CancelMission(two->id).ok());
  EXPECT_EQ(allocator.AvailableChargeSlots(zone), 1);
}

}  // namespace
}  // namespace zonegraph
