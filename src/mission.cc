// Copyright 2026 ZoneGraph Authors

#include "zonegraph/mission.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <iomanip>
#include <sstream>
#include <system_error>

#include "zonegraph/mission_store.h"

namespace zonegraph {

// ---------------------------------------------------------------------------
// State machine
// ---------------------------------------------------------------------------

const char* MissionStateName(MissionState state) {
  switch (state) {
    case MissionState::kRequested:
      return "REQUESTED";
    case MissionState::kReserved:
      return "RESERVED";
    case MissionState::kExecuting:
      return "EXECUTING";
    case MissionState::kComplete:
      return "COMPLETE";
    case MissionState::kFailed:
      return "FAILED";
    case MissionState::kCancelled:
      return "CANCELLED";
  }
  return "UNKNOWN";
}

bool IsTerminalState(MissionState state) {
  return state == MissionState::kComplete || state == MissionState::kFailed ||
         state == MissionState::kCancelled;
}

bool IsLegalTransition(MissionState from, MissionState to) {
  switch (from) {
    case MissionState::kRequested:
      return to == MissionState::kReserved || to == MissionState::kFailed ||
             to == MissionState::kCancelled;
    case MissionState::kReserved:
      return to == MissionState::kExecuting || to == MissionState::kFailed ||
             to == MissionState::kCancelled;
    case MissionState::kExecuting:
      // Deliberately NOT cancellable: an aircraft already in the air is ended
      // by the execution-TTL reaper or by completing the mission.
      return to == MissionState::kComplete || to == MissionState::kFailed;
    case MissionState::kComplete:
    case MissionState::kFailed:
    case MissionState::kCancelled:
      return false;
  }
  return false;
}

std::uint64_t HashRequestPayload(const MissionRequest& request) {
  std::ostringstream os;
  os << std::setprecision(17) << request.from_zone_id << '\x1f'
     << request.to_zone_id << '\x1f' << request.vehicle_range_m << '\x1f'
     << request.charge_zone_id;
  const std::string data = os.str();
  std::uint64_t hash = 1469598103934665603ULL;  // FNV-1a 64 offset basis
  for (char raw : data) {
    hash ^= static_cast<unsigned char>(raw);
    hash *= 1099511628211ULL;
  }
  return hash;
}

// ---------------------------------------------------------------------------
// Allocator
// ---------------------------------------------------------------------------

Allocator::Clock Allocator::SystemClock() {
  return [] { return std::chrono::steady_clock::now(); };
}

Allocator::WallClock Allocator::SystemWallClock() {
  return [] {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
  };
}

Allocator::Allocator(TopologyGraph* graph, Clock clock, MissionStore* store,
                     WallClock wall_clock)
    : graph_(graph), clock_(std::move(clock)), store_(store) {
  if (!clock_)
    clock_ = SystemClock();
  epoch_ = clock_();
  epoch_wall_ms_ = wall_clock();
}

Status Allocator::AddVehicles(const std::vector<std::string>& vehicle_ids) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<std::string> added;
  for (const std::string& id : vehicle_ids) {
    if (vehicles_.insert(id).second) {
      free_vehicles_.insert(id);
      added.push_back(id);
    }
  }
  return InTransaction([&] {
    for (const std::string& id : added) {
      const Status status = PutInventory(id, "");
      if (!status.ok())
        return status;
    }
    return Status::Ok();
  });
}

void Allocator::SetChargeSlots(const std::string& zone_id, int total_slots) {
  std::lock_guard<std::mutex> lock(mutex_);
  const int previous_total = charge_slots_total_[zone_id];
  const int previous_free = charge_slots_free_[zone_id];
  charge_slots_total_[zone_id] = total_slots;
  charge_slots_free_[zone_id] = previous_free + (total_slots - previous_total);
  InTransaction([&] { return PutInventory("", zone_id); });
}

int Allocator::AvailableVehicles() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return static_cast<int>(free_vehicles_.size());
}

