// Copyright 2026 ZoneGraph Authors

#include "zonegraph/geo.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace zonegraph {
namespace {

constexpr double kEarthRadiusM = 6371000.0;
constexpr double kPi = 3.14159265358979323846;
constexpr double kDegToRad = kPi / 180.0;
// Metres per degree of latitude on the same sphere HaversineMeters uses
// (R * pi / 180), so the two stay consistent.
constexpr double kMetersPerDegreeLat = kEarthRadiusM * kPi / 180.0;
// Small safety margin so the bounding box never excludes a point that is
// exactly at the requested radius.
constexpr double kBoxMargin = 1.001;

double Cross(LatLon o, LatLon a, LatLon b) {
  // 2-D cross product in (lon, lat) space.
  return (a.lon - o.lon) * (b.lat - o.lat) - (a.lat - o.lat) * (b.lon - o.lon);
}

// Sign with a tolerance band so that nearly-collinear points are treated as
// collinear, which keeps corner-grazing segments from being reported.
int OrientationSign(double cross, double eps) {
  if (cross > eps)
    return 1;
  if (cross < -eps)
    return -1;
  return 0;
}

bool OnSegment(LatLon a, LatLon b, LatLon p, double eps) {
  if (OrientationSign(Cross(a, b, p), eps) != 0)
    return false;
  return p.lon >= std::min(a.lon, b.lon) - eps &&
         p.lon <= std::max(a.lon, b.lon) + eps &&
         p.lat >= std::min(a.lat, b.lat) - eps &&
         p.lat <= std::max(a.lat, b.lat) + eps;
}

// Proper (interior-to-interior) crossing of segments p1p2 and p3p4. Touching at
// an endpoint does not count, which is what makes corner grazing "clear".
bool ProperlyCrosses(LatLon p1, LatLon p2, LatLon p3, LatLon p4, double eps) {
  const int d1 = OrientationSign(Cross(p3, p4, p1), eps);
  const int d2 = OrientationSign(Cross(p3, p4, p2), eps);
  const int d3 = OrientationSign(Cross(p1, p2, p3), eps);
  const int d4 = OrientationSign(Cross(p1, p2, p4), eps);
  return d1 * d2 < 0 && d3 * d4 < 0;
}

}  // namespace

bool IsValid(const LatLon& p) {
  if (std::isnan(p.lat) || std::isnan(p.lon))
    return false;
  if (!std::isfinite(p.lat) || !std::isfinite(p.lon))
    return false;
  return p.lat >= -90.0 && p.lat <= 90.0 && p.lon >= -180.0 && p.lon <= 180.0;
}

double HaversineMeters(LatLon a, LatLon b) {
  const double lat1 = a.lat * kDegToRad;
  const double lat2 = b.lat * kDegToRad;
  const double dlat = (b.lat - a.lat) * kDegToRad;
  const double dlon = (b.lon - a.lon) * kDegToRad;
  const double sin_dlat = std::sin(dlat / 2.0);
  const double sin_dlon = std::sin(dlon / 2.0);
  const double h = sin_dlat * sin_dlat +
                   std::cos(lat1) * std::cos(lat2) * sin_dlon * sin_dlon;
  const double c = 2.0 * std::asin(std::min(1.0, std::sqrt(h)));
  return kEarthRadiusM * c;
}

BoundingBox Bounds(const Polygon& polygon) {
  BoundingBox box;
  if (polygon.vertices.empty())
    return box;
  box.min_lat = box.max_lat = polygon.vertices.front().lat;
  box.min_lon = box.max_lon = polygon.vertices.front().lon;
  for (const auto& v : polygon.vertices) {
    box.min_lat = std::min(box.min_lat, v.lat);
    box.max_lat = std::max(box.max_lat, v.lat);
    box.min_lon = std::min(box.min_lon, v.lon);
    box.max_lon = std::max(box.max_lon, v.lon);
  }
  return box;
}

BoundingBox BoundsOfSegment(LatLon a, LatLon b) {
  BoundingBox box;
  box.min_lat = std::min(a.lat, b.lat);
  box.max_lat = std::max(a.lat, b.lat);
  box.min_lon = std::min(a.lon, b.lon);
  box.max_lon = std::max(a.lon, b.lon);
  return box;
}

BoundingBox BoundingBoxAround(LatLon center, double radius_m) {
  const double scaled = kBoxMargin * radius_m;
  const double dlat = scaled / kMetersPerDegreeLat;
  const double cos_lat = std::cos(center.lat * kDegToRad);
  // Guard against division by zero near the poles.
  const double lon_scale = std::max(1e-6, std::fabs(cos_lat));
  const double dlon = scaled / (kMetersPerDegreeLat * lon_scale);
  BoundingBox box;
  box.min_lat = std::max(-90.0, center.lat - dlat);
  box.max_lat = std::min(90.0, center.lat + dlat);
  box.min_lon = std::max(-180.0, center.lon - dlon);
  box.max_lon = std::min(180.0, center.lon + dlon);
  return box;
}

bool BoundsOverlap(const BoundingBox& a, const BoundingBox& b) {
  return !(a.max_lat < b.min_lat || b.max_lat < a.min_lat ||
           a.max_lon < b.min_lon || b.max_lon < a.min_lon);
}

bool BoundsContain(const BoundingBox& box, LatLon p) {
  return p.lat >= box.min_lat && p.lat <= box.max_lat && p.lon >= box.min_lon &&
         p.lon <= box.max_lon;
}

bool Contains(const Polygon& polygon, LatLon p) {
  const std::size_t n = polygon.vertices.size();
  if (n < 3)
    return false;
  bool inside = false;
  for (std::size_t i = 0, j = n - 1; i < n; j = i++) {
    const LatLon& vi = polygon.vertices[i];
    const LatLon& vj = polygon.vertices[j];
    const bool crosses = ((vi.lat > p.lat) != (vj.lat > p.lat));
    if (crosses) {
      const double denom = (vj.lat - vi.lat);
      if (denom != 0.0) {
        const double x = (vj.lon - vi.lon) * (p.lat - vi.lat) / denom + vi.lon;
        if (p.lon < x)
          inside = !inside;
      }
    }
  }
  return inside;
}

bool SegmentIntersects(const Polygon& polygon, LatLon a, LatLon b) {
  const std::size_t n = polygon.vertices.size();
  if (n < 3)
    return false;

  // Cheap rejection using bounding boxes first.
  const BoundingBox sb = BoundsOfSegment(a, b);
  if (!BoundsOverlap(sb, Bounds(polygon)))
    return false;

  if (Contains(polygon, a) || Contains(polygon, b))
    return true;

  const double eps = 1e-12;
  for (std::size_t i = 0, j = n - 1; i < n; j = i++) {
    const LatLon& p3 = polygon.vertices[j];
    const LatLon& p4 = polygon.vertices[i];
    if (ProperlyCrosses(a, b, p3, p4, eps))
      return true;
  }
  (void)OnSegment;  // retained for boundary diagnostics / future use
  return false;
}

}  // namespace zonegraph
