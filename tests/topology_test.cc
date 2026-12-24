// Copyright 2026 ZoneGraph Authors
//
// Topology graph tests: a hand-drawn 8-zone fixture whose shortest paths are
// known by hand, a no-fly detour, charge-aware routing, disconnection, and an
// incremental-vs-rebuild equivalence check over randomized mutations.

#include "zonegraph/topology.h"
#include "zonegraph/synthetic.h"

#include <gtest/gtest.h>

#include <cmath>
#include <iostream>
#include <map>
#include <random>
#include <string>
#include <vector>

namespace zonegraph {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kOriginLat = 37.0;
constexpr double kOriginLon = -122.0;
// Matches the sphere radius used by HaversineMeters so that a (east, north)
// offset maps to a great-circle distance of very nearly (east, north).
constexpr double kMetersPerDegreeLat = 6371000.0 * kPi / 180.0;

// Converts a local (east, north) offset in metres into a LatLon.
LatLon At(double east_m, double north_m) {
  const double lat = kOriginLat + north_m / kMetersPerDegreeLat;
  const double lon = kOriginLon + east_m / (kMetersPerDegreeLat *
                                            std::cos(kOriginLat * kPi / 180.0));
  return {lat, lon};
}

Zone MakeZone(const std::string& id, double east, double north,
              ZoneType type = ZoneType::kDelivery, int capacity = 3,
              bool active = true) {
  Zone zone;
  zone.id = id;
  zone.type = type;
  zone.location = At(east, north);
  zone.capacity = capacity;
  zone.charge_slots = type == ZoneType::kCharge ? 2 : 0;
  zone.active = active;
  return zone;
}

NoFlyPolygon Square(const std::string& id, double east, double north,
                    double half_m) {
  NoFlyPolygon polygon;
  polygon.id = id;
  polygon.polygon.vertices = {
      At(east - half_m, north - half_m), At(east + half_m, north - half_m),
      At(east + half_m, north + half_m), At(east - half_m, north + half_m)};
  return polygon;
}

EdgeConstraints GridConstraints() {
  return EdgeConstraints{2600.0, 0.0};
}

// A 4x2 lattice. Distances (metres) between adjacent nodes are 1500 (E-W) and
// 2000 (N-S); the diagonal A-E is exactly 2500.
//
//   G ---- F ---- E ---- D
//   |      |      |      |
//   |      |      |      |
//   A ---- B ---- C      H
std::vector<Zone> GridZones() {
  return {
      MakeZone("A", 0, 0),       MakeZone("B", 1500, 0),
      MakeZone("C", 3000, 0),    MakeZone("D", 3000, 2000),
      MakeZone("E", 1500, 2000), MakeZone("F", 0, 2000),
      MakeZone("G", 0, 4000),    MakeZone("H", 3000, 4000),
  };
}

TEST(TopologyTest, KnownShortestPathsOnEightZoneFixture) {
  TopologyGraph graph(GridZones(), {}, GridConstraints());

  EXPECT_EQ(graph.ZoneCount(), 8u);
  EXPECT_TRUE(graph.HasEdge("A", "B"));
  EXPECT_TRUE(graph.HasEdge("B", "C"));
  // 3000 m apart, beyond the 2500 m hop limit.
  EXPECT_FALSE(graph.HasEdge("A", "C"));
  EXPECT_FALSE(graph.HasEdge("G", "H"));  // 3000 m

  auto a_to_g = graph.ShortestPath("A", "G");
  ASSERT_TRUE(a_to_g.ok()) << a_to_g.status().ToString();
  const std::vector<std::string> expected_ag = {"A", "F", "G"};
  EXPECT_EQ(a_to_g->zone_ids, expected_ag);
  EXPECT_NEAR(a_to_g->total_distance_m, 4000.0, 5.0);

  auto a_to_h = graph.ShortestPath("A", "H");
  ASSERT_TRUE(a_to_h.ok()) << a_to_h.status().ToString();
  const std::vector<std::string> expected_ah = {"A", "E", "H"};
  EXPECT_EQ(a_to_h->zone_ids, expected_ah);
  EXPECT_NEAR(a_to_h->total_distance_m, 5000.0, 5.0);

  auto same = graph.ShortestPath("A", "A");
  ASSERT_TRUE(same.ok());
  EXPECT_EQ(same->total_distance_m, 0.0);

  EXPECT_EQ(graph.ComponentCount(), 1u);

  auto neighbours = graph.Neighbors("E");
  ASSERT_TRUE(neighbours.ok());
  std::vector<std::string> ids;
  for (const Neighbor& n : neighbours.value())
    ids.push_back(n.zone_id);
  const std::vector<std::string> expected_ids = {"A", "B", "C", "D",
                                                 "F", "G", "H"};
  EXPECT_EQ(ids, expected_ids);

  const TopologySummary summary = graph.Summary();
  EXPECT_EQ(summary.zone_count, 8u);
  EXPECT_EQ(summary.active_zone_count, 8u);
  EXPECT_EQ(summary.no_fly_polygon_count, 0u);
  EXPECT_EQ(summary.edge_count, graph.EdgeCount());
}

TEST(TopologyTest, NoFlyPolygonForcesDetour) {
  std::vector<Zone> zones = GridZones();
  const NoFlyPolygon blocker = Square("NF-1", 0, 1000, 150);

  TopologyGraph graph(zones, {blocker}, GridConstraints());
  EXPECT_FALSE(graph.HasEdge("A", "F"));
  EXPECT_FALSE(graph.HasEdge("F", "A"));
  // A-E does not pass through the polygon and must survive.
  EXPECT_TRUE(graph.HasEdge("A", "E"));

  auto path = graph.ShortestPath("A", "G");
  ASSERT_TRUE(path.ok()) << path.status().ToString();
  const std::vector<std::string> expected = {"A", "E", "G"};
  EXPECT_EQ(path->zone_ids, expected);
  EXPECT_NEAR(path->total_distance_m, 5000.0, 5.0);

  // Removing the polygon restores the shorter route.
  ASSERT_TRUE(graph.RemoveNoFlyPolygon("NF-1").ok());
  EXPECT_TRUE(graph.HasEdge("A", "F"));
  auto restored = graph.ShortestPath("A", "G");
  ASSERT_TRUE(restored.ok());
  const std::vector<std::string> restored_expected = {"A", "F", "G"};
  EXPECT_EQ(restored->zone_ids, restored_expected);
}

TEST(TopologyTest, NoRouteReasonNamesTheBlockingPolygon) {
  std::vector<Zone> zones = {MakeZone("A", 0, 0), MakeZone("Z", 2000, 0)};
  const NoFlyPolygon blocker = Square("NF-7", 1000, 0, 150);
  TopologyGraph graph(zones, {blocker}, EdgeConstraints{2500.0, 0.0});

  auto path = graph.ShortestPath("A", "Z");
  ASSERT_FALSE(path.ok());
  EXPECT_EQ(path.code(), StatusCode::kNotFound);
  EXPECT_NE(path.message().find("NF-7"), std::string::npos) << path.message();
  EXPECT_NE(path.message().find("no-fly polygon"), std::string::npos);
}

TEST(TopologyTest, DisconnectedGraphReturnsNotFound) {
  std::vector<Zone> zones = {
      MakeZone("A", 0, 0),
      MakeZone("B", 1500, 0),
      MakeZone("Y", 0, 40000),
      MakeZone("Z", 1500, 40000),
  };
  TopologyGraph graph(zones, {}, GridConstraints());
  EXPECT_EQ(graph.ComponentCount(), 2u);

  auto path = graph.ShortestPath("A", "Z");
  ASSERT_FALSE(path.ok());
  EXPECT_EQ(path.code(), StatusCode::kNotFound);
  EXPECT_FALSE(path.message().empty());
}

TEST(TopologyTest, DestinationWithoutCapacityIsUnreachable) {
  std::vector<Zone> zones = {MakeZone("A", 0, 0),
                             MakeZone("Z", 2000, 0, ZoneType::kDelivery, 0)};
  TopologyGraph graph(zones, {}, EdgeConstraints{2500.0, 0.0});

  auto path = graph.ShortestPath("A", "Z");
  ASSERT_FALSE(path.ok());
  EXPECT_EQ(path.code(), StatusCode::kNotFound);
  EXPECT_NE(path.message().find("disconnected"), std::string::npos)
      << path.message();
}

// A straight chain where every hop is 2500 m; only the CHARGE zones can refill.
std::vector<Zone> ChargeChain() {
  return {
      MakeZone("P0", 0, 0, ZoneType::kPickup),
      MakeZone("C1", 0, 2500, ZoneType::kCharge),
      MakeZone("C2", 0, 5000, ZoneType::kCharge),
      MakeZone("D0", 0, 7500, ZoneType::kDelivery),
  };
}

TEST(TopologyTest, VehicleRangeRequiresChargeStops) {
  TopologyGraph graph(ChargeChain(), {}, EdgeConstraints{3000.0, 0.0});

  // 8000 m of range covers the whole 7500 m trip with no refill.
  auto no_stop = graph.FeasiblePathWithCharging("P0", "D0", 8000.0);
  ASSERT_TRUE(no_stop.ok()) << no_stop.status().ToString();
  EXPECT_EQ(no_stop->charge_stops, 0);
  EXPECT_TRUE(no_stop->charge_zone_ids.empty());
  EXPECT_NEAR(no_stop->total_distance_m, 7500.0, 5.0);

  // 5000 m of range must refill exactly once.
  auto one_stop = graph.FeasiblePathWithCharging("P0", "D0", 5000.0);
  ASSERT_TRUE(one_stop.ok()) << one_stop.status().ToString();
  EXPECT_EQ(one_stop->charge_stops, 1);
  ASSERT_EQ(one_stop->charge_zone_ids.size(), 1u);
  EXPECT_TRUE(one_stop->charge_zone_ids.front() == "C1" ||
              one_stop->charge_zone_ids.front() == "C2");
  const std::vector<std::string> expected = {"P0", "C1", "C2", "D0"};
  EXPECT_EQ(one_stop->zone_ids, expected);
  EXPECT_NEAR(one_stop->total_distance_m, 7500.0, 5.0);

  // 4000 m of range needs two refills (one per intermediate hop).
  auto two_stops = graph.FeasiblePathWithCharging("P0", "D0", 4000.0);
  ASSERT_TRUE(two_stops.ok()) << two_stops.status().ToString();
  EXPECT_EQ(two_stops->charge_stops, 2);
  // Deterministic: C1 then C2, since neither refill can be skipped.
  EXPECT_EQ(two_stops->charge_zone_ids, (std::vector<std::string>{"C1", "C2"}));

  // 2000 m of range cannot even clear a single 2500 m hop.
  auto impossible = graph.FeasiblePathWithCharging("P0", "D0", 2000.0);
  ASSERT_FALSE(impossible.ok());
  EXPECT_EQ(impossible.code(), StatusCode::kNotFound);
  EXPECT_NE(impossible.message().find("vehicle range"), std::string::npos);
}

TEST(TopologyTest, ChargeStopsAreRequiredOnlyWhenChargeZonesExist) {
  std::vector<Zone> zones = ChargeChain();
  for (Zone& zone : zones) {
    if (zone.type == ZoneType::kCharge) {
      zone.type = ZoneType::kDelivery;
      zone.charge_slots = 0;
    }
  }
  TopologyGraph graph(zones, {}, EdgeConstraints{3000.0, 0.0});

  auto path = graph.FeasiblePathWithCharging("P0", "D0", 5000.0);
  EXPECT_FALSE(path.ok());
  EXPECT_EQ(path.code(), StatusCode::kNotFound);
}

TEST(TopologyTest, InvalidVehicleRangeIsRejected) {
  TopologyGraph graph(ChargeChain(), {}, EdgeConstraints{3000.0, 0.0});
  EXPECT_EQ(graph.FeasiblePathWithCharging("P0", "D0", 0.0).code(),
            StatusCode::kInvalidArgument);
  EXPECT_EQ(graph.FeasiblePathWithCharging("P0", "D0", -1.0).code(),
            StatusCode::kInvalidArgument);
  EXPECT_EQ(graph.FeasiblePathWithCharging("nope", "D0", 1000.0).code(),
            StatusCode::kNotFound);
}

TEST(TopologyTest, IncrementalZoneMutationsMatchRebuild) {
  TopologyGraph graph;
  graph.set_constraints(GridConstraints());
  for (const Zone& zone : GridZones()) {
    ASSERT_TRUE(graph.AddZone(zone).ok());
  }

  // Add a zone, then flip one inactive and back.
  ASSERT_TRUE(graph.AddZone(MakeZone("I", 1500, 4000)).ok());
  Zone inactive = MakeZone("B2", 1500, 0);
  ASSERT_TRUE(graph.AddZone(inactive).ok());
  inactive.active = false;
  ASSERT_TRUE(graph.UpdateZone(inactive).ok());

  std::vector<Zone> zones = GridZones();
  zones.push_back(MakeZone("I", 1500, 4000));
  Zone inactive_copy = MakeZone("B2", 1500, 0);
  inactive_copy.active = false;
  zones.push_back(inactive_copy);
  TopologyGraph fresh(zones, {}, GridConstraints());
  EXPECT_TRUE(graph.Equals(fresh));

  ASSERT_TRUE(graph.RemoveZone("I").ok());
  ASSERT_TRUE(graph.RemoveZone("B2").ok());
  const std::vector<Zone> remaining = GridZones();
  TopologyGraph fresh2(remaining, {}, GridConstraints());
  EXPECT_TRUE(graph.Equals(fresh2));

  EXPECT_EQ(graph.RemoveZone("does-not-exist").code(), StatusCode::kNotFound);
  EXPECT_EQ(graph.AddZone(GridZones().front()).code(),
            StatusCode::kAlreadyExists);
}

TEST(TopologyTest, IncrementalMatchesRebuildOverRandomMutations) {
  const EdgeConstraints constraints{2500.0, 100.0};
  std::mt19937 rng(20261015u);
  std::uniform_real_distribution<double> position(-4000.0, 4000.0);
  std::uniform_int_distribution<int> action(0, 4);

  std::map<std::string, Zone> zones;
  std::map<std::string, NoFlyPolygon> polygons;
  TopologyGraph graph;
  graph.set_constraints(constraints);

  int next_zone = 0;
  int next_polygon = 0;

  for (int step = 0; step < 200; ++step) {
    const int choice = action(rng);
    if (choice == 0 || zones.size() < 3) {
      Zone zone = MakeZone("z" + std::to_string(next_zone++), position(rng),
                           position(rng));
      if (rng() % 5 == 0)
        zone.capacity = 0;
      if (rng() % 7 == 0)
        zone.active = false;
      zones[zone.id] = zone;
      ASSERT_TRUE(graph.AddZone(zone).ok());
    } else if (choice == 1) {
      auto it = zones.begin();
      std::advance(it, static_cast<long>(rng() % zones.size()));
      const std::string id = it->first;
      zones.erase(it);
      ASSERT_TRUE(graph.RemoveZone(id).ok());
    } else if (choice == 2) {
      auto it = zones.begin();
      std::advance(it, static_cast<long>(rng() % zones.size()));
      Zone zone = it->second;
      if (rng() % 2 == 0)
        zone.location = At(position(rng), position(rng));
      if (rng() % 3 == 0)
        zone.active = !zone.active;
      zones[zone.id] = zone;
      ASSERT_TRUE(graph.UpdateZone(zone).ok());
    } else if (choice == 3) {
      const std::string id = "nf" + std::to_string(next_polygon++);
      const NoFlyPolygon polygon =
          Square(id, position(rng), position(rng), 400.0);
      polygons[id] = polygon;
      ASSERT_TRUE(graph.AddNoFlyPolygon(polygon).ok());
    } else {
      if (polygons.empty())
        continue;
      auto it = polygons.begin();
      std::advance(it, static_cast<long>(rng() % polygons.size()));
      const std::string id = it->first;
      polygons.erase(it);
      ASSERT_TRUE(graph.RemoveNoFlyPolygon(id).ok());
    }

    std::vector<Zone> zone_list;
    zone_list.reserve(zones.size());
    for (const auto& [id, zone] : zones)
      zone_list.push_back(zone);
    std::vector<NoFlyPolygon> polygon_list;
    polygon_list.reserve(polygons.size());
    for (const auto& [id, polygon] : polygons)
      polygon_list.push_back(polygon);

    TopologyGraph rebuilt(zone_list, polygon_list, constraints);
    ASSERT_TRUE(graph.Equals(rebuilt))
        << "graph diverged at mutation step " << step;
  }
  EXPECT_GT(graph.ZoneCount(), 0u);
}

TEST(TopologyTest, NoFlyEdgeCasesAndMissingZones) {
  TopologyGraph graph(GridZones(), {}, GridConstraints());
  EXPECT_EQ(graph.ShortestPath("ghost", "A").code(), StatusCode::kNotFound);
  EXPECT_EQ(graph.ShortestPath("A", "ghost").code(), StatusCode::kNotFound);
  EXPECT_EQ(graph.Neighbors("ghost").code(), StatusCode::kNotFound);
  EXPECT_EQ(graph.UpdateZone(MakeZone("ghost", 0, 0)).code(),
            StatusCode::kNotFound);
  EXPECT_EQ(graph.RemoveNoFlyPolygon("NF-x").code(), StatusCode::kNotFound);
}

// Checks the search against a different way to get the same answer. A vehicle
// can fly from one refill to the next when the shortest distance between them
// plus the margin fits its range. So: shortest distances between all zones,
// then shortest distances again over start, chargers and goal.
TEST(TopologyTest, ChargeAwareRoutesMatchAnIndependentCalculation) {
  constexpr double kNone = 1e18;
  constexpr double kPenalty = 1e-6;
  int found = 0;
  int with_stops = 0;
  for (std::uint64_t seed = 1; seed <= 60; ++seed) {
    SyntheticOptions options;
    options.zone_count = 40;
    options.seed = seed;
    options.polygon_count = 2;
    options.max_range_m = 900.0;
    options.reserve_margin_m = 50.0;
    options.charge_fraction = 0.2;
    const SyntheticNetwork network = GenerateSyntheticNetwork(options);
    const TopologyGraph graph(network.zones, network.polygons,
                              network.constraints);
    const std::vector<Zone>& zones = network.zones;
    const std::size_t n = zones.size();
    const double range = 1200.0 + 20.0 * static_cast<double>(seed);

    auto close = [n](std::vector<std::vector<double>>* d) {
      for (std::size_t k = 0; k < n; ++k)
        for (std::size_t i = 0; i < n; ++i)
          for (std::size_t j = 0; j < n; ++j)
            (*d)[i][j] = std::min((*d)[i][j], (*d)[i][k] + (*d)[k][j]);
    };
    std::vector<std::vector<double>> direct(n, std::vector<double>(n, kNone));
    for (std::size_t i = 0; i < n; ++i) {
      direct[i][i] = 0.0;
      for (std::size_t j = 0; j < n; ++j) {
        if (graph.HasEdge(zones[i].id, zones[j].id))
          direct[i][j] = HaversineMeters(zones[i].location, zones[j].location);
      }
    }
    close(&direct);
    const double margin = network.constraints.reserve_margin_m;
    auto leg = [&](std::size_t i, std::size_t j) {
      return direct[i][j] + margin <= range ? direct[i][j] : kNone;
    };
    std::vector<std::vector<double>> refills(n, std::vector<double>(n, kNone));
    for (std::size_t i = 0; i < n; ++i) {
      for (std::size_t j = 0; j < n; ++j) {
        if (zones[i].type == ZoneType::kCharge &&
            zones[j].type == ZoneType::kCharge)
          refills[i][j] = i == j ? 0.0 : leg(i, j) + kPenalty;
      }
    }
    close(&refills);

    for (std::size_t from = 0; from < n; ++from) {
      for (std::size_t to = 0; to < n; ++to) {
        if (from == to)
          continue;
        double expected = leg(from, to);
        for (std::size_t a = 0; a < n; ++a) {
          for (std::size_t b = 0; b < n; ++b) {
            expected = std::min(
                expected, leg(from, a) + kPenalty + refills[a][b] + leg(b, to));
          }
        }
        const auto path =
            graph.FeasiblePathWithCharging(zones[from].id, zones[to].id, range);
        ASSERT_EQ(path.ok(), expected < kNone / 2)
            << "seed " << seed << " " << zones[from].id << " " << zones[to].id;
        if (!path.ok())
          continue;
        ++found;
        with_stops += path->charge_stops > 0 ? 1 : 0;
        ASSERT_NEAR(path->total_distance_m + kPenalty * path->charge_stops,
                    expected, 1e-7)
            << "seed " << seed << " " << zones[from].id << " " << zones[to].id;

        // The route itself must be flyable and as long as it says.
        double left = range;
        double length = 0.0;
        std::size_t refill = 0;
        for (std::size_t i = 0; i + 1 < path->zone_ids.size(); ++i) {
          ASSERT_TRUE(graph.HasEdge(path->zone_ids[i], path->zone_ids[i + 1]));
          const double hop =
              HaversineMeters(graph.GetZone(path->zone_ids[i])->location,
                              graph.GetZone(path->zone_ids[i + 1])->location);
          ASSERT_GE(left + 1e-6, hop + margin);
          left -= hop;
          length += hop;
          if (refill < path->charge_zone_ids.size() &&
              path->charge_zone_ids[refill] == path->zone_ids[i + 1]) {
            left = range;
            ++refill;
          }
        }
        ASSERT_EQ(refill, path->charge_zone_ids.size());
        ASSERT_NEAR(length, path->total_distance_m, 1e-6);
      }
    }
  }
  EXPECT_GT(found, 1000);
  EXPECT_GT(with_stops, 1000);
  std::cout << found << " routes, " << with_stops << " with refills\n";
}

}  // namespace
}  // namespace zonegraph
