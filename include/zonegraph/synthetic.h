// Copyright 2026 ZoneGraph Authors
//
// Deterministic synthetic delivery networks, used by the benchmark, the soak
// test and tools/gen_zones. Same seed => byte-identical output.

#ifndef ZONEGRAPH_SYNTHETIC_H_
#define ZONEGRAPH_SYNTHETIC_H_

#include <cstdint>
#include <vector>

#include "zonegraph/geo.h"
#include "zonegraph/topology.h"
#include "zonegraph/zone.h"
#include "zonegraph/zone_store.h"

namespace zonegraph {

struct SyntheticOptions {
  std::uint64_t seed = 1;
  int zone_count = 1000;
  int polygon_count = 5;
  LatLon center{37.7749, -122.4194};
  // Box side in km. When <= 0 it is derived as 0.5 * sqrt(zone_count), which
  // keeps the zone density (and therefore the average node degree for a fixed
  // max_range_m) constant across scales.
  double side_km = 0.0;
  double max_range_m = 700.0;
  double reserve_margin_m = 50.0;
  double charge_fraction = 0.10;
  double pickup_fraction = 0.10;
  double inactive_fraction = 0.02;
};

struct SyntheticNetwork {
  std::vector<Zone> zones;
  std::vector<NoFlyPolygon> polygons;
  EdgeConstraints constraints;
};

SyntheticNetwork GenerateSyntheticNetwork(const SyntheticOptions& options);

}  // namespace zonegraph

#endif  // ZONEGRAPH_SYNTHETIC_H_
