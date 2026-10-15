// Copyright 2026 ZoneGraph Authors
//
// zonegraph_cli: a tiny gRPC client used for the end-to-end worked example in
// the README and by tools/run_results.sh.

#include <grpcpp/grpcpp.h>

#include <cmath>
#include <iomanip>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "zonegraph.grpc.pb.h"

namespace {

namespace v1 = zonegraph::v1;

constexpr double kPi = 3.14159265358979323846;
constexpr double kOriginLat = 37.0;
constexpr double kOriginLon = -122.0;
constexpr double kMetersPerDegreeLat = 6371000.0 * kPi / 180.0;

struct Point {
  double lat;
  double lon;
};

Point At(double north_m) {
  return {kOriginLat + north_m / kMetersPerDegreeLat, kOriginLon};
}

v1::Zone MakeZone(const std::string& id, v1::ZoneType type, double north_m,
                  int capacity, int charge_slots) {
  v1::Zone zone;
  zone.set_id(id);
  zone.set_type(type);
  const Point point = At(north_m);
  zone.mutable_location()->set_lat(point.lat);
  zone.mutable_location()->set_lon(point.lon);
  zone.set_capacity(capacity);
  zone.set_charge_slots(charge_slots);
  zone.set_active(true);
  return zone;
}

std::string StateName(v1::MissionState state) {
  switch (state) {
    case v1::MISSION_STATE_REQUESTED:
      return "REQUESTED";
    case v1::MISSION_STATE_RESERVED:
      return "RESERVED";
    case v1::MISSION_STATE_EXECUTING:
      return "EXECUTING";
    case v1::MISSION_STATE_COMPLETE:
      return "COMPLETE";
    case v1::MISSION_STATE_FAILED:
      return "FAILED";
    case v1::MISSION_STATE_CANCELLED:
      return "CANCELLED";
    default:
      return "UNSPECIFIED";
  }
}

void PrintStatus(const grpc::Status& status, const std::string& what) {
  if (!status.ok()) {
    std::cerr << what << " failed: " << status.error_code() << " "
              << status.error_message() << "\n";
  }
}

int RunDemo(const std::string& target) {
  auto channel =
      grpc::CreateChannel(target, grpc::InsecureChannelCredentials());
  auto zone_stub = v1::ZoneService::NewStub(channel);
  auto topology_stub = v1::TopologyService::NewStub(channel);
  auto mission_stub = v1::MissionService::NewStub(channel);

  grpc::ClientContext context;

  std::cout << "== Creating zones ==\n";
  const std::vector<v1::Zone> zones = {
      MakeZone("P0", v1::ZONE_TYPE_PICKUP, 0, 3, 0),
      MakeZone("C1", v1::ZONE_TYPE_CHARGE, 2000, 3, 2),
      MakeZone("C2", v1::ZONE_TYPE_CHARGE, 4000, 3, 2),
      MakeZone("C3", v1::ZONE_TYPE_CHARGE, 6000, 3, 2),
      MakeZone("D0", v1::ZONE_TYPE_DELIVERY, 8000, 3, 0),
  };
  for (const v1::Zone& zone : zones) {
    v1::CreateZoneRequest request;
    *request.mutable_zone() = zone;
    v1::CreateZoneResponse response;
    grpc::ClientContext call;
    const grpc::Status status =
        zone_stub->CreateZone(&call, request, &response);
    if (!status.ok() &&
        status.error_code() != grpc::StatusCode::ALREADY_EXISTS) {
      PrintStatus(status, "CreateZone(" + zone.id() + ")");
      return 1;
    }
    std::cout << "  " << zone.id() << " created at (" << std::fixed
              << std::setprecision(6) << zone.location().lat() << ", "
              << zone.location().lon() << ")\n";
  }

  std::cout << "\n== Listing zones ==\n";
  {
    v1::ListZonesRequest request;
    v1::ListZonesResponse response;
    grpc::ClientContext call;
    const grpc::Status status = zone_stub->ListZones(&call, request, &response);
    if (!status.ok()) {
      PrintStatus(status, "ListZones");
      return 1;
    }
    for (const v1::Zone& zone : response.zones()) {
      std::cout << "  " << std::left << std::setw(4) << zone.id()
                << " type=" << zone.type() << " capacity=" << zone.capacity()
                << " charge_slots=" << zone.charge_slots() << "\n";
    }
  }

  std::cout << "\n== Topology summary ==\n";
  {
    v1::GetTopologySummaryRequest request;
    v1::GetTopologySummaryResponse response;
    grpc::ClientContext call;
    const grpc::Status status =
        topology_stub->GetTopologySummary(&call, request, &response);
    if (!status.ok()) {
      PrintStatus(status, "GetTopologySummary");
      return 1;
    }
    std::cout << "  zones=" << response.zone_count()
              << " edges=" << response.edge_count()
              << " components=" << response.component_count()
              << " no_fly_polygons=" << response.no_fly_polygon_count()
              << " avg_degree=" << std::fixed << std::setprecision(2)
              << response.average_degree() << "\n";
  }

  constexpr double kRangeM = 4500.0;
  std::cout << "\n== Feasible path P0 -> D0 (vehicle_range="
            << static_cast<int>(kRangeM) << " m) ==\n";
  {
    v1::GetPathRequest request;
    request.set_from_zone_id("P0");
    request.set_to_zone_id("D0");
    request.set_vehicle_range_m(kRangeM);
    v1::GetPathResponse response;
    grpc::ClientContext call;
    const grpc::Status status =
        topology_stub->GetPath(&call, request, &response);
    if (!status.ok()) {
      PrintStatus(status, "GetPath");
      return 1;
    }
    std::cout << "  ";
    for (int i = 0; i < response.path().zone_ids_size(); ++i) {
      if (i != 0)
        std::cout << " -> ";
      std::cout << response.path().zone_ids(i);
    }
    std::cout << "\n  total_distance_m=" << std::fixed << std::setprecision(1)
              << response.path().total_distance_m()
              << " charge_stops=" << response.path().charge_stops() << "\n";
  }

  std::cout << "\n== Requesting a mission ==\n";
  std::string mission_id;
  {
    v1::RequestMissionRequest request;
    request.set_idempotency_key("demo-key-1");
    request.set_from_zone_id("P0");
    request.set_to_zone_id("D0");
    request.set_vehicle_range_m(kRangeM);
    v1::RequestMissionResponse response;
    grpc::ClientContext call;
    const grpc::Status status =
        mission_stub->RequestMission(&call, request, &response);
    if (!status.ok()) {
      PrintStatus(status, "RequestMission");
      return 1;
    }
    mission_id = response.mission().id();
    std::cout << "  " << mission_id
              << " state=" << StateName(response.mission().state())
              << " vehicle=" << response.mission().vehicle_id()
              << " charge_zone=" << response.mission().charge_zone_id()
              << " path=";
    for (int i = 0; i < response.mission().path().zone_ids_size(); ++i) {
      if (i != 0)
        std::cout << "->";
      std::cout << response.mission().path().zone_ids(i);
    }
    std::cout << "\n";
  }

  std::cout << "\n== Idempotent replay of the same request ==\n";
  {
    v1::RequestMissionRequest request;
    request.set_idempotency_key("demo-key-1");
    request.set_from_zone_id("P0");
    request.set_to_zone_id("D0");
    request.set_vehicle_range_m(kRangeM);
    v1::RequestMissionResponse response;
    grpc::ClientContext call;
    const grpc::Status status =
        mission_stub->RequestMission(&call, request, &response);
    if (!status.ok()) {
      PrintStatus(status, "RequestMission(replay)");
      return 1;
    }
    std::cout << "  replayed -> " << response.mission().id()
              << " (same mission: "
              << (response.mission().id() == mission_id ? "yes" : "NO")
              << ")\n";
  }

  std::cout << "\n== Starting execution ==\n";
  {
    v1::StartExecutionRequest request;
    request.set_mission_id(mission_id);
    v1::StartExecutionResponse response;
    grpc::ClientContext call;
    const grpc::Status status =
        mission_stub->StartExecution(&call, request, &response);
    if (!status.ok()) {
      PrintStatus(status, "StartExecution");
      return 1;
    }
    std::cout << "  " << response.mission().id()
              << " state=" << StateName(response.mission().state()) << "\n";
  }

  std::cout << "\n== Completing mission ==\n";
  {
    v1::CompleteMissionRequest request;
    request.set_mission_id(mission_id);
    v1::CompleteMissionResponse response;
    grpc::ClientContext call;
    const grpc::Status status =
        mission_stub->CompleteMission(&call, request, &response);
    if (!status.ok()) {
      PrintStatus(status, "CompleteMission");
      return 1;
    }
    std::cout << "  " << response.mission().id()
              << " state=" << StateName(response.mission().state()) << "\n";
  }

  std::cout << "\n== Allocator stats ==\n";
  {
    v1::GetStatsRequest request;
    v1::GetStatsResponse response;
    grpc::ClientContext call;
    const grpc::Status status =
        mission_stub->GetStats(&call, request, &response);
    if (!status.ok()) {
      PrintStatus(status, "GetStats");
      return 1;
    }
    std::cout << "  requested=" << response.missions_requested()
              << " allocated=" << response.missions_allocated()
              << " completed=" << response.missions_completed()
              << " conflict=" << response.missions_rejected_conflict()
              << " invalid=" << response.missions_rejected_invalid()
              << " idempotent_hits=" << response.idempotent_hits() << "\n"
              << "  vehicles=" << response.vehicles_available() << "/"
              << response.vehicles_total()
              << " charge_slots=" << response.charge_slots_available() << "/"
              << response.charge_slots_total() << "\n";
  }
  return 0;
}

void PrintUsage(const char* program) {
  std::cout << "usage: " << program
            << " [--server host:port] [--command demo]\n";
}

}  // namespace

int main(int argc, char** argv) {
  std::string server = "localhost:50051";
  std::string command = "demo";
  for (int i = 1; i < argc; ++i) {
    const std::string flag = argv[i];
    auto value = [&]() -> std::string {
      if (i + 1 >= argc) {
        std::cerr << "missing value for " << flag << "\n";
        std::exit(2);
      }
      return argv[++i];
    };
    if (flag == "--server") {
      server = value();
    } else if (flag == "--command") {
      command = value();
    } else if (flag == "--help" || flag == "-h") {
      PrintUsage(argv[0]);
      return 0;
    } else {
      std::cerr << "unknown flag: " << flag << "\n";
      PrintUsage(argv[0]);
      return 1;
    }
  }

  if (command == "demo")
    return RunDemo(server);
  std::cerr << "unknown command: " << command << "\n";
  PrintUsage(argv[0]);
  return 1;
}
