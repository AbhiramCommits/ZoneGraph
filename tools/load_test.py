#!/usr/bin/env python3
"""Load-tests the server with ghz and writes results/load/<name>.json.

Everything runs in Docker: the server on CPUs 0-2, PostgreSQL on 3-4 and ghz on
5-7. Each cell is the middle one of several rounds, and every round starts with
empty stores.

    docker build -t zonegraph .
    tools/load_test.py                       # memory, sqlite and postgres
    tools/load_test.py --compare OLD_IMAGE   # one job on two images
"""

import argparse
import json
import math
import pathlib
import random
import statistics
import subprocess
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parent.parent
GHZ = "zonegraph-ghz:0.121.0"
POSTGIS = "imresamu/postgis:16-3.5"
ZONES = 1000
CONCURRENCY = [1, 8, 32, 128]
# Methods whose work includes the zone or mission store.
STORED = ["GetZone", "ListZones", "RequestMission"]
GRAPH_ONLY = ["GetPath", "GetTopologySummary", "GetMission", "GetStats"]
SERVICE = {
    "CreateZone": "ZoneService", "GetZone": "ZoneService",
    "ListZones": "ZoneService", "GetPath": "TopologyService",
    "GetTopologySummary": "TopologyService",
}


def docker(*args, check=True):
    done = subprocess.run(["docker", *args], capture_output=True, text=True)
    if check and done.returncode != 0:
        raise RuntimeError(f"docker {' '.join(args)}: {done.stderr}")
    return done.stdout


def make_zones():
    """A square with 4 zones per square km, 15% of them chargers."""
    rng = random.Random(1)
    side_km = math.sqrt(ZONES / 4)
    zones = []
    for i in range(ZONES):
        charge = rng.random() < 0.15
        zones.append({
            "id": f"Z{i:04d}",
            "type": "ZONE_TYPE_CHARGE" if charge else "ZONE_TYPE_DELIVERY",
            "location": {
                "lat": 37 + rng.random() * side_km / 111.195,
                "lon": -122 + rng.random() * side_km / 88.8,
            },
            "capacity": 5,
            "charge_slots": 100000 if charge else 0,
            "active": True,
        })
    return zones


def payloads(folder):
    zones = make_zones()
    rng = random.Random(2)
    trips = [rng.sample(zones, 2) for _ in range(1000)]
    data = {
        "CreateZone": [{"zone": z} for z in zones],
        "GetZone": [{"id": a["id"]} for a, _ in trips],
        "ListZones": [{"center": a["location"], "radius_m": 1000}
                      for a, _ in trips],
        "RequestMission": [{
            "idempotency_key": "{{.UUID}}", "from_zone_id": a["id"],
            "to_zone_id": b["id"], "vehicle_range_m": 6000,
        } for a, b in trips],
        "GetPath": [{"from_zone_id": a["id"], "to_zone_id": b["id"],
                     "vehicle_range_m": 6000} for a, b in trips],
        "GetTopologySummary": {},
        "GetMission": {"mission_id": "mission-1"},
        "GetStats": {},
    }
    for method, body in data.items():
        (folder / f"{method}.json").write_text(json.dumps(body))
    (folder / "zonegraph.proto").write_text(
        (ROOT / "proto/zonegraph.proto").read_text())


class Stack:
    """A server with empty stores."""

    def __init__(self, image, store, vehicles):
        self.stop()
        docker("network", "create", "zg-load")
        args = ["--db", ":memory:" if store == "memory" else "/data/zg.db"]
        env = []
        if store == "postgres":
            docker("run", "-d", "--name", "zg-load-db", "--network", "zg-load",
                   "--cpuset-cpus", "3-4", "-e", "POSTGRES_PASSWORD=load",
                   POSTGIS)
            url = "postgres://postgres:load@zg-load-db/postgres"
            env = ["-e", "ZONEGRAPH_POSTGRES=" + url]
            for _ in range(120):
                ready = docker("exec", "zg-load-db", "psql", "-h", "127.0.0.1",
                               "-tAc", "select 1", url.replace(
                                   "zg-load-db", "127.0.0.1"), check=False)
                if ready.strip() == "1":
                    break
                time.sleep(0.5)
        docker("run", "-d", "--name", "zg-load-server", "--network", "zg-load",
               "--cpuset-cpus", "0-2", "--user", "0", "-v", "/data", *env,
               image, *args, "--vehicles", str(vehicles),
               "--reservation_ttl_ms", "3600000")
        start = time.monotonic()
        while docker("exec", "zg-load-server", "bash", "-c",
                     "exec 3<>/dev/tcp/127.0.0.1/50051 && echo up",
                     check=False).strip() != "up":
            if time.monotonic() - start > 300:
                raise RuntimeError(docker("logs", "zg-load-server"))
            time.sleep(0.2)

    @staticmethod
    def stop():
        for name in ("zg-load-server", "zg-load-db"):
            docker("rm", "-fv", name, check=False)
        docker("network", "rm", "zg-load", check=False)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.stop()


