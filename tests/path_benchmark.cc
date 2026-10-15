// Copyright 2026 ZoneGraph Authors
//
// Path-query scaling benchmark (ctest label: bench).
//
// Measures TopologyGraph::Build(), ShortestPath() and
// FeasiblePathWithCharging() latency (p50/p95/p99 over 1000 randomized queries
// per scale), plus edge counts and peak-RSS delta. Prints a markdown table to
// stdout and writes the same table to docs/benchmarks.md.

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include <sys/resource.h>
#include <unistd.h>

#include "zonegraph/synthetic.h"
#include "zonegraph/topology.h"

#ifndef ZONEGRAPH_DOCS_DIR
#define ZONEGRAPH_DOCS_DIR "docs"
#endif

namespace zonegraph {
namespace {

constexpr int kQueryCount = 1000;
constexpr double kVehicleRangeM = 5000.0;

std::size_t MaxRssBytes() {
  rusage usage{};
  getrusage(RUSAGE_SELF, &usage);
#ifdef __APPLE__
  return static_cast<std::size_t>(usage.ru_maxrss);  // already bytes on macOS
#else
  return static_cast<std::size_t>(usage.ru_maxrss) * 1024u;  // KiB on Linux
#endif
}

double Milliseconds(std::chrono::steady_clock::duration duration) {
  return std::chrono::duration<double, std::milli>(duration).count();
}

// Nearest-rank percentile.
double Percentile(std::vector<double> values, double percentile) {
  if (values.empty())
    return 0.0;
  std::sort(values.begin(), values.end());
  const double rank = percentile / 100.0 * static_cast<double>(values.size());
  std::size_t index = static_cast<std::size_t>(std::ceil(rank));
  if (index == 0)
    index = 1;
  if (index > values.size())
    index = values.size();
  return values[index - 1];
}

double Mean(const std::vector<double>& values) {
  if (values.empty())
    return 0.0;
  double total = 0.0;
  for (double value : values)
    total += value;
  return total / static_cast<double>(values.size());
}

struct ScaleResult {
  int zone_count = 0;
  std::size_t edge_count = 0;
  std::size_t component_count = 0;
  double build_ms = 0.0;
  double rss_delta_mb = 0.0;
  int shortest_queries = 0;
  int shortest_found = 0;
  double shortest_p50 = 0.0;
  double shortest_p95 = 0.0;
  double shortest_p99 = 0.0;
  double shortest_mean = 0.0;
  int charge_queries = 0;
  int charge_found = 0;
  double charge_p50 = 0.0;
  double charge_p95 = 0.0;
  double charge_p99 = 0.0;
  double charge_mean = 0.0;
};

ScaleResult RunScale(int zone_count, int polygon_count, std::uint64_t seed) {
  SyntheticOptions options;
  options.zone_count = zone_count;
  options.polygon_count = polygon_count;
  options.seed = seed;
  options.max_range_m = 700.0;
  options.reserve_margin_m = 50.0;
  const SyntheticNetwork network = GenerateSyntheticNetwork(options);

  const std::size_t rss_before = MaxRssBytes();
  const auto build_start = std::chrono::steady_clock::now();
  TopologyGraph graph(network.zones, network.polygons, network.constraints);
  const auto build_end = std::chrono::steady_clock::now();
  const std::size_t rss_after = MaxRssBytes();

  ScaleResult result;
  result.zone_count = zone_count;
  result.edge_count = graph.EdgeCount();
  result.component_count = graph.ComponentCount();
  result.build_ms = Milliseconds(build_end - build_start);
  result.rss_delta_mb =
      rss_after > rss_before
          ? static_cast<double>(rss_after - rss_before) / (1024.0 * 1024.0)
          : 0.0;

  std::mt19937_64 rng(0x5EEDu + static_cast<std::uint64_t>(zone_count));
  std::uniform_int_distribution<int> pick(0, zone_count - 1);
  const std::vector<Zone>& zones = network.zones;

  std::vector<double> shortest;
  shortest.reserve(kQueryCount);
  for (int query = 0; query < kQueryCount; ++query) {
    int from = pick(rng);
    int to = pick(rng);
    if (from == to)
      to = (to + 1) % zone_count;
    const auto start = std::chrono::steady_clock::now();
    auto path = graph.ShortestPath(zones[static_cast<std::size_t>(from)].id,
                                   zones[static_cast<std::size_t>(to)].id);
    const auto end = std::chrono::steady_clock::now();
    shortest.push_back(Milliseconds(end - start));
    if (path.ok())
      ++result.shortest_found;
  }
  result.shortest_queries = kQueryCount;
  result.shortest_p50 = Percentile(shortest, 50.0);
  result.shortest_p95 = Percentile(shortest, 95.0);
  result.shortest_p99 = Percentile(shortest, 99.0);
  result.shortest_mean = Mean(shortest);

  std::vector<double> charge;
  charge.reserve(kQueryCount);
  for (int query = 0; query < kQueryCount; ++query) {
    int from = pick(rng);
    int to = pick(rng);
    if (from == to)
      to = (to + 1) % zone_count;
    const auto start = std::chrono::steady_clock::now();
    auto path = graph.FeasiblePathWithCharging(
        zones[static_cast<std::size_t>(from)].id,
        zones[static_cast<std::size_t>(to)].id, kVehicleRangeM);
    const auto end = std::chrono::steady_clock::now();
    charge.push_back(Milliseconds(end - start));
    if (path.ok())
      ++result.charge_found;
  }
  result.charge_queries = kQueryCount;
  result.charge_p50 = Percentile(charge, 50.0);
  result.charge_p95 = Percentile(charge, 95.0);
  result.charge_p99 = Percentile(charge, 99.0);
  result.charge_mean = Mean(charge);

  return result;
}

std::string FormatDouble(double value, int precision) {
  std::ostringstream os;
  os << std::fixed << std::setprecision(precision) << value;
  return os.str();
}

std::string BuildMarkdown(const std::vector<ScaleResult>& results) {
  std::ostringstream os;
  const std::time_t now = std::time(nullptr);
  char stamp[64];
  std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S UTC",
                std::gmtime(&now));
  long processors = sysconf(_SC_NPROCESSORS_ONLN);

