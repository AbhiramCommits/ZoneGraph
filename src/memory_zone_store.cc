// Copyright 2026 ZoneGraph Authors

#include "zonegraph/memory_zone_store.h"

#include <algorithm>

namespace zonegraph {
namespace {

bool PassesFilter(const Zone& zone, const ListOptions& options) {
  return options.include_inactive || zone.active;
}

}  // namespace

Status MemoryZoneStore::Create(const Zone& zone) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (zones_.find(zone.id) != zones_.end()) {
    return Status::AlreadyExists("zone already exists: " + zone.id);
  }
  zones_.emplace(zone.id, zone);
  return Status::Ok();
}

StatusOr<Zone> MemoryZoneStore::Get(const std::string& id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = zones_.find(id);
  if (it == zones_.end()) {
    return Status::NotFound("no such zone: " + id);
  }
  return it->second;
}

Status MemoryZoneStore::Update(const Zone& zone) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = zones_.find(zone.id);
  if (it == zones_.end()) {
    return Status::NotFound("no such zone: " + zone.id);
  }
  it->second = zone;
  return Status::Ok();
}

Status MemoryZoneStore::Delete(const std::string& id) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = zones_.find(id);
  if (it == zones_.end()) {
    return Status::NotFound("no such zone: " + id);
  }
  it->second.active = false;  // soft delete
  return Status::Ok();
}

StatusOr<std::vector<Zone>> MemoryZoneStore::ListByType(
    ZoneType type, const ListOptions& options) const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<Zone> out;
  for (const auto& [id, zone] : zones_) {
    if (zone.type == type && PassesFilter(zone, options))
      out.push_back(zone);
  }
  return out;
}

StatusOr<std::vector<Zone>> MemoryZoneStore::ListAll(
    const ListOptions& options) const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<Zone> out;
  out.reserve(zones_.size());
  for (const auto& [id, zone] : zones_) {
    if (PassesFilter(zone, options))
      out.push_back(zone);
  }
  return out;
}

StatusOr<std::vector<Zone>> MemoryZoneStore::ListWithinRadius(
    LatLon center, double radius_m, const ListOptions& options) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const BoundingBox box = BoundingBoxAround(center, radius_m);
  std::vector<Zone> out;
  for (const auto& [id, zone] : zones_) {
    if (!PassesFilter(zone, options))
      continue;
    if (!BoundsContain(box, zone.location))
      continue;  // cheap prefilter
    if (HaversineMeters(center, zone.location) <= radius_m)
      out.push_back(zone);
  }
  return out;
}

Status MemoryZoneStore::UpsertNoFlyPolygon(const NoFlyPolygon& polygon) {
  std::lock_guard<std::mutex> lock(mutex_);
  polygons_[polygon.id] = polygon;
  return Status::Ok();
}

Status MemoryZoneStore::DeleteNoFlyPolygon(const std::string& id) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (polygons_.erase(id) == 0) {
    return Status::NotFound("no such no-fly polygon: " + id);
  }
  return Status::Ok();
}

StatusOr<std::vector<NoFlyPolygon>> MemoryZoneStore::ListNoFlyPolygons() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<NoFlyPolygon> out;
  out.reserve(polygons_.size());
  for (const auto& [id, polygon] : polygons_)
    out.push_back(polygon);
  return out;
}

}  // namespace zonegraph
