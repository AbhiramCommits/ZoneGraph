// Copyright 2026 ZoneGraph Authors
//
// SQLite-backed ZoneStore. Schema migration runs on open; every mutation runs
// inside an IMMEDIATE transaction under a mutex. Radius queries prefilter on a
// lat/lon index and then apply exact haversine filtering in C++.

#ifndef ZONEGRAPH_SQLITE_ZONE_STORE_H_
#define ZONEGRAPH_SQLITE_ZONE_STORE_H_

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "zonegraph/zone_store.h"

struct sqlite3;

namespace zonegraph {

class SqliteZoneStore : public ZoneStore {
 public:
  // Opens (creating if needed) the database at `path`. Pass ":memory:" for an
  // ephemeral database.
  static StatusOr<std::unique_ptr<SqliteZoneStore>> Open(
      const std::string& path);

  ~SqliteZoneStore() override;

  SqliteZoneStore(const SqliteZoneStore&) = delete;
  SqliteZoneStore& operator=(const SqliteZoneStore&) = delete;

  Status Create(const Zone& zone) override;
  StatusOr<Zone> Get(const std::string& id) const override;
  Status Update(const Zone& zone) override;
  Status Delete(const std::string& id) override;

  StatusOr<std::vector<Zone>> ListByType(
      ZoneType type, const ListOptions& options = {}) const override;
  StatusOr<std::vector<Zone>> ListAll(
      const ListOptions& options = {}) const override;
  StatusOr<std::vector<Zone>> ListWithinRadius(
      LatLon center, double radius_m,
      const ListOptions& options = {}) const override;

  Status UpsertNoFlyPolygon(const NoFlyPolygon& polygon) override;
  Status DeleteNoFlyPolygon(const std::string& id) override;
  StatusOr<std::vector<NoFlyPolygon>> ListNoFlyPolygons() const override;

  // Current on-disk schema version (see src/sqlite_zone_store.cc).
  static constexpr int kSchemaVersion = 1;
  int schema_version() const { return schema_version_; }

 private:
  SqliteZoneStore(sqlite3* db, int schema_version)
      : db_(db), schema_version_(schema_version) {}

  Status Migrate();

  mutable std::mutex mutex_;
  sqlite3* db_ = nullptr;
  int schema_version_ = 0;
};

}  // namespace zonegraph

#endif  // ZONEGRAPH_SQLITE_ZONE_STORE_H_
