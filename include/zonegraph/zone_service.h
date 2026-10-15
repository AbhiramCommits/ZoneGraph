// Copyright 2026 ZoneGraph Authors
//
// ZoneService is the validating service layer that sits between the network
// API and a ZoneStore. It contains all the domain rules (coordinate validation,
// duplicate handling, radius query validation) so the store can stay dumb and
// the transport layer can stay thin.

#ifndef ZONEGRAPH_ZONE_SERVICE_H_
#define ZONEGRAPH_ZONE_SERVICE_H_

#include <optional>
#include <string>
#include <vector>

#include "zonegraph/status.h"
#include "zonegraph/zone.h"
#include "zonegraph/zone_store.h"

namespace zonegraph {

class ZoneService {
 public:
  explicit ZoneService(ZoneStore* store) : store_(store) {}

  // Validates then delegates. kInvalidArgument on bad payload, kAlreadyExists
  // on a duplicate id.
  StatusOr<Zone> CreateZone(const Zone& zone);
  StatusOr<Zone> GetZone(const std::string& id);
  // Validates then delegates. kNotFound when the id is absent.
  Status UpdateZone(const Zone& zone);
  Status DeleteZone(const std::string& id);

  StatusOr<std::vector<Zone>> ListZones(const std::optional<ZoneType>& type,
                                        const ListOptions& options = {});
  // Validates the center and radius, then delegates the spatial query and
  // filters by type when one is supplied.
  StatusOr<std::vector<Zone>> QueryRadius(LatLon center, double radius_m,
                                          const std::optional<ZoneType>& type,
                                          const ListOptions& options = {});

  Status UpsertNoFlyZone(const NoFlyPolygon& polygon);
  StatusOr<std::vector<NoFlyPolygon>> ListNoFlyZones();

  ZoneStore* store() const { return store_; }

 private:
  ZoneStore* store_;
};

}  // namespace zonegraph

#endif  // ZONEGRAPH_ZONE_SERVICE_H_
