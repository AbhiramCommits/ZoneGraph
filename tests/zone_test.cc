// Copyright 2026 ZoneGraph Authors
//
// Tests for the Zone domain type and its validation rules.

#include "zonegraph/zone.h"

#include <gtest/gtest.h>

#include <cmath>

namespace zonegraph {
namespace {

Zone MakeValidZone() {
  Zone z;
  z.id = "zone-1";
  z.type = ZoneType::kDelivery;
  z.location = {37.7749, -122.4194};
  z.capacity = 3;
  z.charge_slots = 0;
  z.active = true;
  return z;
}

TEST(ZoneTypeTest, NamesRoundTrip) {
  EXPECT_EQ(std::string(ZoneTypeName(ZoneType::kDelivery)), "DELIVERY");
  EXPECT_EQ(std::string(ZoneTypeName(ZoneType::kCharge)), "CHARGE");
  EXPECT_EQ(std::string(ZoneTypeName(ZoneType::kPickup)), "PICKUP");
  EXPECT_EQ(ZoneTypeFromName("delivery"), ZoneType::kDelivery);
  EXPECT_EQ(ZoneTypeFromName("CHARGE"), ZoneType::kCharge);
  EXPECT_EQ(ZoneTypeFromName("Pickup"), ZoneType::kPickup);
  EXPECT_FALSE(ZoneTypeFromName("hangar").has_value());
}

TEST(ValidateZoneTest, AcceptsValidZone) {
  EXPECT_TRUE(ValidateZone(MakeValidZone()).ok());
}

TEST(ValidateZoneTest, RejectsEmptyId) {
  Zone z = MakeValidZone();
  z.id = "";
  const Status s = ValidateZone(z);
  EXPECT_EQ(s.code(), StatusCode::kInvalidArgument);
  EXPECT_NE(s.message().find("id"), std::string::npos);
}

TEST(ValidateZoneTest, RejectsIdWithIllegalCharacters) {
  Zone z = MakeValidZone();
  z.id = "bad id!";
  EXPECT_EQ(ValidateZone(z).code(), StatusCode::kInvalidArgument);
}

TEST(ValidateZoneTest, RejectsTooLongId) {
  Zone z = MakeValidZone();
  z.id = std::string(200, 'a');
  EXPECT_EQ(ValidateZone(z).code(), StatusCode::kInvalidArgument);
}

TEST(ValidateZoneTest, RejectsBadCoordinates) {
  {
    Zone z = MakeValidZone();
    z.location = {91.0, 0.0};
    const Status s = ValidateZone(z);
    EXPECT_EQ(s.code(), StatusCode::kInvalidArgument);
    EXPECT_NE(s.message().find("lat"), std::string::npos);
  }
  {
    Zone z = MakeValidZone();
    z.location = {0.0, -181.0};
    EXPECT_EQ(ValidateZone(z).code(), StatusCode::kInvalidArgument);
  }
  {
    Zone z = MakeValidZone();
    z.location = {std::nan(""), 0.0};
    EXPECT_EQ(ValidateZone(z).code(), StatusCode::kInvalidArgument);
  }
}

TEST(ValidateZoneTest, RejectsNegativeCounters) {
  {
    Zone z = MakeValidZone();
    z.capacity = -1;
    EXPECT_EQ(ValidateZone(z).code(), StatusCode::kInvalidArgument);
  }
  {
    Zone z = MakeValidZone();
    z.charge_slots = -1;
    EXPECT_EQ(ValidateZone(z).code(), StatusCode::kInvalidArgument);
  }
}

TEST(ValidateZoneTest, ChargeZoneRequiresSlots) {
  Zone z = MakeValidZone();
  z.type = ZoneType::kCharge;
  z.charge_slots = 0;
  EXPECT_EQ(ValidateZone(z).code(), StatusCode::kInvalidArgument);

  z.charge_slots = 2;
  EXPECT_TRUE(ValidateZone(z).ok());
}

TEST(ValidateZoneTest, NonChargeZoneMustNotDeclareSlots) {
  Zone z = MakeValidZone();
  z.type = ZoneType::kPickup;
  z.charge_slots = 1;
  EXPECT_EQ(ValidateZone(z).code(), StatusCode::kInvalidArgument);
}

TEST(StatusTest, ToStringAndComparison) {
  EXPECT_EQ(Status::Ok().ToString(), "OK");
  const Status s = Status::NotFound("no such zone: z9");
  EXPECT_EQ(s.code(), StatusCode::kNotFound);
  EXPECT_EQ(s.ToString(), "NOT_FOUND: no such zone: z9");
  EXPECT_EQ(StatusCodeName(s.code()), std::string("NOT_FOUND"));
}

TEST(StatusOrTest, ValueAndError) {
  StatusOr<int> ok(42);
  ASSERT_TRUE(ok.ok());
  EXPECT_EQ(ok.value(), 42);
  EXPECT_EQ(ok.ValueOr(0), 42);

  StatusOr<int> err(Status::Conflict("boom"));
  EXPECT_FALSE(err.ok());
  EXPECT_EQ(err.code(), StatusCode::kConflict);
  EXPECT_EQ(err.message(), "boom");
  EXPECT_EQ(err.ValueOr(7), 7);
}

}  // namespace
}  // namespace zonegraph
