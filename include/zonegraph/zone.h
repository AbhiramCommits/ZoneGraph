// Copyright 2026 ZoneGraph Authors
//
// Zone domain type and validation.

#ifndef ZONEGRAPH_ZONE_H_
#define ZONEGRAPH_ZONE_H_

#include <optional>
#include <string>

#include "zonegraph/geo.h"
#include "zonegraph/status.h"

namespace zonegraph {

enum class ZoneType {
  kDelivery = 0,
  kCharge = 1,
  kPickup = 2,
};

// "DELIVERY" / "CHARGE" / "PICKUP". Never returns nullptr.
const char* ZoneTypeName(ZoneType type);
// Parses the case-insensitive names above. Returns nullopt for unknown input.
std::optional<ZoneType> ZoneTypeFromName(const std::string& name);

// Stable integer encoding used by the persistence backends. Returns nullopt
// for values outside the enum.
int ZoneTypeToInt(ZoneType type);
std::optional<ZoneType> ZoneTypeFromInt(int value);

struct Zone {
  std::string id;
  ZoneType type = ZoneType::kDelivery;
  LatLon location;
  int capacity = 0;      // concurrent missions the zone can accept (>= 0)
  int charge_slots = 0;  // physical charge slots (>= 1 for kCharge zones)
  bool active = true;

  friend bool operator==(const Zone& a, const Zone& b) {
    return a.id == b.id && a.type == b.type && a.location == b.location &&
           a.capacity == b.capacity && a.charge_slots == b.charge_slots &&
           a.active == b.active;
  }
  friend bool operator!=(const Zone& a, const Zone& b) { return !(a == b); }
};

// Validates id syntax, coordinate ranges and numeric invariants. On failure the
// returned Status is kInvalidArgument with a specific, testable message.
Status ValidateZone(const Zone& zone);

}  // namespace zonegraph

#endif  // ZONEGRAPH_ZONE_H_
