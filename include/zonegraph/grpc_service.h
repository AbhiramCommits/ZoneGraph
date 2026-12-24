// Copyright 2026 ZoneGraph Authors
//
// gRPC front-end. Three concrete service classes share a ServiceContext so that
// zone mutations also update the topology graph and the allocator inventory.

#ifndef ZONEGRAPH_GRPC_SERVICE_H_
#define ZONEGRAPH_GRPC_SERVICE_H_

#include <mutex>

#include "zonegraph.grpc.pb.h"

#include "zonegraph/mission.h"
#include "zonegraph/topology.h"
#include "zonegraph/zone_service.h"

namespace zonegraph {

struct ServiceContext {
  ZoneService* zone_service = nullptr;
  TopologyGraph* graph = nullptr;
  Allocator* allocator = nullptr;
};

class ZoneServiceGrpc final : public v1::ZoneService::Service {
 public:
  explicit ZoneServiceGrpc(ServiceContext context) : context_(context) {}

  grpc::Status CreateZone(grpc::ServerContext* context,
                          const v1::CreateZoneRequest* request,
                          v1::CreateZoneResponse* response) override;
  grpc::Status GetZone(grpc::ServerContext* context,
                       const v1::GetZoneRequest* request,
                       v1::GetZoneResponse* response) override;
  grpc::Status UpdateZone(grpc::ServerContext* context,
                          const v1::UpdateZoneRequest* request,
                          v1::UpdateZoneResponse* response) override;
  grpc::Status DeleteZone(grpc::ServerContext* context,
                          const v1::DeleteZoneRequest* request,
                          v1::DeleteZoneResponse* response) override;
  grpc::Status ListZones(grpc::ServerContext* context,
                         const v1::ListZonesRequest* request,
                         v1::ListZonesResponse* response) override;
  grpc::Status UpsertNoFlyZone(grpc::ServerContext* context,
                               const v1::UpsertNoFlyZoneRequest* request,
                               v1::UpsertNoFlyZoneResponse* response) override;
  grpc::Status ListNoFlyZones(grpc::ServerContext* context,
                              const v1::ListNoFlyZonesRequest* request,
                              v1::ListNoFlyZonesResponse* response) override;

 private:
  ServiceContext context_;
  // Changes take turns, so the store and the graph see them in the same order.
  std::mutex write_mutex_;
};

class TopologyServiceGrpc final : public v1::TopologyService::Service {
 public:
  explicit TopologyServiceGrpc(ServiceContext context) : context_(context) {}

  grpc::Status GetPath(grpc::ServerContext* context,
                       const v1::GetPathRequest* request,
                       v1::GetPathResponse* response) override;
  grpc::Status GetTopologySummary(
      grpc::ServerContext* context,
      const v1::GetTopologySummaryRequest* request,
      v1::GetTopologySummaryResponse* response) override;

 private:
  ServiceContext context_;
};

class MissionServiceGrpc final : public v1::MissionService::Service {
 public:
  explicit MissionServiceGrpc(ServiceContext context) : context_(context) {}

  grpc::Status RequestMission(grpc::ServerContext* context,
                              const v1::RequestMissionRequest* request,
                              v1::RequestMissionResponse* response) override;
  grpc::Status StartExecution(grpc::ServerContext* context,
                              const v1::StartExecutionRequest* request,
                              v1::StartExecutionResponse* response) override;
  grpc::Status CompleteMission(grpc::ServerContext* context,
                               const v1::CompleteMissionRequest* request,
                               v1::CompleteMissionResponse* response) override;
  grpc::Status CancelMission(grpc::ServerContext* context,
                             const v1::CancelMissionRequest* request,
                             v1::CancelMissionResponse* response) override;
  grpc::Status GetMission(grpc::ServerContext* context,
                          const v1::GetMissionRequest* request,
                          v1::GetMissionResponse* response) override;
  grpc::Status GetStats(grpc::ServerContext* context,
                        const v1::GetStatsRequest* request,
                        v1::GetStatsResponse* response) override;

 private:
  ServiceContext context_;
};

// Exposed for tests and the CLI.
grpc::Status ToGrpcStatus(const Status& status);
v1::Zone ToProtoZone(const Zone& zone);
bool FromProtoZone(const v1::Zone& proto, Zone* out, Status* error);

}  // namespace zonegraph

#endif  // ZONEGRAPH_GRPC_SERVICE_H_
