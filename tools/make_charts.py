#!/usr/bin/env python3
"""Draws docs/latency.svg from results/bench/*.json. Standard library only.

Two panels (p50 and p99), each with the durable and the non-durable round trip, on one log scale. Markers are the
median of the runs; the thin bars span the lowest and highest run.
"""
import glob
import json
import math
import sys

INK, MUTED, GRID, SURFACE = "#191919", "#666666", "#e4e4e4", "#ffffff"
SERIES = [("replicated_durable", "with fsync on a majority", "#257de0"),
          ("replicated_not_durable", "without fsync: NOT durable", "#f47230")]


def load(folder):
    data = {}
    for key, _, _ in SERIES:
        rows = []
        for path in glob.glob(f"{folder}/{key}_[0-9]*.json"):
            with open(path) as f:
                row = json.load(f)
            # A point where the cluster did not keep up is saturation, not latency.
            if row["unanswered"] == 0 and row["acknowledged_per_s"]["min"] >= 0.99 * row["offered_per_s"]:
                rows.append(row)
        data[key] = sorted(rows, key=lambda r: r["offered_per_s"])
    return data


def main(folder, out):
    data = load(folder)
    rates = sorted({r["offered_per_s"] for rows in data.values() for r in rows})
    values = [r[q][k] for rows in data.values() for r in rows for q in ("latency_us_p50", "latency_us_p99") for k in ("min", "max")]
    lo = 10 ** math.floor(math.log10(min(values)))
    hi = 10 ** math.ceil(math.log10(max(values)))
    width, height, top, bottom = 860, 400, 108, 344
    svg = [f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {width} {height}" font-family="system-ui, sans-serif" role="img" '
           f'aria-label="Replicated round-trip latency by request rate, with and without fsync">',
           f'<rect width="{width}" height="{height}" fill="{SURFACE}"/>',
           f'<text x="24" y="30" font-size="16" font-weight="600" fill="{INK}">Replicated round trip, three processes on one machine</text>',
           f'<text x="24" y="50" font-size="12" fill="{MUTED}">Latency from the scheduled send time, log scale. Points: median of runs; bars: lowest and highest run.</text>']
    x = 24
    for _, name, color in SERIES:
        svg.append(f'<circle cx="{x + 5}" cy="72" r="5" fill="{color}"/><text x="{x + 16}" y="76" font-size="12" fill="{INK}">{name}</text>')
        x += 210

    def ypos(v):
        return bottom - (math.log10(v) - math.log10(lo)) / (math.log10(hi) - math.log10(lo)) * (bottom - top)

    for panel, (field, title) in enumerate((("latency_us_p50", "p50"), ("latency_us_p99", "p99"))):
        left, right = 74 + panel * 410, 420 + panel * 410
        svg.append(f'<text x="{left}" y="{top - 8}" font-size="13" font-weight="600" fill="{INK}">{title}</text>')
        for e in range(round(math.log10(lo)), round(math.log10(hi)) + 1):
            y = ypos(10 ** e)
            label = f"{10 ** e // 1000} ms" if e >= 3 else f"{10 ** e} µs"
            svg.append(f'<line x1="{left}" x2="{right}" y1="{y:.1f}" y2="{y:.1f}" stroke="{GRID}"/>'
                       f'<text x="{left - 8}" y="{y + 4:.1f}" font-size="11" text-anchor="end" fill="{MUTED}">{label}</text>')
        step = (right - left - 40) / max(1, len(rates) - 1)
        for i, rate in enumerate(rates):
            svg.append(f'<text x="{left + 20 + i * step:.1f}" y="{bottom + 18}" font-size="11" text-anchor="middle" fill="{MUTED}">{rate // 1000}k</text>')
        svg.append(f'<text x="{(left + right) / 2}" y="{bottom + 38}" font-size="11" text-anchor="middle" fill="{MUTED}">requests offered per second</text>')
        for key, name, color in SERIES:
            pts = [(left + 20 + rates.index(r["offered_per_s"]) * step, r) for r in data[key]]
            path = " ".join(f"{px:.1f},{ypos(r[field]['median']):.1f}" for px, r in pts)
            svg.append(f'<polyline points="{path}" fill="none" stroke="{color}" stroke-width="2"/>')
            for px, r in pts:
                q = r[field]
                svg.append(f'<line x1="{px:.1f}" x2="{px:.1f}" y1="{ypos(q["min"]):.1f}" y2="{ypos(q["max"]):.1f}" stroke="{color}" stroke-width="1"/>'
                           f'<circle cx="{px:.1f}" cy="{ypos(q["median"]):.1f}" r="4.5" fill="{color}" stroke="{SURFACE}" stroke-width="2">'
                           f'<title>{name}, {r["offered_per_s"]} per second: {title} {q["median"]:.0f} µs</title></circle>')
    svg.append("</svg>")
    with open(out, "w") as f:
        f.write("\n".join(svg) + "\n")


if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else "results/bench", sys.argv[2] if len(sys.argv) > 2 else "docs/latency.svg")
