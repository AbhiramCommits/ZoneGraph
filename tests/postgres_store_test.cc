// Copyright 2026 ZoneGraph Authors
//
// The PostgreSQL/PostGIS store cannot be exercised without a live server, so
// this suite covers the part that can be: it must fail cleanly (with a useful
// Status, no crash, no leak) when the database is unreachable. Compiled only
// when libpq was found at configure time.

#include "zonegraph/postgres_zone_store.h"

#include <gtest/gtest.h>

#include <string>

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

}  // namespace
}  // namespace zonegraph
