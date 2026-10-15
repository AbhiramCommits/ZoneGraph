// Copyright 2026 ZoneGraph Authors
//
// Tests for the planar geospatial primitives.

#include "zonegraph/geo.h"

#include <gtest/gtest.h>

#include <cmath>
#include <limits>
#include <vector>

namespace zonegraph {
namespace {

constexpr double kKm = 1000.0;

TEST(HaversineTest, KnownCityPairsWithinOnePercent) {
  struct Case {
    const char* name;
    LatLon a;
    LatLon b;
    double published_m;
  };
  // Published great-circle distances (well known values).
  const std::vector<Case> cases = {
      {"SanFrancisco-NewYork",
       {37.7749, -122.4194},
       {40.7128, -74.0060},
       4129.0 * kKm},
      {"London-Paris", {51.5074, -0.1278}, {48.8566, 2.3522}, 343.5 * kKm},
      {"Sydney-Melbourne",
       {-33.8688, 151.2093},
       {-37.8136, 144.9631},
       713.5 * kKm},
  };

  for (const auto& c : cases) {
    const double got = HaversineMeters(c.a, c.b);
    const double rel_err = std::fabs(got - c.published_m) / c.published_m;
    EXPECT_LT(rel_err, 0.01)
        << c.name << " got=" << got << " expected=" << c.published_m;
  }
}

TEST(HaversineTest, ZeroAndSymmetric) {
  const LatLon p{37.7749, -122.4194};
  EXPECT_DOUBLE_EQ(HaversineMeters(p, p), 0.0);
  const LatLon q{40.7128, -74.0060};
  EXPECT_NEAR(HaversineMeters(p, q), HaversineMeters(q, p), 1e-6);
}

TEST(GeoValidationTest, AcceptsRangeAndRejectsOutOfRange) {
  EXPECT_TRUE(IsValid({0.0, 0.0}));
  EXPECT_TRUE(IsValid({90.0, 180.0}));
  EXPECT_TRUE(IsValid({-90.0, -180.0}));
  EXPECT_FALSE(IsValid({90.0001, 0.0}));
  EXPECT_FALSE(IsValid({-90.0001, 0.0}));
  EXPECT_FALSE(IsValid({0.0, 180.0001}));
  EXPECT_FALSE(IsValid({0.0, -180.0001}));
}

TEST(GeoValidationTest, RejectsNaN) {
  EXPECT_FALSE(IsValid({std::nan(""), 0.0}));
  EXPECT_FALSE(IsValid({0.0, std::nan("")}));
  EXPECT_FALSE(IsValid({std::nan(""), std::nan("")}));
  EXPECT_FALSE(IsValid({std::numeric_limits<double>::infinity(), 0.0}));
  EXPECT_FALSE(IsValid({0.0, -std::numeric_limits<double>::infinity()}));
}

// A unit square with corners (lon, lat) = (0,0),(1,0),(1,1),(0,1).
Polygon UnitSquare() {
  return Polygon{{LatLon{/*lat=*/0.0, /*lon=*/0.0}, LatLon{0.0, 1.0},
                  LatLon{1.0, 1.0}, LatLon{1.0, 0.0}}};
}

// An L-shaped concave polygon. Interior near (lon=0.5, lat=0.5); the notch at
// (lon=3, lat=3) is outside.
Polygon LShape() {
  return Polygon{{LatLon{0.0, 0.0}, LatLon{4.0, 0.0}, LatLon{4.0, 1.0},
                  LatLon{1.0, 1.0}, LatLon{1.0, 4.0}, LatLon{0.0, 4.0}}};
}

TEST(PolygonContainsTest, ConvexSquare) {
  const Polygon sq = UnitSquare();
  EXPECT_TRUE(Contains(sq, {0.5, 0.5}));
  EXPECT_FALSE(Contains(sq, {1.5, 0.5}));
  EXPECT_FALSE(Contains(sq, {-0.5, 0.5}));
  EXPECT_FALSE(Contains(sq, {2.0, 2.0}));
}

TEST(PolygonContainsTest, ConcaveLShape) {
  const Polygon l = LShape();
  EXPECT_TRUE(Contains(l, {0.5, 0.5}));
  EXPECT_TRUE(Contains(l, {3.5, 0.5}));
  EXPECT_TRUE(Contains(l, {0.5, 3.5}));
  // Inside the bounding box but in the notch -> outside.
  EXPECT_FALSE(Contains(l, {3.0, 3.0}));
  EXPECT_FALSE(Contains(l, {5.0, 5.0}));
}

TEST(PolygonBoundsTest, ComputesBoxAndRadiusBox) {
  const BoundingBox b = Bounds(LShape());
  EXPECT_DOUBLE_EQ(b.min_lat, 0.0);
  EXPECT_DOUBLE_EQ(b.max_lat, 4.0);
  EXPECT_DOUBLE_EQ(b.min_lon, 0.0);
  EXPECT_DOUBLE_EQ(b.max_lon, 4.0);

  const BoundingBox r = BoundingBoxAround({0.0, 0.0}, 111194.93);
  // The box must contain every point within one degree of latitude/longitude.
  EXPECT_LE(r.min_lat, -1.0 + 1e-6);
  EXPECT_GE(r.max_lat, 1.0 - 1e-6);
  EXPECT_LE(r.min_lon, -1.0 + 1e-6);
  EXPECT_GE(r.max_lon, 1.0 - 1e-6);
}

TEST(SegmentIntersectTest, DetectsCrossingAndInteriorPoints) {
  const Polygon sq = UnitSquare();
  // Both endpoints outside, segment passes straight through the square.
  EXPECT_TRUE(SegmentIntersects(sq, {0.5, -1.0}, {0.5, 2.0}));
  // One endpoint inside.
  EXPECT_TRUE(SegmentIntersects(sq, {0.5, 0.5}, {5.0, 5.0}));
  // Fully outside.
  EXPECT_FALSE(SegmentIntersects(sq, {2.0, 2.0}, {3.0, 3.0}));
  // Entirely inside.
  EXPECT_TRUE(SegmentIntersects(sq, {0.2, 0.2}, {0.8, 0.8}));
}

TEST(SegmentIntersectTest, CornerGrazingIsClearButClippingIsNot) {
  const Polygon sq = UnitSquare();

  // The line lon+lat == 2 touches the square only at corner (1,1); it never
  // enters the interior, so the segment is considered clear.
  EXPECT_FALSE(SegmentIntersects(sq, {0.0, 2.0}, {2.0, 0.0}));

  // A segment that clips the corner and enters the interior IS a violation.
  EXPECT_TRUE(SegmentIntersects(sq, {0.2, 1.5}, {1.5, 0.2}));
}

TEST(SegmentIntersectTest, SegmentBoundingBoxRejection) {
  const Polygon sq = UnitSquare();
  EXPECT_FALSE(SegmentIntersects(sq, {10.0, 10.0}, {11.0, 11.0}));
}

}  // namespace
}  // namespace zonegraph
