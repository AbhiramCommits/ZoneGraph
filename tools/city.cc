// Copyright 2026 ZoneGraph Authors
//
// Loads a city into a running server, sends delivery orders to it and prints a
// JSON report. The server needs an empty store.
//
//   city SERVER ZONES_CSV NO_FLY_CSV [--orders N] [--in-flight N] [--range M]

#include <grpcpp/grpcpp.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <iostream>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "zonegraph.grpc.pb.h"
#include "zonegraph/geo.h"

namespace {

namespace v1 = zonegraph::v1;
using grpc::ClientContext;

void Check(const grpc::Status& status, const std::string& what) {
  if (!status.ok()) {
    std::cerr << what << ": " << status.error_message() << "\n";
    std::exit(1);
  }
}

std::vector<std::vector<std::string>> ReadCsv(const std::string& path) {
  std::ifstream file(path);
  if (!file) {
    std::cerr << "cannot read " << path << "\n";
    std::exit(1);
  }
  std::vector<std::vector<std::string>> rows;
  std::string line;
  std::getline(file, line);  // header
  while (std::getline(file, line)) {
    std::vector<std::string> row;
    std::istringstream fields(line);
    for (std::string field; std::getline(fields, field, ',');)
      row.push_back(field);
    rows.push_back(row);
  }
  return rows;
}

double Percentile(std::vector<double> values, double share) {
  if (values.empty())
    return 0.0;
  std::sort(values.begin(), values.end());
  return values[static_cast<std::size_t>(
      share * static_cast<double>(values.size() - 1))];
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 4) {
    std::cerr << "usage: city SERVER ZONES_CSV NO_FLY_CSV [--orders N] "
                 "[--in-flight N] [--range M]\n";
    return 2;
  }
  int orders = 2000;
  std::size_t in_flight = 100;
  double range = 4000.0;
  for (int i = 4; i + 1 < argc; i += 2) {
    const std::string flag = argv[i];
    if (flag == "--orders") {
      orders = std::stoi(argv[i + 1]);
    } else if (flag == "--in-flight") {
      in_flight = static_cast<std::size_t>(std::stoi(argv[i + 1]));
    } else if (flag == "--range") {
      range = std::stod(argv[i + 1]);
    } else {
      std::cerr << "unknown flag: " << flag << "\n";
      return 2;
    }
  }

  auto channel =
      grpc::CreateChannel(argv[1], grpc::InsecureChannelCredentials());
  auto zones = v1::ZoneService::NewStub(channel);
  auto topology = v1::TopologyService::NewStub(channel);
  auto missions = v1::MissionService::NewStub(channel);
  auto summary = [&] {
    ClientContext context;
    v1::GetTopologySummaryResponse response;
    Check(topology->GetTopologySummary(&context, {}, &response), "summary");
    return response;
  };

  std::map<std::string, zonegraph::LatLon> places;
  std::vector<std::string> pickups;
  std::vector<std::string> deliveries;
  int chargers = 0;
  int slots = 0;
  for (const auto& row : ReadCsv(argv[2])) {
    ClientContext context;
    v1::CreateZoneRequest request;
    v1::CreateZoneResponse response;
    v1::Zone* zone = request.mutable_zone();
    const zonegraph::LatLon place{std::stod(row.at(2)), std::stod(row.at(3))};
    zone->set_id(row.at(0));
    zone->mutable_location()->set_lat(place.lat);
    zone->mutable_location()->set_lon(place.lon);
    zone->set_capacity(1);
    zone->set_active(true);
    if (row.at(1) == "charge") {
      zone->set_type(v1::ZONE_TYPE_CHARGE);
      zone->set_charge_slots(std::stoi(row.at(4)));
      ++chargers;
      slots += zone->charge_slots();
    } else if (row.at(1) == "pickup") {
      zone->set_type(v1::ZONE_TYPE_PICKUP);
      pickups.push_back(row.at(0));
    } else {
      zone->set_type(v1::ZONE_TYPE_DELIVERY);
      deliveries.push_back(row.at(0));
    }
    places[row.at(0)] = place;
    Check(zones->CreateZone(&context, request, &response), row.at(0));
  }
  const v1::GetTopologySummaryResponse open = summary();

  std::size_t polygons = 0;
  for (const auto& row : ReadCsv(argv[3])) {
    ClientContext context;
    v1::UpsertNoFlyZoneRequest request;
    v1::UpsertNoFlyZoneResponse response;
    request.mutable_no_fly_zone()->set_id(row.at(0));
    std::istringstream numbers(row.at(1));
    for (double lat = 0, lon = 0; numbers >> lat >> lon;) {
      v1::LatLon* vertex = request.mutable_no_fly_zone()->add_vertices();
      vertex->set_lat(lat);
      vertex->set_lon(lon);
    }
    Check(zones->UpsertNoFlyZone(&context, request, &response), row.at(0));
    ++polygons;
  }
  const v1::GetTopologySummaryResponse closed = summary();

