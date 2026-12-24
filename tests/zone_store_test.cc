// Copyright 2026 ZoneGraph Authors
//
// The SAME test body is instantiated against every ZoneStore backend.

#include "zonegraph/zone_store.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

#include "backends.h"

namespace zonegraph {
namespace {

class ZoneStoreTest : public ::testing::TestWithParam<Backend> {
 protected:
  void SetUp() override { store_ = GetParam().make(); }

  Status Create(const std::string& id, ZoneType type, double lat, double lon,
                bool active = true, int capacity = 3, int charge_slots = 0) {
    Zone zone;
    zone.id = id;
    zone.type = type;
    zone.location = {lat, lon};
    zone.capacity = capacity;
    zone.charge_slots = charge_slots;
    zone.active = active;
    return store_->Create(zone);
  }

  std::unique_ptr<ZoneStore> store_;
};

INSTANTIATE_TEST_SUITE_P(Backends, ZoneStoreTest,
                         ::testing::ValuesIn(Backends()), BackendName);

TEST_P(ZoneStoreTest, CrudRoundTrip) {
  ASSERT_TRUE(Create("z1", ZoneType::kDelivery, 37.0, -122.0).ok());

  auto got = store_->Get("z1");
  ASSERT_TRUE(got.ok());
  EXPECT_EQ(got->id, "z1");
  EXPECT_EQ(got->type, ZoneType::kDelivery);
  EXPECT_DOUBLE_EQ(got->location.lat, 37.0);
  EXPECT_DOUBLE_EQ(got->location.lon, -122.0);

  Zone updated = got.value();
  updated.capacity = 9;
  updated.active = false;
  ASSERT_TRUE(store_->Update(updated).ok());
  auto after = store_->Get("z1");
  ASSERT_TRUE(after.ok());
  EXPECT_EQ(after->capacity, 9);
  EXPECT_FALSE(after->active);
}

TEST_P(ZoneStoreTest, DuplicateCreateIsRejected) {
  ASSERT_TRUE(Create("dup", ZoneType::kDelivery, 1.0, 1.0).ok());
  const Status second = Create("dup", ZoneType::kCharge, 2.0, 2.0, true, 1, 2);
  EXPECT_EQ(second.code(), StatusCode::kAlreadyExists);
}

TEST_P(ZoneStoreTest, DuplicateAfterSoftDeleteStillRejected) {
  ASSERT_TRUE(Create("dup", ZoneType::kDelivery, 1.0, 1.0).ok());
  ASSERT_TRUE(store_->Delete("dup").ok());
  EXPECT_EQ(Create("dup", ZoneType::kDelivery, 1.0, 1.0).code(),
            StatusCode::kAlreadyExists);
}

TEST_P(ZoneStoreTest, GetMissingIsNotFound) {
  const auto got = store_->Get("nope");
  EXPECT_FALSE(got.ok());
  EXPECT_EQ(got.code(), StatusCode::kNotFound);
}

TEST_P(ZoneStoreTest, UpdateMissingIsNotFound) {
  Zone zone;
  zone.id = "ghost";
  zone.type = ZoneType::kDelivery;
  zone.location = {0.0, 0.0};
  EXPECT_EQ(store_->Update(zone).code(), StatusCode::kNotFound);
}

TEST_P(ZoneStoreTest, DeleteMissingIsNotFound) {
  EXPECT_EQ(store_->Delete("ghost").code(), StatusCode::kNotFound);
}

TEST_P(ZoneStoreTest, SoftDeleteHidesFromListsButGetStillWorks) {
  ASSERT_TRUE(Create("live", ZoneType::kDelivery, 10.0, 10.0).ok());
  ASSERT_TRUE(Create("dead", ZoneType::kDelivery, 11.0, 11.0).ok());
  ASSERT_TRUE(store_->Delete("dead").ok());

  auto visible = store_->ListAll();
  ASSERT_TRUE(visible.ok());
  ASSERT_EQ(visible->size(), 1u);
  EXPECT_EQ(visible->front().id, "live");

  ListOptions all;
  all.include_inactive = true;
  auto everything = store_->ListAll(all);
  ASSERT_TRUE(everything.ok());
  EXPECT_EQ(everything->size(), 2u);

  auto dead = store_->Get("dead");
  ASSERT_TRUE(dead.ok());
  EXPECT_FALSE(dead->active);
}

TEST_P(ZoneStoreTest, ListByTypeFilters) {
  ASSERT_TRUE(Create("d1", ZoneType::kDelivery, 1.0, 1.0).ok());
  ASSERT_TRUE(Create("d2", ZoneType::kDelivery, 2.0, 2.0).ok());
  ASSERT_TRUE(Create("c1", ZoneType::kCharge, 3.0, 3.0, true, 0, 4).ok());
  ASSERT_TRUE(Create("p1", ZoneType::kPickup, 4.0, 4.0).ok());

  auto deliveries = store_->ListByType(ZoneType::kDelivery);
  ASSERT_TRUE(deliveries.ok());
  EXPECT_EQ(deliveries->size(), 2u);

  auto chargers = store_->ListByType(ZoneType::kCharge);
  ASSERT_TRUE(chargers.ok());
  ASSERT_EQ(chargers->size(), 1u);
  EXPECT_EQ(chargers->front().charge_slots, 4);
}

// Hand-computed radius set. Center is San Francisco; offsets are chosen from
// 111.32 km per degree of latitude so the expected answer is exact by hand.
TEST_P(ZoneStoreTest, RadiusQueryMatchesHandComputedSet) {
  const LatLon center{37.7749, -122.4194};
  ASSERT_TRUE(
      Create("z-center", ZoneType::kDelivery, center.lat, center.lon).ok());
  // +0.005 deg lat ~= 556 m -> inside a 1000 m radius.
  ASSERT_TRUE(Create("z-near", ZoneType::kDelivery, 37.7799, -122.4194).ok());
  // +0.01 deg lon ~= 880 m at this latitude -> inside.
  ASSERT_TRUE(Create("z-east", ZoneType::kDelivery, 37.7749, -122.4094).ok());
  // +0.02 deg lat ~= 2226 m -> outside.
  ASSERT_TRUE(Create("z-far", ZoneType::kDelivery, 37.7949, -122.4194).ok());
  // +0.001 deg lat ~= 111 m but inactive -> filtered out.
  ASSERT_TRUE(Create("z-inactive", ZoneType::kDelivery, 37.7759, -122.4194,
                     /*active=*/false)
                  .ok());

  auto zones = store_->ListWithinRadius(center, 1000.0);
  ASSERT_TRUE(zones.ok());
  std::vector<std::string> ids;
  for (const Zone& z : zones.value())
    ids.push_back(z.id);
  const std::vector<std::string> expected = {"z-center", "z-east", "z-near"};
  EXPECT_EQ(ids, expected);

  ListOptions all;
  all.include_inactive = true;
  auto with_inactive = store_->ListWithinRadius(center, 1000.0, all);
  ASSERT_TRUE(with_inactive.ok());
  ids.clear();
  for (const Zone& z : with_inactive.value())
    ids.push_back(z.id);
  const std::vector<std::string> expected_all = {"z-center", "z-east",
                                                 "z-inactive", "z-near"};
  EXPECT_EQ(ids, expected_all);
}

TEST_P(ZoneStoreTest, RadiusQueryExcludesDistantZones) {
  ASSERT_TRUE(Create("near", ZoneType::kDelivery, 37.7749, -122.4194).ok());
  ASSERT_TRUE(Create("far", ZoneType::kDelivery, 40.7128, -74.0060).ok());
  auto zones = store_->ListWithinRadius({37.7749, -122.4194}, 5000.0);
  ASSERT_TRUE(zones.ok());
  ASSERT_EQ(zones->size(), 1u);
  EXPECT_EQ(zones->front().id, "near");
}

TEST_P(ZoneStoreTest, CoordinatesComeBackExactly) {
  const LatLon point{37.774929123456789, -122.41941012345678};
  ASSERT_TRUE(Create("exact", ZoneType::kDelivery, point.lat, point.lon).ok());
  auto got = store_->Get("exact");
  ASSERT_TRUE(got.ok());
  EXPECT_EQ(got->location.lat, point.lat);
  EXPECT_EQ(got->location.lon, point.lon);

  Zone moved = got.value();
  moved.location = {-point.lat, point.lon / 3};
  ASSERT_TRUE(store_->Update(moved).ok());
  got = store_->Get("exact");
  ASSERT_TRUE(got.ok());
  EXPECT_EQ(got->location.lat, moved.location.lat);
  EXPECT_EQ(got->location.lon, moved.location.lon);
}

// All stores must agree on what is inside a radius, also close to its edge,
// where an ellipsoid and a sphere give different answers.
TEST_P(ZoneStoreTest, RadiusQueryUsesTheSameDistanceAsRouting) {
  const LatLon center{52.52, 13.405};
  std::vector<std::string> expected;
  for (int i = 0; i < 400; ++i) {
    const double angle = i * 0.137;
    const double degrees = 0.0170 + 0.00001 * i;
    const LatLon point{center.lat + degrees * std::sin(angle),
                       center.lon + degrees * std::cos(angle) * 1.64};
    const std::string id = "z" + std::to_string(1000 + i);
    ASSERT_TRUE(Create(id, ZoneType::kDelivery, point.lat, point.lon).ok());
    if (HaversineMeters(center, point) <= 2100.0)
      expected.push_back(id);
  }
  ASSERT_GT(expected.size(), 50u);
  ASSERT_LT(expected.size(), 350u);
  auto zones = store_->ListWithinRadius(center, 2100.0);
  ASSERT_TRUE(zones.ok());
  std::vector<std::string> ids;
  for (const Zone& zone : zones.value())
    ids.push_back(zone.id);
  EXPECT_EQ(ids, expected);
}

TEST_P(ZoneStoreTest, NoFlyPolygonUpsertListDelete) {
  NoFlyPolygon polygon;
  polygon.id = "NF-1";
  polygon.polygon.vertices = {{0.0, 0.0}, {0.0, 1.0}, {1.0, 1.0}};
  ASSERT_TRUE(store_->UpsertNoFlyPolygon(polygon).ok());

  // Upsert with the same id replaces the geometry.
  polygon.polygon.vertices = {{2.0, 2.0}, {2.0, 3.0}, {3.0, 3.0}, {3.0, 2.0}};
  ASSERT_TRUE(store_->UpsertNoFlyPolygon(polygon).ok());

  auto listed = store_->ListNoFlyPolygons();
  ASSERT_TRUE(listed.ok());
  ASSERT_EQ(listed->size(), 1u);
  EXPECT_EQ(listed->front().id, "NF-1");
  EXPECT_EQ(listed->front().polygon.vertices.size(), 4u);
  EXPECT_DOUBLE_EQ(listed->front().polygon.vertices[0].lat, 2.0);

  ASSERT_TRUE(store_->DeleteNoFlyPolygon("NF-1").ok());
  auto empty = store_->ListNoFlyPolygons();
  ASSERT_TRUE(empty.ok());
  EXPECT_TRUE(empty->empty());

  EXPECT_EQ(store_->DeleteNoFlyPolygon("NF-1").code(), StatusCode::kNotFound);
}

}  // namespace
}  // namespace zonegraph
