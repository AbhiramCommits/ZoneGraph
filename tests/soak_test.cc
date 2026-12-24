// Copyright 2026 ZoneGraph Authors
//
// Concurrency soak test (ctest label: soak).
//
// 16 threads hammer the allocator with thousands of requests, including
// deliberate idempotency-key collisions, against a deliberately tiny pool.
// Invariants asserted:
//   * active missions never exceed the vehicle pool ("no double-held vehicle"),
//   * vehicles_available + active_missions == vehicles_total at all times,
//   * at most `charge_slots` missions hold a slot at the hub,
//   * every rejection is kConflict (never kInternal / kNotFound),
//   * every idempotent replay returns the identical mission id,
//   * after completing everything the pool is exactly back to its start.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "zonegraph/mission.h"
#include "zonegraph/topology.h"

namespace zonegraph {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kMetersPerDegreeLat = 6371000.0 * kPi / 180.0;

constexpr int kVehicles = 50;
constexpr int kChargeSlots = 30;
constexpr int kThreads = 16;
constexpr int kOpsPerThread = 400;
constexpr int kIdempotentKeys = 32;
constexpr double kMaxRangeM = 8000.0;
constexpr double kRingRadiusM = 7000.0;
constexpr double kVehicleRangeM = 9000.0;

LatLon At(double east_m, double north_m) {
  return {
      37.0 + north_m / kMetersPerDegreeLat,
      -122.0 + east_m / (kMetersPerDegreeLat * std::cos(37.0 * kPi / 180.0))};
}

// A hub and five delivery zones on a ring. Ring spacing keeps every D-D pair
// further apart than max_range_m, so all delivery-to-delivery traffic must go
// through the hub and therefore needs a charge slot there.
TopologyGraph MakeSoakGraph() {
  std::vector<Zone> zones;
  Zone hub;
  hub.id = "HUB";
  hub.type = ZoneType::kCharge;
  hub.location = At(0.0, 0.0);
  hub.capacity = 1000;
  hub.charge_slots = kChargeSlots;
  hub.active = true;
  zones.push_back(hub);

  constexpr int kDelivery = 5;
  for (int i = 0; i < kDelivery; ++i) {
    const double angle = 2.0 * kPi * static_cast<double>(i) / kDelivery;
    Zone zone;
    zone.id = "D" + std::to_string(i);
    zone.type = ZoneType::kDelivery;
    zone.location =
        At(kRingRadiusM * std::sin(angle), kRingRadiusM * std::cos(angle));
    zone.capacity = 5;
    zone.charge_slots = 0;
    zone.active = true;
    zones.push_back(zone);
  }
  return TopologyGraph(zones, std::vector<NoFlyPolygon>{},
                       EdgeConstraints{kMaxRangeM, 0.0});
}

TEST(SoakTest, ConcurrentAllocationPreservesResourceAccounting) {
  TopologyGraph graph = MakeSoakGraph();
  Allocator allocator(&graph, Allocator::SystemClock());
  allocator.set_reservation_ttl(std::chrono::hours(24));
  allocator.set_execution_ttl(std::chrono::hours(24));
  for (int i = 0; i < kVehicles; ++i) {
    allocator.AddVehicle("vehicle-" + std::to_string(i + 1));
  }
  allocator.SetChargeSlots("HUB", kChargeSlots);

  // Sanity: the fixture really does require a charge stop for D -> D traffic.
  auto probe = graph.FeasiblePathWithCharging("D0", "D1", kVehicleRangeM);
  ASSERT_TRUE(probe.ok()) << probe.status().ToString();
  EXPECT_EQ(probe->charge_stops, 1);
  ASSERT_EQ(probe->charge_zone_ids.size(), 1u);
  EXPECT_EQ(probe->charge_zone_ids.front(), "HUB");
  EXPECT_EQ(probe->zone_ids.size(), 3u);

  std::atomic<int> ok_count{0};
  std::atomic<int> conflict_count{0};
  std::atomic<int> invalid_count{0};
  std::atomic<int> other_errors{0};
  std::atomic<int> idempotent_ok{0};
  std::atomic<int> invariant_violations{0};
  std::atomic<int> max_active{0};

  std::mutex ids_mutex;
  std::vector<std::set<std::string>> idempotent_ids(kIdempotentKeys);
  std::vector<std::string> live_missions;  // guarded by ids_mutex

  auto check_invariants = [&]() {
    const MissionStats stats = allocator.Stats();
    if (stats.active_missions > static_cast<std::size_t>(kVehicles)) {
      invariant_violations.fetch_add(1);
    }
    if (stats.vehicles_available + stats.active_missions !=
        stats.vehicles_total) {
      invariant_violations.fetch_add(1);
    }
    int current = static_cast<int>(stats.active_missions);
    int observed = max_active.load();
    while (current > observed &&
           !max_active.compare_exchange_weak(observed, current)) {
      observed = max_active.load();
    }

    auto missions = allocator.ListMissions();
    if (!missions.ok()) {
      invariant_violations.fetch_add(1);
      return;
    }
    std::set<std::string> held_vehicles;
    int held_slots = 0;
    for (const Mission& mission : missions.value()) {
      if (mission.state != MissionState::kComplete &&
          mission.state != MissionState::kFailed &&
          mission.state != MissionState::kCancelled) {
        if (mission.vehicle_held) {
          if (!held_vehicles.insert(mission.vehicle_id).second) {
            invariant_violations.fetch_add(1);  // same vehicle held twice
          }
        }
        if (mission.charge_slot_held)
          ++held_slots;
      }
    }
    if (held_slots > kChargeSlots)
      invariant_violations.fetch_add(1);
  };

  auto worker = [&](int thread_index) {
    std::mt19937 rng(static_cast<std::uint32_t>(0xC0FFEE + thread_index));
    for (int op = 0; op < kOpsPerThread; ++op) {
      // One op in eight releases a random in-flight mission, so the soak
      // exercises the reserve/release paths concurrently rather than just
      // hammering the conflict path.
      if (op % 8 == 7) {
        std::string victim;
        {
          std::lock_guard<std::mutex> lock(ids_mutex);
          if (!live_missions.empty()) {
            victim = live_missions[rng() % live_missions.size()];
          }
        }
        if (!victim.empty()) {
          allocator.StartExecution(victim);  // may already be complete: ignore
          allocator.CompleteMission(victim);
        }
        check_invariants();
        continue;
      }

      MissionRequest request;
      const bool idempotent_op = (op % 4 == 0);
      if (idempotent_op) {
        const int key_index = static_cast<int>(
            rng() % static_cast<std::uint32_t>(kIdempotentKeys));
        request.idempotency_key = "hot-key-" + std::to_string(key_index);
        request.from_zone_id = "D" + std::to_string(key_index % 5);
        request.to_zone_id = "D" + std::to_string((key_index + 1) % 5);
      } else {
        request.idempotency_key =
            "unique-" + std::to_string(thread_index) + "-" + std::to_string(op);
        request.from_zone_id = "D" + std::to_string(rng() % 5);
        request.to_zone_id = "D" + std::to_string((rng() % 5 + 1) % 5);
      }
      request.vehicle_range_m = kVehicleRangeM;

      auto mission = allocator.AllocateMission(request);
      if (mission.ok()) {
        ok_count.fetch_add(1);
        {
          std::lock_guard<std::mutex> lock(ids_mutex);
          live_missions.push_back(mission->id);
        }
        if (idempotent_op) {
          idempotent_ok.fetch_add(1);
          const int key_index = std::stoi(
              request.idempotency_key.substr(std::string("hot-key-").size()));
          std::lock_guard<std::mutex> lock(ids_mutex);
          idempotent_ids[static_cast<std::size_t>(key_index)].insert(
              mission->id);
        }
      } else if (mission.code() == StatusCode::kConflict) {
        conflict_count.fetch_add(1);
      } else if (mission.code() == StatusCode::kInvalidArgument) {
        invalid_count.fetch_add(1);
      } else {
        other_errors.fetch_add(1);
      }

      if (op % 100 == 99)
        check_invariants();
    }
  };

  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < kThreads; ++i)
    threads.emplace_back(worker, i);
  for (std::thread& thread : threads)
    thread.join();
  const auto elapsed = std::chrono::steady_clock::now() - start;

