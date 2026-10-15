// Copyright 2026 ZoneGraph Authors

#include "zonegraph/postgres_zone_store.h"

#include <libpq-fe.h>

#include <charconv>
#include <cstdlib>
#include <iomanip>
#include <sstream>
#include <system_error>
#include <utility>

namespace zonegraph {
namespace {

Status PgStatus(PGconn* connection, const std::string& context) {
  const char* message = PQerrorMessage(connection);
  return Status::Internal(context + ": " +
                          (message != nullptr ? std::string(message)
                                              : std::string("unknown error")));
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

PostgresZoneStore::~PostgresZoneStore() {
  if (connection_ != nullptr)
    PQfinish(connection_);
}

Status PostgresZoneStore::Migrate() {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char* kDdl =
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

  PGresult* result = PQexec(connection_, kDdl);
  if (result == nullptr || PQresultStatus(result) != PGRES_COMMAND_OK) {
    const Status status = PgStatus(connection_, "PostgreSQL migration failed");
    if (result != nullptr)
      PQclear(result);
    return status;
  }
  PQclear(result);
  return Status::Ok();
}

Status PostgresZoneStore::Create(const Zone& zone) {
  std::lock_guard<std::mutex> lock(mutex_);
  const char* params[9];
  const std::string type_value = std::to_string(ZoneTypeToInt(zone.type));
  const std::string lat = std::to_string(zone.location.lat);
  const std::string lon = std::to_string(zone.location.lon);
  const std::string capacity = std::to_string(zone.capacity);
  const std::string slots = std::to_string(zone.charge_slots);
  const std::string active = zone.active ? "true" : "false";
  params[0] = zone.id.c_str();
  params[1] = type_value.c_str();
  params[2] = lat.c_str();
  params[3] = lon.c_str();
  params[4] = capacity.c_str();
  params[5] = slots.c_str();
  params[6] = active.c_str();
  params[7] = lon.c_str();  // ST_MakePoint(lon, lat)
  params[8] = lat.c_str();

  PGresult* result = PQexecParams(
      connection_,
      "INSERT INTO zones(id, type, lat, lon, capacity, charge_slots, active, "
      "geog) VALUES($1, $2, $3, $4, $5, $6, $7, "
      "ST_SetSRID(ST_MakePoint($8, $9::double precision), 4326)::geography) "
      "ON CONFLICT (id) DO NOTHING",
      9, nullptr, params, nullptr, nullptr, 0);
  const bool unique_violation =
      result != nullptr && PQresultStatus(result) == PGRES_FATAL_ERROR &&
      std::string(PQresultErrorField(result, PG_DIAG_SQLSTATE)) == "23505";
  if (unique_violation) {
    PQclear(result);
    return Status::AlreadyExists("zone already exists: " + zone.id);
  }
  if (result == nullptr || PQresultStatus(result) != PGRES_COMMAND_OK) {
    const Status status = PgStatus(connection_, "insert zone failed");
    if (result != nullptr)
      PQclear(result);
    return status;
  }
  const char* affected = PQcmdTuples(result);
  const bool inserted = ParseInt(affected) > 0;
  PQclear(result);
  if (!inserted) {
    return Status::AlreadyExists("zone already exists: " + zone.id);
  }
  return Status::Ok();
}

StatusOr<Zone> PostgresZoneStore::Get(const std::string& id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const char* params[1] = {id.c_str()};
  PGresult* result = PQexecParams(
      connection_,
      (std::string("SELECT ") + kZoneColumns + " FROM zones WHERE id = $1")
          .c_str(),
      1, nullptr, params, nullptr, nullptr, 0);
  if (result == nullptr || PQresultStatus(result) != PGRES_TUPLES_OK) {
    const Status status = PgStatus(connection_, "select zone failed");
    if (result != nullptr)
      PQclear(result);
    return status;
  }
  if (PQntuples(result) == 0) {
    PQclear(result);
    return Status::NotFound("no such zone: " + id);
  }
  const Zone zone = RowToZone(result, 0);
  PQclear(result);
  return zone;
}

Status PostgresZoneStore::Update(const Zone& zone) {
  std::lock_guard<std::mutex> lock(mutex_);
  const std::string type_value = std::to_string(ZoneTypeToInt(zone.type));
  const std::string lat = std::to_string(zone.location.lat);
  const std::string lon = std::to_string(zone.location.lon);
  const std::string capacity = std::to_string(zone.capacity);
  const std::string slots = std::to_string(zone.charge_slots);
  const std::string active = zone.active ? "true" : "false";
  const char* params[7] = {type_value.c_str(), lat.c_str(),   lon.c_str(),
                           capacity.c_str(),   slots.c_str(), active.c_str(),
                           zone.id.c_str()};
  PGresult* result = PQexecParams(
      connection_,
      "UPDATE zones SET type=$1, lat=$2, lon=$3, capacity=$4, charge_slots=$5, "
      "active=$6, geog=ST_SetSRID(ST_MakePoint($3::double precision, "
      "$2::double precision), 4326)::geography WHERE id=$7",
      7, nullptr, params, nullptr, nullptr, 0);
  if (result == nullptr || PQresultStatus(result) != PGRES_COMMAND_OK) {
    const Status status = PgStatus(connection_, "update zone failed");
    if (result != nullptr)
      PQclear(result);
    return status;
  }
  const char* affected = PQcmdTuples(result);
  const bool updated = ParseInt(affected) > 0;
  PQclear(result);
  if (!updated)
    return Status::NotFound("no such zone: " + zone.id);
  return Status::Ok();
}

Status PostgresZoneStore::Delete(const std::string& id) {
  std::lock_guard<std::mutex> lock(mutex_);
  const char* params[1] = {id.c_str()};
  PGresult* result =
      PQexecParams(connection_, "UPDATE zones SET active=false WHERE id = $1",
                   1, nullptr, params, nullptr, nullptr, 0);
  if (result == nullptr || PQresultStatus(result) != PGRES_COMMAND_OK) {
    const Status status = PgStatus(connection_, "delete zone failed");
    if (result != nullptr)
      PQclear(result);
    return status;
  }
  const char* affected = PQcmdTuples(result);
  const bool updated = ParseInt(affected) > 0;
  PQclear(result);
  if (!updated)
    return Status::NotFound("no such zone: " + id);
  return Status::Ok();
}

StatusOr<std::vector<Zone>> PostgresZoneStore::ListByType(
    ZoneType type, const ListOptions& options) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const std::string type_value = std::to_string(ZoneTypeToInt(type));
  const std::string include_inactive =
      options.include_inactive ? "true" : "false";
  const char* params[2] = {type_value.c_str(), include_inactive.c_str()};
  PGresult* result = PQexecParams(
      connection_,
      (std::string("SELECT ") + kZoneColumns +
       " FROM zones WHERE type = $1 AND (active OR $2::boolean) ORDER BY id")
          .c_str(),
      2, nullptr, params, nullptr, nullptr, 0);
  if (result == nullptr || PQresultStatus(result) != PGRES_TUPLES_OK) {
    const Status status = PgStatus(connection_, "list zones failed");
    if (result != nullptr)
      PQclear(result);
    return status;
  }
  std::vector<Zone> zones;
  zones.reserve(static_cast<std::size_t>(PQntuples(result)));
  for (int row = 0; row < PQntuples(result); ++row) {
    zones.push_back(RowToZone(result, row));
  }
  PQclear(result);
  return zones;
}

StatusOr<std::vector<Zone>> PostgresZoneStore::ListAll(
    const ListOptions& options) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const std::string include_inactive =
      options.include_inactive ? "true" : "false";
  const char* params[1] = {include_inactive.c_str()};
  PGresult* result =
      PQexecParams(connection_,
                   (std::string("SELECT ") + kZoneColumns +
                    " FROM zones WHERE (active OR $1::boolean) ORDER BY id")
                       .c_str(),
                   1, nullptr, params, nullptr, nullptr, 0);
  if (result == nullptr || PQresultStatus(result) != PGRES_TUPLES_OK) {
    const Status status = PgStatus(connection_, "list zones failed");
    if (result != nullptr)
      PQclear(result);
    return status;
  }
  std::vector<Zone> zones;
  zones.reserve(static_cast<std::size_t>(PQntuples(result)));
  for (int row = 0; row < PQntuples(result); ++row) {
    zones.push_back(RowToZone(result, row));
  }
  PQclear(result);
  return zones;
}

StatusOr<std::vector<Zone>> PostgresZoneStore::ListWithinRadius(
    LatLon center, double radius_m, const ListOptions& options) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const std::string lat = std::to_string(center.lat);
  const std::string lon = std::to_string(center.lon);
  const std::string radius = std::to_string(radius_m);
  const std::string include_inactive =
      options.include_inactive ? "true" : "false";
  const char* params[4] = {lon.c_str(), lat.c_str(), radius.c_str(),
                           include_inactive.c_str()};
  // ST_DWithin on geography is a true geodesic distance test, so no extra
  // haversine filter is required.
  PGresult* result = PQexecParams(
      connection_,
      (std::string("SELECT ") + kZoneColumns +
       " FROM zones WHERE (active OR $4::boolean) AND ST_DWithin(geog, "
       "ST_SetSRID(ST_MakePoint($1::double precision, $2::double precision), "
       "4326)::geography, $3::double precision) ORDER BY id")
          .c_str(),
      4, nullptr, params, nullptr, nullptr, 0);
  if (result == nullptr || PQresultStatus(result) != PGRES_TUPLES_OK) {
    const Status status = PgStatus(connection_, "radius query failed");
    if (result != nullptr)
      PQclear(result);
    return status;
  }
  std::vector<Zone> zones;
  zones.reserve(static_cast<std::size_t>(PQntuples(result)));
  for (int row = 0; row < PQntuples(result); ++row) {
    zones.push_back(RowToZone(result, row));
  }
  PQclear(result);
  return zones;
}

