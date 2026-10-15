// Copyright 2026 ZoneGraph Authors

#include "zonegraph/topology.h"

#include <algorithm>
#include <cmath>
#include <deque>
#include <functional>
#include <queue>
#include <set>
#include <string>
#include <utility>

namespace zonegraph {
namespace {

constexpr double kPi = 3.14159265358979323846;
// Matches the sphere radius used by HaversineMeters.
constexpr double kMetersPerDegreeLat = 6371000.0 * kPi / 180.0;
constexpr double kEpsilon = 1e-9;
// Tiny per-charge-stop penalty so that, among equal-distance routes, the one
// with fewer charge stops wins. Expressed in metres; far below measurement
// resolution.
constexpr double kChargeStopPenalty = 1e-6;

}  // namespace

TopologyGraph::TopologyGraph(std::vector<Zone> zones,
                             std::vector<NoFlyPolygon> polygons,
                             EdgeConstraints constraints)
    : constraints_(constraints) {
  for (Zone& zone : zones) {
    zones_.emplace(zone.id, std::move(zone));
  }
  for (NoFlyPolygon& polygon : polygons) {
    polygons_.emplace(polygon.id, std::move(polygon));
  }
  Build();
}

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

bool TopologyGraph::CanConnect(const Zone& source,
                               const Zone& destination) const {
  if (source.id == destination.id)
    return false;
  if (!source.active || !destination.active)
    return false;
  if (destination.capacity <= 0)
    return false;

  const double distance =
      HaversineMeters(source.location, destination.location);
  if (distance > constraints_.max_range_m)
    return false;

  if (polygons_.empty())
    return true;
  const BoundingBox segment =
      BoundsOfSegment(source.location, destination.location);
  for (const auto& [id, polygon] : polygons_) {
    if (polygon.polygon.vertices.size() < 3)
      continue;
    if (!BoundsOverlap(segment, Bounds(polygon.polygon)))
      continue;
    if (SegmentIntersects(polygon.polygon, source.location,
                          destination.location)) {
      return false;
    }
  }
  return true;
}

void TopologyGraph::Build() {
  adjacency_.clear();
  for (const auto& [id, zone] : zones_)
    adjacency_[id];

  if (constraints_.max_range_m <= 0.0 || zones_.size() < 2)
    return;

  // Grid cells are sized so that a single cell edge spans at least
  // max_range_m metres at every latitude in the data set (5% safety margin).
  // That guarantees a pair within range always lands in the same or an
  // adjacent cell, so the 3x3 neighbourhood scan cannot miss an edge.
  double min_abs_cos = 1.0;
  for (const auto& [id, zone] : zones_) {
    const double c = std::fabs(std::cos(zone.location.lat * kPi / 180.0));
    min_abs_cos = std::min(min_abs_cos, c);
  }
  min_abs_cos = std::max(min_abs_cos, 0.01);
  const double cell_deg =
      1.05 * constraints_.max_range_m / (kMetersPerDegreeLat * min_abs_cos);

  using CellKey = std::pair<long long, long long>;
  auto cell_of = [cell_deg](LatLon p) -> CellKey {
    return {static_cast<long long>(std::floor(p.lon / cell_deg)),
            static_cast<long long>(std::floor(p.lat / cell_deg))};
  };

  std::map<CellKey, std::vector<std::string>> cells;
  for (const auto& [id, zone] : zones_) {
    cells[cell_of(zone.location)].push_back(id);
  }

  auto consider = [this](const std::string& a, const std::string& b) {
    const Zone& za = zones_.at(a);
    const Zone& zb = zones_.at(b);
    const double d = HaversineMeters(za.location, zb.location);
    if (CanConnect(za, zb))
      UpsertEdge(a, b, d);
    if (CanConnect(zb, za))
      UpsertEdge(b, a, d);
  };

  static const int kOffsets[5][2] = {{0, 0}, {0, 1}, {1, -1}, {1, 0}, {1, 1}};
  for (const auto& [key, ids] : cells) {
    for (const auto& offset : kOffsets) {
      const CellKey neighbour_key{key.first + offset[0],
                                  key.second + offset[1]};
      const auto it = cells.find(neighbour_key);
      if (offset[0] == 0 && offset[1] == 0) {
        for (std::size_t i = 0; i < ids.size(); ++i) {
          for (std::size_t j = i + 1; j < ids.size(); ++j) {
            consider(ids[i], ids[j]);
          }
        }
      } else if (it != cells.end()) {
        for (const std::string& a : ids) {
          for (const std::string& b : it->second)
            consider(a, b);
        }
      }
    }
  }
}

void TopologyGraph::RebuildAll() {
  Build();
}

// ---------------------------------------------------------------------------
// Edge maintenance helpers
// ---------------------------------------------------------------------------

void TopologyGraph::UpsertEdge(const std::string& from_id,
                               const std::string& to_id, double distance_m) {
  auto& neighbours = adjacency_[from_id];
  const auto it = std::lower_bound(
      neighbours.begin(), neighbours.end(), to_id,
      [](const Neighbor& n, const std::string& id) { return n.zone_id < id; });
  if (it != neighbours.end() && it->zone_id == to_id) {
    it->distance_m = distance_m;
    return;
  }
  neighbours.insert(it, Neighbor{to_id, distance_m});
}

void TopologyGraph::EraseEdge(const std::string& from_id,
                              const std::string& to_id) {
  const auto adj_it = adjacency_.find(from_id);
  if (adj_it == adjacency_.end())
    return;
  auto& neighbours = adj_it->second;
  const auto it = std::lower_bound(
      neighbours.begin(), neighbours.end(), to_id,
      [](const Neighbor& n, const std::string& id) { return n.zone_id < id; });
  if (it != neighbours.end() && it->zone_id == to_id) {
    neighbours.erase(it);
  }
}

void TopologyGraph::EraseEdgesTouching(const std::string& id) {
  adjacency_.erase(id);
  for (auto& [from, neighbours] : adjacency_) {
    const auto it =
        std::lower_bound(neighbours.begin(), neighbours.end(), id,
                         [](const Neighbor& n, const std::string& other) {
                           return n.zone_id < other;
                         });
    if (it != neighbours.end() && it->zone_id == id) {
      neighbours.erase(it);
    }
  }
}

void TopologyGraph::ReconnectZone(const std::string& id) {
  const auto self = zones_.find(id);
  if (self == zones_.end())
    return;
  adjacency_[id];
  for (const auto& [other_id, other] : zones_) {
    if (other_id == id)
      continue;
    const double d = HaversineMeters(self->second.location, other.location);
    if (CanConnect(self->second, other))
      UpsertEdge(id, other_id, d);
    if (CanConnect(other, self->second))
      UpsertEdge(other_id, id, d);
  }
}

// ---------------------------------------------------------------------------
// Incremental maintenance
// ---------------------------------------------------------------------------

Status TopologyGraph::AddZone(const Zone& zone) {
  if (zones_.find(zone.id) != zones_.end()) {
    return Status::AlreadyExists("zone already exists: " + zone.id);
  }
  zones_.emplace(zone.id, zone);
  ReconnectZone(zone.id);
  return Status::Ok();
}

Status TopologyGraph::RemoveZone(const std::string& id) {
  const auto it = zones_.find(id);
  if (it == zones_.end()) {
    return Status::NotFound("no such zone: " + id);
  }
  EraseEdgesTouching(id);
  zones_.erase(it);
  return Status::Ok();
}

Status TopologyGraph::UpdateZone(const Zone& zone) {
  const auto it = zones_.find(zone.id);
  if (it == zones_.end()) {
    return Status::NotFound("no such zone: " + zone.id);
  }
  EraseEdgesTouching(zone.id);
  adjacency_[zone.id];
  zones_[zone.id] = zone;
  ReconnectZone(zone.id);
  return Status::Ok();
}

Status TopologyGraph::AddNoFlyPolygon(const NoFlyPolygon& polygon) {
  polygons_[polygon.id] = polygon;
  if (polygon.polygon.vertices.size() < 3)
    return Status::Ok();
  // Adding a polygon can only remove edges, so filter each adjacency list.
  for (auto& [from_id, neighbours] : adjacency_) {
    const Zone& from = zones_.at(from_id);
    neighbours.erase(std::remove_if(neighbours.begin(), neighbours.end(),
                                    [&](const Neighbor& n) {
                                      const Zone& to = zones_.at(n.zone_id);
                                      return SegmentIntersects(polygon.polygon,
                                                               from.location,
                                                               to.location);
                                    }),
                     neighbours.end());
  }
  return Status::Ok();
}

Status TopologyGraph::RemoveNoFlyPolygon(const std::string& id) {
  const auto it = polygons_.find(id);
  if (it == polygons_.end()) {
    return Status::NotFound("no such no-fly polygon: " + id);
  }
  const Polygon polygon = it->second.polygon;
  polygons_.erase(it);

  if (constraints_.max_range_m <= 0.0)
    return Status::Ok();

  // Removing a polygon can only add edges, and only for pairs whose segment
  // passes through the removed polygon's bounding box. Recompute exactly the
  // ordered pairs that could be affected.
  double min_abs_cos = 1.0;
  for (const auto& [zone_id, zone] : zones_) {
    min_abs_cos = std::min(
        min_abs_cos, std::fabs(std::cos(zone.location.lat * kPi / 180.0)));
  }
  min_abs_cos = std::max(min_abs_cos, 0.01);
  const double pad_lat = 1.05 * constraints_.max_range_m / kMetersPerDegreeLat;
  const double pad_lon =
      1.05 * constraints_.max_range_m / (kMetersPerDegreeLat * min_abs_cos);
  BoundingBox box = Bounds(polygon);
  box.min_lat -= pad_lat;
  box.max_lat += pad_lat;
  box.min_lon -= pad_lon;
  box.max_lon += pad_lon;

  std::vector<std::string> candidates;
  for (const auto& [zone_id, zone] : zones_) {
    if (BoundsContain(box, zone.location))
      candidates.push_back(zone_id);
  }

  for (const std::string& a : candidates) {
    for (const std::string& b : candidates) {
      if (a == b)
        continue;
      const Zone& za = zones_.at(a);
      const Zone& zb = zones_.at(b);
      const double d = HaversineMeters(za.location, zb.location);
      if (CanConnect(za, zb)) {
        UpsertEdge(a, b, d);
      } else {
        EraseEdge(a, b);
      }
    }
  }
  return Status::Ok();
}

// ---------------------------------------------------------------------------
// Queries
// ---------------------------------------------------------------------------

bool TopologyGraph::HasZone(const std::string& id) const {
  return zones_.find(id) != zones_.end();
}

bool TopologyGraph::HasEdge(const std::string& from_id,
                            const std::string& to_id) const {
  const auto it = adjacency_.find(from_id);
  if (it == adjacency_.end())
    return false;
  const auto found = std::lower_bound(
      it->second.begin(), it->second.end(), to_id,
      [](const Neighbor& n, const std::string& id) { return n.zone_id < id; });
  return found != it->second.end() && found->zone_id == to_id;
}

std::size_t TopologyGraph::EdgeCount() const {
  std::size_t count = 0;
  for (const auto& [id, neighbours] : adjacency_)
    count += neighbours.size();
  return count;
}

StatusOr<std::vector<Neighbor>> TopologyGraph::Neighbors(
    const std::string& id) const {
  const auto it = adjacency_.find(id);
  if (it == adjacency_.end()) {
    return Status::NotFound("no such zone: " + id);
  }
  return it->second;
}

std::string TopologyGraph::ExplainNoRoute(const std::string& from_id,
                                          const std::string& to_id) const {
  const Zone& a = zones_.at(from_id);
  const Zone& b = zones_.at(to_id);
  const double direct = HaversineMeters(a.location, b.location);
  if (direct > constraints_.max_range_m) {
    return "no route from '" + from_id + "' to '" + to_id +
           "': direct distance " +
           std::to_string(static_cast<long long>(direct)) +
           " m exceeds max_range_m " +
           std::to_string(static_cast<long long>(constraints_.max_range_m)) +
           " m";
  }
  const BoundingBox segment = BoundsOfSegment(a.location, b.location);
  for (const auto& [id, polygon] : polygons_) {
    if (polygon.polygon.vertices.size() < 3)
      continue;
    if (!BoundsOverlap(segment, Bounds(polygon.polygon)))
      continue;
    if (SegmentIntersects(polygon.polygon, a.location, b.location)) {
      return "no route from '" + from_id + "' to '" + to_id +
             "': direct segment blocked by no-fly polygon " + id;
    }
  }
  return "no route from '" + from_id + "' to '" + to_id +
         "': graph disconnected";
}

StatusOr<Path> TopologyGraph::ShortestPath(const std::string& from_id,
                                           const std::string& to_id) const {
  if (!HasZone(from_id))
    return Status::NotFound("no such zone: " + from_id);
  if (!HasZone(to_id))
    return Status::NotFound("no such zone: " + to_id);
  if (from_id == to_id) {
    Path path;
    path.zone_ids = {from_id};
    return path;
  }

  using Entry = std::pair<double, std::string>;
  std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> queue;
  std::unordered_map<std::string, double> best;
  std::unordered_map<std::string, std::string> previous;

  best[from_id] = 0.0;
  queue.emplace(0.0, from_id);

  while (!queue.empty()) {
    const auto [distance, current] = queue.top();
    queue.pop();
    const auto known = best.find(current);
    if (known != best.end() && distance > known->second + kEpsilon)
      continue;
    if (current == to_id)
      break;

    const auto it = adjacency_.find(current);
    if (it == adjacency_.end())
      continue;
    for (const Neighbor& neighbour : it->second) {
      const double candidate = distance + neighbour.distance_m;
      const auto found = best.find(neighbour.zone_id);
      if (found == best.end() || candidate < found->second - kEpsilon) {
        best[neighbour.zone_id] = candidate;
        previous[neighbour.zone_id] = current;
        queue.emplace(candidate, neighbour.zone_id);
      }
    }
  }

  const auto goal = best.find(to_id);
  if (goal == best.end()) {
    return Status::NotFound(ExplainNoRoute(from_id, to_id));
  }
  std::vector<std::string> ids;
  for (std::string cursor = to_id;; cursor = previous.at(cursor)) {
    ids.push_back(cursor);
    if (cursor == from_id)
      break;
  }
  std::reverse(ids.begin(), ids.end());
  Path path;
  path.zone_ids = std::move(ids);
  path.total_distance_m = goal->second;
  return path;
}

namespace {

// A label in the (zone, remaining_range) state-space search.
struct ChargeLabel {
  double cost = 0.0;       // distance + stop penalty (search key)
  double distance = 0.0;   // real travelled distance
  double remaining = 0.0;  // range left in the battery on arrival
  int stops = 0;
  bool recharged = false;  // this label arrived by refilling at `zone`
  std::string zone;
  int parent = -1;
};

}  // namespace

StatusOr<Path> TopologyGraph::FeasiblePathWithCharging(
    const std::string& from_id, const std::string& to_id,
    double vehicle_range_m) const {
  if (!HasZone(from_id))
    return Status::NotFound("no such zone: " + from_id);
  if (!HasZone(to_id))
    return Status::NotFound("no such zone: " + to_id);
  if (std::isnan(vehicle_range_m) || vehicle_range_m <= 0.0) {
    return Status::InvalidArgument("vehicle_range_m must be a positive number");
  }
  if (from_id == to_id) {
    Path path;
    path.zone_ids = {from_id};
    return path;
  }

  const double margin = constraints_.reserve_margin_m;
  std::deque<ChargeLabel> labels;
  std::unordered_map<std::string, std::vector<int>> settled;

  using QEntry = std::pair<double, int>;
  std::priority_queue<QEntry, std::vector<QEntry>, std::greater<QEntry>> queue;

  auto push_label = [&](const std::string& zone, double distance,
                        double remaining, int stops, bool recharged,
                        int parent) {
    ChargeLabel label;
    label.zone = zone;
    label.distance = distance;
    label.remaining = remaining;
    label.stops = stops;
    label.recharged = recharged;
    label.parent = parent;
    label.cost = distance + kChargeStopPenalty * static_cast<double>(stops);
    labels.push_back(std::move(label));
    queue.emplace(labels.back().cost, static_cast<int>(labels.size()) - 1);
  };

  push_label(from_id, 0.0, vehicle_range_m, 0, false, -1);

  int goal = -1;
  while (!queue.empty()) {
    const auto [cost, index] = queue.top();
    queue.pop();
    if (cost > labels[static_cast<std::size_t>(index)].cost + 1e-12)
      continue;

    const ChargeLabel& label = labels[static_cast<std::size_t>(index)];
    bool dominated = false;
    for (int settled_index : settled[label.zone]) {
      const ChargeLabel& other =
          labels[static_cast<std::size_t>(settled_index)];
      if (other.cost <= label.cost + 1e-12 &&
          other.remaining >= label.remaining - kEpsilon) {
        dominated = true;
        break;
      }
    }
    if (dominated)
      continue;
    settled[label.zone].push_back(index);

    if (label.zone == to_id) {
      goal = index;
      break;
    }

    const auto it = adjacency_.find(label.zone);
    if (it == adjacency_.end())
      continue;
    for (const Neighbor& neighbour : it->second) {
      const double need = neighbour.distance_m + margin;
      if (label.remaining + kEpsilon < need)
        continue;
      const double arrived =
          std::max(0.0, label.remaining - neighbour.distance_m);
      push_label(neighbour.zone_id, label.distance + neighbour.distance_m,
                 arrived, label.stops, false, index);
      if (zones_.at(neighbour.zone_id).type == ZoneType::kCharge) {
        push_label(neighbour.zone_id, label.distance + neighbour.distance_m,
                   vehicle_range_m, label.stops + 1, true, index);
      }
    }
  }

  if (goal < 0) {
    return Status::NotFound(
        "no feasible path from '" + from_id + "' to '" + to_id +
        "' within vehicle range " +
        std::to_string(static_cast<long long>(vehicle_range_m)) + " m");
  }

  std::vector<std::string> ids;
  std::vector<std::string> charge_zone_ids;
  int cursor = goal;
  while (cursor >= 0) {
    const ChargeLabel& label = labels[static_cast<std::size_t>(cursor)];
    ids.push_back(label.zone);
    if (label.recharged)
      charge_zone_ids.push_back(label.zone);
    cursor = label.parent;
  }
  std::reverse(ids.begin(), ids.end());
  std::reverse(charge_zone_ids.begin(), charge_zone_ids.end());
  const ChargeLabel& final_label = labels[static_cast<std::size_t>(goal)];
  Path path;
  path.zone_ids = std::move(ids);
  path.total_distance_m = final_label.distance;
  path.charge_stops = final_label.stops;
  path.charge_zone_ids = std::move(charge_zone_ids);
  return path;
}

std::size_t TopologyGraph::ComponentCount() const {
  std::unordered_map<std::string, std::size_t> index;
  std::vector<std::string> ids;
  ids.reserve(zones_.size());
  for (const auto& [id, zone] : zones_) {
    index[id] = ids.size();
    ids.push_back(id);
  }
  std::vector<std::size_t> parent(ids.size());
  for (std::size_t i = 0; i < parent.size(); ++i)
    parent[i] = i;

  std::function<std::size_t(std::size_t)> find_root = [&](std::size_t x) {
    while (parent[x] != x) {
      parent[x] = parent[parent[x]];
      x = parent[x];
    }
    return x;
  };
  for (const auto& [from, neighbours] : adjacency_) {
    for (const Neighbor& n : neighbours) {
      const auto a = index.find(from);
      const auto b = index.find(n.zone_id);
      if (a == index.end() || b == index.end())
        continue;
      const std::size_t ra = find_root(a->second);
      const std::size_t rb = find_root(b->second);
      if (ra != rb)
        parent[ra] = rb;
    }
  }
  std::size_t components = 0;
  for (std::size_t i = 0; i < parent.size(); ++i) {
    if (find_root(i) == i)
      ++components;
  }
  return components;
}

TopologySummary TopologyGraph::Summary() const {
  TopologySummary summary;
  summary.zone_count = zones_.size();
  for (const auto& [id, zone] : zones_) {
    if (zone.active)
      ++summary.active_zone_count;
  }
  summary.edge_count = EdgeCount();
  summary.component_count = ComponentCount();
  summary.no_fly_polygon_count = polygons_.size();
  summary.average_degree = zones_.empty()
                               ? 0.0
                               : static_cast<double>(summary.edge_count) /
                                     static_cast<double>(zones_.size());
  summary.max_range_m = constraints_.max_range_m;
  summary.reserve_margin_m = constraints_.reserve_margin_m;
  return summary;
}

bool TopologyGraph::Equals(const TopologyGraph& other) const {
  if (constraints_.max_range_m != other.constraints_.max_range_m)
    return false;
  if (constraints_.reserve_margin_m != other.constraints_.reserve_margin_m) {
    return false;
  }
  if (zones_.size() != other.zones_.size())
    return false;
  for (const auto& [id, zone] : zones_) {
    const auto it = other.zones_.find(id);
    if (it == other.zones_.end() || !(it->second == zone))
      return false;
  }
  if (polygons_.size() != other.polygons_.size())
    return false;
  for (const auto& [id, polygon] : polygons_) {
    const auto it = other.polygons_.find(id);
    if (it == other.polygons_.end() || !(it->second == polygon))
      return false;
  }
  if (adjacency_.size() != other.adjacency_.size())
    return false;
  for (const auto& [id, neighbours] : adjacency_) {
    const auto it = other.adjacency_.find(id);
    if (it == other.adjacency_.end())
      return false;
    if (it->second.size() != neighbours.size())
      return false;
    for (std::size_t i = 0; i < neighbours.size(); ++i) {
      if (!(it->second[i] == neighbours[i]))
        return false;
    }
  }
  return true;
}

}  // namespace zonegraph