  const int total_ops = kThreads * kOpsPerThread;
  std::cout
      << "[soak] threads=" << kThreads << " ops=" << total_ops
      << " ok=" << ok_count.load() << " conflict=" << conflict_count.load()
      << " invalid=" << invalid_count.load()
      << " other_errors=" << other_errors.load()
      << " max_active=" << max_active.load() << " elapsed_ms="
      << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
      << "\n";

  EXPECT_EQ(other_errors.load(), 0) << "every rejection must be kConflict";
  EXPECT_EQ(invalid_count.load(), 0);
  EXPECT_EQ(invariant_violations.load(), 0);
  EXPECT_GT(ok_count.load(), 0);
  EXPECT_GT(conflict_count.load(), 0) << "the fixture must be contended";
  EXPECT_LE(max_active.load(), kVehicles);
  EXPECT_GT(idempotent_ok.load(), 0);

  // Every idempotency key must have mapped to exactly one mission.
  for (int i = 0; i < kIdempotentKeys; ++i) {
    EXPECT_LE(idempotent_ids[static_cast<std::size_t>(i)].size(), 1u)
        << "idempotency key hot-key-" << i << " produced multiple missions";
  }

  // ---- Drain: complete every mission and check the pool is exact. ----
  auto missions = allocator.ListMissions();
  ASSERT_TRUE(missions.ok());
  int completed = 0;
  for (const Mission& mission : missions.value()) {
    if (mission.state == MissionState::kReserved) {
      ASSERT_TRUE(allocator.StartExecution(mission.id).ok());
      ASSERT_TRUE(allocator.CompleteMission(mission.id).ok());
      ++completed;
    } else if (mission.state == MissionState::kExecuting) {
      ASSERT_TRUE(allocator.CompleteMission(mission.id).ok());
      ++completed;
    }
  }