  os << "# ZoneGraph path-query benchmarks\n\n";
  os << "Generated by `tests/path_benchmark.cc` on " << stamp << ".\n\n";
  os << "Build type: see `docs/results.txt`. Compiler: `" << __VERSION__
     << "`. Logical CPUs: " << processors << ".\n\n";
  os << "Synthetic network: square box, side = 0.5 * sqrt(zone_count) km, "
        "max_range_m = 700, reserve_margin_m = 50, 10 no-fly polygons of half "
        "size 0.4 * max_range.\n\n";
  os << "Query mix: " << kQueryCount
     << " uniformly random zone pairs per scale per algorithm "
        "(charge-aware range = "
     << static_cast<int>(kVehicleRangeM) << " m).\n\n";

  os << "| Zones | Edges | Components | Build (ms) | Peak RSS delta (MB) | "
        "ShortestPath p50 / p95 / p99 (ms) | found | "
        "Charge-aware p50 / p95 / p99 (ms) | found |\n";
  os << "|---:|---:|---:|---:|---:|---:|---:|---:|---:|\n";
  for (const ScaleResult& r : results) {
    os << "| " << r.zone_count << " | " << r.edge_count << " | "
       << r.component_count << " | " << FormatDouble(r.build_ms, 2) << " | "
       << FormatDouble(r.rss_delta_mb, 1) << " | "
       << FormatDouble(r.shortest_p50, 3) << " / "
       << FormatDouble(r.shortest_p95, 3) << " / "
       << FormatDouble(r.shortest_p99, 3) << " | " << r.shortest_found << "/"
       << r.shortest_queries << " | " << FormatDouble(r.charge_p50, 3) << " / "
       << FormatDouble(r.charge_p95, 3) << " / "
       << FormatDouble(r.charge_p99, 3) << " | " << r.charge_found << "/"
       << r.charge_queries << " |\n";
  }
  os << "\nMean latencies (ms):\n\n";
  os << "| Zones | ShortestPath mean | Charge-aware mean |\n";
  os << "|---:|---:|---:|\n";
  for (const ScaleResult& r : results) {
    os << "| " << r.zone_count << " | " << FormatDouble(r.shortest_mean, 3)
       << " | " << FormatDouble(r.charge_mean, 3) << " |\n";
  }
  os << "\nPeak RSS delta is measured with `getrusage(RUSAGE_SELF).ru_maxrss` "
        "around the graph construction and is a high-water-mark difference, "
        "not "
        "an exact heap accounting.\n";
  return os.str();
}

TEST(PathBenchmark, Scaling) {
  const std::vector<int> scales = {100, 1000, 10000, 50000};
  std::vector<ScaleResult> results;
  results.reserve(scales.size());
  for (int scale : scales) {
    results.push_back(RunScale(scale, 10, 20260101u));
  }

  const std::string markdown = BuildMarkdown(results);
  std::cout << "\n" << markdown << std::endl;

  std::ofstream out(std::string(ZONEGRAPH_DOCS_DIR) + "/benchmarks.md");
  ASSERT_TRUE(out.good()) << "cannot write " << ZONEGRAPH_DOCS_DIR
                          << "/benchmarks.md";
  out << markdown;
  out.close();

  for (const ScaleResult& r : results) {
    EXPECT_GT(r.edge_count, 0u);
    EXPECT_GT(r.zone_count, 0);
  }
}

}  // namespace
}  // namespace zonegraph
