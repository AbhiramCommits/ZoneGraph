// Copyright 2026 ZoneGraph Authors
//
// Optional PostgreSQL/PostGIS implementation of ZoneStore. It is compiled only
// when libpq is found at configure time (ZONEGRAPH_ENABLE_POSTGRES); SQLite
// remains the default backend so the project never needs a live database.
//
// The store keeps a PostGIS `geography(Point,4326)` shadow column so radius
// queries can use the GiST index and `ST_DWithin` (a true geodesic test)
// instead of a bounding box plus a client-side haversine filter.

#ifndef ZONEGRAPH_POSTGRES_ZONE_STORE_H_
#define ZONEGRAPH_POSTGRES_ZONE_STORE_H_

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "zonegraph/zone_store.h"

struct pg_conn;
typedef struct pg_conn PGconn;

namespace zonegraph {

class PostgresZoneStore : public ZoneStore {
 public:
  // `connection_string` is a libpq connection string, e.g.
  // "host=localhost port=5432 dbname=zonegraph user=zonegraph".
  static StatusOr<std::unique_ptr<PostgresZoneStore>> Open(
      const std::string& connection_string);

  ~PostgresZoneStore() override;

  PostgresZoneStore(const PostgresZoneStore&) = delete;
  PostgresZoneStore& operator=(const PostgresZoneStore&) = delete;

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
  explicit PostgresZoneStore(PGconn* connection) : connection_(connection) {}
  Status Migrate();

  mutable std::mutex mutex_;
  PGconn* connection_ = nullptr;
};

}  // namespace zonegraph

#endif  // ZONEGRAPH_POSTGRES_ZONE_STORE_H_