  const MissionStats final_stats = allocator.Stats();
  EXPECT_EQ(final_stats.vehicles_available,
            static_cast<std::size_t>(kVehicles));
  EXPECT_EQ(final_stats.charge_slots_available,
            static_cast<std::size_t>(kChargeSlots));
  EXPECT_EQ(final_stats.active_missions, 0u);
  EXPECT_EQ(final_stats.allocated + final_stats.idempotent_hits,
            static_cast<std::uint64_t>(ok_count.load()));
  std::cout << "[soak] missions=" << final_stats.missions
            << " completed=" << completed
            << " allocated=" << final_stats.allocated
            << " idempotent_hits=" << final_stats.idempotent_hits
            << " vehicles_free=" << final_stats.vehicles_available << "/"
            << final_stats.vehicles_total
            << " slots_free=" << final_stats.charge_slots_available << "/"
            << final_stats.charge_slots_total << "\n";

  // Exactly one mission row per idempotency key.
  std::map<std::string, int> per_key;
  for (const Mission& mission : missions.value()) {
    per_key[mission.idempotency_key] += 1;
  }
  for (int i = 0; i < kIdempotentKeys; ++i) {
    EXPECT_LE(per_key["hot-key-" + std::to_string(i)], 1);
  }
}

// Zones change while routes are being computed, as they do in the server.
TEST(SoakTest, GraphChangesWhileRoutesAreComputed) {
  TopologyGraph graph = MakeSoakGraph();
  const std::unordered_map<std::string, Zone> zones = graph.zones();
  std::vector<std::string> ids;
  for (const auto& [id, zone] : zones)
    ids.push_back(id);
  const TopologyGraph original = graph;

  std::atomic<bool> stop{false};
  std::atomic<int> routes{0};
  std::vector<std::thread> readers;
  for (int t = 0; t < 4; ++t) {
    readers.emplace_back([&, t] {
      for (std::size_t i = static_cast<std::size_t>(t); !stop.load(); ++i) {
        const std::string& from = ids[i % ids.size()];
        const std::string& to = ids[(i * 7 + 3) % ids.size()];
        graph.ShortestPath(from, to);
        graph.FeasiblePathWithCharging(from, to, 4000.0);
        graph.Summary();
        ++routes;
      }
    });
  }
  for (int round = 0; round < 200 || routes.load() < 200; ++round) {
    Zone extra = zones.at(ids.front());
    extra.id = "extra";
    ASSERT_TRUE(graph.AddZone(extra).ok());
    ASSERT_TRUE(graph.RemoveZone("extra").ok());
  }
  stop.store(true);
  for (std::thread& reader : readers)
    reader.join();
  EXPECT_TRUE(graph == original);
}

}  // namespace
}  // namespace zonegraph
