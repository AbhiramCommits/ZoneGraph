// Copyright 2026 ZoneGraph Authors

#include "zonegraph/postgres_zone_store.h"

#include <libpq-fe.h>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <sstream>
#include <system_error>
#include <utility>

namespace zonegraph {
namespace {

Status PgStatus(PGconn* connection, const std::string& context) {
  return Status::Internal(context + ": " + PQerrorMessage(connection));
}

// Text that reads back as the same number. std::to_string would
// keep only six decimals.
std::string Number(double value) {
  char buffer[64];
  const int length = std::snprintf(buffer, sizeof(buffer), "%.17g", value);
  return std::string(buffer, static_cast<std::size_t>(length));
}

const char* Bool(bool value) {
  return value ? "true" : "false";
}

const char* kZoneColumns = "id, type, lat, lon, capacity, charge_slots, active";

// libpq hands back text; parse it without the silent-failure semantics of
// atoi/strtol.
int ParseInt(const char* text) {
  if (text == nullptr)
    return 0;
  while (*text == ' ')
    ++text;
  const char* end = text;
  while (*end != '\0')
    ++end;
  int value = 0;
  const auto result = std::from_chars(text, end, value);
  return result.ec == std::errc() ? value : 0;
}

Zone RowToZone(PGresult* result, int row) {
  Zone zone;
  zone.id = PQgetvalue(result, row, 0);
  const int type_value = ParseInt(PQgetvalue(result, row, 1));
  zone.type = ZoneTypeFromInt(type_value).value_or(ZoneType::kDelivery);
  zone.location.lat = std::strtod(PQgetvalue(result, row, 2), nullptr);
  zone.location.lon = std::strtod(PQgetvalue(result, row, 3), nullptr);
  zone.capacity = ParseInt(PQgetvalue(result, row, 4));
  zone.charge_slots = ParseInt(PQgetvalue(result, row, 5));
  zone.active = PQgetvalue(result, row, 6)[0] == 't';
  return zone;
}

std::string EncodePolygon(const Polygon& polygon) {
  std::ostringstream os;
  os << std::setprecision(17);
  for (std::size_t i = 0; i < polygon.vertices.size(); ++i) {
    if (i != 0)
      os << ' ';
    os << polygon.vertices[i].lat << ',' << polygon.vertices[i].lon;
  }
  return os.str();
}

Polygon DecodePolygon(const std::string& encoded) {
  Polygon polygon;
  std::istringstream is(encoded);
  std::string token;
  while (is >> token) {
    const std::size_t comma = token.find(',');
    if (comma == std::string::npos)
      continue;
    LatLon vertex;
    vertex.lat = std::strtod(token.substr(0, comma).c_str(), nullptr);
    vertex.lon = std::strtod(token.substr(comma + 1).c_str(), nullptr);
    polygon.vertices.push_back(vertex);
  }
  return polygon;
}

std::string EncodeWkt(const Polygon& polygon) {
  // PostGIS polygon rings are (lon lat) and must be closed.
  std::ostringstream os;
  os << std::setprecision(17) << "POLYGON((";
  for (std::size_t i = 0; i < polygon.vertices.size(); ++i) {
    if (i != 0)
      os << ',';
    os << polygon.vertices[i].lon << ' ' << polygon.vertices[i].lat;
  }
  if (!polygon.vertices.empty()) {
    os << ',' << polygon.vertices.front().lon << ' '
       << polygon.vertices.front().lat;
  }
  os << "))";
  return os.str();
}

}  // namespace

StatusOr<std::unique_ptr<PostgresZoneStore>> PostgresZoneStore::Open(
    const std::string& connection_string) {
  PGconn* connection = PQconnectdb(connection_string.c_str());
  if (connection == nullptr) {
    return Status::Internal("libpq could not allocate a connection");
  }
  if (PQstatus(connection) != CONNECTION_OK) {
    const Status status =
        PgStatus(connection, "failed to connect to PostgreSQL");
    PQfinish(connection);
    return status;
  }
  std::unique_ptr<PostgresZoneStore> store(new PostgresZoneStore(connection));
  const Status migrated = store->Migrate();
  if (!migrated.ok())
    return migrated;
  return store;
}

void PostgresZoneStore::ResultDeleter::operator()(PGresult* result) const {
  PQclear(result);
}

PostgresZoneStore::~PostgresZoneStore() {
  if (connection_ != nullptr)
    PQfinish(connection_);
}

Status PostgresZoneStore::Migrate() {
  std::lock_guard<std::mutex> lock(mutex_);
  // The lock makes servers that start together take turns: two of them running
  // CREATE EXTENSION IF NOT EXISTS at once would make one fail.
  static const char* kDdl =
      "SET client_min_messages = warning;"
      "SELECT pg_advisory_xact_lock(7203114);"
      "CREATE EXTENSION IF NOT EXISTS postgis;"
      "CREATE TABLE IF NOT EXISTS zones("
      "  id text PRIMARY KEY,"
      "  type integer NOT NULL,"
      "  lat double precision NOT NULL,"
      "  lon double precision NOT NULL,"
      "  capacity integer NOT NULL DEFAULT 0,"
      "  charge_slots integer NOT NULL DEFAULT 0,"
      "  active boolean NOT NULL DEFAULT true,"
      "  geog geography(Point,4326) NOT NULL);"
      "CREATE INDEX IF NOT EXISTS idx_zones_geog ON zones USING GIST (geog);"
      "CREATE INDEX IF NOT EXISTS idx_zones_type ON zones(type);"
      "CREATE TABLE IF NOT EXISTS no_fly_polygons("
      "  id text PRIMARY KEY,"
      "  min_lat double precision NOT NULL,"
      "  min_lon double precision NOT NULL,"
      "  max_lat double precision NOT NULL,"
      "  max_lon double precision NOT NULL,"
      "  vertices text NOT NULL,"
      "  geog geography(Polygon,4326) NOT NULL);"
      "CREATE INDEX IF NOT EXISTS idx_polygons_geog "
      "  ON no_fly_polygons USING GIST (geog);";

  const Result result(PQexec(connection_, kDdl));
  if (PQresultStatus(result.get()) != PGRES_COMMAND_OK)
    return PgStatus(connection_, "PostgreSQL migration failed");
  Configure();
  return Status::Ok();
}

Status PostgresZoneStore::Create(const Zone& zone) {
  std::lock_guard<std::mutex> lock(mutex_);
  const Result result = Run(
      "INSERT INTO zones(id, type, lat, lon, capacity, charge_slots, active, "
      "geog) VALUES($1, $2, $3::double precision, $4::double precision, $5, "
      "$6, $7, ST_SetSRID(ST_MakePoint($4::double precision, "
      "$3::double precision), 4326)::geography) ON CONFLICT (id) DO NOTHING",
      {zone.id, std::to_string(ZoneTypeToInt(zone.type)),
       Number(zone.location.lat), Number(zone.location.lon),
       std::to_string(zone.capacity), std::to_string(zone.charge_slots),
       Bool(zone.active)},
      /*read_only=*/false);
  if (PQresultStatus(result.get()) != PGRES_COMMAND_OK)
    return PgStatus(connection_, "insert zone failed");
  if (ParseInt(PQcmdTuples(result.get())) == 0)
    return Status::AlreadyExists("zone already exists: " + zone.id);
  return Status::Ok();
}

StatusOr<Zone> PostgresZoneStore::Get(const std::string& id) const {
  auto zones = Select("WHERE id = $1", {id});
  if (!zones.ok())
    return zones.status();
  if (zones->empty())
    return Status::NotFound("no such zone: " + id);
  return zones->front();
}

Status PostgresZoneStore::Update(const Zone& zone) {
  return Change(
      "UPDATE zones SET type=$1, lat=$2::double precision, "
      "lon=$3::double precision, capacity=$4, charge_slots=$5, active=$6, "
      "geog=ST_SetSRID(ST_MakePoint($3::double precision, "
      "$2::double precision), 4326)::geography WHERE id=$7",
      {std::to_string(ZoneTypeToInt(zone.type)), Number(zone.location.lat),
       Number(zone.location.lon), std::to_string(zone.capacity),
       std::to_string(zone.charge_slots), Bool(zone.active), zone.id},
      "no such zone: " + zone.id);
}

Status PostgresZoneStore::Delete(const std::string& id) {
  return Change("UPDATE zones SET active=false WHERE id = $1", {id},
                "no such zone: " + id);
}

StatusOr<std::vector<Zone>> PostgresZoneStore::ListByType(
    ZoneType type, const ListOptions& options) const {
  return Select(
      "WHERE type = $1 AND (active OR $2::boolean) ORDER BY id",
      {std::to_string(ZoneTypeToInt(type)), Bool(options.include_inactive)});
}

StatusOr<std::vector<Zone>> PostgresZoneStore::ListAll(
    const ListOptions& options) const {
  return Select("WHERE active OR $1::boolean ORDER BY id",
                {Bool(options.include_inactive)});
}

StatusOr<std::vector<Zone>> PostgresZoneStore::ListWithinRadius(
    LatLon center, double radius_m, const ListOptions& options) const {
  // PostGIS measures on an ellipsoid or on a sphere of a slightly different
  // size. It finds the candidates through its index, and HaversineMeters then
  // decides, as it does for routes and in the other stores. A sphere and the
  // ellipsoid differ by less than 1%.
  auto zones = Select(
      "WHERE (active OR $4::boolean) AND ST_DWithin(geog, "
      "ST_SetSRID(ST_MakePoint($1::double precision, $2::double precision), "
      "4326)::geography, $3::double precision) ORDER BY id",
      {Number(center.lon), Number(center.lat), Number(radius_m * 1.01 + 1.0),
       Bool(options.include_inactive)});
  if (!zones.ok())
    return zones;
  zones->erase(std::remove_if(zones->begin(), zones->end(),
                              [&](const Zone& zone) {
                                return HaversineMeters(center, zone.location) >
                                       radius_m;
                              }),
               zones->end());
  return zones;
}

Status PostgresZoneStore::UpsertNoFlyPolygon(const NoFlyPolygon& polygon) {
  const BoundingBox box = Bounds(polygon.polygon);
  return Change(
      "INSERT INTO no_fly_polygons(id, min_lat, min_lon, max_lat, max_lon, "
      "vertices, geog) VALUES($1,$2,$3,$4,$5,$6, ST_GeogFromText($7)) "
      "ON CONFLICT (id) DO UPDATE SET min_lat=EXCLUDED.min_lat, "
      "min_lon=EXCLUDED.min_lon, max_lat=EXCLUDED.max_lat, "
      "max_lon=EXCLUDED.max_lon, vertices=EXCLUDED.vertices, "
      "geog=EXCLUDED.geog",
      {polygon.id, Number(box.min_lat), Number(box.min_lon),
       Number(box.max_lat), Number(box.max_lon), EncodePolygon(polygon.polygon),
       EncodeWkt(polygon.polygon)},
      "polygon was not stored: " + polygon.id);
}

Status PostgresZoneStore::DeleteNoFlyPolygon(const std::string& id) {
  return Change("DELETE FROM no_fly_polygons WHERE id = $1", {id},
                "no such no-fly polygon: " + id);
}

StatusOr<std::vector<NoFlyPolygon>> PostgresZoneStore::ListNoFlyPolygons()
    const {
  std::lock_guard<std::mutex> lock(mutex_);
  const Result result =
      Run("SELECT id, vertices FROM no_fly_polygons ORDER BY id", {},
          /*read_only=*/true);
  if (PQresultStatus(result.get()) != PGRES_TUPLES_OK)
    return PgStatus(connection_, "list polygons failed");
  std::vector<NoFlyPolygon> polygons;
  for (int row = 0; row < PQntuples(result.get()); ++row) {
    NoFlyPolygon polygon;
    polygon.id = PQgetvalue(result.get(), row, 0);
    polygon.polygon = DecodePolygon(PQgetvalue(result.get(), row, 1));
    polygons.push_back(std::move(polygon));
  }
  return polygons;
}

void PostgresZoneStore::Configure() const {
  prepared_.clear();
  // Planning a radius query costs ten times as much as running it, so every
  // statement is planned once.
  PQclear(PQexec(connection_, "SET plan_cache_mode = force_generic_plan"));
}

PostgresZoneStore::Result PostgresZoneStore::Run(
    const std::string& sql, const std::vector<std::string>& values,
    bool read_only) const {
  auto reconnect = [&] {
    PQreset(connection_);
    Configure();
  };
  if (PQstatus(connection_) != CONNECTION_OK)
    reconnect();
  std::vector<const char*> params;
  params.reserve(values.size());
  for (const std::string& value : values)
    params.push_back(value.c_str());
  auto send = [&] {
    auto known = prepared_.find(sql);
    if (known == prepared_.end()) {
      const std::string name = "s" + std::to_string(prepared_.size());
      Result made(
          PQprepare(connection_, name.c_str(), sql.c_str(), 0, nullptr));
      if (PQresultStatus(made.get()) != PGRES_COMMAND_OK)
        return made;
      known = prepared_.emplace(sql, name).first;
    }
    return Result(PQexecPrepared(connection_, known->second.c_str(),
                                 static_cast<int>(params.size()), params.data(),
                                 nullptr, nullptr, 0));
  };
  Result result = send();
  if (PQstatus(connection_) != CONNECTION_OK) {
    reconnect();
    if (read_only)
      result = send();
  }
  return result;
}

StatusOr<std::vector<Zone>> PostgresZoneStore::Select(
    const std::string& condition,
    const std::vector<std::string>& values) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const Result result =
      Run(std::string("SELECT ") + kZoneColumns + " FROM zones " + condition,
          values, /*read_only=*/true);
  if (PQresultStatus(result.get()) != PGRES_TUPLES_OK)
    return PgStatus(connection_, "zone query failed");
  std::vector<Zone> zones;
  const int rows = PQntuples(result.get());
  zones.reserve(static_cast<std::size_t>(rows));
  for (int row = 0; row < rows; ++row)
    zones.push_back(RowToZone(result.get(), row));
  return zones;
}

Status PostgresZoneStore::Change(const std::string& sql,
                                 const std::vector<std::string>& values,
                                 const std::string& not_found) {
  std::lock_guard<std::mutex> lock(mutex_);
  const Result result = Run(sql, values, /*read_only=*/false);
  if (PQresultStatus(result.get()) != PGRES_COMMAND_OK)
    return PgStatus(connection_, "write failed");
  if (ParseInt(PQcmdTuples(result.get())) == 0)
    return Status::NotFound(not_found);
  return Status::Ok();
}

}  // namespace zonegraph