def ghz(folder, method, concurrency, *limit):
    service = SERVICE.get(method, "MissionService")
    out = docker(
        "run", "--rm", "--network", "zg-load", "--cpuset-cpus", "5-7",
        "-v", f"{folder}:/w:ro", GHZ, "--insecure",
        "--proto", "/w/zonegraph.proto",
        "--call", f"zonegraph.v1.{service}.{method}",
        "-D", f"/w/{method}.json", "-c", str(concurrency),
        "--connections", str(min(concurrency, 8)), "-O", "json", *limit,
        "zg-load-server:50051")
    result = json.loads(out)
    codes = result["statusCodeDistribution"]
    # Calls that ghz itself cuts off at the end of a timed run.
    cut = codes.pop("Unavailable", 0) + codes.pop("Canceled", 0)
    if set(codes) != {"OK"} or cut > concurrency:
        raise RuntimeError(f"{method}: {result['statusCodeDistribution']} "
                           f"{result.get('errorDistribution')}")
    latency = {p["percentage"]: p["latency"] / 1e6
               for p in result["latencyDistribution"]}
    return {"rps": result["rps"], "p50_ms": latency[50],
            "p99_ms": latency[99], "calls": codes["OK"]}


def middle(rounds):
    """The round with the median throughput, and the range over all rounds."""
    ordered = sorted(rounds, key=lambda r: r["rps"])
    pick = dict(ordered[len(ordered) // 2])
    pick["rps_range"] = [ordered[0]["rps"], ordered[-1]["rps"]]
    return {k: v if k == "calls" else
            [round(x, 1) for x in v] if k == "rps_range" else round(v, 3)
            for k, v in pick.items()}


def environment():
    info = json.loads(docker("info", "--format", "{{json .}}"))
    return {
        "docker": info["ServerVersion"], "cpus": info["NCPU"],
        "architecture": info["Architecture"], "ghz": GHZ,
        "postgis": POSTGIS, "zones": ZONES,
    }


def save(name, report):
    path = ROOT / "results/load" / f"{name}.json"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(report, indent=1) + "\n")
    print("wrote", path.relative_to(ROOT))


def sweep(args, folder):
    cells = {}
    for number in range(args.rounds):
        for store in ("memory", "sqlite", "postgres"):
            with Stack(args.image, store, 300000) as _:
                def record(method, concurrency, *limit):
                    got = ghz(folder, method, concurrency, *limit)
                    cells.setdefault((store, method, concurrency),
                                     []).append(got)
                    print(number, store, method, concurrency,
                          f"{got['rps']:.0f}/s p99 {got['p99_ms']:.2f} ms",
                          flush=True)

                record("CreateZone", 8, "-n", str(ZONES))
                methods = STORED + (GRAPH_ONLY if store == "memory" else [])
                for method in methods:
                    for concurrency in CONCURRENCY:
                        record(method, concurrency, "-z", f"{args.seconds}s",
                               "--duration-stop", "wait")
    save("methods", {
        "environment": environment(), "rounds": args.rounds,
        "seconds_per_cell": args.seconds,
        "results": [{"store": s, "method": m, "concurrency": c, **middle(r)}
                    for (s, m, c), r in cells.items()],
    })


def compare(args, folder):
    """The same 1,500 missions on an old and on the current image."""
    results = {}
    for _ in range(args.rounds):
        for name, image in (("before", args.compare), ("after", args.image)):
            for store in ("memory", "sqlite"):
                begin = time.monotonic()
                with Stack(image, store, args.vehicles):
                    start = time.monotonic() - begin
                    # One at a time: the old server crashes otherwise.
                    ghz(folder, "CreateZone", 1, "-n", str(ZONES))
                    got = ghz(folder, "RequestMission", 8, "-n", "1500")
                got["start_s"] = start
                results.setdefault((store, name), []).append(got)
                print(store, name, f"{got['rps']:.0f}/s, p99 "
                      f"{got['p99_ms']:.1f} ms, start {start:.1f} s",
                      flush=True)
    save("missions_before_after", {
        "environment": environment(), "rounds": args.rounds,
        "vehicles": args.vehicles, "missions": 1500, "concurrency": 8,
        "results": [{"store": s, "version": v, **middle(r),
                     "start_s": round(statistics.median(
                         x["start_s"] for x in r), 1)}
                    for (s, v), r in results.items()],
    })


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--image", default="zonegraph")
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--seconds", type=int, default=3)
    parser.add_argument("--vehicles", type=int, default=2000,
                        help="fleet size for --compare")
    parser.add_argument("--compare", metavar="OLD_IMAGE")
    args = parser.parse_args()
    docker("build", "-q", "-t", GHZ, "-f", str(ROOT / "tools/ghz.Dockerfile"),
           str(ROOT / "tools"))
    with tempfile.TemporaryDirectory(dir=ROOT) as name:
        folder = pathlib.Path(name)
        payloads(folder)
        (compare if args.compare else sweep)(args, folder)


if __name__ == "__main__":
    main()
