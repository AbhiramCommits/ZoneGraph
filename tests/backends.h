// Copyright 2026 ZoneGraph Authors
//
// Every ZoneStore the shared tests run against. PostgreSQL joins in when
// ZONEGRAPH_TEST_POSTGRES holds a postgres:// URL (see compose.yaml).

#ifndef ZONEGRAPH_TESTS_BACKENDS_H_
#define ZONEGRAPH_TESTS_BACKENDS_H_

#include <gtest/gtest.h>

#include <cstdlib>
#include <functional>
#include <memory>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

#include "zonegraph/memory_zone_store.h"
#include "zonegraph/sqlite_zone_store.h"

#ifdef ZONEGRAPH_HAVE_POSTGRES
#include <libpq-fe.h>
#include <unistd.h>

#include "zonegraph/postgres_zone_store.h"
#endif

namespace zonegraph {

struct Backend {
  std::string name;
  std::function<std::unique_ptr<ZoneStore>()> make;
};

// Makes gtest print the backend name instead of a raw byte dump, which keeps
// ctest test names readable.
inline void PrintTo(const Backend& backend, std::ostream* os) {
  *os << backend.name;
}

inline std::string BackendName(const ::testing::TestParamInfo<Backend>& info) {
  return info.param.name;
}

inline std::unique_ptr<ZoneStore> MakeMemory() {
  return std::make_unique<MemoryZoneStore>();
}

inline std::unique_ptr<ZoneStore> MakeSqlite() {
  auto store = SqliteZoneStore::Open(":memory:");
  EXPECT_TRUE(store.ok()) << store.status().ToString();
  return std::move(store).value();
}

#ifdef ZONEGRAPH_HAVE_POSTGRES
// One schema per test process, so tests can run at the same time. Dropped at
// the start of every test and when the process ends.
class PostgresSchema {
 public:
  explicit PostgresSchema(std::string url)
      : url_(std::move(url)), name_("zg_test_" + std::to_string(getpid())) {}
  ~PostgresSchema() { Query("DROP SCHEMA IF EXISTS " + name_ + " CASCADE"); }
  PostgresSchema(const PostgresSchema&) = delete;
  PostgresSchema& operator=(const PostgresSchema&) = delete;

  std::string Reset() {
    Query("DROP SCHEMA IF EXISTS " + name_ + " CASCADE; CREATE SCHEMA " +
          name_);
    const char* separator = url_.find('?') == std::string::npos ? "?" : "&";
    return url_ + separator + "options=-csearch_path%3D" + name_ + ",public";
  }

  // Runs SQL inside the schema and returns the first column of the last result.
  std::string Query(const std::string& sql) const {
    PGconn* connection = PQconnectdb(url_.c_str());
    const std::string prefix =
        "SET client_min_messages = warning; SET search_path = " + name_ +
        ", public; ";
    PGresult* result = PQexec(connection, (prefix + sql).c_str());
    const ExecStatusType status = PQresultStatus(result);
    EXPECT_TRUE(status == PGRES_COMMAND_OK || status == PGRES_TUPLES_OK)
        << PQerrorMessage(connection);
    std::string text;
    for (int row = 0; row < PQntuples(result); ++row)
      text += std::string(PQgetvalue(result, row, 0)) + "\n";
    PQclear(result);
    PQfinish(connection);
    return text;
  }

 private:
  std::string url_;
  std::string name_;
};

inline std::unique_ptr<ZoneStore> MakePostgres() {
  static PostgresSchema schema(std::getenv("ZONEGRAPH_TEST_POSTGRES"));
  auto store = PostgresZoneStore::Open(schema.Reset());
  EXPECT_TRUE(store.ok()) << store.status().ToString();
  return std::move(store).value();
}
#endif

inline std::vector<Backend> Backends() {
  std::vector<Backend> backends = {{"memory", MakeMemory},
                                   {"sqlite", MakeSqlite}};
#ifdef ZONEGRAPH_HAVE_POSTGRES
  if (std::getenv("ZONEGRAPH_TEST_POSTGRES") != nullptr)
    backends.push_back({"postgres", MakePostgres});
#endif
  return backends;
}

}  // namespace zonegraph

#endif  // ZONEGRAPH_TESTS_BACKENDS_H_
