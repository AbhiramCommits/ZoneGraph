// Copyright 2026 ZoneGraph Authors

#include "zonegraph/sqlite_zone_store.h"

#include <sqlite3.h>

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <iomanip>
#include <sstream>
#include <utility>

namespace zonegraph {
namespace {

Status SqliteStatus(sqlite3* db, const std::string& context) {
  return Status::Internal(context + ": " + sqlite3_errmsg(db));
}

int Exec(sqlite3* db, const char* sql) {
  return sqlite3_exec(db, sql, nullptr, nullptr, nullptr);
}

// Thin RAII wrapper over sqlite3_stmt.
class Stmt {
 public:
  Stmt(sqlite3* db, const std::string& sql) : db_(db) {
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt_, nullptr) != SQLITE_OK) {
      stmt_ = nullptr;
    }
  }
  ~Stmt() {
    if (stmt_ != nullptr)
      sqlite3_finalize(stmt_);
  }
  Stmt(const Stmt&) = delete;
  Stmt& operator=(const Stmt&) = delete;

  bool valid() const { return stmt_ != nullptr; }

  Stmt& BindText(int index, const std::string& value) {
    sqlite3_bind_text(stmt_, index, value.c_str(),
                      static_cast<int>(value.size()), SQLITE_TRANSIENT);
    return *this;
  }
  Stmt& BindInt(int index, int value) {
    sqlite3_bind_int(stmt_, index, value);
    return *this;
  }
  Stmt& BindDouble(int index, double value) {
    sqlite3_bind_double(stmt_, index, value);
    return *this;
  }

  // Returns true when a row is available.
  bool Row() { return sqlite3_step(stmt_) == SQLITE_ROW; }
  Status Done() {
    const int rc = sqlite3_step(stmt_);
    if (rc == SQLITE_DONE)
      return Status::Ok();
    return SqliteStatus(db_, "statement failed");
  }

  std::string Text(int index) const {
    const unsigned char* text = sqlite3_column_text(stmt_, index);
    return text != nullptr ? reinterpret_cast<const char*>(text)
                           : std::string();
  }
  int Int(int index) const { return sqlite3_column_int(stmt_, index); }
  double Double(int index) const { return sqlite3_column_double(stmt_, index); }

 private:
  sqlite3* db_;
  sqlite3_stmt* stmt_ = nullptr;
};

// BEGIN IMMEDIATE / COMMIT / ROLLBACK on scope exit.
class Transaction {
 public:
  explicit Transaction(sqlite3* db) : db_(db) { Exec(db_, "BEGIN IMMEDIATE"); }
  ~Transaction() {
    if (!committed_)
      Exec(db_, "ROLLBACK");
  }
  Transaction(const Transaction&) = delete;
  Transaction& operator=(const Transaction&) = delete;

  Status Commit() {
    if (Exec(db_, "COMMIT") != SQLITE_OK)
      return SqliteStatus(db_, "commit failed");
    committed_ = true;
    return Status::Ok();
  }

 private:
  sqlite3* db_;
  bool committed_ = false;
};

const char* kZoneSelect =
    "SELECT id, type, lat, lon, capacity, charge_slots, "
    "active FROM zones";

Zone RowToZone(Stmt& stmt) {
  Zone zone;
  zone.id = stmt.Text(0);
  zone.type = ZoneTypeFromInt(stmt.Int(1)).value_or(ZoneType::kDelivery);
  zone.location.lat = stmt.Double(2);
  zone.location.lon = stmt.Double(3);
  zone.capacity = stmt.Int(4);
  zone.charge_slots = stmt.Int(5);
  zone.active = stmt.Int(6) != 0;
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

}  // namespace

