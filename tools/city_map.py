#!/usr/bin/env python3
"""Draws results/city/berlin.json on data/berlin as an SVG map.

    tools/city_map.py results/city/berlin.json data/berlin docs/berlin.svg
"""

import csv
import json
import math
import pathlib
import sys

WIDTH = 1200


def main():
    report = json.loads(pathlib.Path(sys.argv[1]).read_text())
    data = pathlib.Path(sys.argv[2])
    with open(data / "zones.csv") as file:
        zones = {r["id"]: r for r in csv.DictReader(file)}
    with open(data / "no_fly.csv") as file:
        no_fly = [list(map(float, r["lat_lon_pairs"].split()))
                  for r in csv.DictReader(file)]
    lats = [float(z["lat"]) for z in zones.values()]
    lons = [float(z["lon"]) for z in zones.values()]
    lats += [lat for ring in no_fly for lat in ring[::2]]
    lons += [lon for ring in no_fly for lon in ring[1::2]]
    south, north, west, east = min(lats), max(lats), min(lons), max(lons)
    squeeze = math.cos(math.radians((south + north) / 2))
    scale = (WIDTH - 40) / ((east - west) * squeeze)
    height = (north - south) * scale + 90

    def xy(lat, lon):
        return (f"{20 + (float(lon) - west) * squeeze * scale:.1f}",
                f"{20 + (north - float(lat)) * scale:.1f}")

    out = [f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {WIDTH} '
           f'{height:.0f}" font-family="sans-serif" font-size="17">',
           f'<rect width="{WIDTH}" height="{height:.0f}" fill="#fff"/>']
    for ring in no_fly:
        points = " ".join(",".join(xy(a, b))
                          for a, b in zip(ring[::2], ring[1::2]))
        out.append(f'<polygon points="{points}" fill="#d64545" '
                   f'fill-opacity=".55" stroke="#a02020"/>')
    most = max(count for _, _, count in report["hops"])
    for a, b, count in sorted(report["hops"], key=lambda h: h[2]):
        (x1, y1), (x2, y2) = (xy(zones[i]["lat"], zones[i]["lon"])
                              for i in (a, b))
        out.append(f'<path d="M{x1} {y1}L{x2} {y2}" stroke="#2a5db0" '
                   f'stroke-width="{0.5 + 4 * count / most:.1f}" '
                   f'stroke-opacity=".3"/>')
    looks = {"delivery": ("#8a8a8a", 2.2), "pickup": ("#1f8a4c", 4.5),
             "charge": ("#f0a202", 4.5)}
    for kind, (colour, size) in looks.items():
        for zone in zones.values():
            if zone["type"] == kind:
                x, y = xy(zone["lat"], zone["lon"])
                out.append(f'<circle cx="{x}" cy="{y}" r="{size}" '
                           f'fill="{colour}"/>')
    y = height - 42
    x = 24
    for label, colour in (("delivery", "#8a8a8a"), ("pickup", "#1f8a4c"),
                          ("charging", "#f0a202"), ("no-fly", "#d64545"),
                          ("flown hops, wider means more", "#2a5db0")):
        out.append(f'<circle cx="{x}" cy="{y - 6:.0f}" r="6" fill="{colour}"/>'
                   f'<text x="{x + 12}" y="{y:.0f}">{label}</text>')
        x += 40 + 9 * len(label)
    out.append(f'<text x="20" y="{height - 14:.0f}" fill="#555">Map data '
               f'© OpenStreetMap contributors, ODbL</text></svg>')
    pathlib.Path(sys.argv[3]).write_text("\n".join(out) + "\n")


if __name__ == "__main__":
    main()
