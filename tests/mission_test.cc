// Copyright 2026 ZoneGraph Authors
//
// Mission allocator tests: lifecycle, illegal transitions, conflict handling
// with the "no partial reservation" invariant, idempotency, and the reaper.

#include "zonegraph/mission.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

#include "zonegraph/topology.h"

namespace zonegraph {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kOriginLat = 37.0;
constexpr double kOriginLon = -122.0;
constexpr double kMetersPerDegreeLat = 6371000.0 * kPi / 180.0;

LatLon At(double east_m, double north_m) {
  const double lat = kOriginLat + north_m / kMetersPerDegreeLat;
  const double lon = kOriginLon + east_m / (kMetersPerDegreeLat *
                                            std::cos(kOriginLat * kPi / 180.0));
  return {lat, lon};
}

Zone MakeZone(const std::string& id, double east, double north, ZoneType type) {
  Zone zone;
  zone.id = id;
  zone.type = type;
  zone.location = At(east, north);
  zone.capacity = 3;
  zone.charge_slots = type == ZoneType::kCharge ? 2 : 0;
  zone.active = true;
  return zone;
}

// P0 -> C1 -> C2 -> D0, each hop 2500 m, graph hop limit 3000 m.
std::vector<Zone> ChargeChain() {
  return {
      MakeZone("P0", 0, 0, ZoneType::kPickup),
      MakeZone("C1", 0, 2500, ZoneType::kCharge),
      MakeZone("C2", 0, 5000, ZoneType::kCharge),
      MakeZone("D0", 0, 7500, ZoneType::kDelivery),
  };
}

class FakeClock {
 public:
  TimePoint now() const { return base_ + offset_; }
  void Advance(std::chrono::milliseconds delta) { offset_ += delta; }

 private:
  TimePoint base_ = TimePoint(std::chrono::seconds(1000));
  std::chrono::milliseconds offset_{0};
};

class MissionTest : public ::testing::Test {
 protected:
  void SetUp() override {
    graph_ = std::make_unique<TopologyGraph>(ChargeChain(),
                                             std::vector<NoFlyPolygon>{},
                                             EdgeConstraints{3000.0, 0.0});
    allocator_ = std::make_unique<Allocator>(graph_.get(),
                                             [this] { return clock_.now(); });
    allocator_->set_reservation_ttl(std::chrono::milliseconds(1000));
    allocator_->set_execution_ttl(std::chrono::milliseconds(5000));
  }

  MissionRequest Request(const std::string& key, const std::string& from = "P0",
                         const std::string& to = "D0", double range_m = 8000.0,
                         const std::string& charge_zone = "") {
    MissionRequest request;
    request.idempotency_key = key;
    request.from_zone_id = from;
    request.to_zone_id = to;
    request.vehicle_range_m = range_m;
    request.charge_zone_id = charge_zone;
    return request;
  }

