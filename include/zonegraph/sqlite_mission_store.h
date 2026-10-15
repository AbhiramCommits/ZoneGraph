// Copyright 2026 ZoneGraph Authors
//
// SQLite implementation of MissionStore. Each allocator mutation maps to one
// immediate transaction covering the mission row, the idempotency row and the
// resource rows.

#ifndef ZONEGRAPH_SQLITE_MISSION_STORE_H_
#define ZONEGRAPH_SQLITE_MISSION_STORE_H_

#include <memory>
#include <string>
#include <vector>

#include "zonegraph/mission_store.h"

struct sqlite3;

namespace zonegraph {

class SqliteMissionStore : public MissionStore {
 public:
  static StatusOr<std::unique_ptr<SqliteMissionStore>> Open(
      const std::string& path);
  ~SqliteMissionStore() override;

  SqliteMissionStore(const SqliteMissionStore&) = delete;
  SqliteMissionStore& operator=(const SqliteMissionStore&) = delete;

  Status BeginTransaction() override;
  Status CommitTransaction() override;
  Status RollbackTransaction() override;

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
  explicit SqliteMissionStore(sqlite3* db) : db_(db) {}
  Status Migrate();

  sqlite3* db_ = nullptr;
};

}  // namespace zonegraph

#endif  // ZONEGRAPH_SQLITE_MISSION_STORE_H_
