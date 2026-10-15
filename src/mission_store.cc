// Copyright 2026 ZoneGraph Authors

#include "zonegraph/mission_store.h"

namespace zonegraph {

Status MemoryMissionStore::PutMission(const MissionRecord& record) {
  std::lock_guard<std::mutex> lock(mutex_);
  missions_[record.id] = record;
  return Status::Ok();
}

StatusOr<MissionRecord> MemoryMissionStore::GetMission(
    const std::string& id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = missions_.find(id);
  if (it == missions_.end()) {
    return Status::NotFound("no such mission: " + id);
  }
  return it->second;
}

StatusOr<std::vector<MissionRecord>> MemoryMissionStore::ListMissions() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<MissionRecord> out;
  out.reserve(missions_.size());
  for (const auto& [id, record] : missions_)
    out.push_back(record);
  return out;
}

Status MemoryMissionStore::PutIdempotency(const IdempotencyEntry& entry) {
  std::lock_guard<std::mutex> lock(mutex_);
  idempotency_[entry.key] = entry;
  return Status::Ok();
}

StatusOr<std::vector<IdempotencyEntry>> MemoryMissionStore::ListIdempotency()
    const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<IdempotencyEntry> out;
  out.reserve(idempotency_.size());
  for (const auto& [key, entry] : idempotency_)
    out.push_back(entry);
  return out;
}

Status MemoryMissionStore::PutVehicle(const VehicleRecord& record) {
  std::lock_guard<std::mutex> lock(mutex_);
  vehicles_[record.id] = record;
  return Status::Ok();
}

StatusOr<std::vector<VehicleRecord>> MemoryMissionStore::ListVehicles() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<VehicleRecord> out;
  out.reserve(vehicles_.size());
  for (const auto& [id, record] : vehicles_)
    out.push_back(record);
  return out;
}

Status MemoryMissionStore::PutChargeSlots(const ChargeSlotRecord& record) {
  std::lock_guard<std::mutex> lock(mutex_);
  charge_slots_[record.zone_id] = record;
  return Status::Ok();
}

StatusOr<std::vector<ChargeSlotRecord>> MemoryMissionStore::ListChargeSlots()
    const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<ChargeSlotRecord> out;
  out.reserve(charge_slots_.size());
  for (const auto& [zone_id, record] : charge_slots_)
    out.push_back(record);
  return out;
}

}  // namespace zonegraph