StatusOr<std::unique_ptr<SqliteZoneStore>> SqliteZoneStore::Open(
    const std::string& path) {
  sqlite3* db = nullptr;
  const int rc = sqlite3_open_v2(
      path.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
  if (rc != SQLITE_OK) {
    const std::string message =
        db != nullptr ? sqlite3_errmsg(db) : "unknown error";
    if (db != nullptr)
      sqlite3_close(db);
    return Status::Internal("failed to open sqlite database '" + path +
                            "': " + message);
  }
  sqlite3_busy_timeout(db, 5000);
  // One flush to disk per commit instead of several. Still safe on power loss.
  Exec(db, "PRAGMA journal_mode=WAL");
  Exec(db, "PRAGMA foreign_keys=ON");
  std::unique_ptr<SqliteZoneStore> store(new SqliteZoneStore(db, 0));
  const Status migrated = store->Migrate();
  if (!migrated.ok()) {
    return migrated;
  }
  return store;
}

SqliteZoneStore::~SqliteZoneStore() {
  if (db_ != nullptr)
    sqlite3_close(db_);
}

Status SqliteZoneStore::Migrate() {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char* kDdl =
      "CREATE TABLE IF NOT EXISTS meta("
      "  key TEXT PRIMARY KEY, value TEXT NOT NULL);"
      "CREATE TABLE IF NOT EXISTS zones("
      "  id TEXT PRIMARY KEY,"
      "  type INTEGER NOT NULL,"
      "  lat REAL NOT NULL,"
      "  lon REAL NOT NULL,"
      "  capacity INTEGER NOT NULL DEFAULT 0,"
      "  charge_slots INTEGER NOT NULL DEFAULT 0,"
      "  active INTEGER NOT NULL DEFAULT 1);"
      "CREATE INDEX IF NOT EXISTS idx_zones_lat_lon ON zones(lat, lon);"
      "CREATE INDEX IF NOT EXISTS idx_zones_type ON zones(type);"
      "CREATE TABLE IF NOT EXISTS no_fly_polygons("
      "  id TEXT PRIMARY KEY,"
      "  min_lat REAL NOT NULL,"
      "  min_lon REAL NOT NULL,"
      "  max_lat REAL NOT NULL,"
      "  max_lon REAL NOT NULL,"
      "  vertices TEXT NOT NULL);";
  if (Exec(db_, kDdl) != SQLITE_OK) {
    return SqliteStatus(db_, "schema migration failed");
  }

  int version = 0;
  {
    Stmt stmt(db_, "SELECT value FROM meta WHERE key = 'schema_version'");
    if (!stmt.valid())
      return SqliteStatus(db_, "cannot read schema_version");
    if (stmt.Row()) {
      const std::string text = stmt.Text(0);
      int parsed = 0;
      const auto result =
          std::from_chars(text.data(), text.data() + text.size(), parsed);
      if (result.ec == std::errc())
        version = parsed;
    }
  }
  if (version == 0) {
    Stmt insert(
        db_,
        "INSERT OR REPLACE INTO meta(key, value) VALUES('schema_version', ?)");
    if (!insert.valid())
      return SqliteStatus(db_, "cannot write schema_version");
    insert.BindText(1, std::to_string(kSchemaVersion));
    Status status = insert.Done();
    if (!status.ok())
      return status;
    version = kSchemaVersion;
  } else if (version > kSchemaVersion) {
    return Status::FailedPrecondition("database schema version " +
                                      std::to_string(version) +
                                      " is newer than this binary supports (" +
                                      std::to_string(kSchemaVersion) + ")");
  }
  schema_version_ = version;
  return Status::Ok();
}

Status SqliteZoneStore::Create(const Zone& zone) {
  std::lock_guard<std::mutex> lock(mutex_);
  Transaction txn(db_);
  {
    Stmt check(db_, "SELECT 1 FROM zones WHERE id = ?");
    if (!check.valid())
      return SqliteStatus(db_, "create prepare failed");
    check.BindText(1, zone.id);
    if (check.Row()) {
      return Status::AlreadyExists("zone already exists: " + zone.id);
    }
  }
  Stmt insert(db_,
              "INSERT INTO zones(id, type, lat, lon, capacity, charge_slots, "
              "active) VALUES(?, ?, ?, ?, ?, ?, ?)");
  if (!insert.valid())
    return SqliteStatus(db_, "create prepare failed");
  insert.BindText(1, zone.id)
      .BindInt(2, ZoneTypeToInt(zone.type))
      .BindDouble(3, zone.location.lat)
      .BindDouble(4, zone.location.lon)
      .BindInt(5, zone.capacity)
      .BindInt(6, zone.charge_slots)
      .BindInt(7, zone.active ? 1 : 0);
  Status status = insert.Done();
  if (!status.ok())
    return status;
  return txn.Commit();
}

StatusOr<Zone> SqliteZoneStore::Get(const std::string& id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  Stmt stmt(db_, std::string(kZoneSelect) + " WHERE id = ?");
  if (!stmt.valid())
    return SqliteStatus(db_, "get prepare failed");
  stmt.BindText(1, id);
  if (!stmt.Row())
    return Status::NotFound("no such zone: " + id);
  return RowToZone(stmt);
}

Status SqliteZoneStore::Update(const Zone& zone) {
  std::lock_guard<std::mutex> lock(mutex_);
  Transaction txn(db_);
  {
    Stmt check(db_, "SELECT 1 FROM zones WHERE id = ?");
    if (!check.valid())
      return SqliteStatus(db_, "update prepare failed");
    check.BindText(1, zone.id);
    if (!check.Row())
      return Status::NotFound("no such zone: " + zone.id);
  }
  Stmt update(db_,
              "UPDATE zones SET type = ?, lat = ?, lon = ?, capacity = ?, "
              "charge_slots = ?, active = ? WHERE id = ?");
  if (!update.valid())
    return SqliteStatus(db_, "update prepare failed");
  update.BindInt(1, ZoneTypeToInt(zone.type))
      .BindDouble(2, zone.location.lat)
      .BindDouble(3, zone.location.lon)
      .BindInt(4, zone.capacity)
      .BindInt(5, zone.charge_slots)
      .BindInt(6, zone.active ? 1 : 0)
      .BindText(7, zone.id);
  Status status = update.Done();
  if (!status.ok())
    return status;
  return txn.Commit();
}

Status SqliteZoneStore::Delete(const std::string& id) {
  std::lock_guard<std::mutex> lock(mutex_);
  Transaction txn(db_);
  Stmt update(db_, "UPDATE zones SET active = 0 WHERE id = ?");
  if (!update.valid())
    return SqliteStatus(db_, "delete prepare failed");
  update.BindText(1, id);
  Status status = update.Done();
  if (!status.ok())
    return status;
  if (sqlite3_changes(db_) == 0) {
    return Status::NotFound("no such zone: " + id);
  }
  return txn.Commit();
}

StatusOr<std::vector<Zone>> SqliteZoneStore::ListByType(
    ZoneType type, const ListOptions& options) const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::string sql = std::string(kZoneSelect) + " WHERE type = ?";
  if (!options.include_inactive)
    sql += " AND active = 1";
  sql += " ORDER BY id";
  Stmt stmt(db_, sql);
  if (!stmt.valid())
    return SqliteStatus(db_, "list prepare failed");
  stmt.BindInt(1, ZoneTypeToInt(type));
  std::vector<Zone> out;
  while (stmt.Row())
    out.push_back(RowToZone(stmt));
  return out;
}