int Allocator::AvailableChargeSlots(const std::string& zone_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = charge_slots_free_.find(zone_id);
  return it == charge_slots_free_.end() ? 0 : std::max(0, it->second);
}

void Allocator::set_reservation_ttl(std::chrono::milliseconds ttl) {
  std::lock_guard<std::mutex> lock(mutex_);
  reservation_ttl_ = ttl;
}

void Allocator::set_execution_ttl(std::chrono::milliseconds ttl) {
  std::lock_guard<std::mutex> lock(mutex_);
  execution_ttl_ = ttl;
}

std::int64_t Allocator::ToMillis(TimePoint point) const {
  return epoch_wall_ms_ +
         std::chrono::duration_cast<std::chrono::milliseconds>(point - epoch_)
             .count();
}

TimePoint Allocator::FromMillis(std::int64_t millis) const {
  return epoch_ + std::chrono::milliseconds(millis - epoch_wall_ms_);
}

void Allocator::ReleaseResources(Mission* mission) {
  if (mission->vehicle_held) {
    free_vehicles_.insert(mission->vehicle_id);
    mission->vehicle_held = false;
  }
  if (mission->charge_slot_held) {
    charge_slots_free_[mission->charge_zone_id] += 1;
    mission->charge_slot_held = false;
  }
}

MissionRecord Allocator::ToRecord(const Mission& mission) const {
  MissionRecord record;
  record.id = mission.id;
  record.idempotency_key = mission.idempotency_key;
  record.state = static_cast<int>(mission.state);
  record.vehicle_id = mission.vehicle_id;
  record.charge_zone_id = mission.charge_zone_id;
  record.from_zone_id = mission.from_zone_id;
  record.to_zone_id = mission.to_zone_id;
  record.vehicle_range_m = mission.vehicle_range_m;
  record.path_zone_ids = mission.path.zone_ids;
  record.path_distance_m = mission.path.total_distance_m;
  record.path_charge_stops = mission.path.charge_stops;
  record.path_charge_zone_ids = mission.path.charge_zone_ids;
  record.deadline_ms = ToMillis(mission.deadline);
  record.updated_at_ms = ToMillis(mission.updated_at);
  record.vehicle_held = mission.vehicle_held;
  record.charge_slot_held = mission.charge_slot_held;
  return record;
}

Status Allocator::PutInventory(const std::string& vehicle_id,
                               const std::string& charge_zone_id) {
  if (!vehicle_id.empty()) {
    const Status status = store_->PutVehicle(
        VehicleRecord{vehicle_id, free_vehicles_.count(vehicle_id) > 0});
    if (!status.ok())
      return status;
  }
  if (charge_zone_id.empty())
    return Status::Ok();
  return store_->PutChargeSlots(
      ChargeSlotRecord{charge_zone_id, charge_slots_total_[charge_zone_id],
                       charge_slots_free_[charge_zone_id]});
}

Status Allocator::InTransaction(const std::function<Status()>& write) {
  if (store_ == nullptr)
    return Status::Ok();
  Status status = store_->BeginTransaction();
  if (!status.ok())
    return status;
  status = write();
  if (status.ok())
    status = store_->CommitTransaction();
  if (!status.ok())
    store_->RollbackTransaction();
  return status;
}

Status Allocator::PersistMission(const Mission& mission) {
  return InTransaction([&] {
    Status status = store_->PutMission(ToRecord(mission));
    if (status.ok()) {
      status = store_->PutIdempotency(IdempotencyEntry{
          mission.idempotency_key, mission.id, mission.payload_hash});
    }
    // A mission changes no other vehicle and no other charge zone.
    if (status.ok())
      status = PutInventory(mission.vehicle_id, mission.charge_zone_id);
    return status;
  });
}

