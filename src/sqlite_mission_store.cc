// Copyright 2026 ZoneGraph Authors

#include "zonegraph/sqlite_mission_store.h"

#include <sqlite3.h>

#include <cstdlib>
#include <set>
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
  Stmt& BindInt64(int index, std::int64_t value) {
    sqlite3_bind_int64(stmt_, index, value);
    return *this;
  }
  Stmt& BindDouble(int index, double value) {
    sqlite3_bind_double(stmt_, index, value);
    return *this;
  }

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
  std::int64_t Int64(int index) const {
    return static_cast<std::int64_t>(sqlite3_column_int64(stmt_, index));
  }
  double Double(int index) const { return sqlite3_column_double(stmt_, index); }

 private:
  sqlite3* db_;
  sqlite3_stmt* stmt_ = nullptr;
};

std::string EncodeIds(const std::vector<std::string>& ids) {
  std::string out;
  for (std::size_t i = 0; i < ids.size(); ++i) {
    if (i != 0)
      out.push_back('|');
    out += ids[i];
  }
  return out;
}

std::vector<std::string> DecodeIds(const std::string& encoded) {
  std::vector<std::string> ids;
  if (encoded.empty())
    return ids;
  std::string current;
  std::istringstream is(encoded);
  while (std::getline(is, current, '|'))
    ids.push_back(current);
  return ids;
}

}  // namespace

