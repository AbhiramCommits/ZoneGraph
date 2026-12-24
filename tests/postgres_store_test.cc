// Copyright 2026 ZoneGraph Authors
//
// What only the PostgreSQL store does: connecting, failing to connect and
// connecting again. zone_store_test.cc covers the rest on every store.

#include "zonegraph/postgres_zone_store.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "backends.h"

namespace zonegraph {
namespace {

TEST(PostgresZoneStoreTest, UnreachableServerFailsCleanly) {
  // Port 1 is reserved and never has a PostgreSQL server listening.
  auto store = PostgresZoneStore::Open(
      "host=127.0.0.1 port=1 dbname=zonegraph user=nobody connect_timeout=1");
  ASSERT_FALSE(store.ok());
  EXPECT_EQ(store.code(), StatusCode::kInternal);
  EXPECT_FALSE(store.message().empty());
}

TEST(PostgresZoneStoreTest, InvalidHostFailsCleanly) {
  auto store = PostgresZoneStore::Open(
      "host=does-not-exist.invalid port=5432 dbname=zonegraph "
      "connect_timeout=1");
  ASSERT_FALSE(store.ok());
  EXPECT_EQ(store.code(), StatusCode::kInternal);
}

class LivePostgresTest : public ::testing::Test {
 protected:
  void SetUp() override {
    const char* url = std::getenv("ZONEGRAPH_TEST_POSTGRES");
    if (url == nullptr)
      GTEST_SKIP() << "ZONEGRAPH_TEST_POSTGRES is not set";
    schema_ = std::make_unique<PostgresSchema>(url);
    url_ = schema_->Reset();
  }

  std::unique_ptr<PostgresSchema> schema_;
  std::string url_;
};

Zone SomeZone(const std::string& id) {
  Zone zone;
  zone.id = id;
  zone.location = {37.0, -122.0};
  zone.capacity = 1;
  return zone;
}

TEST_F(LivePostgresTest, SurvivesALostConnection) {
  auto store = PostgresZoneStore::Open(url_ + "&application_name=zg_victim");
  ASSERT_TRUE(store.ok()) << store.status().ToString();
  ASSERT_TRUE(store.value()->Create(SomeZone("a")).ok());
  const std::string kill =
      "SELECT pg_terminate_backend(pid, 5000) FROM pg_stat_activity "
      "WHERE application_name = 'zg_victim'";

  // A read notices, reconnects and answers.
  schema_->Query(kill);
  auto got = store.value()->Get("a");
  EXPECT_TRUE(got.ok()) << got.status().ToString();

  // A write that notices fails, because it is not known whether it was
  // applied. The next one works.
  schema_->Query(kill);
  EXPECT_EQ(store.value()->Create(SomeZone("b")).code(), StatusCode::kInternal);
  EXPECT_TRUE(store.value()->Create(SomeZone("b")).ok());
}

TEST_F(LivePostgresTest, SeveralServersCanStartAtOnce) {
  std::vector<std::thread> servers;
  for (int i = 0; i < 8; ++i) {
    servers.emplace_back([this] {
      auto store = PostgresZoneStore::Open(url_);
      EXPECT_TRUE(store.ok()) << store.status().ToString();
    });
  }
  for (std::thread& server : servers)
    server.join();
}

TEST_F(LivePostgresTest, RadiusQueryCanUseTheIndex) {
  auto store = PostgresZoneStore::Open(url_);
  ASSERT_TRUE(store.ok()) << store.status().ToString();
  ASSERT_TRUE(store.value()->Create(SomeZone("a")).ok());
  const std::string plan = schema_->Query(
      "SET enable_seqscan = off; EXPLAIN SELECT id FROM zones WHERE "
      "ST_DWithin(geog, ST_SetSRID(ST_MakePoint(-122, 37), 4326)::geography, "
      "1000)");
  EXPECT_NE(plan.find("idx_zones_geog"), std::string::npos) << plan;
}

}  // namespace
}  // namespace zonegraph