Status Allocator::LoadFromStore() {
  if (store_ == nullptr)
    return Status::Ok();
  std::lock_guard<std::mutex> lock(mutex_);

  auto vehicles = store_->ListVehicles();
  if (!vehicles.ok())
    return vehicles.status();
  for (const VehicleRecord& record : vehicles.value()) {
    vehicles_.insert(record.id);
    if (record.available)
      free_vehicles_.insert(record.id);
  }

  auto slots = store_->ListChargeSlots();
  if (!slots.ok())
    return slots.status();
  for (const ChargeSlotRecord& record : slots.value()) {
    charge_slots_total_[record.zone_id] = record.total;
    charge_slots_free_[record.zone_id] = record.free;
  }

  auto missions = store_->ListMissions();
  if (!missions.ok())
    return missions.status();
  for (const MissionRecord& record : missions.value()) {
    Mission mission;
    mission.id = record.id;
    mission.idempotency_key = record.idempotency_key;
    mission.state = static_cast<MissionState>(record.state);
    mission.vehicle_id = record.vehicle_id;
    mission.charge_zone_id = record.charge_zone_id;
    mission.from_zone_id = record.from_zone_id;
    mission.to_zone_id = record.to_zone_id;
    mission.vehicle_range_m = record.vehicle_range_m;
    mission.path.zone_ids = record.path_zone_ids;
    mission.path.total_distance_m = record.path_distance_m;
    mission.path.charge_stops = record.path_charge_stops;
    mission.path.charge_zone_ids = record.path_charge_zone_ids;
    mission.deadline = FromMillis(record.deadline_ms);
    mission.updated_at = FromMillis(record.updated_at_ms);
    mission.vehicle_held = record.vehicle_held;
    mission.charge_slot_held = record.charge_slot_held;
    missions_[mission.id] = mission;
    if (!IsTerminalState(mission.state))
      active_missions_.insert(mission.id);
    const std::size_t dash = mission.id.rfind('-');
    if (dash != std::string::npos) {
      const std::string suffix = mission.id.substr(dash + 1);
      std::uint64_t number = 0;
      const auto parsed =
          std::from_chars(suffix.data(), suffix.data() + suffix.size(), number);
      if (parsed.ec == std::errc()) {
        next_mission_number_ = std::max(next_mission_number_, number + 1);
      }
    }
  }

  auto idempotency = store_->ListIdempotency();
  if (!idempotency.ok())
    return idempotency.status();
  for (const IdempotencyEntry& entry : idempotency.value()) {
    idempotency_[entry.key] =
        IdempotencyRecord{entry.mission_id, entry.payload_hash};
    // The mission writes its hash back on every change.
    const auto mission = missions_.find(entry.mission_id);
    if (mission != missions_.end())
      mission->second.payload_hash = entry.payload_hash;
  }

  return Status::Ok();
}

StatusOr<Mission> Allocator::RejectInvalid(const std::string& message) {
  ++stats_.rejected_invalid;
  return Status::InvalidArgument(message);
}

std::optional<StatusOr<Mission>> Allocator::FindReplay(
    const MissionRequest& request, std::uint64_t payload_hash) {
  const auto existing = idempotency_.find(request.idempotency_key);
  if (existing == idempotency_.end())
    return std::nullopt;
  if (existing->second.payload_hash != payload_hash) {
    return RejectInvalid("idempotency_key '" + request.idempotency_key +
                         "' was already used with a different payload");
  }
  const auto mission = missions_.find(existing->second.mission_id);
  if (mission == missions_.end())
    return std::nullopt;
  ++stats_.idempotent_hits;
  return mission->second;
}

