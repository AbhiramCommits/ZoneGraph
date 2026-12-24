// Copyright 2026 ZoneGraph Authors
//
// TopologyGraph turns a set of zones plus no-fly polygons into a routable
// graph.
//
// An edge a -> b exists iff:
//   * a != b,
//   * both zones are active,
//   * the destination has capacity > 0,
//   * the great-circle distance is <= max_range_m,
//   * the a->b segment does not enter any no-fly polygon.
//
// Edges are directed because the destination-capacity rule is asymmetric. The
// graph supports incremental maintenance (AddZone / RemoveZone / UpdateZone /
// AddNoFlyPolygon / RemoveNoFlyPolygon) that is guaranteed to produce exactly
// the same graph as a full RebuildAll(); tests assert this over randomized
// mutation sequences.

#ifndef ZONEGRAPH_TOPOLOGY_H_
#define ZONEGRAPH_TOPOLOGY_H_

#include <cstddef>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "zonegraph/geo.h"
#include "zonegraph/status.h"
#include "zonegraph/zone.h"
#include "zonegraph/zone_store.h"

namespace zonegraph {

struct EdgeConstraints {
  double max_range_m = 0.0;       // hard hop limit between two zones
  double reserve_margin_m = 0.0;  // extra range the vehicle must keep in hand
};

struct Path {
  std::vector<std::string> zone_ids;
  double total_distance_m = 0.0;
  int charge_stops = 0;
  // Zones at which the vehicle actually refilled, in traversal order. Always
  // has exactly `charge_stops` entries for charge-aware paths.
  std::vector<std::string> charge_zone_ids;

  friend bool operator==(const Path& a, const Path& b) {
    return a.zone_ids == b.zone_ids &&
           a.total_distance_m == b.total_distance_m &&
           a.charge_stops == b.charge_stops &&
           a.charge_zone_ids == b.charge_zone_ids;
  }
  friend bool operator!=(const Path& a, const Path& b) { return !(a == b); }
};

struct Neighbor {
  std::string zone_id;
  double distance_m = 0.0;

  friend bool operator==(const Neighbor& a, const Neighbor& b) {
    return a.zone_id == b.zone_id && a.distance_m == b.distance_m;
  }
};

struct TopologySummary {
  std::size_t zone_count = 0;
  std::size_t active_zone_count = 0;
  std::size_t edge_count = 0;
  std::size_t component_count = 0;
  std::size_t no_fly_polygon_count = 0;
  double average_degree = 0.0;
  double max_range_m = 0.0;
  double reserve_margin_m = 0.0;
};

// All methods may be called from several threads: queries share a lock, changes
// take it alone. The exceptions return references and are marked below.
class TopologyGraph {
 public:
  TopologyGraph() = default;
  TopologyGraph(std::vector<Zone> zones, std::vector<NoFlyPolygon> polygons,
                EdgeConstraints constraints);

  // Full (re)construction from the current zone/polygon sets.
  void Build();
  void RebuildAll();

  // ---------------------------------------------------------------------------
  // Incremental maintenance
  // ---------------------------------------------------------------------------
  Status AddZone(const Zone& zone);
  Status RemoveZone(const std::string& id);
  Status UpdateZone(const Zone& zone);
  Status AddNoFlyPolygon(const NoFlyPolygon& polygon);
  Status RemoveNoFlyPolygon(const std::string& id);

  // ---------------------------------------------------------------------------
  // Queries
  // ---------------------------------------------------------------------------
  // Minimum-distance path ignoring vehicle range. kNotFound carries a reason.
  StatusOr<Path> ShortestPath(const std::string& from_id,
                              const std::string& to_id) const;
  // Range-aware routing: the vehicle may only traverse a hop it can still
  // reach, and may refill to `vehicle_range_m` at any CHARGE zone. The search
  // runs over the state space (zone, remaining_range) with Pareto dominance on
  // (cost, remaining) - see docs/design.md.
  StatusOr<Path> FeasiblePathWithCharging(const std::string& from_id,
                                          const std::string& to_id,
                                          double vehicle_range_m) const;
  StatusOr<std::vector<Neighbor>> Neighbors(const std::string& id) const;
  std::size_t ComponentCount() const;

  TopologySummary Summary() const;

  // ---------------------------------------------------------------------------
  // Introspection
  // ---------------------------------------------------------------------------
  bool HasZone(const std::string& id) const;
  StatusOr<Zone> GetZone(const std::string& id) const;
  bool HasEdge(const std::string& from_id, const std::string& to_id) const;
  std::size_t EdgeCount() const;
  std::size_t ZoneCount() const;
  // The next four are not locked: do not use them while another thread changes
  // the graph.
  const std::unordered_map<std::string, Zone>& zones() const { return zones_; }
  const std::map<std::string, NoFlyPolygon>& polygons() const {
    return polygons_;
  }
  const EdgeConstraints& constraints() const { return constraints_; }
  void set_constraints(const EdgeConstraints& constraints) {
    constraints_ = constraints;
  }

  // Structural equality: same zones, polygons, constraints and edges.
  bool Equals(const TopologyGraph& other) const;

 private:
  // A lock that copying a graph leaves behind: each copy gets its own.
  struct Mutex {
    Mutex() = default;
    Mutex(const Mutex&) {}
    Mutex& operator=(const Mutex&) { return *this; }
    mutable std::shared_mutex value;
  };
  using ReadLock = std::shared_lock<std::shared_mutex>;
  using WriteLock = std::unique_lock<std::shared_mutex>;

  // Methods ending in Locked expect the caller to hold the lock.
  void BuildLocked();
  Status RemoveNoFlyPolygonLocked(const std::string& id);
  bool HasZoneLocked(const std::string& id) const;
  std::size_t EdgeCountLocked() const;
  std::size_t ComponentCountLocked() const;
  bool CanConnect(const Zone& source, const Zone& destination) const;
  void ReconnectZone(const std::string& id);
  void UpsertEdge(const std::string& from_id, const std::string& to_id,
                  double distance_m);
  void EraseEdge(const std::string& from_id, const std::string& to_id);
  void EraseEdgesTouching(const std::string& id);
  std::string ExplainNoRoute(const std::string& from_id,
                             const std::string& to_id) const;

  Mutex mutex_;
  std::unordered_map<std::string, Zone> zones_;
  std::map<std::string, NoFlyPolygon> polygons_;
  std::unordered_map<std::string, std::vector<Neighbor>> adjacency_;
  EdgeConstraints constraints_;
};

inline bool operator==(const TopologyGraph& a, const TopologyGraph& b) {
  return a.Equals(b);
}
inline bool operator!=(const TopologyGraph& a, const TopologyGraph& b) {
  return !a.Equals(b);
}

}  // namespace zonegraph

#endif  // ZONEGRAPH_TOPOLOGY_H_
