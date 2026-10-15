// Copyright 2026 ZoneGraph Authors
//
// In-memory ZoneStore. Used by unit tests and by the server when started with
// --db=:memory:. Guards every mutation with a mutex.

#ifndef ZONEGRAPH_MEMORY_ZONE_STORE_H_
#define ZONEGRAPH_MEMORY_ZONE_STORE_H_

#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "zonegraph/zone_store.h"

namespace zonegraph {

class MemoryZoneStore : public ZoneStore {
 public:
  MemoryZoneStore() = default;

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

 private:
  mutable std::mutex mutex_;
  std::map<std::string, Zone> zones_;
  std::map<std::string, NoFlyPolygon> polygons_;
};

}  // namespace zonegraph

#endif  // ZONEGRAPH_MEMORY_ZONE_STORE_H_
