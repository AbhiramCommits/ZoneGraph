// Copyright 2026 ZoneGraph Authors

#include "zonegraph/synthetic.h"

#include <cmath>
#include <iomanip>
#include <random>
#include <sstream>
#include <string>

namespace zonegraph {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kMetersPerDegreeLat = 6371000.0 * kPi / 180.0;

std::string ZeroPadded(int value, int width) {
  std::ostringstream os;
  os << std::setw(width) << std::setfill('0') << value;
  return os.str();
}

}  // namespace

SyntheticNetwork GenerateSyntheticNetwork(const SyntheticOptions& options) {
  SyntheticNetwork network;
  std::mt19937_64 rng(options.seed);

  const double side_km =
      options.side_km > 0.0 ? options.side_km
                            : 0.5 * std::sqrt(static_cast<double>(
                                        options.zone_count));
  const double half_lat = side_km / 2.0 / (kMetersPerDegreeLat / 1000.0);
  const double cos_lat = std::cos(options.center.lat * kPi / 180.0);
  const double half_lon =
      side_km / 2.0 / (kMetersPerDegreeLat / 1000.0 * std::max(0.01, cos_lat));

  std::uniform_real_distribution<double> lat_dist(options.center.lat - half_lat,
                                                  options.center.lat + half_lat);
  std::uniform_real_distribution<double> lon_dist(options.center.lon - half_lon,
                                                  options.center.lon + half_lon);
  std::uniform_real_distribution<double> unit(0.0, 1.0);
  std::uniform_int_distribution<int> capacity_dist(1, 5);
  std::uniform_int_distribution<int> slots_dist(1, 4);

  const int id_width = std::max(6, static_cast<int>(
                                      std::to_string(options.zone_count).size()));

  network.zones.reserve(static_cast<std::size_t>(options.zone_count));
  for (int i = 0; i < options.zone_count; ++i) {
    Zone zone;
    zone.id = "Z" + ZeroPadded(i, id_width);
    const double roll = unit(rng);
    if (roll < options.charge_fraction) {
      zone.type = ZoneType::kCharge;
      zone.charge_slots = slots_dist(rng);
    } else if (roll < options.charge_fraction + options.pickup_fraction) {
      zone.type = ZoneType::kPickup;
      zone.charge_slots = 0;
    } else {
      zone.type = ZoneType::kDelivery;
      zone.charge_slots = 0;
    }
    zone.location = {lat_dist(rng), lon_dist(rng)};
    zone.capacity = capacity_dist(rng);
    zone.active = unit(rng) >= options.inactive_fraction;
    network.zones.push_back(std::move(zone));
  }

  const double half_extent_deg =
      0.4 * options.max_range_m / kMetersPerDegreeLat;
  const double half_extent_lon_deg =
      0.4 * options.max_range_m /
      (kMetersPerDegreeLat * std::max(0.01, cos_lat));
  for (int i = 0; i < options.polygon_count; ++i) {
    NoFlyPolygon polygon;
    polygon.id = "NF-" + std::to_string(i + 1);
    const double lat = lat_dist(rng);
    const double lon = lon_dist(rng);
    polygon.polygon.vertices = {
        {lat - half_extent_deg, lon - half_extent_lon_deg},
        {lat - half_extent_deg, lon + half_extent_lon_deg},
        {lat + half_extent_deg, lon + half_extent_lon_deg},
        {lat + half_extent_deg, lon - half_extent_lon_deg}};
    network.polygons.push_back(std::move(polygon));
  }

  network.constraints.max_range_m = options.max_range_m;
  network.constraints.reserve_margin_m = options.reserve_margin_m;
  return network;
}

}  // namespace zonegraph