StatusOr<std::unique_ptr<SqliteMissionStore>> SqliteMissionStore::Open(
    const std::string& path) {
  sqlite3* db = nullptr;
  const int rc = sqlite3_open_v2(
      path.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
  if (rc != SQLITE_OK) {
    const std::string message = db != nullptr ? sqlite3_errmsg(db) : "unknown";
    if (db != nullptr)
      sqlite3_close(db);
    return Status::Internal("failed to open mission database '" + path +
                            "': " + message);
  }
  sqlite3_busy_timeout(db, 5000);
  // One flush to disk per commit instead of several. Still safe on power loss.
  Exec(db, "PRAGMA journal_mode=WAL");
  std::unique_ptr<SqliteMissionStore> store(new SqliteMissionStore(db));
  const Status migrated = store->Migrate();
  if (!migrated.ok())
    return migrated;
  return store;
}

SqliteMissionStore::~SqliteMissionStore() {
  if (db_ != nullptr)
    sqlite3_close(db_);
}

Status SqliteMissionStore::Migrate() {
  static const char* kDdl =
      "CREATE TABLE IF NOT EXISTS missions("
      "  id TEXT PRIMARY KEY,"
      "  idempotency_key TEXT NOT NULL,"
      "  state INTEGER NOT NULL,"
      "  vehicle_id TEXT NOT NULL DEFAULT '',"
      "  charge_zone_id TEXT NOT NULL DEFAULT '',"
      "  from_zone_id TEXT NOT NULL DEFAULT '',"
      "  to_zone_id TEXT NOT NULL DEFAULT '',"
      "  vehicle_range_m REAL NOT NULL DEFAULT 0,"
      "  path_zone_ids TEXT NOT NULL DEFAULT '',"
      "  path_distance_m REAL NOT NULL DEFAULT 0,"
      "  path_charge_stops INTEGER NOT NULL DEFAULT 0,"
      "  deadline_ms INTEGER NOT NULL DEFAULT 0,"
      "  updated_at_ms INTEGER NOT NULL DEFAULT 0,"
      "  vehicle_held INTEGER NOT NULL DEFAULT 0,"
      "  charge_slot_held INTEGER NOT NULL DEFAULT 0);"
      "CREATE TABLE IF NOT EXISTS mission_idempotency("
      "  key TEXT PRIMARY KEY,"
      "  mission_id TEXT NOT NULL,"
      "  payload_hash INTEGER NOT NULL);"
      "CREATE TABLE IF NOT EXISTS mission_vehicles("
      "  id TEXT PRIMARY KEY,"
      "  available INTEGER NOT NULL);"
      "CREATE TABLE IF NOT EXISTS mission_charge_slots("
      "  zone_id TEXT PRIMARY KEY,"
      "  total INTEGER NOT NULL,"
      "  free INTEGER NOT NULL);";
  if (Exec(db_, kDdl) != SQLITE_OK) {
    return SqliteStatus(db_, "mission schema migration failed");
  }
  // Databases from before this column existed get it here.
  Stmt column(db_,
              "SELECT 1 FROM pragma_table_info('missions') "
              "WHERE name = 'path_charge_zone_ids'");
  if (!column.Row() &&
      Exec(db_,
           "ALTER TABLE missions ADD COLUMN path_charge_zone_ids TEXT NOT "
           "NULL DEFAULT ''") != SQLITE_OK) {
    return SqliteStatus(db_, "mission schema migration failed");
  }
  return Status::Ok();
}

Status SqliteMissionStore::BeginTransaction() {
  if (Exec(db_, "BEGIN IMMEDIATE") != SQLITE_OK) {
    return SqliteStatus(db_, "begin failed");
  }
  return Status::Ok();
}

Status SqliteMissionStore::CommitTransaction() {
  if (Exec(db_, "COMMIT") != SQLITE_OK) {
    return SqliteStatus(db_, "commit failed");
  }
  return Status::Ok();
}

Status SqliteMissionStore::RollbackTransaction() {
  if (Exec(db_, "ROLLBACK") != SQLITE_OK) {
    return SqliteStatus(db_, "rollback failed");
  }
  return Status::Ok();
}

Status SqliteMissionStore::PutMission(const MissionRecord& record) {
  Stmt stmt(
      db_,
      "INSERT INTO missions(id, idempotency_key, state, vehicle_id, "
      "charge_zone_id, from_zone_id, to_zone_id, vehicle_range_m, "
      "path_zone_ids, path_distance_m, path_charge_stops, deadline_ms, "
      "updated_at_ms, vehicle_held, charge_slot_held, path_charge_zone_ids) "
      "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?) "
      "ON CONFLICT(id) DO UPDATE SET idempotency_key=excluded.idempotency_key,"
      " state=excluded.state, vehicle_id=excluded.vehicle_id,"
      " charge_zone_id=excluded.charge_zone_id, "
      "from_zone_id=excluded.from_zone_id,"
      " to_zone_id=excluded.to_zone_id, "
      "vehicle_range_m=excluded.vehicle_range_m,"
      " path_zone_ids=excluded.path_zone_ids, "
      "path_distance_m=excluded.path_distance_m,"
      " path_charge_stops=excluded.path_charge_stops, "
      "deadline_ms=excluded.deadline_ms,"
      " updated_at_ms=excluded.updated_at_ms, "
      "vehicle_held=excluded.vehicle_held,"
      " charge_slot_held=excluded.charge_slot_held,"
      " path_charge_zone_ids=excluded.path_charge_zone_ids");
  if (!stmt.valid())
    return SqliteStatus(db_, "put mission prepare failed");
  stmt.BindText(1, record.id)
      .BindText(2, record.idempotency_key)
      .BindInt(3, record.state)
      .BindText(4, record.vehicle_id)
      .BindText(5, record.charge_zone_id)
      .BindText(6, record.from_zone_id)
      .BindText(7, record.to_zone_id)
      .BindDouble(8, record.vehicle_range_m)
      .BindText(9, EncodeIds(record.path_zone_ids))
      .BindDouble(10, record.path_distance_m)
      .BindInt(11, record.path_charge_stops)
      .BindInt64(12, record.deadline_ms)
      .BindInt64(13, record.updated_at_ms)
      .BindInt(14, record.vehicle_held ? 1 : 0)
      .BindInt(15, record.charge_slot_held ? 1 : 0)
      .BindText(16, EncodeIds(record.path_charge_zone_ids));
  return stmt.Done();
}

namespace {

MissionRecord ReadMission(Stmt& stmt) {
  MissionRecord record;
  record.id = stmt.Text(0);
  record.idempotency_key = stmt.Text(1);
  record.state = stmt.Int(2);
  record.vehicle_id = stmt.Text(3);
  record.charge_zone_id = stmt.Text(4);
  record.from_zone_id = stmt.Text(5);
  record.to_zone_id = stmt.Text(6);
  record.vehicle_range_m = stmt.Double(7);
  record.path_zone_ids = DecodeIds(stmt.Text(8));
  record.path_distance_m = stmt.Double(9);
  record.path_charge_stops = stmt.Int(10);
  record.deadline_ms = stmt.Int64(11);
  record.updated_at_ms = stmt.Int64(12);
  record.vehicle_held = stmt.Int(13) != 0;
  record.charge_slot_held = stmt.Int(14) != 0;
  record.path_charge_zone_ids = DecodeIds(stmt.Text(15));
  return record;
}

const char* kMissionColumns =
    "id, idempotency_key, state, vehicle_id, charge_zone_id, from_zone_id, "
    "to_zone_id, vehicle_range_m, path_zone_ids, path_distance_m, "
    "path_charge_stops, deadline_ms, updated_at_ms, vehicle_held, "
    "charge_slot_held, path_charge_zone_ids";

}  // namespace

StatusOr<MissionRecord> SqliteMissionStore::GetMission(
    const std::string& id) const {
  Stmt stmt(db_, std::string("SELECT ") + kMissionColumns +
                     " FROM missions WHERE id = ?");
  if (!stmt.valid())
    return SqliteStatus(db_, "get mission prepare failed");
  stmt.BindText(1, id);
  if (!stmt.Row())
    return Status::NotFound("no such mission: " + id);
  return ReadMission(stmt);
}

StatusOr<std::vector<MissionRecord>> SqliteMissionStore::ListMissions() const {
  Stmt stmt(db_, std::string("SELECT ") + kMissionColumns +
                     " FROM missions ORDER BY id");
  if (!stmt.valid())
    return SqliteStatus(db_, "list missions prepare failed");
  std::vector<MissionRecord> out;
  while (stmt.Row())
    out.push_back(ReadMission(stmt));
  return out;
}

Status SqliteMissionStore::PutIdempotency(const IdempotencyEntry& entry) {
  Stmt stmt(
      db_,
      "INSERT INTO mission_idempotency(key, mission_id, payload_hash) "
      "VALUES(?,?,?) ON CONFLICT(key) DO UPDATE SET "
      "mission_id=excluded.mission_id, payload_hash=excluded.payload_hash");
  if (!stmt.valid())
    return SqliteStatus(db_, "put idempotency prepare failed");
  stmt.BindText(1, entry.key)
      .BindText(2, entry.mission_id)
      .BindInt64(3, static_cast<std::int64_t>(entry.payload_hash));
  return stmt.Done();
}

StatusOr<std::vector<IdempotencyEntry>> SqliteMissionStore::ListIdempotency()
    const {
  Stmt stmt(db_,
            "SELECT key, mission_id, payload_hash FROM mission_idempotency "
            "ORDER BY key");
  if (!stmt.valid()) {
    return SqliteStatus(db_, "list idempotency prepare failed");
  }
  std::vector<IdempotencyEntry> out;
  while (stmt.Row()) {
    IdempotencyEntry entry;
    entry.key = stmt.Text(0);
    entry.mission_id = stmt.Text(1);
    entry.payload_hash = static_cast<std::uint64_t>(stmt.Int64(2));
    out.push_back(std::move(entry));
  }
  return out;
}

Status SqliteMissionStore::PutVehicle(const VehicleRecord& record) {
  Stmt stmt(db_,
            "INSERT INTO mission_vehicles(id, available) VALUES(?,?) "
            "ON CONFLICT(id) DO UPDATE SET available=excluded.available");
  if (!stmt.valid())
    return SqliteStatus(db_, "put vehicle prepare failed");
  stmt.BindText(1, record.id).BindInt(2, record.available ? 1 : 0);
  return stmt.Done();
}

StatusOr<std::vector<VehicleRecord>> SqliteMissionStore::ListVehicles() const {
  Stmt stmt(db_, "SELECT id, available FROM mission_vehicles ORDER BY id");
  if (!stmt.valid())
    return SqliteStatus(db_, "list vehicles prepare failed");
  std::vector<VehicleRecord> out;
  while (stmt.Row()) {
    VehicleRecord record;
    record.id = stmt.Text(0);
    record.available = stmt.Int(1) != 0;
    out.push_back(std::move(record));
  }
  return out;
}

Status SqliteMissionStore::PutChargeSlots(const ChargeSlotRecord& record) {
  Stmt stmt(db_,
            "INSERT INTO mission_charge_slots(zone_id, total, free) "
            "VALUES(?,?,?) ON CONFLICT(zone_id) DO UPDATE SET "
            "total=excluded.total, free=excluded.free");
  if (!stmt.valid())
    return SqliteStatus(db_, "put slots prepare failed");
  stmt.BindText(1, record.zone_id)
      .BindInt(2, record.total)
      .BindInt(3, record.free);
  return stmt.Done();
}

StatusOr<std::vector<ChargeSlotRecord>> SqliteMissionStore::ListChargeSlots()
    const {
  Stmt stmt(
      db_,
      "SELECT zone_id, total, free FROM mission_charge_slots ORDER BY zone_id");
  if (!stmt.valid())
    return SqliteStatus(db_, "list slots prepare failed");
  std::vector<ChargeSlotRecord> out;
  while (stmt.Row()) {
    ChargeSlotRecord record;
    record.zone_id = stmt.Text(0);
    record.total = stmt.Int(1);
    record.free = stmt.Int(2);
    out.push_back(std::move(record));
  }
  return out;
}

}  // namespace zonegraph