StatusOr<std::vector<Zone>> SqliteZoneStore::ListAll(
    const ListOptions& options) const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::string sql = kZoneSelect;
  if (!options.include_inactive)
    sql += " WHERE active = 1";
  sql += " ORDER BY id";
  Stmt stmt(db_, sql);
  if (!stmt.valid())
    return SqliteStatus(db_, "list prepare failed");
  std::vector<Zone> out;
  while (stmt.Row())
    out.push_back(RowToZone(stmt));
  return out;
}

StatusOr<std::vector<Zone>> SqliteZoneStore::ListWithinRadius(
    LatLon center, double radius_m, const ListOptions& options) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const BoundingBox box = BoundingBoxAround(center, radius_m);
  std::string sql = std::string(kZoneSelect) +
                    " WHERE lat BETWEEN ? AND ? AND lon BETWEEN ? AND ?";
  if (!options.include_inactive)
    sql += " AND active = 1";
  sql += " ORDER BY id";
  Stmt stmt(db_, sql);
  if (!stmt.valid())
    return SqliteStatus(db_, "radius prepare failed");
  stmt.BindDouble(1, box.min_lat)
      .BindDouble(2, box.max_lat)
      .BindDouble(3, box.min_lon)
      .BindDouble(4, box.max_lon);
  std::vector<Zone> out;
  while (stmt.Row()) {
    Zone zone = RowToZone(stmt);
    // Exact haversine filter after the bounding-box prefilter.
    if (HaversineMeters(center, zone.location) <= radius_m) {
      out.push_back(std::move(zone));
    }
  }
  return out;
}

Status SqliteZoneStore::UpsertNoFlyPolygon(const NoFlyPolygon& polygon) {
  std::lock_guard<std::mutex> lock(mutex_);
  Transaction txn(db_);
  const BoundingBox box = Bounds(polygon.polygon);
  Stmt stmt(db_,
            "INSERT INTO no_fly_polygons(id, min_lat, min_lon, max_lat, "
            "max_lon, vertices) VALUES(?, ?, ?, ?, ?, ?) "
            "ON CONFLICT(id) DO UPDATE SET min_lat = excluded.min_lat, "
            "min_lon = excluded.min_lon, max_lat = excluded.max_lat, "
            "max_lon = excluded.max_lon, vertices = excluded.vertices");
  if (!stmt.valid())
    return SqliteStatus(db_, "upsert polygon prepare failed");
  stmt.BindText(1, polygon.id)
      .BindDouble(2, box.min_lat)
      .BindDouble(3, box.min_lon)
      .BindDouble(4, box.max_lat)
      .BindDouble(5, box.max_lon)
      .BindText(6, EncodePolygon(polygon.polygon));
  Status status = stmt.Done();
  if (!status.ok())
    return status;
  return txn.Commit();
}

Status SqliteZoneStore::DeleteNoFlyPolygon(const std::string& id) {
  std::lock_guard<std::mutex> lock(mutex_);
  Transaction txn(db_);
  Stmt stmt(db_, "DELETE FROM no_fly_polygons WHERE id = ?");
  if (!stmt.valid())
    return SqliteStatus(db_, "delete polygon prepare failed");
  stmt.BindText(1, id);
  Status status = stmt.Done();
  if (!status.ok())
    return status;
  if (sqlite3_changes(db_) == 0) {
    return Status::NotFound("no such no-fly polygon: " + id);
  }
  return txn.Commit();
}

StatusOr<std::vector<NoFlyPolygon>> SqliteZoneStore::ListNoFlyPolygons() const {
  std::lock_guard<std::mutex> lock(mutex_);
  Stmt stmt(db_, "SELECT id, vertices FROM no_fly_polygons ORDER BY id");
  if (!stmt.valid())
    return SqliteStatus(db_, "list polygons prepare failed");
  std::vector<NoFlyPolygon> out;
  while (stmt.Row()) {
    NoFlyPolygon polygon;
    polygon.id = stmt.Text(0);
    polygon.polygon = DecodePolygon(stmt.Text(1));
    out.push_back(std::move(polygon));
  }
  return out;
}

}  // namespace zonegraph
