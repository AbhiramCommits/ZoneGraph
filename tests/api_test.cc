// Copyright 2026 ZoneGraph Authors
//
// Calls every method of the three gRPC services through a real server and
// client, on every ZoneStore.

#include <grpcpp/grpcpp.h>
#include <gtest/gtest.h>

#include <atomic>
#include <cmath>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "backends.h"
#include "zonegraph/grpc_service.h"

namespace zonegraph {
namespace {

using grpc::ClientContext;
using grpc::StatusCode;

class ApiTest : public ::testing::TestWithParam<Backend> {
 protected:
  void SetUp() override {
    store_ = GetParam().make();
    zone_service_ = std::make_unique<ZoneService>(store_.get());
    allocator_ = std::make_unique<Allocator>(&graph_);
    allocator_->AddVehicle("v1");
    const ServiceContext context{zone_service_.get(), &graph_,
                                 allocator_.get()};
    zone_grpc_ = std::make_unique<ZoneServiceGrpc>(context);
    topology_grpc_ = std::make_unique<TopologyServiceGrpc>(context);
    mission_grpc_ = std::make_unique<MissionServiceGrpc>(context);
    grpc::ServerBuilder builder;
    int port = 0;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(),
                             &port);
    builder.RegisterService(zone_grpc_.get());
    builder.RegisterService(topology_grpc_.get());
    builder.RegisterService(mission_grpc_.get());
    server_ = builder.BuildAndStart();
    ASSERT_NE(server_, nullptr);
    auto channel = grpc::CreateChannel("127.0.0.1:" + std::to_string(port),
                                       grpc::InsecureChannelCredentials());
    zones_ = v1::ZoneService::NewStub(channel);
    topology_ = v1::TopologyService::NewStub(channel);
    missions_ = v1::MissionService::NewStub(channel);
  }

  void TearDown() override {
    if (server_ != nullptr)
      server_->Shutdown();
  }

  static v1::Zone MakeZone(const std::string& id, v1::ZoneType type,
                           double north_m) {
    v1::Zone zone;
    zone.set_id(id);
    zone.set_type(type);
    zone.mutable_location()->set_lat(37.0 + north_m / 111194.93);
    zone.mutable_location()->set_lon(-122.0);
    zone.set_capacity(3);
    zone.set_charge_slots(type == v1::ZONE_TYPE_CHARGE ? 1 : 0);
    zone.set_active(true);
    return zone;
  }

  grpc::Status Create(const v1::Zone& zone) {
    ClientContext context;
    v1::CreateZoneRequest request;
    v1::CreateZoneResponse response;
    *request.mutable_zone() = zone;
    return zones_->CreateZone(&context, request, &response);
  }

  // P --2.5 km-- C --2.5 km-- D, with hops of at most 3 km.
  void CreateChain() {
    ASSERT_TRUE(Create(MakeZone("P", v1::ZONE_TYPE_PICKUP, 0)).ok());
    ASSERT_TRUE(Create(MakeZone("C", v1::ZONE_TYPE_CHARGE, 2500)).ok());
    ASSERT_TRUE(Create(MakeZone("D", v1::ZONE_TYPE_DELIVERY, 5000)).ok());
  }

  grpc::Status GetPath(double range_m, v1::Path* path) {
    ClientContext context;
    v1::GetPathRequest request;
    v1::GetPathResponse response;
    request.set_from_zone_id("P");
    request.set_to_zone_id("D");
    if (range_m > 0)
      request.set_vehicle_range_m(range_m);
    const grpc::Status status =
        topology_->GetPath(&context, request, &response);
    *path = response.path();
    return status;
  }

  grpc::Status Request(const std::string& key, v1::Mission* mission) {
    ClientContext context;
    v1::RequestMissionRequest request;
    v1::RequestMissionResponse response;
    request.set_idempotency_key(key);
    request.set_from_zone_id("P");
    request.set_to_zone_id("D");
    request.set_vehicle_range_m(4000);
    const grpc::Status status =
        missions_->RequestMission(&context, request, &response);
    *mission = response.mission();
    return status;
  }

  v1::GetStatsResponse Stats() {
    ClientContext context;
    v1::GetStatsResponse response;
    EXPECT_TRUE(missions_->GetStats(&context, {}, &response).ok());
    return response;
  }