Status PostgresZoneStore::UpsertNoFlyPolygon(const NoFlyPolygon& polygon) {
  std::lock_guard<std::mutex> lock(mutex_);
  const BoundingBox box = Bounds(polygon.polygon);
  const std::string min_lat = std::to_string(box.min_lat);
  const std::string min_lon = std::to_string(box.min_lon);
  const std::string max_lat = std::to_string(box.max_lat);
  const std::string max_lon = std::to_string(box.max_lon);
  const std::string vertices = EncodePolygon(polygon.polygon);
  const std::string wkt = EncodeWkt(polygon.polygon);
  const char* params[7] = {
      polygon.id.c_str(), min_lat.c_str(),  min_lon.c_str(), max_lat.c_str(),
      max_lon.c_str(),    vertices.c_str(), wkt.c_str()};
  PGresult* result = PQexecParams(
      connection_,
      "INSERT INTO no_fly_polygons(id, min_lat, min_lon, max_lat, max_lon, "
      "vertices, geog) VALUES($1,$2,$3,$4,$5,$6, ST_GeogFromText($7)) "
      "ON CONFLICT (id) DO UPDATE SET min_lat=EXCLUDED.min_lat, "
      "min_lon=EXCLUDED.min_lon, max_lat=EXCLUDED.max_lat, "
      "max_lon=EXCLUDED.max_lon, vertices=EXCLUDED.vertices, "
      "geog=EXCLUDED.geog",
      7, nullptr, params, nullptr, nullptr, 0);
  if (result == nullptr || PQresultStatus(result) != PGRES_COMMAND_OK) {
    const Status status = PgStatus(connection_, "upsert polygon failed");
    if (result != nullptr)
      PQclear(result);
    return status;
  }
  PQclear(result);
  return Status::Ok();
}

