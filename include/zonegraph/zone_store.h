// Copyright 2026 ZoneGraph Authors
//
// ZoneStore is the pure-virtual persistence interface. Two in-tree backends
// implement it (in-memory and SQLite); an optional PostgreSQL/PostGIS backend
// compiles only when libpq is present. Every method returns Status/StatusOr so
// callers never have to deal with exceptions from the storage layer.

#ifndef ZONEGRAPH_ZONE_STORE_H_
#define ZONEGRAPH_ZONE_STORE_H_

#include <memory>
#include <string>
#include <vector>

#include "zonegraph/geo.h"
#include "zonegraph/status.h"
#include "zonegraph/zone.h"

namespace zonegraph {

struct NoFlyPolygon {
  std::string id;
  Polygon polygon;

  friend bool operator==(const NoFlyPolygon& a, const NoFlyPolygon& b) {
    return a.id == b.id && a.polygon.vertices == b.polygon.vertices;
  }
  friend bool operator!=(const NoFlyPolygon& a, const NoFlyPolygon& b) {
    return !(a == b);
  }
};

struct ListOptions {
  // When false (default) soft-deleted (inactive) zones are filtered out.
  bool include_inactive = false;
};

// Abstract persistence layer for zones and no-fly polygons.
//
// Semantics:
//   * Create  -> kAlreadyExists when the id is taken (even by an inactive row).
//   * Update  -> kNotFound when the id is absent; may flip `active`.
//   * Delete  -> soft delete: sets active=false, keeps the row for history.
//   * Get     -> returns inactive zones too (active flag is meaningful).
//   * List*   -> honours ListOptions::include_inactive.
//
// Implementations must be safe for concurrent use by multiple threads.
class ZoneStore {
 public:
  virtual ~ZoneStore() = default;

  virtual Status Create(const Zone& zone) = 0;
  virtual StatusOr<Zone> Get(const std::string& id) const = 0;
  virtual Status Update(const Zone& zone) = 0;
  virtual Status Delete(const std::string& id) = 0;

  virtual StatusOr<std::vector<Zone>> ListByType(
      ZoneType type, const ListOptions& options = {}) const = 0;
  virtual StatusOr<std::vector<Zone>> ListAll(
      const ListOptions& options = {}) const = 0;
  // Zones whose great-circle distance to `center` is <= radius_m. Uses a
  // bounding-box prefilter internally followed by exact haversine filtering.
  virtual StatusOr<std::vector<Zone>> ListWithinRadius(
      LatLon center, double radius_m,
      const ListOptions& options = {}) const = 0;

  virtual Status UpsertNoFlyPolygon(const NoFlyPolygon& polygon) = 0;
  virtual Status DeleteNoFlyPolygon(const std::string& id) = 0;
  virtual StatusOr<std::vector<NoFlyPolygon>> ListNoFlyPolygons() const = 0;
};

}  // namespace zonegraph

#endif  // ZONEGRAPH_ZONE_STORE_H_
