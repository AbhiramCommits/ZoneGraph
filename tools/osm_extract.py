#!/usr/bin/env python3
"""Turns an Overpass answer into data/berlin/zones.csv and no_fly.csv.

    curl -A zonegraph --data-urlencode "data@data/berlin/query.txt" \\
        https://overpass-api.de/api/interpreter -o raw.json
    tools/osm_extract.py raw.json data/berlin

OpenStreetMap has no drone zones, so ordinary places stand in for them:
  residential, commercial and retail areas   delivery zones, at their centre
  supermarkets                               pickup zones
  charging stations for cars                 charging zones
  schools, kindergartens, hospitals          no-fly zones, with their outline
"""

import csv
import json
import pathlib
import sys

NO_FLY = {"school", "kindergarten", "hospital", "prison"}
AREAS = {"residential", "commercial", "retail"}


def centre(ring):
    """Centre of gravity of a closed ring of (lat, lon)."""
    lat0, lon0 = ring[0]
    area = lat = lon = 0.0
    for (y1, x1), (y2, x2) in zip(ring, ring[1:]):
        y1, y2, x1, x2 = y1 - lat0, y2 - lat0, x1 - lon0, x2 - lon0
        cross = x1 * y2 - x2 * y1
        area += cross
        lat += (y1 + y2) * cross
        lon += (x1 + x2) * cross
    if area == 0:
        return ring[0]
    return lat0 + lat / (3 * area), lon0 + lon / (3 * area)


def slots(text):
    """`capacity` is free text. Use it when it is a plain number."""
    return min(max(int(text), 1), 50) if text.isdigit() else 1


def main():
    raw, out = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    data = json.loads(raw.read_text())
    zones, no_fly = [], []
    for element in data["elements"]:
        tags = element.get("tags", {})
        name = f"{element['type'][0]}{element['id']}"
        ring = [(p["lat"], p["lon"]) for p in element.get("geometry", [])]
        closed = len(ring) >= 4 and ring[0] == ring[-1]
        if tags.get("amenity") in NO_FLY:
            if closed:
                no_fly.append((name, ring[:-1]))
            continue
        if element["type"] == "node":
            point = element["lat"], element["lon"]
        elif closed:
            point = centre(ring)
        else:
            continue
        if tags.get("amenity") == "charging_station":
            zones.append((name, "charge", *point,
                          slots(tags.get("capacity", ""))))
        elif tags.get("shop") == "supermarket":
            zones.append((name, "pickup", *point, 0))
        elif tags.get("landuse") in AREAS:
            zones.append((name, "delivery", *point, 0))
    with open(out / "zones.csv", "w", newline="") as file:
        writer = csv.writer(file, lineterminator="\n")
        writer.writerow(["id", "type", "lat", "lon", "charge_slots"])
        for name, kind, lat, lon, count in sorted(zones):
            writer.writerow([name, kind, f"{lat:.7f}", f"{lon:.7f}", count])
    with open(out / "no_fly.csv", "w", newline="") as file:
        writer = csv.writer(file, lineterminator="\n")
        writer.writerow(["id", "lat_lon_pairs"])
        for name, ring in sorted(no_fly):
            writer.writerow([name, " ".join(f"{a:.7f} {b:.7f}"
                                            for a, b in ring)])
    print(len(zones), "zones,", len(no_fly), "no-fly zones, map data of",
          data["osm3s"]["timestamp_osm_base"])


if __name__ == "__main__":
    main()
