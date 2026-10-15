// Copyright 2026 ZoneGraph Authors

#include "zonegraph/zone.h"

#include <algorithm>
#include <cctype>

namespace zonegraph {
namespace {

constexpr std::size_t kMaxIdLength = 128;

bool IsValidZoneId(const std::string& id) {
  if (id.empty() || id.size() > kMaxIdLength)
    return false;
  for (char c : id) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (std::isalnum(uc) || c == '-' || c == '_' || c == '.')
      continue;
    return false;
  }
  return true;
}

}  // namespace

const char* ZoneTypeName(ZoneType type) {
  switch (type) {
    case ZoneType::kDelivery:
      return "DELIVERY";
    case ZoneType::kCharge:
      return "CHARGE";
    case ZoneType::kPickup:
      return "PICKUP";
  }
  return "UNKNOWN";
}

std::optional<ZoneType> ZoneTypeFromName(const std::string& name) {
  std::string lower;
  lower.reserve(name.size());
  for (char c : name) {
    lower.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  if (lower == "delivery")
    return ZoneType::kDelivery;
  if (lower == "charge")
    return ZoneType::kCharge;
  if (lower == "pickup")
    return ZoneType::kPickup;
  return std::nullopt;
}

int ZoneTypeToInt(ZoneType type) {
  return static_cast<int>(type);
}

std::optional<ZoneType> ZoneTypeFromInt(int value) {
  switch (value) {
    case 0:
      return ZoneType::kDelivery;
    case 1:
      return ZoneType::kCharge;
    case 2:
      return ZoneType::kPickup;
    default:
      return std::nullopt;
  }
}

Status ValidateZone(const Zone& zone) {
  if (!IsValidZoneId(zone.id)) {
    return Status::InvalidArgument(
        "zone id must be non-empty, <= 128 chars, and contain only "
        "[A-Za-z0-9._-]");
  }
  if (!IsValid(zone.location)) {
    return Status::InvalidArgument(
        "zone location is out of range: lat must be in [-90,90] and lon in "
        "[-180,180] with no NaN");
  }
  if (zone.capacity < 0) {
    return Status::InvalidArgument("zone capacity must be >= 0");
  }
  if (zone.charge_slots < 0) {
    return Status::InvalidArgument("zone charge_slots must be >= 0");
  }
  if (zone.type == ZoneType::kCharge && zone.charge_slots < 1) {
    return Status::InvalidArgument(
        "CHARGE zones must declare at least one charge slot");
  }
  if (zone.type != ZoneType::kCharge && zone.charge_slots != 0) {
    return Status::InvalidArgument(
        "only CHARGE zones may declare charge slots");
  }
  return Status::Ok();
}

}  // namespace zonegraph
