// Copyright 2026 ZoneGraph Authors

#include "zonegraph/grpc_service.h"

#include <string>

namespace zonegraph {
namespace {

v1::ZoneType ToProtoType(ZoneType type) {
  switch (type) {
    case ZoneType::kDelivery:
      return v1::ZONE_TYPE_DELIVERY;
    case ZoneType::kCharge:
      return v1::ZONE_TYPE_CHARGE;
    case ZoneType::kPickup:
      return v1::ZONE_TYPE_PICKUP;
  }
  return v1::ZONE_TYPE_UNSPECIFIED;
}

bool ToDomainType(v1::ZoneType type, ZoneType* out) {
  switch (type) {
    case v1::ZONE_TYPE_DELIVERY:
      *out = ZoneType::kDelivery;
      return true;
    case v1::ZONE_TYPE_CHARGE:
      *out = ZoneType::kCharge;
      return true;
    case v1::ZONE_TYPE_PICKUP:
      *out = ZoneType::kPickup;
      return true;
    default:
      return false;
  }
}

v1::MissionState ToProtoState(MissionState state) {
  switch (state) {
    case MissionState::kRequested:
      return v1::MISSION_STATE_REQUESTED;
    case MissionState::kReserved:
      return v1::MISSION_STATE_RESERVED;
    case MissionState::kExecuting:
      return v1::MISSION_STATE_EXECUTING;
    case MissionState::kComplete:
      return v1::MISSION_STATE_COMPLETE;
    case MissionState::kFailed:
      return v1::MISSION_STATE_FAILED;
    case MissionState::kCancelled:
      return v1::MISSION_STATE_CANCELLED;
  }
  return v1::MISSION_STATE_UNSPECIFIED;
}

void SetProtoPath(const Path& path, v1::Path* out) {
  for (const std::string& id : path.zone_ids)
    out->add_zone_ids(id);
  out->set_total_distance_m(path.total_distance_m);
  out->set_charge_stops(path.charge_stops);
  for (const std::string& id : path.charge_zone_ids) {
    out->add_charge_zone_ids(id);
  }
}

void SetProtoMission(const Mission& mission, v1::Mission* out) {
  out->set_id(mission.id);
  out->set_idempotency_key(mission.idempotency_key);
  out->set_state(ToProtoState(mission.state));
  out->set_vehicle_id(mission.vehicle_id);
  out->set_charge_zone_id(mission.charge_zone_id);
  out->set_from_zone_id(mission.from_zone_id);
  out->set_to_zone_id(mission.to_zone_id);
  out->set_vehicle_range_m(mission.vehicle_range_m);
  SetProtoPath(mission.path, out->mutable_path());
}

}  // namespace

grpc::Status ToGrpcStatus(const Status& status) {
  if (status.ok())
    return grpc::Status::OK;
  grpc::StatusCode code = grpc::StatusCode::UNKNOWN;
  switch (status.code()) {
    case StatusCode::kOk:
      return grpc::Status::OK;
    case StatusCode::kInvalidArgument:
      code = grpc::StatusCode::INVALID_ARGUMENT;
      break;
    case StatusCode::kNotFound:
      code = grpc::StatusCode::NOT_FOUND;
      break;
    case StatusCode::kAlreadyExists:
      code = grpc::StatusCode::ALREADY_EXISTS;
      break;
    case StatusCode::kConflict:
      code = grpc::StatusCode::ABORTED;
      break;
    case StatusCode::kFailedPrecondition:
      code = grpc::StatusCode::FAILED_PRECONDITION;
      break;
    case StatusCode::kInternal:
      code = grpc::StatusCode::INTERNAL;
      break;
  }
  return grpc::Status(code, status.message());
}

v1::Zone ToProtoZone(const Zone& zone) {
  v1::Zone out;
  out.set_id(zone.id);
  out.set_type(ToProtoType(zone.type));
  out.mutable_location()->set_lat(zone.location.lat);
  out.mutable_location()->set_lon(zone.location.lon);
  out.set_capacity(zone.capacity);
  out.set_charge_slots(zone.charge_slots);
  out.set_active(zone.active);
  return out;
}

bool FromProtoZone(const v1::Zone& proto, Zone* out, Status* error) {
  if (proto.id().empty()) {
    *error = Status::InvalidArgument("zone.id must not be empty");
    return false;
  }
  ZoneType type;
  if (!ToDomainType(proto.type(), &type)) {
    *error =
        Status::InvalidArgument("zone.type must be DELIVERY, CHARGE or PICKUP");
    return false;
  }
  out->id = proto.id();
  out->type = type;
  out->location = {proto.location().lat(), proto.location().lon()};
  out->capacity = proto.capacity();
  out->charge_slots = proto.charge_slots();
  out->active = proto.active();
  return true;
}

// ---------------------------------------------------------------------------
// ZoneService
// ---------------------------------------------------------------------------

grpc::Status ZoneServiceGrpc::CreateZone(grpc::ServerContext*,
                                         const v1::CreateZoneRequest* request,
                                         v1::CreateZoneResponse* response) {
  if (!request->has_zone()) {
    return ToGrpcStatus(Status::InvalidArgument("zone is required"));
  }
  Zone zone;
  Status error;
  if (!FromProtoZone(request->zone(), &zone, &error)) {
    return ToGrpcStatus(error);
  }
  const std::lock_guard<std::mutex> lock(write_mutex_);
  auto created = context_.zone_service->CreateZone(zone);
  if (!created.ok())
    return ToGrpcStatus(created.status());
  if (context_.graph != nullptr) {
    const Status applied = context_.graph->AddZone(created.value());
    if (!applied.ok() && applied.code() != StatusCode::kAlreadyExists) {
      return ToGrpcStatus(applied);
    }
  }
  if (context_.allocator != nullptr && created->type == ZoneType::kCharge) {
    context_.allocator->SetChargeSlots(created->id, created->charge_slots);
  }
  *response->mutable_zone() = ToProtoZone(created.value());
  return grpc::Status::OK;
}

grpc::Status ZoneServiceGrpc::GetZone(grpc::ServerContext*,
                                      const v1::GetZoneRequest* request,
                                      v1::GetZoneResponse* response) {
  auto zone = context_.zone_service->GetZone(request->id());
  if (!zone.ok())
    return ToGrpcStatus(zone.status());
  *response->mutable_zone() = ToProtoZone(zone.value());
  return grpc::Status::OK;
}

grpc::Status ZoneServiceGrpc::UpdateZone(grpc::ServerContext*,
                                         const v1::UpdateZoneRequest* request,
                                         v1::UpdateZoneResponse* response) {
  if (!request->has_zone()) {
    return ToGrpcStatus(Status::InvalidArgument("zone is required"));
  }
  Zone zone;
  Status error;
  if (!FromProtoZone(request->zone(), &zone, &error)) {
    return ToGrpcStatus(error);
  }
  const std::lock_guard<std::mutex> lock(write_mutex_);
  const Status updated = context_.zone_service->UpdateZone(zone);
  if (!updated.ok())
    return ToGrpcStatus(updated);
  if (context_.graph != nullptr) {
    const Status applied = context_.graph->UpdateZone(zone);
    if (!applied.ok() && applied.code() != StatusCode::kNotFound) {
      return ToGrpcStatus(applied);
    }
  }
  if (context_.allocator != nullptr && zone.type == ZoneType::kCharge) {
    context_.allocator->SetChargeSlots(zone.id, zone.charge_slots);
  }
  *response->mutable_zone() = ToProtoZone(zone);
  return grpc::Status::OK;
}

grpc::Status ZoneServiceGrpc::DeleteZone(grpc::ServerContext*,
                                         const v1::DeleteZoneRequest* request,
                                         v1::DeleteZoneResponse*) {
  const std::lock_guard<std::mutex> lock(write_mutex_);
  const Status deleted = context_.zone_service->DeleteZone(request->id());
  if (!deleted.ok())
    return ToGrpcStatus(deleted);
  // Delete is a soft delete, so mirror the inactive flag into the graph.
  if (context_.graph != nullptr) {
    auto zone = context_.zone_service->GetZone(request->id());
    if (zone.ok())
      context_.graph->UpdateZone(zone.value());
  }
  return grpc::Status::OK;
}

grpc::Status ZoneServiceGrpc::ListZones(grpc::ServerContext*,
                                        const v1::ListZonesRequest* request,
                                        v1::ListZonesResponse* response) {
  ListOptions options;
  options.include_inactive = request->include_inactive();

  std::optional<ZoneType> type;
  if (request->has_type() && request->type() != v1::ZONE_TYPE_UNSPECIFIED) {
    ZoneType parsed;
    if (!ToDomainType(request->type(), &parsed)) {
      return ToGrpcStatus(Status::InvalidArgument("unknown zone type"));
    }
    type = parsed;
  }

  StatusOr<std::vector<Zone>> zones = [&]() {
    if (request->has_center()) {
      const double radius = request->has_radius_m() ? request->radius_m() : 0.0;
      return context_.zone_service->QueryRadius(
          {request->center().lat(), request->center().lon()}, radius, type,
          options);
    }
    return context_.zone_service->ListZones(type, options);
  }();

  if (!zones.ok())
    return ToGrpcStatus(zones.status());
  for (const Zone& zone : zones.value()) {
    *response->add_zones() = ToProtoZone(zone);
  }
  return grpc::Status::OK;
}

grpc::Status ZoneServiceGrpc::UpsertNoFlyZone(
    grpc::ServerContext*, const v1::UpsertNoFlyZoneRequest* request,
    v1::UpsertNoFlyZoneResponse*) {
  if (!request->has_no_fly_zone()) {
    return ToGrpcStatus(Status::InvalidArgument("no_fly_zone is required"));
  }
  NoFlyPolygon polygon;
  polygon.id = request->no_fly_zone().id();
  for (const v1::LatLon& vertex : request->no_fly_zone().vertices()) {
    polygon.polygon.vertices.push_back({vertex.lat(), vertex.lon()});
  }
  const std::lock_guard<std::mutex> lock(write_mutex_);
  const Status stored = context_.zone_service->UpsertNoFlyZone(polygon);
  if (!stored.ok())
    return ToGrpcStatus(stored);
  if (context_.graph != nullptr) {
    const Status applied = context_.graph->AddNoFlyPolygon(polygon);
    if (!applied.ok())
      return ToGrpcStatus(applied);
  }
  return grpc::Status::OK;
}

grpc::Status ZoneServiceGrpc::ListNoFlyZones(
    grpc::ServerContext*, const v1::ListNoFlyZonesRequest*,
    v1::ListNoFlyZonesResponse* response) {
  auto polygons = context_.zone_service->ListNoFlyZones();
  if (!polygons.ok())
    return ToGrpcStatus(polygons.status());
  for (const NoFlyPolygon& polygon : polygons.value()) {
    v1::NoFlyZone* out = response->add_no_fly_zones();
    out->set_id(polygon.id);
    for (const LatLon& vertex : polygon.polygon.vertices) {
      v1::LatLon* point = out->add_vertices();
      point->set_lat(vertex.lat);
      point->set_lon(vertex.lon);
    }
  }
  return grpc::Status::OK;
}

// ---------------------------------------------------------------------------
// TopologyService
// ---------------------------------------------------------------------------

grpc::Status TopologyServiceGrpc::GetPath(grpc::ServerContext*,
                                          const v1::GetPathRequest* request,
                                          v1::GetPathResponse* response) {
  if (context_.graph == nullptr) {
    return ToGrpcStatus(Status::FailedPrecondition("topology unavailable"));
  }
  StatusOr<Path> path = [&]() {
    if (request->has_vehicle_range_m()) {
      return context_.graph->FeasiblePathWithCharging(
          request->from_zone_id(), request->to_zone_id(),
          request->vehicle_range_m());
    }
    return context_.graph->ShortestPath(request->from_zone_id(),
                                        request->to_zone_id());
  }();
  if (!path.ok())
    return ToGrpcStatus(path.status());
  SetProtoPath(path.value(), response->mutable_path());
  return grpc::Status::OK;
}

grpc::Status TopologyServiceGrpc::GetTopologySummary(
    grpc::ServerContext*, const v1::GetTopologySummaryRequest*,
    v1::GetTopologySummaryResponse* response) {
  if (context_.graph == nullptr) {
    return ToGrpcStatus(Status::FailedPrecondition("topology unavailable"));
  }
  const TopologySummary summary = context_.graph->Summary();
  response->set_zone_count(static_cast<std::int64_t>(summary.zone_count));
  response->set_active_zone_count(
      static_cast<std::int64_t>(summary.active_zone_count));
  response->set_edge_count(static_cast<std::int64_t>(summary.edge_count));
  response->set_component_count(
      static_cast<std::int64_t>(summary.component_count));
  response->set_no_fly_polygon_count(
      static_cast<std::int64_t>(summary.no_fly_polygon_count));
  response->set_average_degree(summary.average_degree);
  response->set_max_range_m(summary.max_range_m);
  response->set_reserve_margin_m(summary.reserve_margin_m);
  return grpc::Status::OK;
}

// ---------------------------------------------------------------------------
// MissionService
// ---------------------------------------------------------------------------

grpc::Status MissionServiceGrpc::RequestMission(
    grpc::ServerContext*, const v1::RequestMissionRequest* request,
    v1::RequestMissionResponse* response) {
  if (context_.allocator == nullptr) {
    return ToGrpcStatus(Status::FailedPrecondition("allocator unavailable"));
  }
  MissionRequest mission_request;
  mission_request.idempotency_key = request->idempotency_key();
  mission_request.from_zone_id = request->from_zone_id();
  mission_request.to_zone_id = request->to_zone_id();
  mission_request.vehicle_range_m = request->vehicle_range_m();
  mission_request.charge_zone_id = request->charge_zone_id();

  auto mission = context_.allocator->AllocateMission(mission_request);
  if (!mission.ok())
    return ToGrpcStatus(mission.status());
  SetProtoMission(mission.value(), response->mutable_mission());
  return grpc::Status::OK;
}

grpc::Status MissionServiceGrpc::StartExecution(
    grpc::ServerContext*, const v1::StartExecutionRequest* request,
    v1::StartExecutionResponse* response) {
  const Status status =
      context_.allocator->StartExecution(request->mission_id());
  if (!status.ok())
    return ToGrpcStatus(status);
  auto mission = context_.allocator->GetMission(request->mission_id());
  if (!mission.ok())
    return ToGrpcStatus(mission.status());
  SetProtoMission(mission.value(), response->mutable_mission());
  return grpc::Status::OK;
}

grpc::Status MissionServiceGrpc::CompleteMission(
    grpc::ServerContext*, const v1::CompleteMissionRequest* request,
    v1::CompleteMissionResponse* response) {
  const Status status =
      context_.allocator->CompleteMission(request->mission_id());
  if (!status.ok())
    return ToGrpcStatus(status);
  auto mission = context_.allocator->GetMission(request->mission_id());
  if (!mission.ok())
    return ToGrpcStatus(mission.status());
  SetProtoMission(mission.value(), response->mutable_mission());
  return grpc::Status::OK;
}

grpc::Status MissionServiceGrpc::CancelMission(
    grpc::ServerContext*, const v1::CancelMissionRequest* request,
    v1::CancelMissionResponse* response) {
  const Status status =
      context_.allocator->CancelMission(request->mission_id());
  if (!status.ok())
    return ToGrpcStatus(status);
  auto mission = context_.allocator->GetMission(request->mission_id());
  if (!mission.ok())
    return ToGrpcStatus(mission.status());
  SetProtoMission(mission.value(), response->mutable_mission());
  return grpc::Status::OK;
}

grpc::Status MissionServiceGrpc::GetMission(
    grpc::ServerContext*, const v1::GetMissionRequest* request,
    v1::GetMissionResponse* response) {
  auto mission = context_.allocator->GetMission(request->mission_id());
  if (!mission.ok())
    return ToGrpcStatus(mission.status());
  SetProtoMission(mission.value(), response->mutable_mission());
  return grpc::Status::OK;
}

grpc::Status MissionServiceGrpc::GetStats(grpc::ServerContext*,
                                          const v1::GetStatsRequest*,
                                          v1::GetStatsResponse* response) {
  const MissionStats stats = context_.allocator->Stats();
  response->set_missions_requested(stats.requested);
  response->set_missions_allocated(stats.allocated);
  response->set_missions_rejected_conflict(stats.rejected_conflict);
  response->set_missions_rejected_invalid(stats.rejected_invalid);
  response->set_missions_reaped(stats.reaped);
  response->set_idempotent_hits(stats.idempotent_hits);
  response->set_missions_completed(stats.completed);
  response->set_missions_cancelled(stats.cancelled);
  response->set_vehicles_total(static_cast<std::int64_t>(stats.vehicles_total));
  response->set_vehicles_available(
      static_cast<std::int64_t>(stats.vehicles_available));
  response->set_charge_slots_total(
      static_cast<std::int64_t>(stats.charge_slots_total));
  response->set_charge_slots_available(
      static_cast<std::int64_t>(stats.charge_slots_available));
  response->set_active_missions(
      static_cast<std::int64_t>(stats.active_missions));
  response->set_missions_total(static_cast<std::int64_t>(stats.missions));
  return grpc::Status::OK;
}

}  // namespace zonegraph
