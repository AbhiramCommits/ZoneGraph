// Copyright 2026 ZoneGraph Authors
//
// Mission lifecycle and the mission allocator.
//
// State machine (illegal transitions return kFailedPrecondition):
//
//   kRequested --+--> kReserved --+--> kExecuting --+--> kComplete
//                |               |                 |
//                +--> kFailed    +--> kFailed      +--> kFailed   (reaper)
//                +--> kCancelled +--> kCancelled
//
//   kComplete / kFailed / kCancelled are terminal.
//
// Allocator invariants:
//   * A mission either gets BOTH a vehicle and (when required) a charge slot,
//     or it gets neither. Conflicts never consume a resource.
//   * Requests are idempotent on `idempotency_key`: replaying the same payload
//     returns the original mission; reusing a key with a different payload is
//     kInvalidArgument.
//   * The clock is injectable so tests can drive the reaper deterministically.

#ifndef ZONEGRAPH_MISSION_H_
#define ZONEGRAPH_MISSION_H_

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "zonegraph/status.h"
#include "zonegraph/topology.h"

namespace zonegraph {

class MissionStore;
struct MissionRecord;

using TimePoint = std::chrono::steady_clock::time_point;
using Minutes = std::chrono::minutes;

enum class MissionState {
  kRequested = 0,
  kReserved = 1,
  kExecuting = 2,
  kComplete = 3,
  kFailed = 4,
  kCancelled = 5,
};

const char* MissionStateName(MissionState state);
bool IsTerminalState(MissionState state);
// True when `to` is reachable from `from` in one legal step.
bool IsLegalTransition(MissionState from, MissionState to);

struct MissionRequest {
  std::string idempotency_key;
  std::string from_zone_id;
  std::string to_zone_id;
  double vehicle_range_m = 0.0;
  // Optional: pin the charge slot to a specific zone on the path. When empty
  // the allocator uses the first CHARGE zone the path recharges at.
  std::string charge_zone_id;
};

struct Mission {
  std::string id;
  std::string idempotency_key;
  MissionState state = MissionState::kRequested;
  std::string vehicle_id;
  std::string charge_zone_id;  // empty when no charge slot is held
  std::string from_zone_id;
  std::string to_zone_id;
  double vehicle_range_m = 0.0;
  Path path;
  TimePoint created_at{};
  TimePoint updated_at{};
  TimePoint deadline{};
  std::uint64_t payload_hash = 0;
  bool charge_slot_held = false;
  bool vehicle_held = false;
};

struct MissionStats {
  std::uint64_t requested = 0;
  std::uint64_t allocated = 0;
  std::uint64_t rejected_conflict = 0;
  std::uint64_t rejected_invalid = 0;
  std::uint64_t reaped = 0;
  std::uint64_t idempotent_hits = 0;
  std::uint64_t completed = 0;
  std::uint64_t cancelled = 0;
  std::size_t vehicles_total = 0;
  std::size_t vehicles_available = 0;
  std::size_t charge_slots_total = 0;
  std::size_t charge_slots_available = 0;
  std::size_t active_missions = 0;
  std::size_t missions = 0;
};

class Allocator {
 public:
  using Clock = std::function<TimePoint()>;
  // Milliseconds since 1970. Stored deadlines use it, because they must keep
  // their meaning after a restart and a steady clock does not.
  using WallClock = std::function<std::int64_t()>;
  static Clock SystemClock();
  static WallClock SystemWallClock();

  explicit Allocator(TopologyGraph* graph, Clock clock = SystemClock(),
                     MissionStore* store = nullptr,
                     WallClock wall_clock = SystemWallClock());

  // ---------------------------------------------------------------------------
  // Inventory
  // ---------------------------------------------------------------------------
  void AddVehicle(const std::string& vehicle_id) { AddVehicles({vehicle_id}); }
  // Adds every vehicle that is not known yet, in one transaction.
  Status AddVehicles(const std::vector<std::string>& vehicle_ids);
  // Adds `total_slots` charge slots for `zone_id` (idempotent; replaces).
  void SetChargeSlots(const std::string& zone_id, int total_slots);
  int AvailableVehicles() const;
  int AvailableChargeSlots(const std::string& zone_id) const;

  void set_reservation_ttl(std::chrono::milliseconds ttl);
  void set_execution_ttl(std::chrono::milliseconds ttl);
  std::chrono::milliseconds reservation_ttl() const { return reservation_ttl_; }
  std::chrono::milliseconds execution_ttl() const { return execution_ttl_; }

  // Reloads inventory, missions and idempotency records from the store.
  Status LoadFromStore();

  // ---------------------------------------------------------------------------
  // Mission API
  // ---------------------------------------------------------------------------
  StatusOr<Mission> AllocateMission(const MissionRequest& request);
  Status StartExecution(const std::string& mission_id);
  Status CompleteMission(const std::string& mission_id);
  Status CancelMission(const std::string& mission_id);
  StatusOr<Mission> GetMission(const std::string& mission_id) const;
  StatusOr<std::vector<Mission>> ListMissions() const;

  MissionStats Stats() const;

  // Releases stranded reservations/executions and returns the number of
  // missions reaped. `now` is explicit so the caller (or a test) controls time.
  int ReaperTick(TimePoint now);
  int ReaperTick() { return ReaperTick(clock_()); }

 private:
  // The methods below expect the caller to hold mutex_.
  StatusOr<Mission> RejectInvalid(const std::string& message);
  // The answer for a key that was used before.
  std::optional<StatusOr<Mission>> FindReplay(const MissionRequest& request,
                                              std::uint64_t payload_hash);
  Status ApplyTransitionLocked(const std::string& mission_id,
                               MissionState target, TimePoint now);
  void ReleaseResources(Mission* mission);
  std::int64_t ToMillis(TimePoint point) const;
  TimePoint FromMillis(std::int64_t millis) const;
  MissionRecord ToRecord(const Mission& mission) const;
  Status PersistMission(const Mission& mission);
  Status InTransaction(const std::function<Status()>& write);
  // Writes one vehicle and one charge zone. "" skips either.
  Status PutInventory(const std::string& vehicle_id,
                      const std::string& charge_zone_id);

  TopologyGraph* graph_;
  Clock clock_;
  MissionStore* store_ = nullptr;

  mutable std::mutex mutex_;
  TimePoint epoch_;
  std::int64_t epoch_wall_ms_ = 0;
  std::chrono::milliseconds reservation_ttl_{5000};
  std::chrono::milliseconds execution_ttl_{30000};

  std::set<std::string> vehicles_;       // every known vehicle id
  std::set<std::string> free_vehicles_;  // currently available
  std::map<std::string, int> charge_slots_total_;
  // Below zero while a zone that was made smaller waits for vehicles to leave.
  std::map<std::string, int> charge_slots_free_;

  std::map<std::string, Mission> missions_;
  std::set<std::string> active_missions_;  // not yet in a terminal state
  std::uint64_t next_mission_number_ = 1;

  struct IdempotencyRecord {
    std::string mission_id;
    std::uint64_t payload_hash = 0;
  };
  std::map<std::string, IdempotencyRecord> idempotency_;

  MissionStats stats_;
};

// Stable hash of a request payload, used for idempotency key checking.
std::uint64_t HashRequestPayload(const MissionRequest& request);

}  // namespace zonegraph

#endif  // ZONEGRAPH_MISSION_H_