StatusOr<Mission> Allocator::AllocateMission(const MissionRequest& request) {
  const std::uint64_t payload_hash = HashRequestPayload(request);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    ++stats_.requested;
    if (request.idempotency_key.empty())
      return RejectInvalid("idempotency_key must not be empty");
    if (request.from_zone_id.empty() || request.to_zone_id.empty())
      return RejectInvalid("from_zone_id and to_zone_id must both be set");
    if (std::isnan(request.vehicle_range_m) || request.vehicle_range_m <= 0.0)
      return RejectInvalid("vehicle_range_m must be a positive number");
    if (graph_ == nullptr)
      return RejectInvalid("topology graph is not available");
    if (auto replay = FindReplay(request, payload_hash))
      return *replay;
  }

  // The search is the slow part, so other missions may proceed meanwhile.
  auto path = graph_->FeasiblePathWithCharging(
      request.from_zone_id, request.to_zone_id, request.vehicle_range_m);

  std::lock_guard<std::mutex> lock(mutex_);
  // The same request may have been sent twice and have won in the meantime.
  if (auto replay = FindReplay(request, payload_hash))
    return *replay;
  if (!path.ok())
    return path.status();

  // Which charge zone (if any) must be reserved?
  std::string charge_zone;
  if (!request.charge_zone_id.empty()) {
    charge_zone = request.charge_zone_id;
    const bool on_path = std::find(path->zone_ids.begin(), path->zone_ids.end(),
                                   charge_zone) != path->zone_ids.end();
    if (!on_path) {
      return RejectInvalid("charge_zone_id '" + charge_zone +
                           "' is not on the computed mission path");
    }
    const auto zone = graph_->GetZone(charge_zone);
    if (!zone.ok() || zone->type != ZoneType::kCharge) {
      return RejectInvalid("charge_zone_id '" + charge_zone +
                           "' is not a CHARGE zone");
    }
  } else if (!path->charge_zone_ids.empty()) {
    // Reserve at the first zone where the vehicle actually refuels.
    charge_zone = path->charge_zone_ids.front();
  }
  const bool needs_charge_slot = !charge_zone.empty();

  // ---- Availability check. Nothing is mutated before both checks pass. ----
  if (free_vehicles_.empty()) {
    ++stats_.rejected_conflict;
    return StatusOr<Mission>(Status::Conflict("no vehicle available: all " +
                                              std::to_string(vehicles_.size()) +
                                              " vehicles are reserved"));
  }
  if (needs_charge_slot) {
    const auto slot_it = charge_slots_free_.find(charge_zone);
    const int free_slots =
        slot_it == charge_slots_free_.end() ? 0 : slot_it->second;
    if (free_slots <= 0) {
      ++stats_.rejected_conflict;
      return StatusOr<Mission>(Status::Conflict(
          "no charge slot available at zone '" + charge_zone + "'"));
    }
  }

  const std::string vehicle = *free_vehicles_.begin();
  const TimePoint now = clock_();

  Mission mission;
  mission.id = "mission-" + std::to_string(next_mission_number_);
  mission.idempotency_key = request.idempotency_key;
  mission.state = MissionState::kReserved;
  mission.vehicle_id = vehicle;
  mission.charge_zone_id = charge_zone;
  mission.from_zone_id = request.from_zone_id;
  mission.to_zone_id = request.to_zone_id;
  mission.vehicle_range_m = request.vehicle_range_m;
  mission.path = path.value();
  mission.created_at = now;
  mission.updated_at = now;
  mission.deadline = now + reservation_ttl_;
  mission.payload_hash = payload_hash;
  mission.vehicle_held = true;
  mission.charge_slot_held = needs_charge_slot;

  // ---- Commit: apply to memory, then write through in one transaction. ----
  free_vehicles_.erase(vehicle);
  if (needs_charge_slot)
    charge_slots_free_[charge_zone] -= 1;
  missions_[mission.id] = mission;
  active_missions_.insert(mission.id);
  idempotency_[request.idempotency_key] =
      IdempotencyRecord{mission.id, payload_hash};
  ++next_mission_number_;

  const Status persisted = PersistMission(mission);
  if (!persisted.ok()) {
    // Never leave a reservation visible only in memory.
    free_vehicles_.insert(vehicle);
    if (needs_charge_slot)
      charge_slots_free_[charge_zone] += 1;
    missions_.erase(mission.id);
    active_missions_.erase(mission.id);
    idempotency_.erase(request.idempotency_key);
    --next_mission_number_;
    return StatusOr<Mission>(
        Status::Internal("failed to persist mission: " + persisted.message()));
  }

  ++stats_.allocated;
  return mission;
}