  FakeClock clock_;
  std::unique_ptr<TopologyGraph> graph_;
  std::unique_ptr<Allocator> allocator_;
};

TEST_F(MissionTest, HappyPathLifecycle) {
  allocator_->AddVehicle("v1");
  allocator_->SetChargeSlots("C1", 2);

  auto mission = allocator_->AllocateMission(Request("k1", "P0", "D0", 4000.0));
  ASSERT_TRUE(mission.ok()) << mission.status().ToString();
  EXPECT_EQ(mission->state, MissionState::kReserved);
  EXPECT_EQ(mission->vehicle_id, "v1");
  EXPECT_EQ(mission->charge_zone_id, "C1");
  EXPECT_EQ(mission->path.charge_stops, 2);
  EXPECT_EQ(mission->path.charge_zone_ids,
            (std::vector<std::string>{"C1", "C2"}));

  EXPECT_EQ(allocator_->AvailableVehicles(), 0);
  EXPECT_EQ(allocator_->AvailableChargeSlots("C1"), 1);

  ASSERT_TRUE(allocator_->StartExecution(mission->id).ok());
  auto executing = allocator_->GetMission(mission->id);
  ASSERT_TRUE(executing.ok());
  EXPECT_EQ(executing->state, MissionState::kExecuting);

  ASSERT_TRUE(allocator_->CompleteMission(mission->id).ok());
  auto complete = allocator_->GetMission(mission->id);
  ASSERT_TRUE(complete.ok());
  EXPECT_EQ(complete->state, MissionState::kComplete);

  // The pool returns to its starting counts.
  EXPECT_EQ(allocator_->AvailableVehicles(), 1);
  EXPECT_EQ(allocator_->AvailableChargeSlots("C1"), 2);
  const MissionStats stats = allocator_->Stats();
  EXPECT_EQ(stats.requested, 1u);
  EXPECT_EQ(stats.allocated, 1u);
  EXPECT_EQ(stats.completed, 1u);
  EXPECT_EQ(stats.active_missions, 0u);
}

TEST_F(MissionTest, EveryIllegalTransitionIsRejected) {
  allocator_->AddVehicle("v1");
  allocator_->SetChargeSlots("C1", 1);

  auto mission = allocator_->AllocateMission(Request("k1", "P0", "D0", 4000.0));
  ASSERT_TRUE(mission.ok());

  // RESERVED -> COMPLETE is illegal (must go through EXECUTING).
  {
    const Status status = allocator_->CompleteMission(mission->id);
    EXPECT_EQ(status.code(), StatusCode::kFailedPrecondition)
        << status.message();
  }
  // Starting execution twice: the second one is EXECUTING -> EXECUTING.
  ASSERT_TRUE(allocator_->StartExecution(mission->id).ok());
  {
    const Status status = allocator_->StartExecution(mission->id);
    EXPECT_EQ(status.code(), StatusCode::kFailedPrecondition);
  }
  // An in-flight mission cannot be cancelled.
  {
    const Status status = allocator_->CancelMission(mission->id);
    EXPECT_EQ(status.code(), StatusCode::kFailedPrecondition);
  }
  ASSERT_TRUE(allocator_->CompleteMission(mission->id).ok());
  // Terminal states accept nothing.
  EXPECT_EQ(allocator_->CompleteMission(mission->id).code(),
            StatusCode::kFailedPrecondition);
  EXPECT_EQ(allocator_->CancelMission(mission->id).code(),
            StatusCode::kFailedPrecondition);
  EXPECT_EQ(allocator_->StartExecution(mission->id).code(),
            StatusCode::kFailedPrecondition);

  // Unknown mission -> kNotFound.
  EXPECT_EQ(allocator_->StartExecution("mission-999").code(),
            StatusCode::kNotFound);
}

TEST_F(MissionTest, CancelReleasesReservation) {
  allocator_->AddVehicle("v1");
  allocator_->SetChargeSlots("C1", 1);

  auto mission = allocator_->AllocateMission(Request("k1", "P0", "D0", 4000.0));
  ASSERT_TRUE(mission.ok());
  ASSERT_TRUE(allocator_->CancelMission(mission->id).ok());

  auto cancelled = allocator_->GetMission(mission->id);
  ASSERT_TRUE(cancelled.ok());
  EXPECT_EQ(cancelled->state, MissionState::kCancelled);
  EXPECT_EQ(allocator_->AvailableVehicles(), 1);
  EXPECT_EQ(allocator_->AvailableChargeSlots("C1"), 1);
}

TEST_F(MissionTest, ConflictWhenVehiclesExhausted) {
  allocator_->AddVehicle("v1");
  allocator_->SetChargeSlots("C1", 4);

  auto first = allocator_->AllocateMission(Request("k1", "P0", "D0", 8000.0));
  ASSERT_TRUE(first.ok());

  auto second = allocator_->AllocateMission(Request("k2", "P0", "D0", 8000.0));
  ASSERT_FALSE(second.ok());
  EXPECT_EQ(second.code(), StatusCode::kConflict);
  EXPECT_NE(second.message().find("vehicle"), std::string::npos)
      << second.message();

  // Releasing the first makes the pool allocatable again.
  ASSERT_TRUE(allocator_->StartExecution(first->id).ok());
  ASSERT_TRUE(allocator_->CompleteMission(first->id).ok());
  auto third = allocator_->AllocateMission(Request("k3", "P0", "D0", 8000.0));
  EXPECT_TRUE(third.ok()) << third.status().ToString();
  EXPECT_EQ(allocator_->Stats().rejected_conflict, 1u);
}

// The central "no partial reservation" invariant: a charge-slot conflict must
// NOT consume a vehicle.
TEST_F(MissionTest, ChargeSlotConflictDoesNotConsumeVehicle) {
  allocator_->AddVehicle("v1");
  allocator_->AddVehicle("v2");
  allocator_->SetChargeSlots("C1", 1);

  // range 5000 forces exactly one stop at C1, so a charge slot is required.
  auto first = allocator_->AllocateMission(Request("k1", "P0", "D0", 4000.0));
  ASSERT_TRUE(first.ok()) << first.status().ToString();
  EXPECT_EQ(allocator_->AvailableVehicles(), 1);
  EXPECT_EQ(allocator_->AvailableChargeSlots("C1"), 0);

  auto second = allocator_->AllocateMission(Request("k2", "P0", "D0", 4000.0));
  ASSERT_FALSE(second.ok());
  EXPECT_EQ(second.code(), StatusCode::kConflict);
  EXPECT_NE(second.message().find("charge slot"), std::string::npos)
      << second.message();

  // Proof: the vehicle pool is untouched and no mission row was written.
  EXPECT_EQ(allocator_->AvailableVehicles(), 1);
  EXPECT_EQ(allocator_->AvailableChargeSlots("C1"), 0);
  const MissionStats stats = allocator_->Stats();
  EXPECT_EQ(stats.allocated, 1u);
  EXPECT_EQ(stats.missions, 1u);
  EXPECT_EQ(stats.rejected_conflict, 1u);

  // Once a slot frees up, the still-available vehicle can be used.
  ASSERT_TRUE(allocator_->CancelMission(first->id).ok());
  auto third = allocator_->AllocateMission(Request("k3", "P0", "D0", 4000.0));
  ASSERT_TRUE(third.ok()) << third.status().ToString();
  EXPECT_EQ(third->vehicle_id, "v1");  // deterministic lowest free id
}

TEST_F(MissionTest, IdempotentReplayReturnsIdenticalMission) {
  allocator_->AddVehicle("v1");
  allocator_->SetChargeSlots("C1", 1);

  const MissionRequest request = Request("same-key", "P0", "D0", 4000.0);
  auto first = allocator_->AllocateMission(request);
  ASSERT_TRUE(first.ok());

  auto replay = allocator_->AllocateMission(request);
  ASSERT_TRUE(replay.ok());
  EXPECT_EQ(replay->id, first->id);
  EXPECT_EQ(replay->vehicle_id, first->vehicle_id);
  EXPECT_EQ(replay->charge_zone_id, first->charge_zone_id);

  const MissionStats stats = allocator_->Stats();
  EXPECT_EQ(stats.allocated, 1u);
  EXPECT_EQ(stats.idempotent_hits, 1u);
  EXPECT_EQ(stats.vehicles_available, 0u);  // not double-allocated
}

TEST_F(MissionTest, SameKeyDifferentPayloadIsInvalid) {
  allocator_->AddVehicle("v1");
  allocator_->SetChargeSlots("C1", 1);

  ASSERT_TRUE(
      allocator_->AllocateMission(Request("k1", "P0", "D0", 4000.0)).ok());
  auto conflicting =
      allocator_->AllocateMission(Request("k1", "P0", "D0", 8000.0));
  ASSERT_FALSE(conflicting.ok());
  EXPECT_EQ(conflicting.code(), StatusCode::kInvalidArgument);
  EXPECT_EQ(allocator_->Stats().rejected_invalid, 1u);
}

TEST_F(MissionTest, InvalidRequestsAreRejected) {
  allocator_->AddVehicle("v1");
  allocator_->SetChargeSlots("C1", 1);

  EXPECT_EQ(allocator_->AllocateMission(Request("", "P0", "D0", 8000.0)).code(),
            StatusCode::kInvalidArgument);
  EXPECT_EQ(allocator_->AllocateMission(Request("k", "", "D0", 8000.0)).code(),
            StatusCode::kInvalidArgument);
  EXPECT_EQ(allocator_->AllocateMission(Request("k", "P0", "D0", 0.0)).code(),
            StatusCode::kInvalidArgument);
  EXPECT_EQ(
      allocator_->AllocateMission(Request("k", "ghost", "D0", 8000.0)).code(),
      StatusCode::kNotFound);
  EXPECT_EQ(allocator_->AllocateMission(Request("k", "P0", "D0", 100.0)).code(),
            StatusCode::kNotFound);  // no hop is within 100 m
  EXPECT_EQ(allocator_->AllocateMission(Request("k", "P0", "D0", 4000.0, "D0"))
                .code(),
            StatusCode::kInvalidArgument);  // not a CHARGE zone
  EXPECT_EQ(allocator_->GetMission("mission-404").code(),
            StatusCode::kNotFound);
}

TEST_F(MissionTest, ReaperReleasesStrandedReservation) {
  allocator_->AddVehicle("v1");
  allocator_->SetChargeSlots("C1", 1);

  auto mission = allocator_->AllocateMission(Request("k1", "P0", "D0", 4000.0));
  ASSERT_TRUE(mission.ok());
  EXPECT_EQ(allocator_->AvailableVehicles(), 0);

  // Not yet expired.
  clock_.Advance(std::chrono::milliseconds(500));
  EXPECT_EQ(allocator_->ReaperTick(clock_.now()), 0);

  // Past the 1000 ms reservation TTL.
  clock_.Advance(std::chrono::milliseconds(600));
  EXPECT_EQ(allocator_->ReaperTick(clock_.now()), 1);

  auto failed = allocator_->GetMission(mission->id);
  ASSERT_TRUE(failed.ok());
  EXPECT_EQ(failed->state, MissionState::kFailed);
  EXPECT_EQ(allocator_->AvailableVehicles(), 1);
  EXPECT_EQ(allocator_->AvailableChargeSlots("C1"), 1);

  // The resource is allocatable again.
  auto replacement =
      allocator_->AllocateMission(Request("k2", "P0", "D0", 4000.0));
  EXPECT_TRUE(replacement.ok()) << replacement.status().ToString();

  // Reaping is idempotent for already-terminal missions.
  EXPECT_EQ(allocator_->ReaperTick(clock_.now()), 0);
  EXPECT_EQ(allocator_->Stats().reaped, 1u);
}

TEST_F(MissionTest, ReaperReleasesStrandedExecution) {
  allocator_->AddVehicle("v1");
  allocator_->SetChargeSlots("C1", 1);

  auto mission = allocator_->AllocateMission(Request("k1", "P0", "D0", 8000.0));
  ASSERT_TRUE(mission.ok());
  ASSERT_TRUE(allocator_->StartExecution(mission->id).ok());

  clock_.Advance(std::chrono::milliseconds(4000));
  EXPECT_EQ(allocator_->ReaperTick(clock_.now()), 0);

  clock_.Advance(std::chrono::milliseconds(1500));
  EXPECT_EQ(allocator_->ReaperTick(clock_.now()), 1);
  auto failed = allocator_->GetMission(mission->id);
  ASSERT_TRUE(failed.ok());
  EXPECT_EQ(failed->state, MissionState::kFailed);
  EXPECT_EQ(allocator_->AvailableVehicles(), 1);
}

TEST_F(MissionTest, StatsTrackEveryCounter) {
  allocator_->AddVehicle("v1");
  allocator_->SetChargeSlots("C1", 1);

  auto first = allocator_->AllocateMission(Request("k1", "P0", "D0", 4000.0));
  ASSERT_TRUE(first.ok());
  ASSERT_TRUE(
      allocator_->AllocateMission(Request("k1", "P0", "D0", 4000.0)).ok());
  EXPECT_EQ(
      allocator_->AllocateMission(Request("k2", "P0", "D0", 4000.0)).code(),
      StatusCode::kConflict);
  ASSERT_TRUE(allocator_->CancelMission(first->id).ok());
  clock_.Advance(std::chrono::milliseconds(5000));
  EXPECT_EQ(allocator_->Stats().reaped, 0u);

  const MissionStats stats = allocator_->Stats();
  EXPECT_EQ(stats.requested, 3u);
  EXPECT_EQ(stats.allocated, 1u);
  EXPECT_EQ(stats.rejected_conflict, 1u);
  EXPECT_EQ(stats.idempotent_hits, 1u);
  EXPECT_EQ(stats.cancelled, 1u);
  EXPECT_EQ(stats.vehicles_total, 1u);
  EXPECT_EQ(stats.vehicles_available, 1u);
  EXPECT_EQ(stats.charge_slots_total, 1u);
  EXPECT_EQ(stats.charge_slots_available, 1u);
}

TEST(MissionStateMachineTest, TransitionTableIsExplicit) {
  EXPECT_TRUE(
      IsLegalTransition(MissionState::kRequested, MissionState::kReserved));
  EXPECT_TRUE(
      IsLegalTransition(MissionState::kRequested, MissionState::kFailed));
  EXPECT_TRUE(
      IsLegalTransition(MissionState::kRequested, MissionState::kCancelled));
  EXPECT_TRUE(
      IsLegalTransition(MissionState::kReserved, MissionState::kExecuting));
  EXPECT_TRUE(
      IsLegalTransition(MissionState::kReserved, MissionState::kFailed));
  EXPECT_TRUE(
      IsLegalTransition(MissionState::kReserved, MissionState::kCancelled));
  EXPECT_TRUE(
      IsLegalTransition(MissionState::kExecuting, MissionState::kComplete));
  EXPECT_TRUE(
      IsLegalTransition(MissionState::kExecuting, MissionState::kFailed));
  EXPECT_FALSE(
      IsLegalTransition(MissionState::kExecuting, MissionState::kCancelled));
  EXPECT_FALSE(
      IsLegalTransition(MissionState::kReserved, MissionState::kComplete));
  EXPECT_FALSE(
      IsLegalTransition(MissionState::kComplete, MissionState::kFailed));
  EXPECT_FALSE(
      IsLegalTransition(MissionState::kFailed, MissionState::kReserved));
  EXPECT_FALSE(
      IsLegalTransition(MissionState::kCancelled, MissionState::kComplete));
  EXPECT_TRUE(IsTerminalState(MissionState::kComplete));
  EXPECT_TRUE(IsTerminalState(MissionState::kFailed));
  EXPECT_TRUE(IsTerminalState(MissionState::kCancelled));
  EXPECT_FALSE(IsTerminalState(MissionState::kReserved));
}

}  // namespace
}  // namespace zonegraph
