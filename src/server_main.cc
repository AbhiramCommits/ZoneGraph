// Copyright 2026 ZoneGraph Authors
//
// zonegraph_server: boots the store, builds the topology, starts the allocator
// reaper on a background thread and serves the three gRPC services.

#include <grpcpp/grpcpp.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "zonegraph/grpc_service.h"
#include "zonegraph/memory_zone_store.h"
#include "zonegraph/mission_store.h"
#ifdef ZONEGRAPH_HAVE_POSTGRES
#include "zonegraph/postgres_zone_store.h"
#endif
#include "zonegraph/sqlite_mission_store.h"
#include "zonegraph/sqlite_zone_store.h"
#include "zonegraph/synthetic.h"
#include "zonegraph/topology.h"
#include "zonegraph/zone_service.h"

namespace {

std::atomic<bool> g_shutdown{false};

void HandleSignal(int /*signal*/) {
  g_shutdown.store(true);
}

struct Options {
  int port = 50051;
  std::string db = ":memory:";
  std::string postgres;
  int vehicles = 50;
  long reservation_ttl_ms = 30000;
  long execution_ttl_ms = 300000;
  double max_range_m = 3000.0;
  double reserve_margin_m = 0.0;
  int seed_zones = 0;
  int seed_polygons = 0;
  unsigned long seed = 1;
  long reaper_interval_ms = 500;
};

void PrintUsage(const char* program) {
  std::cout
      << "usage: " << program << " [options]\n"
      << "  --port N                 gRPC listen port (default 50051)\n"
      << "  --db PATH                sqlite path, or :memory: (default)\n"
      << "  --postgres URL           keep zones in PostgreSQL/PostGIS "
         "instead;\n"
      << "                           missions stay in --db (default: the\n"
      << "                           ZONEGRAPH_POSTGRES variable)\n"
      << "  --vehicles N             vehicles in the pool (default 50)\n"
      << "  --reservation_ttl_ms N   reservation TTL (default 30000)\n"
      << "  --execution_ttl_ms N     execution TTL (default 300000)\n"
      << "  --max-range-m F          topology hop limit (default 3000)\n"
      << "  --reserve-margin-m F     extra range margin (default 0)\n"
      << "  --seed-zones N           preload N synthetic zones if empty\n"
      << "  --seed-polygons N        synthetic no-fly polygons (default 0)\n"
      << "  --seed N                 synthetic generator seed (default 1)\n"
      << "  --reaper-interval-ms N   reaper tick period (default 500)\n";
}

bool ParseOptions(int argc, char** argv, Options* options) {
  for (int i = 1; i < argc; ++i) {
    const std::string flag = argv[i];
    auto next = [&](const char* name) -> std::string {
      if (i + 1 >= argc) {
        std::cerr << "missing value for " << name << "\n";
        std::exit(2);
      }
      return argv[++i];
    };
    if (flag == "--help" || flag == "-h") {
      PrintUsage(argv[0]);
      return false;
    } else if (flag == "--port") {
      options->port = std::stoi(next("--port"));
    } else if (flag == "--db") {
      options->db = next("--db");
    } else if (flag == "--postgres") {
      options->postgres = next("--postgres");
    } else if (flag == "--vehicles") {
      options->vehicles = std::stoi(next("--vehicles"));
    } else if (flag == "--reservation_ttl_ms") {
      options->reservation_ttl_ms = std::stol(next("--reservation_ttl_ms"));
    } else if (flag == "--execution_ttl_ms") {
      options->execution_ttl_ms = std::stol(next("--execution_ttl_ms"));
    } else if (flag == "--max-range-m") {
      options->max_range_m = std::stod(next("--max-range-m"));
    } else if (flag == "--reserve-margin-m") {
      options->reserve_margin_m = std::stod(next("--reserve-margin-m"));
    } else if (flag == "--seed-zones") {
      options->seed_zones = std::stoi(next("--seed-zones"));
    } else if (flag == "--seed-polygons") {
      options->seed_polygons = std::stoi(next("--seed-polygons"));
    } else if (flag == "--seed") {
      options->seed = std::stoul(next("--seed"));
    } else if (flag == "--reaper-interval-ms") {
      options->reaper_interval_ms = std::stol(next("--reaper-interval-ms"));
    } else {
      std::cerr << "unknown flag: " << flag << "\n";
      PrintUsage(argv[0]);
      return false;
    }
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  Options options;
  // A URL with a password belongs in the environment, not in the process list.
  if (const char* url = std::getenv("ZONEGRAPH_POSTGRES"))
    options.postgres = url;
  if (!ParseOptions(argc, argv, &options))
    return 1;

  std::signal(SIGINT, HandleSignal);
  std::signal(SIGTERM, HandleSignal);

  // ---- Store -------------------------------------------------------------
  std::unique_ptr<zonegraph::ZoneStore> zone_store;
  std::unique_ptr<zonegraph::MissionStore> mission_store;
  const bool in_memory = options.db.empty() || options.db == ":memory:";
  if (in_memory) {
    zone_store = std::make_unique<zonegraph::MemoryZoneStore>();
    mission_store = std::make_unique<zonegraph::MemoryMissionStore>();
  } else {
    auto sqlite_zones = zonegraph::SqliteZoneStore::Open(options.db);
    if (!sqlite_zones.ok()) {
      std::cerr << "zone store: " << sqlite_zones.status().ToString() << "\n";
      return 1;
    }
    zone_store = std::move(sqlite_zones).value();
    auto sqlite_missions = zonegraph::SqliteMissionStore::Open(options.db);
    if (!sqlite_missions.ok()) {
      std::cerr << "mission store: " << sqlite_missions.status().ToString()
                << "\n";
      return 1;
    }
    mission_store = std::move(sqlite_missions).value();
  }

  if (!options.postgres.empty()) {
#ifdef ZONEGRAPH_HAVE_POSTGRES
    auto postgres = zonegraph::PostgresZoneStore::Open(options.postgres);
    if (!postgres.ok()) {
      std::cerr << "zone store: " << postgres.status().ToString() << "\n";
      return 1;
    }
    zone_store = std::move(postgres).value();
#else
    std::cerr << "this build has no PostgreSQL support\n";
    return 1;
#endif
  }

  // ---- Optional synthetic seed ------------------------------------------
  const zonegraph::ListOptions kAllZones{/*include_inactive=*/true};
  auto existing = zone_store->ListAll(kAllZones);
  if (!existing.ok()) {
    std::cerr << existing.status().ToString() << "\n";
    return 1;
  }
  if (options.seed_zones > 0 && existing->empty()) {
    zonegraph::SyntheticOptions synthetic;
    synthetic.zone_count = options.seed_zones;
    synthetic.polygon_count = options.seed_polygons;
    synthetic.seed = options.seed;
    synthetic.max_range_m = options.max_range_m;
    synthetic.reserve_margin_m = options.reserve_margin_m;
    const zonegraph::SyntheticNetwork network =
        zonegraph::GenerateSyntheticNetwork(synthetic);
    for (const zonegraph::Zone& zone : network.zones) {
      zone_store->Create(zone);
    }
    for (const zonegraph::NoFlyPolygon& polygon : network.polygons) {
      zone_store->UpsertNoFlyPolygon(polygon);
    }
    std::cout << "seeded " << network.zones.size() << " zones and "
              << network.polygons.size() << " no-fly polygons\n";
  }

  // ---- Topology ----------------------------------------------------------
  auto zones = zone_store->ListAll(kAllZones);
  auto polygons = zone_store->ListNoFlyPolygons();
  if (!zones.ok() || !polygons.ok()) {
    std::cerr << "failed to load topology inputs\n";
    return 1;
  }
  zonegraph::EdgeConstraints constraints;
  constraints.max_range_m = options.max_range_m;
  constraints.reserve_margin_m = options.reserve_margin_m;
  zonegraph::TopologyGraph graph(zones.value(), polygons.value(), constraints);

  // ---- Allocator ---------------------------------------------------------
  zonegraph::Allocator allocator(&graph, zonegraph::Allocator::SystemClock(),
                                 mission_store.get());
  allocator.set_reservation_ttl(
      std::chrono::milliseconds(options.reservation_ttl_ms));
  allocator.set_execution_ttl(
      std::chrono::milliseconds(options.execution_ttl_ms));
  const zonegraph::Status loaded = allocator.LoadFromStore();
  if (!loaded.ok()) {
    std::cerr << "allocator: " << loaded.ToString() << "\n";
    return 1;
  }
  std::vector<std::string> vehicles;
  vehicles.reserve(static_cast<std::size_t>(std::max(options.vehicles, 0)));
  for (int i = 0; i < options.vehicles; ++i)
    vehicles.push_back("vehicle-" + std::to_string(i + 1));
  const zonegraph::Status added = allocator.AddVehicles(vehicles);
  if (!added.ok()) {
    std::cerr << "allocator: " << added.ToString() << "\n";
    return 1;
  }
  for (const zonegraph::Zone& zone : zones.value()) {
    if (zone.type == zonegraph::ZoneType::kCharge) {
      allocator.SetChargeSlots(zone.id, zone.charge_slots);
    }
  }

  // ---- Reaper thread -----------------------------------------------------
  std::atomic<bool> stop_reaper{false};
  std::thread reaper([&allocator, &stop_reaper, &options] {
    while (!stop_reaper.load()) {
      std::this_thread::sleep_for(
          std::chrono::milliseconds(options.reaper_interval_ms));
      if (stop_reaper.load())
        break;
      const int reaped = allocator.ReaperTick();
      if (reaped > 0) {
        std::cout << "[reaper] released " << reaped << " stranded mission(s)\n";
      }
    }
  });

  // ---- gRPC --------------------------------------------------------------
  zonegraph::ZoneService zone_service(zone_store.get());
  zonegraph::ServiceContext context{&zone_service, &graph, &allocator};
  zonegraph::ZoneServiceGrpc zone_grpc(context);
  zonegraph::TopologyServiceGrpc topology_grpc(context);
  zonegraph::MissionServiceGrpc mission_grpc(context);

  const std::string address = "0.0.0.0:" + std::to_string(options.port);
  grpc::ServerBuilder builder;
  builder.AddListeningPort(address, grpc::InsecureServerCredentials());
  builder.RegisterService(&zone_grpc);
  builder.RegisterService(&topology_grpc);
  builder.RegisterService(&mission_grpc);
  std::unique_ptr<grpc::Server> server = builder.BuildAndStart();
  if (server == nullptr) {
    std::cerr << "failed to bind " << address << "\n";
    stop_reaper.store(true);
    reaper.join();
    return 1;
  }

  const zonegraph::MissionStats stats = allocator.Stats();
  std::cout << "zonegraph_server listening on " << address << "\n"
            << "  zones=" << graph.ZoneCount() << " edges=" << graph.EdgeCount()
            << " vehicles=" << stats.vehicles_total
            << " charge_slots=" << stats.charge_slots_total
            << " reservation_ttl_ms=" << options.reservation_ttl_ms
            << " execution_ttl_ms=" << options.execution_ttl_ms << "\n"
            << "press Ctrl-C to stop\n";

  while (!g_shutdown.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  std::cout << "shutting down...\n";
  server->Shutdown(std::chrono::system_clock::now() + std::chrono::seconds(2));
  stop_reaper.store(true);
  reaper.join();
  std::cout << "stopped\n";
  return 0;
}