  // Orders arrive one after another. When the server refuses one because no
  // drone or charging slot is free, the drone that has flown longest lands and
  // the order is sent again.
  std::mt19937 rng(1);
  std::deque<std::string> flying;
  std::vector<double> request_ms;
  std::vector<double> detours;
  std::map<int, int> stops;
  std::map<std::pair<std::string, std::string>, int> hops;
  int unreachable = 0;
  int no_drone = 0;
  int no_slot = 0;
  auto land = [&] {
    ClientContext context;
    v1::CompleteMissionRequest request;
    v1::CompleteMissionResponse response;
    request.set_mission_id(flying.front());
    flying.pop_front();
    Check(missions->CompleteMission(&context, request, &response), "complete");
  };
  for (int order = 0; order < orders; ++order) {
    v1::RequestMissionRequest request;
    request.set_idempotency_key("order-" + std::to_string(order));
    request.set_from_zone_id(pickups[rng() % pickups.size()]);
    request.set_to_zone_id(deliveries[rng() % deliveries.size()]);
    request.set_vehicle_range_m(range);
    v1::RequestMissionResponse response;
    grpc::Status status;
    while (true) {
      ClientContext context;
      const auto start = std::chrono::steady_clock::now();
      status = missions->RequestMission(&context, request, &response);
      request_ms.push_back(std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - start)
                               .count());
      if (status.error_code() != grpc::StatusCode::ABORTED || flying.empty())
        break;
      ++(status.error_message().find("charge slot") != std::string::npos
             ? no_slot
             : no_drone);
      land();
    }
    if (status.error_code() == grpc::StatusCode::NOT_FOUND) {
      ++unreachable;
      continue;
    }
    Check(status, "order");
    const v1::Mission& mission = response.mission();
    ++stops[mission.path().charge_stops()];
    const double straight = zonegraph::HaversineMeters(
        places.at(mission.from_zone_id()), places.at(mission.to_zone_id()));
    if (straight > 0)
      detours.push_back(mission.path().total_distance_m() / straight);
    for (int i = 0; i + 1 < mission.path().zone_ids_size(); ++i)
      ++hops[{mission.path().zone_ids(i), mission.path().zone_ids(i + 1)}];
    {
      ClientContext context;
      v1::StartExecutionRequest start;
      v1::StartExecutionResponse started;
      start.set_mission_id(mission.id());
      Check(missions->StartExecution(&context, start, &started), "start");
    }
    flying.push_back(mission.id());
    if (flying.size() > in_flight)
      land();
  }
  while (!flying.empty())
    land();
  v1::GetStatsResponse stats;
  {
    ClientContext context;
    Check(missions->GetStats(&context, {}, &stats), "stats");
  }

  std::cout << "{\n \"delivery_zones\": " << deliveries.size()
            << ",\n \"pickup_zones\": " << pickups.size()
            << ",\n \"charging_zones\": " << chargers
            << ",\n \"charging_slots\": " << slots
            << ",\n \"no_fly_zones\": " << polygons
            << ",\n \"links_without_no_fly_zones\": " << open.edge_count()
            << ",\n \"links\": " << closed.edge_count()
            << ",\n \"longest_hop_m\": " << closed.max_range_m()
            << ",\n \"reserve_m\": " << closed.reserve_margin_m()
            << ",\n \"drone_range_m\": " << range
            << ",\n \"most_in_flight\": " << in_flight
            << ",\n \"orders\": " << orders
            << ",\n \"unreachable\": " << unreachable
            << ",\n \"completed\": " << stats.missions_completed()
            << ",\n \"refused_no_drone\": " << no_drone
            << ",\n \"refused_no_charging_slot\": " << no_slot
            << ",\n \"drones_free_at_end\": " << stats.vehicles_available()
            << ",\n \"drones\": " << stats.vehicles_total()
            << ",\n \"slots_free_at_end\": " << stats.charge_slots_available()
            << ",\n \"request_ms_p50\": " << Percentile(request_ms, 0.5)
            << ",\n \"request_ms_p99\": " << Percentile(request_ms, 0.99)
            << ",\n \"route_over_straight_line_p50\": "
            << Percentile(detours, 0.5)
            << ",\n \"route_over_straight_line_p99\": "
            << Percentile(detours, 0.99)
            << ",\n \"orders_by_charging_stops\": {";
  const char* comma = "";
  for (const auto& [count, number] : stops) {
    std::cout << comma << "\"" << count << "\": " << number;
    comma = ", ";
  }
  std::cout << "},\n \"hops\": [";
  comma = "";
  for (const auto& [hop, number] : hops) {
    std::cout << comma << "\n  [\"" << hop.first << "\", \"" << hop.second
              << "\", " << number << "]";
    comma = ",";
  }
  std::cout << "]\n}\n";
  return 0;
}
