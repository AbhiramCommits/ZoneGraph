// Copyright 2026 ZoneGraph Authors
//
// The SAME service-level test body runs against both ZoneStore backends.

#include "zonegraph/zone_service.h"

#include <gtest/gtest.h>

#include <functional>
#include <memory>
#include <ostream>
#include <string>
#include <vector>

#include "zonegraph/memory_zone_store.h"
#include "zonegraph/sqlite_zone_store.h"

namespace zonegraph {
namespace {

struct Backend {
  std::string name;
  std::function<std::unique_ptr<ZoneStore>()> make;
};

// Makes gtest print the backend name instead of a raw byte dump, which keeps
// ctest test names readable.
void PrintTo(const Backend& backend, std::ostream* os) {
  *os << backend.name;
}

std::string BackendName(const ::testing::TestParamInfo<Backend>& info) {
  return info.param.name;
}

std::unique_ptr<ZoneStore> MakeMemory() {
  return std::make_unique<MemoryZoneStore>();
}

std::unique_ptr<ZoneStore> MakeSqlite() {
  auto store = SqliteZoneStore::Open(":memory:");
  EXPECT_TRUE(store.ok()) << store.status().ToString();
  return std::unique_ptr<ZoneStore>(std::move(store).value().release());
}

class ZoneServiceTest : public ::testing::TestWithParam<Backend> {
 protected:
  void SetUp() override {
    store_ = GetParam().make();
    service_ = std::make_unique<ZoneService>(store_.get());
  }

  Zone MakeZone(const std::string& id, ZoneType type, double lat, double lon) {
    Zone zone;
    zone.id = id;
    zone.type = type;
    zone.location = {lat, lon};
    zone.capacity = 3;
    zone.charge_slots = type == ZoneType::kCharge ? 2 : 0;
    return zone;
  }

