// Copyright 2026 ZoneGraph Authors
//
// Persistence boundary for allocator state. The allocator writes through this
// interface inside a single transaction per mutation so that a mission, its
// reservations and its idempotency record can never be observed half-written.

#ifndef ZONEGRAPH_MISSION_STORE_H_
#define ZONEGRAPH_MISSION_STORE_H_

#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "zonegraph/mission.h"
#include "zonegraph/status.h"

namespace zonegraph {

struct MissionRecord {
  std::string id;
  std::string idempotency_key;
  int state = 0;
  std::string vehicle_id;
  std::string charge_zone_id;
  std::string from_zone_id;
  std::string to_zone_id;
  double vehicle_range_m = 0.0;
  std::vector<std::string> path_zone_ids;
  double path_distance_m = 0.0;
  int path_charge_stops = 0;
  std::vector<std::string> path_charge_zone_ids;
  std::int64_t deadline_ms = 0;
  std::int64_t updated_at_ms = 0;
  bool vehicle_held = false;
  bool charge_slot_held = false;
};

struct VehicleRecord {
  std::string id;
  bool available = true;
};

struct ChargeSlotRecord {
  std::string zone_id;
  int total = 0;
  int free = 0;
};

struct IdempotencyEntry {
  std::string key;
  std::string mission_id;
  std::uint64_t payload_hash = 0;
};

class MissionStore {
 public:
  virtual ~MissionStore() = default;

  virtual Status BeginTransaction() = 0;
  virtual Status CommitTransaction() = 0;
  virtual Status RollbackTransaction() = 0;

  virtual Status PutMission(const MissionRecord& record) = 0;
  virtual StatusOr<MissionRecord> GetMission(const std::string& id) const = 0;
  virtual StatusOr<std::vector<MissionRecord>> ListMissions() const = 0;

  virtual Status PutIdempotency(const IdempotencyEntry& entry) = 0;
  virtual StatusOr<std::vector<IdempotencyEntry>> ListIdempotency() const = 0;

  virtual Status PutVehicle(const VehicleRecord& record) = 0;
  virtual StatusOr<std::vector<VehicleRecord>> ListVehicles() const = 0;

  virtual Status PutChargeSlots(const ChargeSlotRecord& record) = 0;
  virtual StatusOr<std::vector<ChargeSlotRecord>> ListChargeSlots() const = 0;
};

// In-memory implementation. Transactions are no-ops because writes are atomic
// under the store's own mutex.
class MemoryMissionStore : public MissionStore {
 public:
  Status BeginTransaction() override { return Status::Ok(); }
  Status CommitTransaction() override { return Status::Ok(); }
  Status RollbackTransaction() override { return Status::Ok(); }

  Status PutMission(const MissionRecord& record) override;
  StatusOr<MissionRecord> GetMission(const std::string& id) const override;
  StatusOr<std::vector<MissionRecord>> ListMissions() const override;

  Status PutIdempotency(const IdempotencyEntry& entry) override;
  StatusOr<std::vector<IdempotencyEntry>> ListIdempotency() const override;

  Status PutVehicle(const VehicleRecord& record) override;
  StatusOr<std::vector<VehicleRecord>> ListVehicles() const override;

  Status PutChargeSlots(const ChargeSlotRecord& record) override;
  StatusOr<std::vector<ChargeSlotRecord>> ListChargeSlots() const override;

 private:
  mutable std::mutex mutex_;
  std::map<std::string, MissionRecord> missions_;
  std::map<std::string, IdempotencyEntry> idempotency_;
  std::map<std::string, VehicleRecord> vehicles_;
  std::map<std::string, ChargeSlotRecord> charge_slots_;
};

}  // namespace zonegraph

#endif  // ZONEGRAPH_MISSION_STORE_H_