  std::unique_ptr<ZoneStore> store_;
  TopologyGraph graph_{{}, {}, EdgeConstraints{3000.0, 0.0}};
  std::unique_ptr<ZoneService> zone_service_;
  std::unique_ptr<Allocator> allocator_;
  std::unique_ptr<ZoneServiceGrpc> zone_grpc_;
  std::unique_ptr<TopologyServiceGrpc> topology_grpc_;
  std::unique_ptr<MissionServiceGrpc> mission_grpc_;
  std::unique_ptr<grpc::Server> server_;
  std::unique_ptr<v1::ZoneService::Stub> zones_;
  std::unique_ptr<v1::TopologyService::Stub> topology_;
  std::unique_ptr<v1::MissionService::Stub> missions_;
};

INSTANTIATE_TEST_SUITE_P(Backends, ApiTest, ::testing::ValuesIn(Backends()),
                         BackendName);

TEST_P(ApiTest, ZoneMethods) {
  CreateChain();
  EXPECT_EQ(Create(MakeZone("P", v1::ZONE_TYPE_PICKUP, 0)).error_code(),
            StatusCode::ALREADY_EXISTS);
  EXPECT_EQ(Create(MakeZone("X", v1::ZONE_TYPE_UNSPECIFIED, 0)).error_code(),
            StatusCode::INVALID_ARGUMENT);

  v1::GetZoneRequest get;
  v1::GetZoneResponse got;
  get.set_id("C");
  {
    ClientContext context;
    ASSERT_TRUE(zones_->GetZone(&context, get, &got).ok());
    EXPECT_EQ(got.zone().charge_slots(), 1);
    EXPECT_EQ(got.zone().location().lat(), 37.0 + 2500 / 111194.93);
  }
  {
    ClientContext context;
    v1::UpdateZoneRequest request;
    v1::UpdateZoneResponse response;
    *request.mutable_zone() = got.zone();
    request.mutable_zone()->set_charge_slots(4);
    ASSERT_TRUE(zones_->UpdateZone(&context, request, &response).ok());
    EXPECT_EQ(Stats().charge_slots_total(), 4);
  }
  {
    ClientContext context;
    v1::ListZonesRequest request;
    v1::ListZonesResponse response;
    request.mutable_center()->set_lat(37.0);
    request.mutable_center()->set_lon(-122.0);
    request.set_radius_m(2600);
    ASSERT_TRUE(zones_->ListZones(&context, request, &response).ok());
    ASSERT_EQ(response.zones_size(), 2);
    EXPECT_EQ(response.zones(0).id(), "C");
    EXPECT_EQ(response.zones(1).id(), "P");
  }
  {
    ClientContext context;
    v1::DeleteZoneRequest request;
    v1::DeleteZoneResponse response;
    request.set_id("C");
    ASSERT_TRUE(zones_->DeleteZone(&context, request, &response).ok());
  }
  v1::Path path;
  EXPECT_EQ(GetPath(0, &path).error_code(), StatusCode::NOT_FOUND);
  for (const bool all : {false, true}) {
    ClientContext context;
    v1::ListZonesRequest request;
    v1::ListZonesResponse response;
    request.set_include_inactive(all);
    ASSERT_TRUE(zones_->ListZones(&context, request, &response).ok());
    EXPECT_EQ(response.zones_size(), all ? 3 : 2);
  }
}

TEST_P(ApiTest, NoFlyZoneCutsTheRoute) {
  CreateChain();
  v1::Path path;
  ASSERT_TRUE(GetPath(0, &path).ok());
  EXPECT_EQ(path.zone_ids_size(), 3);
  EXPECT_NEAR(path.total_distance_m(), 5000, 0.1);
  EXPECT_EQ(path.charge_stops(), 0);
  ASSERT_TRUE(GetPath(4000, &path).ok());
  EXPECT_EQ(path.charge_stops(), 1);
  EXPECT_EQ(path.charge_zone_ids(0), "C");

  {
    ClientContext context;
    v1::GetTopologySummaryResponse summary;
    ASSERT_TRUE(topology_->GetTopologySummary(&context, {}, &summary).ok());
    EXPECT_EQ(summary.zone_count(), 3);
    EXPECT_EQ(summary.edge_count(), 4);
    EXPECT_EQ(summary.component_count(), 1);
  }
  {
    ClientContext context;
    v1::UpsertNoFlyZoneRequest request;
    v1::UpsertNoFlyZoneResponse response;
    v1::NoFlyZone* zone = request.mutable_no_fly_zone();
    zone->set_id("NF");
    const double corners[][2] = {{37.030, -122.01},
                                 {37.030, -121.99},
                                 {37.035, -121.99},
                                 {37.035, -122.01}};
    for (const auto& corner : corners) {
      v1::LatLon* vertex = zone->add_vertices();
      vertex->set_lat(corner[0]);
      vertex->set_lon(corner[1]);
    }
    ASSERT_TRUE(zones_->UpsertNoFlyZone(&context, request, &response).ok());
  }
  {
    ClientContext context;
    v1::ListNoFlyZonesResponse response;
    ASSERT_TRUE(zones_->ListNoFlyZones(&context, {}, &response).ok());
    ASSERT_EQ(response.no_fly_zones_size(), 1);
    EXPECT_EQ(response.no_fly_zones(0).vertices_size(), 4);
  }
  EXPECT_EQ(GetPath(0, &path).error_code(), StatusCode::NOT_FOUND);
}

TEST_P(ApiTest, MovingANoFlyZoneOpensTheOldPlace) {
  CreateChain();
  v1::Path path;
  for (const double lon : {-122.0, -110.0}) {
    ClientContext context;
    v1::UpsertNoFlyZoneRequest request;
    v1::UpsertNoFlyZoneResponse response;
    request.mutable_no_fly_zone()->set_id("NF");
    const double corners[][2] = {
        {37.030, -0.01}, {37.030, 0.01}, {37.035, 0.01}, {37.035, -0.01}};
    for (const auto& corner : corners) {
      v1::LatLon* vertex = request.mutable_no_fly_zone()->add_vertices();
      vertex->set_lat(corner[0]);
      vertex->set_lon(lon + corner[1]);
    }
    ASSERT_TRUE(zones_->UpsertNoFlyZone(&context, request, &response).ok());
    EXPECT_EQ(GetPath(0, &path).ok(), lon == -110.0);
  }
}

TEST_P(ApiTest, MissionMethods) {
  CreateChain();
  v1::Mission first;
  ASSERT_TRUE(Request("one", &first).ok());
  EXPECT_EQ(first.state(), v1::MISSION_STATE_RESERVED);
  EXPECT_EQ(first.charge_zone_id(), "C");

  v1::Mission other;
  ASSERT_TRUE(Request("one", &other).ok());
  EXPECT_EQ(other.id(), first.id());
  EXPECT_EQ(Request("two", &other).error_code(), StatusCode::ABORTED);

  {
    ClientContext context;
    v1::StartExecutionRequest request;
    v1::StartExecutionResponse response;
    request.set_mission_id(first.id());
    ASSERT_TRUE(missions_->StartExecution(&context, request, &response).ok());
    EXPECT_EQ(response.mission().state(), v1::MISSION_STATE_EXECUTING);
  }
  {
    ClientContext context;
    v1::CancelMissionRequest request;
    v1::CancelMissionResponse response;
    request.set_mission_id(first.id());
    EXPECT_EQ(
        missions_->CancelMission(&context, request, &response).error_code(),
        StatusCode::FAILED_PRECONDITION);
  }
  {
    ClientContext context;
    v1::CompleteMissionRequest request;
    v1::CompleteMissionResponse response;
    request.set_mission_id(first.id());
    ASSERT_TRUE(missions_->CompleteMission(&context, request, &response).ok());
  }
  {
    ClientContext context;
    v1::GetMissionRequest request;
    v1::GetMissionResponse response;
    request.set_mission_id(first.id());
    ASSERT_TRUE(missions_->GetMission(&context, request, &response).ok());
    EXPECT_EQ(response.mission().state(), v1::MISSION_STATE_COMPLETE);
  }
  ASSERT_TRUE(Request("three", &other).ok());
  {
    ClientContext context;
    v1::CancelMissionRequest request;
    v1::CancelMissionResponse response;
    request.set_mission_id(other.id());
    ASSERT_TRUE(missions_->CancelMission(&context, request, &response).ok());
  }
  const v1::GetStatsResponse stats = Stats();
  EXPECT_EQ(stats.missions_completed(), 1u);
  EXPECT_EQ(stats.missions_cancelled(), 1u);
  EXPECT_EQ(stats.idempotent_hits(), 1u);
  EXPECT_EQ(stats.vehicles_available(), 1);
  EXPECT_EQ(stats.charge_slots_available(), 1);
}

TEST_P(ApiTest, ZonesChangeWhileRoutesAreRequested) {
  CreateChain();
  std::atomic<bool> stop{false};
  std::vector<std::thread> clients;
  for (int t = 0; t < 4; ++t) {
    clients.emplace_back([&] {
      v1::Path path;
      while (!stop.load())
        EXPECT_TRUE(GetPath(4000, &path).ok());
    });
  }
  for (int i = 0; i < 100; ++i) {
    EXPECT_TRUE(Create(MakeZone("extra-" + std::to_string(i),
                                v1::ZONE_TYPE_DELIVERY, 100.0 * i))
                    .ok());
  }
  stop.store(true);
  for (std::thread& client : clients)
    client.join();
  EXPECT_EQ(graph_.ZoneCount(), 103u);
}

}  // namespace
}  // namespace zonegraph
