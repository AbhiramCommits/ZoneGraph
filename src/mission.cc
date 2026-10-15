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

Allocator::Allocator(TopologyGraph* graph, Clock clock, MissionStore* store)
    : graph_(graph), clock_(std::move(clock)), store_(store) {
  if (!clock_)
    clock_ = SystemClock();
  epoch_ = clock_();
}

void Allocator::AddVehicle(const std::string& vehicle_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (vehicles_.find(vehicle_id) != vehicles_.end())
    return;
  vehicles_.insert(vehicle_id);
  free_vehicles_.insert(vehicle_id);
  UpdateDerivedStats();
  PersistInventory();
}

void Allocator::SetChargeSlots(const std::string& zone_id, int total_slots) {
  std::lock_guard<std::mutex> lock(mutex_);
  const int previous_total = charge_slots_total_[zone_id];
  const int previous_free = charge_slots_free_[zone_id];
  charge_slots_total_[zone_id] = total_slots;
  charge_slots_free_[zone_id] =
      std::max(0, previous_free + (total_slots - previous_total));
  UpdateDerivedStats();
  PersistInventory();
}

int Allocator::AvailableVehicles() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return static_cast<int>(free_vehicles_.size());
}

int Allocator::AvailableChargeSlots(const std::string& zone_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = charge_slots_free_.find(zone_id);
  return it == charge_slots_free_.end() ? 0 : it->second;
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
  return std::chrono::duration_cast<std::chrono::milliseconds>(point - epoch_)
      .count();
}

TimePoint Allocator::FromMillis(std::int64_t millis) const {
  return epoch_ + std::chrono::milliseconds(millis);
}

std::size_t Allocator::CountFreeChargeSlotsLocked() const {
  std::size_t total = 0;
  for (const auto& [zone_id, count] : charge_slots_free_) {
    total += static_cast<std::size_t>(std::max(0, count));
  }
  return total;
}

void Allocator::UpdateDerivedStats() const {
  stats_.vehicles_total = vehicles_.size();
  stats_.vehicles_available = free_vehicles_.size();
  std::size_t total_slots = 0;
  for (const auto& [zone_id, count] : charge_slots_total_) {
    total_slots += static_cast<std::size_t>(std::max(0, count));
  }
  stats_.charge_slots_total = total_slots;
  stats_.charge_slots_available = CountFreeChargeSlotsLocked();
  stats_.missions = missions_.size();
  std::size_t active = 0;
  for (const auto& [id, mission] : missions_) {
    if (!IsTerminalState(mission.state))
      ++active;
  }
  stats_.active_missions = active;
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
  record.deadline_ms = ToMillis(mission.deadline);
  record.updated_at_ms = ToMillis(mission.updated_at);
  record.vehicle_held = mission.vehicle_held;
  record.charge_slot_held = mission.charge_slot_held;
  return record;
}

Status Allocator::PersistInventory() {
  if (store_ == nullptr)
    return Status::Ok();
  Status status = store_->BeginTransaction();
  if (!status.ok())
    return status;
  for (const std::string& vehicle : vehicles_) {
    const VehicleRecord record{
        vehicle, free_vehicles_.find(vehicle) != free_vehicles_.end()};
    status = store_->PutVehicle(record);
    if (!status.ok()) {
      store_->RollbackTransaction();
      return status;
    }
  }
  for (const auto& [zone_id, total] : charge_slots_total_) {
    const auto it = charge_slots_free_.find(zone_id);
    const ChargeSlotRecord record{
        zone_id, total, it == charge_slots_free_.end() ? 0 : it->second};
    status = store_->PutChargeSlots(record);
    if (!status.ok()) {
      store_->RollbackTransaction();
      return status;
    }
  }
  return store_->CommitTransaction();
}

Status Allocator::PersistMission(const Mission& mission) {
  if (store_ == nullptr)
    return Status::Ok();
  Status status = store_->BeginTransaction();
  if (!status.ok())
    return status;
  auto fail = [&](const Status& failure) {
    store_->RollbackTransaction();
    return failure;
  };

  status = store_->PutMission(ToRecord(mission));
  if (!status.ok())
    return fail(status);

  status = store_->PutIdempotency(IdempotencyEntry{
      mission.idempotency_key, mission.id, mission.payload_hash});
  if (!status.ok())
    return fail(status);

  for (const std::string& vehicle : vehicles_) {
    const VehicleRecord record{
        vehicle, free_vehicles_.find(vehicle) != free_vehicles_.end()};
    status = store_->PutVehicle(record);
    if (!status.ok())
      return fail(status);
  }
  for (const auto& [zone_id, total] : charge_slots_total_) {
    const auto it = charge_slots_free_.find(zone_id);
    const ChargeSlotRecord record{
        zone_id, total, it == charge_slots_free_.end() ? 0 : it->second};
    status = store_->PutChargeSlots(record);
    if (!status.ok())
      return fail(status);
  }
  return store_->CommitTransaction();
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
    mission.deadline = FromMillis(record.deadline_ms);
    mission.updated_at = FromMillis(record.updated_at_ms);
    mission.vehicle_held = record.vehicle_held;
    mission.charge_slot_held = record.charge_slot_held;
    missions_[mission.id] = mission;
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
  }

  UpdateDerivedStats();
  return Status::Ok();
}

