// Copyright 2026 ZoneGraph Authors

#include "zonegraph/zone_service.h"

#include <cmath>

namespace zonegraph {

StatusOr<Zone> ZoneService::CreateZone(const Zone& zone) {
  const Status validation = ValidateZone(zone);
  if (!validation.ok()) return validation;
  const Status created = store_->Create(zone);
  if (!created.ok()) return created;
  return zone;
}

StatusOr<Zone> ZoneService::GetZone(const std::string& id) {
  if (id.empty()) {
    return Status::InvalidArgument("zone id must not be empty");
  }
  return store_->Get(id);
}

Status ZoneService::UpdateZone(const Zone& zone) {
  const Status validation = ValidateZone(zone);
  if (!validation.ok()) return validation;
  return store_->Update(zone);
}

Status ZoneService::DeleteZone(const std::string& id) {
  if (id.empty()) {
    return Status::InvalidArgument("zone id must not be empty");
  }
  return store_->Delete(id);
}

StatusOr<std::vector<Zone>> ZoneService::ListZones(
    const std::optional<ZoneType>& type, const ListOptions& options) {
  if (type.has_value()) {
    return store_->ListByType(*type, options);
  }
  return store_->ListAll(options);
}

StatusOr<std::vector<Zone>> ZoneService::QueryRadius(
    LatLon center, double radius_m, const std::optional<ZoneType>& type,
    const ListOptions& options) {
  if (!IsValid(center)) {
    return Status::InvalidArgument(
        "query center is out of range: lat must be in [-90,90] and lon in "
        "[-180,180] with no NaN");
  }
  if (std::isnan(radius_m) || radius_m <= 0.0) {
    return Status::InvalidArgument("radius_m must be a positive number");
  }
  auto zones = store_->ListWithinRadius(center, radius_m, options);
  if (!zones.ok()) return zones.status();
  if (!type.has_value()) return zones;
  std::vector<Zone> filtered;
  for (const Zone& zone : zones.value()) {
    if (zone.type == *type) filtered.push_back(zone);
  }
  return filtered;
}

Status ZoneService::UpsertNoFlyZone(const NoFlyPolygon& polygon) {
  if (polygon.id.empty()) {
    return Status::InvalidArgument("no-fly polygon id must not be empty");
  }
  if (polygon.polygon.vertices.size() < 3) {
    return Status::InvalidArgument(
        "no-fly polygon must have at least 3 vertices");
  }
  for (const LatLon& vertex : polygon.polygon.vertices) {
    if (!IsValid(vertex)) {
      return Status::InvalidArgument(
          "no-fly polygon vertex is out of range");
    }
  }
  return store_->UpsertNoFlyPolygon(polygon);
}

StatusOr<std::vector<NoFlyPolygon>> ZoneService::ListNoFlyZones() {
  return store_->ListNoFlyPolygons();
}

}  // namespace zonegraph