Status PostgresZoneStore::DeleteNoFlyPolygon(const std::string& id) {
  std::lock_guard<std::mutex> lock(mutex_);
  const char* params[1] = {id.c_str()};
  PGresult* result =
      PQexecParams(connection_, "DELETE FROM no_fly_polygons WHERE id = $1", 1,
                   nullptr, params, nullptr, nullptr, 0);
  if (result == nullptr || PQresultStatus(result) != PGRES_COMMAND_OK) {
    const Status status = PgStatus(connection_, "delete polygon failed");
    if (result != nullptr)
      PQclear(result);
    return status;
  }
  const char* affected = PQcmdTuples(result);
  const bool deleted = ParseInt(affected) > 0;
  PQclear(result);
  if (!deleted)
    return Status::NotFound("no such no-fly polygon: " + id);
  return Status::Ok();
}

StatusOr<std::vector<NoFlyPolygon>> PostgresZoneStore::ListNoFlyPolygons()
    const {
  std::lock_guard<std::mutex> lock(mutex_);
  PGresult* result = PQexec(
      connection_, "SELECT id, vertices FROM no_fly_polygons ORDER BY id");
  if (result == nullptr || PQresultStatus(result) != PGRES_TUPLES_OK) {
    const Status status = PgStatus(connection_, "list polygons failed");
    if (result != nullptr)
      PQclear(result);
    return status;
  }
  std::vector<NoFlyPolygon> polygons;
  for (int row = 0; row < PQntuples(result); ++row) {
    NoFlyPolygon polygon;
    polygon.id = PQgetvalue(result, row, 0);
    polygon.polygon = DecodePolygon(PQgetvalue(result, row, 1));
    polygons.push_back(std::move(polygon));
  }
  PQclear(result);
  return polygons;
}

}  // namespace zonegraph