StatusOr<Mission> Allocator::AllocateMission(const MissionRequest& request) {
  std::lock_guard<std::mutex> lock(mutex_);
  ++stats_.requested;

  auto reject_invalid = [&](const std::string& message) {
    ++stats_.rejected_invalid;
    UpdateDerivedStats();
    return StatusOr<Mission>(Status::InvalidArgument(message));
  };

  if (request.idempotency_key.empty()) {
    return reject_invalid("idempotency_key must not be empty");
  }
  if (request.from_zone_id.empty() || request.to_zone_id.empty()) {
    return reject_invalid("from_zone_id and to_zone_id must both be set");
  }
  if (std::isnan(request.vehicle_range_m) || request.vehicle_range_m <= 0.0) {
    return reject_invalid("vehicle_range_m must be a positive number");
  }
  if (graph_ == nullptr) {
    return reject_invalid("topology graph is not available");
  }

  const std::uint64_t payload_hash = HashRequestPayload(request);
  const auto existing = idempotency_.find(request.idempotency_key);
  if (existing != idempotency_.end()) {
    if (existing->second.payload_hash != payload_hash) {
      return reject_invalid("idempotency_key '" + request.idempotency_key +
                            "' was already used with a different payload");
    }
    const auto mission = missions_.find(existing->second.mission_id);
    if (mission != missions_.end()) {
      ++stats_.idempotent_hits;
      UpdateDerivedStats();
      return mission->second;
    }
  }

  auto path = graph_->FeasiblePathWithCharging(
      request.from_zone_id, request.to_zone_id, request.vehicle_range_m);
  if (!path.ok()) {
    UpdateDerivedStats();
    return path.status();
  }

  // Which charge zone (if any) must be reserved?
  std::string charge_zone;
  if (!request.charge_zone_id.empty()) {
    charge_zone = request.charge_zone_id;
    const bool on_path = std::find(path->zone_ids.begin(), path->zone_ids.end(),
                                   charge_zone) != path->zone_ids.end();
    if (!on_path) {
      return reject_invalid("charge_zone_id '" + charge_zone +
                            "' is not on the computed mission path");
    }
    const auto zone_it = graph_->zones().find(charge_zone);
    if (zone_it == graph_->zones().end() ||
        zone_it->second.type != ZoneType::kCharge) {
      return reject_invalid("charge_zone_id '" + charge_zone +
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
    UpdateDerivedStats();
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
      UpdateDerivedStats();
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
    idempotency_.erase(request.idempotency_key);
    --next_mission_number_;
    UpdateDerivedStats();
    return StatusOr<Mission>(
        Status::Internal("failed to persist mission: " + persisted.message()));
  }

  ++stats_.allocated;
  UpdateDerivedStats();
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

  mission.state = target;
  mission.updated_at = now;
  switch (target) {
    case MissionState::kExecuting:
      mission.deadline = now + execution_ttl_;
      break;
    case MissionState::kComplete:
      ReleaseResources(&mission);
      ++stats_.completed;
      break;
    case MissionState::kCancelled:
      ReleaseResources(&mission);
      ++stats_.cancelled;
      break;
    case MissionState::kFailed:
      ReleaseResources(&mission);
      break;
    case MissionState::kRequested:
    case MissionState::kReserved:
      break;
  }

  const Status persisted = PersistMission(mission);
  if (!persisted.ok()) {
    return Status::Internal("failed to persist mission: " +
                            persisted.message());
  }
  UpdateDerivedStats();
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
  UpdateDerivedStats();
  return stats_;
}

int Allocator::ReaperTick(TimePoint now) {
  std::lock_guard<std::mutex> lock(mutex_);
  int reaped = 0;
  // Reaping transitions values in place; it never inserts or erases map nodes,
  // so iterating missions_ here is safe.
  for (auto& [mission_id, mission] : missions_) {
    const bool stranded_reservation =
        mission.state == MissionState::kReserved && now >= mission.deadline;
    const bool stranded_execution =
        mission.state == MissionState::kExecuting && now >= mission.deadline;
    if (!stranded_reservation && !stranded_execution)
      continue;
    const Status transitioned =
        ApplyTransitionLocked(mission_id, MissionState::kFailed, now);
    if (transitioned.ok()) {
      ++reaped;
      ++stats_.reaped;
    }
  }
  UpdateDerivedStats();
  return reaped;
}

}  // namespace zonegraph
