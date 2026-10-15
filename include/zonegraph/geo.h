// Copyright 2026 ZoneGraph Authors
//
// Planar geospatial primitives.
//
// NOTE ON THE MODEL: distances use the haversine great-circle formula on a
// spherical Earth (R = 6371 km). Point-in-polygon and segment intersection are
// evaluated in the (lon, lat) plane, which is a well-behaved approximation for
// city-scale extents (a few hundred km) where the no-fly polygons live. This
// trade-off is documented in docs/design.md.

#ifndef ZONEGRAPH_GEO_H_
#define ZONEGRAPH_GEO_H_

#include <cstddef>
#include <vector>

namespace zonegraph {

struct LatLon {
  double lat = 0.0;
  double lon = 0.0;

  friend bool operator==(const LatLon& a, const LatLon& b) {
    return a.lat == b.lat && a.lon == b.lon;
  }
  friend bool operator!=(const LatLon& a, const LatLon& b) { return !(a == b); }
};

// True when lat is in [-90, 90], lon in [-180, 180] and neither is NaN.
// Infinities are rejected by the range checks.
bool IsValid(const LatLon& p);

// Great-circle distance in metres using the haversine formula.
double HaversineMeters(LatLon a, LatLon b);

struct Polygon {
  std::vector<LatLon> vertices;
};

// Axis-aligned lat/lon bounding box. Used for cheap spatial prefilters in the
// store and the topology builder.
struct BoundingBox {
  double min_lat = 0.0;
  double min_lon = 0.0;
  double max_lat = 0.0;
  double max_lon = 0.0;
};

BoundingBox Bounds(const Polygon& polygon);
BoundingBox BoundsOfSegment(LatLon a, LatLon b);
// A conservative box guaranteed to contain every point within `radius_m` of
// `center`. Uses a spherical-earth degree conversion.
BoundingBox BoundingBoxAround(LatLon center, double radius_m);

bool BoundsOverlap(const BoundingBox& a, const BoundingBox& b);
bool BoundsContain(const BoundingBox& box, LatLon p);

// Point-in-polygon test via ray casting (even-odd rule). Points exactly on an
// edge are unspecified; callers should not rely on boundary behaviour.
bool Contains(const Polygon& polygon, LatLon p);

// True when the segment a->b crosses the interior of the polygon: either
// endpoint is inside, or the segment properly crosses an edge. A segment that
// merely grazes a single vertex without entering the interior is NOT reported
// (see docs/design.md, "corner grazing").
bool SegmentIntersects(const Polygon& polygon, LatLon a, LatLon b);

}  // namespace zonegraph

#endif  // ZONEGRAPH_GEO_H_
