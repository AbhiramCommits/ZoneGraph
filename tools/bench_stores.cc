// Copyright 2026 ZoneGraph Authors
//
// Compares the zone stores as the number of zones grows, and prints JSON.
//
//   bench_stores memory|sqlite|postgres [CONNECTION]
//   bench_stores allocate
//
// Zones fill a disc from the middle outwards, 4 per square km, so a query meets
// about the same number of zones at every size.

#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "zonegraph/memory_zone_store.h"
#include "zonegraph/mission.h"
#include "zonegraph/sqlite_zone_store.h"
#include "zonegraph/topology.h"
#ifdef ZONEGRAPH_HAVE_POSTGRES
#include <libpq-fe.h>

#include "zonegraph/postgres_zone_store.h"
#endif

namespace {

using zonegraph::LatLon;
using zonegraph::Zone;
using zonegraph::ZoneStore;

constexpr std::array<int, 7> kSizes = {1000,  2000,  5000,  10000,
                                       20000, 50000, 100000};
constexpr double kPi = 3.14159265358979323846;
constexpr double kZonesPerKm2 = 4.0;

LatLon Offset(double radius_km, double angle) {
  return {37.0 + radius_km * std::sin(angle) / 111.195,
          -122.0 + radius_km * std::cos(angle) / 88.8};
}

double DiscRadiusKm(int zones) {
  return std::sqrt(zones / kZonesPerKm2 / kPi);
}

std::vector<Zone> MakeZones() {
  std::mt19937_64 rng(1);
  std::uniform_real_distribution<double> unit(0.0, 1.0);
  std::vector<Zone> zones;
  for (int i = 0; i < kSizes.back(); ++i) {
    Zone zone;
    zone.id = "Z" + std::to_string(1000000 + i);
    zone.location = Offset(DiscRadiusKm(i + 1), 2 * kPi * unit(rng));
    zone.capacity = 5;
    if (unit(rng) < 0.15) {
      zone.type = zonegraph::ZoneType::kCharge;
      zone.charge_slots = 4;
    }
    zones.push_back(zone);
  }
  return zones;
}

struct Timing {
  double p50 = 0.0;
  double p99 = 0.0;
};

Timing Summarize(std::vector<double>* values) {
  std::sort(values->begin(), values->end());
  const std::size_t last = values->size() - 1;
  return {(*values)[last / 2], (*values)[last * 99 / 100]};
}

// Memory of this process. Linux only: 0 elsewhere.
double ResidentMb() {
  std::ifstream file("/proc/self/statm");
  double total = 0.0;
  double resident = 0.0;
  file >> total >> resident;
  return resident * static_cast<double>(sysconf(_SC_PAGESIZE)) / 1048576.0;
}

void Fail(const std::string& message) {
  std::cerr << message << "\n";
  std::exit(1);
}

// Runs `query` for at least a second and 200 times.
Timing Time(const std::function<void()>& query) {
  std::vector<double> micros;
  const auto start = std::chrono::steady_clock::now();
  while (micros.size() < 200 ||
         std::chrono::steady_clock::now() - start < std::chrono::seconds(1)) {
    const auto before = std::chrono::steady_clock::now();
    query();
    micros.push_back(std::chrono::duration<double, std::micro>(
                         std::chrono::steady_clock::now() - before)
                         .count());
  }
  return Summarize(&micros);
}

void Print(const std::string& name, const Timing& timing) {
  std::cout << ", \"" << name << "_us\": {\"p50\": " << timing.p50
            << ", \"p99\": " << timing.p99 << "}";
}

int BenchStore(const std::string& kind, const std::string& connection) {
  const std::vector<Zone> zones = MakeZones();
  const double memory_before = ResidentMb();
  std::unique_ptr<ZoneStore> store;
  if (kind == "memory") {
    store = std::make_unique<zonegraph::MemoryZoneStore>();
  } else if (kind == "sqlite") {
    auto opened = zonegraph::SqliteZoneStore::Open(connection);
    if (!opened.ok())
      Fail(opened.status().ToString());
    store = std::move(opened).value();
  } else {
#ifdef ZONEGRAPH_HAVE_POSTGRES
    auto opened = zonegraph::PostgresZoneStore::Open(connection);
    if (!opened.ok())
      Fail(opened.status().ToString());
    store = std::move(opened).value();
#else
    Fail("this build has no PostgreSQL support");
#endif
  }

  std::mt19937_64 rng(2);
  std::uniform_real_distribution<double> unit(0.0, 1.0);
  std::size_t loaded = 0;
  const char* comma = "";
  std::cout << "[";
  for (const int size : kSizes) {
    std::vector<double> inserts;
    while (loaded < static_cast<std::size_t>(size)) {
      const auto before = std::chrono::steady_clock::now();
      if (!store->Create(zones[loaded]).ok())
        Fail("insert failed");
      inserts.push_back(std::chrono::duration<double, std::micro>(
                            std::chrono::steady_clock::now() - before)
                            .count());
      ++loaded;
    }
    double stored_mb = ResidentMb() - memory_before;
#ifdef ZONEGRAPH_HAVE_POSTGRES
    if (kind == "postgres") {
      // Autovacuum would do this within a minute or so.
      PGconn* side = PQconnectdb(connection.c_str());
      PQclear(PQexec(side, "VACUUM ANALYZE zones"));
      PGresult* bytes = PQexec(side, "SELECT pg_total_relation_size('zones')");
      stored_mb = std::stod(PQgetvalue(bytes, 0, 0)) / 1048576.0;
      PQclear(bytes);
      PQfinish(side);
    }
#endif
    std::size_t matches = 0;
    std::size_t queries = 0;
    auto radius = [&](double km) {
      return [&, km] {
        const LatLon center = Offset(DiscRadiusKm(size) * std::sqrt(unit(rng)),
                                     2 * kPi * unit(rng));
        auto found = store->ListWithinRadius(center, km * 1000.0);
        if (!found.ok())
          Fail(found.status().ToString());
        matches += found->size();
        ++queries;
      };
    };
    std::cout << comma << "\n  {\"zones\": " << size;
    Print("insert", Summarize(&inserts));
    Print("get", Time([&] {
            const auto index = static_cast<std::size_t>(unit(rng) * size);
            if (!store->Get(zones[index].id).ok())
              Fail("get failed");
          }));
    Print("within_1km", Time(radius(1.0)));
    std::cout << ", \"zones_within_1km\": "
              << static_cast<double>(matches) / static_cast<double>(queries);
    Print("within_5km", Time(radius(5.0)));
    if (kind != "sqlite")
      std::cout << ", \"stored_mb\": " << stored_mb;
    std::cout << "}" << std::flush;
    comma = ",";
  }
  std::cout << "\n]\n";
  return 0;
}

// Missions between zones up to 10 km apart. They use the routing graph, which
// is always in memory, whatever the zone store is.
int BenchAllocate() {
  const std::vector<Zone> all = MakeZones();
  const char* comma = "";
  std::cout << "[";
  for (const int size : kSizes) {
    const std::vector<Zone> zones(all.begin(), all.begin() + size);
    const double before = ResidentMb();
    const auto start = std::chrono::steady_clock::now();
    zonegraph::TopologyGraph graph(zones, {}, {2000.0, 200.0});
    const double build_ms = std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - start)
                                .count();
    const double graph_mb = ResidentMb() - before;
    zonegraph::Allocator allocator(&graph);
    allocator.AddVehicle("v1");
    for (const Zone& zone : zones) {
      if (zone.charge_slots > 0)
        allocator.SetChargeSlots(zone.id, zone.charge_slots);
    }
    std::mt19937_64 rng(3);
    std::uniform_int_distribution<int> pick(0, size - 1);
    std::vector<double> micros;
    for (int i = 0; micros.size() < 2000; ++i) {
      const Zone& from = zones[static_cast<std::size_t>(pick(rng))];
      const Zone& to = zones[static_cast<std::size_t>(pick(rng))];
      if (zonegraph::HaversineMeters(from.location, to.location) > 10000.0)
        continue;
      zonegraph::MissionRequest request{std::to_string(i), from.id, to.id,
                                        5000.0, ""};
      const auto begin = std::chrono::steady_clock::now();
      auto mission = allocator.AllocateMission(request);
      micros.push_back(std::chrono::duration<double, std::micro>(
                           std::chrono::steady_clock::now() - begin)
                           .count());
      if (mission.ok() && !allocator.CancelMission(mission->id).ok())
        Fail("cancel failed");
    }
    std::cout << comma << "\n  {\"zones\": " << size
              << ", \"links\": " << graph.EdgeCount()
              << ", \"graph_build_ms\": " << build_ms
              << ", \"graph_mb\": " << graph_mb;
    Print("allocate", Summarize(&micros));
    std::cout << "}" << std::flush;
    comma = ",";
  }
  std::cout << "\n]\n";
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  const std::string kind = argc > 1 ? argv[1] : "";
  if (kind == "allocate")
    return BenchAllocate();
  if (kind == "memory" ||
      (argc > 2 && (kind == "sqlite" || kind == "postgres")))
    return BenchStore(kind, argc > 2 ? argv[2] : "");
  std::cerr << "usage: bench_stores memory|sqlite|postgres [CONNECTION]\n"
               "       bench_stores allocate\n";
  return 2;
}
