// Copyright 2026 ZoneGraph Authors
//
// gen_zones: deterministic synthetic network generator. Prints the network as
// CSV, or seeds it into a store (used by the benchmark and by demo setups).

#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "zonegraph/sqlite_zone_store.h"
#include "zonegraph/synthetic.h"
#include "zonegraph/zone_store.h"

namespace {

void PrintUsage(const char* program) {
  std::cout << "usage: " << program
            << " [--zones N] [--polygons K] [--seed S] [--max-range-m F]\n"
               "       [--db PATH] [--format csv|zones|polygons]\n";
}

}  // namespace

int main(int argc, char** argv) {
  zonegraph::SyntheticOptions options;
  options.zone_count = 100;
  options.polygon_count = 3;
  std::string db;
  std::string format = "csv";

  for (int i = 1; i < argc; ++i) {
    const std::string flag = argv[i];
    auto value = [&]() -> std::string {
      if (i + 1 >= argc) {
        std::cerr << "missing value for " << flag << "\n";
        std::exit(2);
      }
      return argv[++i];
    };
    if (flag == "--zones") {
      options.zone_count = std::stoi(value());
    } else if (flag == "--polygons") {
      options.polygon_count = std::stoi(value());
    } else if (flag == "--seed") {
      options.seed = std::stoul(value());
    } else if (flag == "--max-range-m") {
      options.max_range_m = std::stod(value());
    } else if (flag == "--db") {
      db = value();
    } else if (flag == "--format") {
      format = value();
    } else if (flag == "--help" || flag == "-h") {
      PrintUsage(argv[0]);
      return 0;
    } else {
      std::cerr << "unknown flag: " << flag << "\n";
      PrintUsage(argv[0]);
      return 1;
    }
  }

  const zonegraph::SyntheticNetwork network =
      zonegraph::GenerateSyntheticNetwork(options);

  if (!db.empty()) {
    auto store = zonegraph::SqliteZoneStore::Open(db);
    if (!store.ok()) {
      std::cerr << store.status().ToString() << "\n";
      return 1;
    }
    for (const zonegraph::Zone& zone : network.zones) {
      const zonegraph::Status status = store.value()->Create(zone);
      if (!status.ok()) {
        std::cerr << "create " << zone.id << ": " << status.ToString() << "\n";
        return 1;
      }
    }
    for (const zonegraph::NoFlyPolygon& polygon : network.polygons) {
      const zonegraph::Status status =
          store.value()->UpsertNoFlyPolygon(polygon);
      if (!status.ok()) {
        std::cerr << "polygon " << polygon.id << ": " << status.ToString()
                  << "\n";
        return 1;
      }
    }
    std::cout << "seeded " << network.zones.size() << " zones and "
              << network.polygons.size() << " polygons into " << db << "\n";
    return 0;
  }

  std::cout << std::fixed << std::setprecision(7);
  if (format == "zones" || format == "csv") {
    std::cout << "zone_id,type,lat,lon,capacity,charge_slots,active\n";
    for (const zonegraph::Zone& zone : network.zones) {
      std::cout << zone.id << ',' << zonegraph::ZoneTypeName(zone.type) << ','
                << zone.location.lat << ',' << zone.location.lon << ','
                << zone.capacity << ',' << zone.charge_slots << ','
                << (zone.active ? "true" : "false") << '\n';
    }
  }
  if (format == "polygons" || format == "csv") {
    if (format == "csv")
      std::cout << '\n';
    std::cout << "polygon_id,vertex_index,lat,lon\n";
    for (const zonegraph::NoFlyPolygon& polygon : network.polygons) {
      for (std::size_t i = 0; i < polygon.polygon.vertices.size(); ++i) {
        const zonegraph::LatLon& vertex = polygon.polygon.vertices[i];
        std::cout << polygon.id << ',' << i << ',' << vertex.lat << ','
                  << vertex.lon << '\n';
      }
    }
  }
  return 0;
}
