#!/usr/bin/env python3
"""Draws the charts in docs/perf/ from the CSV scripts/perf/bench.py writes.

Standard library only: each chart is a small hand-written SVG, so the docs need
no plotting package to regenerate.

Usage: scripts/perf/plot.py [--csv docs/perf/results.csv] [--out docs/perf]
"""

import argparse
import csv
import math
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

# Categorical slots 1-3 of a palette validated for colour-vision deficiency;
# every chart here has three series or fewer, in this fixed order.
SERIES_COLOURS = ["#2a78d6", "#eb6834", "#1baf7a"]
SURFACE = "#fcfcfb"
TEXT = "#0b0b0b"
TEXT_2 = "#52514e"
GRID = "#e4e3df"
AXIS = "#b9b8b2"

W, H = 720, 380
LEFT, RIGHT, TOP, BOTTOM = 64, 190, 56, 52


def nice_ceiling(value):
    if value <= 0:
        return 1.0
    exponent = math.floor(math.log10(value))
    for step in (1, 2, 2.5, 5, 10):
        top = step * 10 ** exponent
        if top >= value:
            return top
    return 10 ** (exponent + 1)


def fmt(v):
    if v >= 1000:
        return f"{v / 1000:g}k"
    return f"{v:g}"


def chart(title, subtitle, series, x_label, y_label, log_x, path):
    """series: list of (name, [(x, y), ...]) in slot order."""
    xs = sorted({x for _, points in series for x, _ in points})
    y_max = nice_ceiling(max(y for _, points in series for _, y in points) * 1.05)
    pw, ph = W - LEFT - RIGHT, H - TOP - BOTTOM

    if log_x:
        lo, hi = math.log10(xs[0]), math.log10(xs[-1])
        sx = lambda x: LEFT + (math.log10(x) - lo) / (hi - lo or 1) * pw
    else:
        lo, hi = xs[0], xs[-1]
        sx = lambda x: LEFT + (x - lo) / (hi - lo or 1) * pw
    sy = lambda y: TOP + ph - y / y_max * ph

    out = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" '
           f'viewBox="0 0 {W} {H}" font-family="-apple-system, Segoe UI, Helvetica, Arial, '
           f'sans-serif">',
           f'<rect width="{W}" height="{H}" rx="8" fill="{SURFACE}"/>',
           f'<text x="{LEFT}" y="24" font-size="15" font-weight="600" fill="{TEXT}">{title}</text>',
           f'<text x="{LEFT}" y="42" font-size="12" fill="{TEXT_2}">{subtitle}</text>']

    # Horizontal grid and y ticks.
    ticks = 5
    for i in range(ticks + 1):
        v = y_max * i / ticks
        y = sy(v)
        out.append(f'<line x1="{LEFT}" x2="{LEFT + pw}" y1="{y:.1f}" y2="{y:.1f}" '
                   f'stroke="{GRID if i else AXIS}" stroke-width="1"/>')
        out.append(f'<text x="{LEFT - 8}" y="{y + 4:.1f}" font-size="11" text-anchor="end" '
                   f'fill="{TEXT_2}">{v:g}</text>')
    out.append(f'<text x="16" y="{TOP + ph / 2:.1f}" font-size="11" fill="{TEXT_2}" '
               f'text-anchor="middle" transform="rotate(-90 16 {TOP + ph / 2:.1f})">{y_label}</text>')

    # X ticks at every measured point.
    for x in xs:
        px = sx(x)
        out.append(f'<line x1="{px:.1f}" x2="{px:.1f}" y1="{TOP + ph}" y2="{TOP + ph + 4}" '
                   f'stroke="{AXIS}"/>')
        out.append(f'<text x="{px:.1f}" y="{TOP + ph + 17}" font-size="11" text-anchor="middle" '
                   f'fill="{TEXT_2}">{fmt(x)}</text>')
    out.append(f'<text x="{LEFT + pw / 2:.1f}" y="{H - 12}" font-size="11" text-anchor="middle" '
               f'fill="{TEXT_2}">{x_label}</text>')

    # Lines, markers, and a direct label at each line's end (which doubles as
    # the legend). Labels are nudged apart so close endings do not collide.
    ends = []
    for i, (name, points) in enumerate(series):
        colour = SERIES_COLOURS[i]
        points = sorted(points)
        d = " ".join(f"{'M' if j == 0 else 'L'}{sx(x):.1f},{sy(y):.1f}"
                     for j, (x, y) in enumerate(points))
        out.append(f'<path d="{d}" fill="none" stroke="{colour}" stroke-width="2" '
                   f'stroke-linejoin="round" stroke-linecap="round"/>')
        for x, y in points:
            out.append(f'<circle cx="{sx(x):.1f}" cy="{sy(y):.1f}" r="4" fill="{colour}" '
                       f'stroke="{SURFACE}" stroke-width="2"><title>{name}: {fmt(x)} -> '
                       f'{y:.2f} ms</title></circle>')
        x_end, y_end = points[-1]
        ends.append([sy(y_end), name, colour, y_end])
    def wrap(name):
        lines, line = [], ""
        for w in name.split(" "):
            if len(line) + len(w) > 22 and line:
                lines.append(line)
                line = w
            else:
                line = (line + " " + w).strip()
        return lines + [line]

    # Stack the label blocks top to bottom in the order the lines end, each
    # pushed below the previous one's last line so multi-line names never meet.
    ends.sort()
    placed, cursor = [], TOP
    for y, name, colour, value in ends:
        lines = wrap(name)
        y = max(y, cursor)
        placed.append((y, lines, colour, value))
        cursor = y + (len(lines) + 1) * 13 + 8
    for y, lines, colour, value in placed:
        lx = LEFT + pw + 12
        out.append(f'<rect x="{lx}" y="{y - 9:.1f}" width="10" height="10" rx="2" fill="{colour}"/>')
        for k, text in enumerate(lines):
            out.append(f'<text x="{lx + 16}" y="{y + k * 13:.1f}" font-size="11" '
                       f'fill="{TEXT}">{text}</text>')
        out.append(f'<text x="{lx + 16}" y="{y + len(lines) * 13:.1f}" font-size="11" '
                   f'fill="{TEXT_2}">{value:.2f} ms</text>')
    out.append("</svg>")
    path.write_text("\n".join(out) + "\n")
    print(f"wrote {path.relative_to(ROOT) if path.is_relative_to(ROOT) else path}")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--csv", default=str(ROOT / "docs" / "perf" / "results.csv"))
    parser.add_argument("--out", default=str(ROOT / "docs" / "perf"))
    options = parser.parse_args()
    out = Path(options.out)

    with open(options.csv) as f:
        rows = list(csv.DictReader(f))

    def pick(sweep, metric, series=None):
        names = []
        for r in rows:
            if r["sweep"] == sweep and r["series"] not in names:
                names.append(r["series"])
        if series is not None:
            names = [n for n in names if n in series]
        return [(n, [(float(r["x"]), float(r[metric])) for r in rows
                     if r["sweep"] == sweep and r["series"] == n]) for n in names]

    def passes(sweep, series_name):
        # One series split into its two passes plus the total.
        sel = [r for r in rows if r["sweep"] == sweep and r["series"] == series_name]
        return [(label, [(float(r["x"]), float(r[key])) for r in sel])
                for label, key in (("GPU total", "gpu_ms"), ("scene pass", "scene_ms"),
                                   ("shadow pass", "shadow_ms"))]

    setup = "Apple M5, MoltenVK, 1280x720, 4x MSAA, 512² shadow cubes; median of 5, GPU kept saturated"
    have = {r["sweep"] for r in rows}
    if "objects" in have:
        chart("GPU time vs object count", setup + "; 3 shadow lights",
              passes("objects", "opaque boxes"), "opaque boxes (log scale)", "ms per frame",
              True, out / "objects.svg")
        chart("Frame time vs object count", "wall clock per frame, CPU included; " + setup,
              pick("objects", "frame_ms"), "opaque boxes (log scale)", "ms per frame",
              True, out / "objects-frame.svg")
    if "lights" in have:
        chart("GPU time vs light count (no shadows)", setup + "; 1,100 objects",
              passes("lights", "no shadows"), "lights", "ms per frame", False,
              out / "lights.svg")
    if "shadow_lights" in have:
        chart("GPU time vs shadow-casting lights", setup + "; 8 lights, 1,100 objects",
              pick("shadow_lights", "gpu_ms"), "lights casting shadows (of 8)",
              "ms per frame", False, out / "shadow-lights.svg")
        chart("Shadow pass vs shadow-casting lights", setup + "; 8 lights, 1,100 objects",
              pick("shadow_lights", "shadow_ms"), "lights casting shadows (of 8)",
              "ms per frame", False, out / "shadow-lights-pass.svg")
    if "transparent" in have:
        chart("GPU time vs transparent object count", setup + "; 3 shadow lights",
              pick("transparent", "gpu_ms"), "boxes (log scale)", "ms per frame", True,
              out / "transparent.svg")
    if "materials" in have:
        chart("GPU time vs material count", setup + "; 1,024 boxes",
              pick("materials", "gpu_ms"), "materials (log scale)", "ms per frame", True,
              out / "materials.svg")
        chart("Frame time vs material count", "wall clock per frame, CPU included; " + setup,
              pick("materials", "frame_ms"), "materials (log scale)", "ms per frame", True,
              out / "materials-frame.svg")


if __name__ == "__main__":
    main()