Status Allocator::ApplyTransitionLocked(const std::string& mission_id,
                                        MissionState target, TimePoint now) {
  const auto it = missions_.find(mission_id);
  if (it == missions_.end()) {
    return Status::NotFound("no such mission: " + mission_id);
  }
  Mission& mission = it->second;
  if (!IsLegalTransition(mission.state, target)) {
    return Status::FailedPrecondition(
        std::string("illegal mission transition ") +
        MissionStateName(mission.state) + " -> " + MissionStateName(target) +
        " for mission " + mission_id);
  }

  const Mission before = mission;
  mission.state = target;
  mission.updated_at = now;
  if (target == MissionState::kExecuting)
    mission.deadline = now + execution_ttl_;
  if (IsTerminalState(target))
    ReleaseResources(&mission);

  const Status persisted = PersistMission(mission);
  if (!persisted.ok()) {
    // Memory must not run ahead of the store: put everything back.
    if (before.vehicle_held && !mission.vehicle_held)
      free_vehicles_.erase(mission.vehicle_id);
    if (before.charge_slot_held && !mission.charge_slot_held)
      charge_slots_free_[mission.charge_zone_id] -= 1;
    mission = before;
    return Status::Internal("failed to persist mission: " +
                            persisted.message());
  }

  if (IsTerminalState(target))
    active_missions_.erase(mission_id);
  if (target == MissionState::kComplete)
    ++stats_.completed;
  if (target == MissionState::kCancelled)
    ++stats_.cancelled;
  return Status::Ok();
}

Status Allocator::StartExecution(const std::string& mission_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  return ApplyTransitionLocked(mission_id, MissionState::kExecuting, clock_());
}

Status Allocator::CompleteMission(const std::string& mission_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  return ApplyTransitionLocked(mission_id, MissionState::kComplete, clock_());
}

Status Allocator::CancelMission(const std::string& mission_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  return ApplyTransitionLocked(mission_id, MissionState::kCancelled, clock_());
}

StatusOr<Mission> Allocator::GetMission(const std::string& mission_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = missions_.find(mission_id);
  if (it == missions_.end()) {
    return Status::NotFound("no such mission: " + mission_id);
  }
  return it->second;
}

StatusOr<std::vector<Mission>> Allocator::ListMissions() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<Mission> out;
  out.reserve(missions_.size());
  for (const auto& [id, mission] : missions_)
    out.push_back(mission);
  return out;
}

MissionStats Allocator::Stats() const {
  std::lock_guard<std::mutex> lock(mutex_);
  MissionStats stats = stats_;
  stats.vehicles_total = vehicles_.size();
  stats.vehicles_available = free_vehicles_.size();
  for (const auto& [zone_id, count] : charge_slots_total_)
    stats.charge_slots_total += static_cast<std::size_t>(std::max(0, count));
  for (const auto& [zone_id, count] : charge_slots_free_)
    stats.charge_slots_available +=
        static_cast<std::size_t>(std::max(0, count));
  stats.missions = missions_.size();
  stats.active_missions = active_missions_.size();
  return stats;
}

int Allocator::ReaperTick(TimePoint now) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<std::string> expired;
  for (const std::string& id : active_missions_) {
    const Mission& mission = missions_.at(id);
    if (mission.state != MissionState::kRequested && now >= mission.deadline)
      expired.push_back(id);
  }
  int reaped = 0;
  for (const std::string& id : expired) {
    if (ApplyTransitionLocked(id, MissionState::kFailed, now).ok())
      ++reaped;
  }
  stats_.reaped += static_cast<std::uint64_t>(reaped);
  return reaped;
}

}  // namespace zonegraph