  std::unique_ptr<ZoneStore> store_;
  std::unique_ptr<ZoneService> service_;
};

INSTANTIATE_TEST_SUITE_P(Backends, ZoneServiceTest,
                         ::testing::Values(Backend{"memory", MakeMemory},
                                           Backend{"sqlite", MakeSqlite}),
                         BackendName);

TEST_P(ZoneServiceTest, CreateZoneValidatesAndStores) {
  const Zone zone = MakeZone("z1", ZoneType::kDelivery, 37.0, -122.0);
  auto created = service_->CreateZone(zone);
  ASSERT_TRUE(created.ok()) << created.status().ToString();
  EXPECT_EQ(created->id, "z1");

  auto got = service_->GetZone("z1");
  ASSERT_TRUE(got.ok());
  EXPECT_EQ(*got, zone);
}

TEST_P(ZoneServiceTest, BadCoordinatesReturnInvalidArgument) {
  Zone zone = MakeZone("z1", ZoneType::kDelivery, 91.0, -122.0);
  auto created = service_->CreateZone(zone);
  ASSERT_FALSE(created.ok());
  EXPECT_EQ(created.code(), StatusCode::kInvalidArgument);
  EXPECT_NE(created.message().find("lat"), std::string::npos);
}

TEST_P(ZoneServiceTest, DuplicateIdReturnsAlreadyExists) {
  const Zone zone = MakeZone("z1", ZoneType::kDelivery, 37.0, -122.0);
  ASSERT_TRUE(service_->CreateZone(zone).ok());
  auto dup = service_->CreateZone(zone);
  ASSERT_FALSE(dup.ok());
  EXPECT_EQ(dup.code(), StatusCode::kAlreadyExists);
}

TEST_P(ZoneServiceTest, GetMissingReturnsNotFound) {
  auto got = service_->GetZone("ghost");
  ASSERT_FALSE(got.ok());
  EXPECT_EQ(got.code(), StatusCode::kNotFound);
}

TEST_P(ZoneServiceTest, GetEmptyIdReturnsInvalidArgument) {
  auto got = service_->GetZone("");
  ASSERT_FALSE(got.ok());
  EXPECT_EQ(got.code(), StatusCode::kInvalidArgument);
}

TEST_P(ZoneServiceTest, UpdateMissingReturnsNotFound) {
  const Zone zone = MakeZone("ghost", ZoneType::kDelivery, 1.0, 1.0);
  EXPECT_EQ(service_->UpdateZone(zone).code(), StatusCode::kNotFound);
}

TEST_P(ZoneServiceTest, UpdateInvalidReturnsInvalidArgument) {
  Zone zone = MakeZone("z1", ZoneType::kDelivery, 200.0, 1.0);
  EXPECT_EQ(service_->UpdateZone(zone).code(), StatusCode::kInvalidArgument);
}

TEST_P(ZoneServiceTest, DeleteMissingReturnsNotFound) {
  EXPECT_EQ(service_->DeleteZone("ghost").code(), StatusCode::kNotFound);
}

TEST_P(ZoneServiceTest, DeleteSoftDeletes) {
  ASSERT_TRUE(service_->CreateZone(
                  MakeZone("z1", ZoneType::kDelivery, 1.0, 1.0))
                  .ok());
  ASSERT_TRUE(service_->DeleteZone("z1").ok());
  auto got = service_->GetZone("z1");
  ASSERT_TRUE(got.ok());
  EXPECT_FALSE(got->active);

  auto listed = service_->ListZones(std::nullopt);
  ASSERT_TRUE(listed.ok());
  EXPECT_TRUE(listed->empty());
}

TEST_P(ZoneServiceTest, QueryRadiusValidatesInputs) {
  auto bad_center = service_->QueryRadius({100.0, 0.0}, 1000.0, std::nullopt);
  ASSERT_FALSE(bad_center.ok());
  EXPECT_EQ(bad_center.code(), StatusCode::kInvalidArgument);

  auto bad_radius = service_->QueryRadius({0.0, 0.0}, -5.0, std::nullopt);
  ASSERT_FALSE(bad_radius.ok());
  EXPECT_EQ(bad_radius.code(), StatusCode::kInvalidArgument);

  auto nan_radius = service_->QueryRadius({0.0, 0.0}, 0.0, std::nullopt);
  ASSERT_FALSE(nan_radius.ok());
  EXPECT_EQ(nan_radius.code(), StatusCode::kInvalidArgument);
}

TEST_P(ZoneServiceTest, QueryRadiusFiltersByType) {
  ASSERT_TRUE(service_->CreateZone(
                  MakeZone("d1", ZoneType::kDelivery, 37.7749, -122.4194))
                  .ok());
  ASSERT_TRUE(service_->CreateZone(
                  MakeZone("c1", ZoneType::kCharge, 37.7750, -122.4193))
                  .ok());

  auto all = service_->QueryRadius({37.7749, -122.4194}, 1000.0, std::nullopt);
  ASSERT_TRUE(all.ok());
  EXPECT_EQ(all->size(), 2u);

  auto charges = service_->QueryRadius({37.7749, -122.4194}, 1000.0,
                                       ZoneType::kCharge);
  ASSERT_TRUE(charges.ok());
  ASSERT_EQ(charges->size(), 1u);
  EXPECT_EQ(charges->front().id, "c1");
}

TEST_P(ZoneServiceTest, UpsertNoFlyZoneValidation) {
  NoFlyPolygon bad_id;
  EXPECT_EQ(service_->UpsertNoFlyZone(bad_id).code(),
            StatusCode::kInvalidArgument);

  NoFlyPolygon too_few;
  too_few.id = "NF";
  EXPECT_EQ(service_->UpsertNoFlyZone(too_few).code(),
            StatusCode::kInvalidArgument);

  NoFlyPolygon bad_vertex;
  bad_vertex.id = "NF";
  bad_vertex.polygon.vertices = {{0.0, 0.0}, {0.0, 1.0}, {95.0, 1.0}};
  EXPECT_EQ(service_->UpsertNoFlyZone(bad_vertex).code(),
            StatusCode::kInvalidArgument);

  NoFlyPolygon good;
  good.id = "NF";
  good.polygon.vertices = {{0.0, 0.0}, {0.0, 1.0}, {1.0, 1.0}, {1.0, 0.0}};
  ASSERT_TRUE(service_->UpsertNoFlyZone(good).ok());
  auto listed = service_->ListNoFlyZones();
  ASSERT_TRUE(listed.ok());
  EXPECT_EQ(listed->size(), 1u);
}

}  // namespace
}  // namespace zonegraph
