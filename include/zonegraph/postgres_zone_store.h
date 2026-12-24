// Copyright 2026 ZoneGraph Authors
//
// ZoneStore on PostgreSQL with PostGIS. Compiled only when libpq is found at
// configure time (ZONEGRAPH_ENABLE_POSTGRES).
//
// Radius queries use a GiST index on a geography(Point,4326) column to find
// candidates. All calls share one connection, so they run one after another.

#ifndef ZONEGRAPH_POSTGRES_ZONE_STORE_H_
#define ZONEGRAPH_POSTGRES_ZONE_STORE_H_

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "zonegraph/zone_store.h"

struct pg_conn;
typedef struct pg_conn PGconn;
struct pg_result;
typedef struct pg_result PGresult;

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
  struct ResultDeleter {
    void operator()(PGresult* result) const;
  };
  using Result = std::unique_ptr<PGresult, ResultDeleter>;

  Status Migrate();
  // Settings of a new connection.
  void Configure() const;
  // Runs one statement. After the database restarts or drops the connection,
  // the first statement to notice it reconnects. A statement that only reads is
  // then sent again; a write is not, because it may already have been applied.
  Result Run(const std::string& sql, const std::vector<std::string>& values,
             bool read_only) const;
  // Zones that match a WHERE clause.
  StatusOr<std::vector<Zone>> Select(
      const std::string& condition,
      const std::vector<std::string>& values) const;
  // A write that must touch at least one row.
  Status Change(const std::string& sql, const std::vector<std::string>& values,
                const std::string& not_found);

  mutable std::mutex mutex_;
  PGconn* connection_ = nullptr;
  mutable std::map<std::string, std::string> prepared_;  // SQL to its name
};

}  // namespace zonegraph

#endif  // ZONEGRAPH_POSTGRES_ZONE_STORE_H_
