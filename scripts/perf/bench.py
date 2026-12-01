#!/usr/bin/env python3
"""Performance sweeps for vulkan_shadow_demo.

Runs the demo over a range of object, light, shadow-light, transparent-object
and material counts and writes one CSV row per configuration. Standard library
only; plot the CSV with scripts/perf/plot.py.

Method (see docs/performance.md for why):
  * --no-vsync --no-ui, a fixed window, the default 4x MSAA and 512^2 shadow cube.
  * --bench-repeat K renders every frame's shadow and scene passes K times, K
    picked per configuration so one presented frame holds ~25 ms of GPU work.
    macOS paces presentation even with --no-vsync, so a light frame otherwise
    leaves the GPU idle and its clocks drop: single-frame timings came out
    1.5-4x too high and swung 2x between identical runs.
  * GPU time per pass from --stats, which divides by K.
  * Frame time is the wall clock the demo itself measures from frame 31 to
    the last, divided by K: throughput with the GPU saturated, CPU recording
    included. Process start-up and scene build stay out of it.
  * Every number is the median of --reps runs. The repetitions are
    interleaved - every configuration once, then every configuration again -
    after a warm-up, so GPU clock ramp-up and thermal drift on a fanless
    machine land on all configurations alike instead of on whichever ran first.

The material sweep needs scenes with N materials; this script generates them
(scene JSON, and glTF files with N untextured or N textured materials) under
the --work directory, which defaults to build/perf.

Usage:
  scripts/perf/bench.py                         # every sweep, ~35 minutes
  scripts/perf/bench.py --sweeps lights,objects --reps 1 --quick
"""

import argparse
import base64
import csv
import json
import os
import re
import statistics
import struct
import subprocess
import sys
import time
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

STATS = {
    "shadow_ms": re.compile(r"^\s*shadow pass\s+([\d.]+) ms", re.M),
    "scene_ms": re.compile(r"^\s*scene pass\s+([\d.]+) ms", re.M),
    "gpu_ms": re.compile(r"^\s*total\s+([\d.]+) ms", re.M),
    "frame_ms": re.compile(r"^Frame time \(wall clock[^)]*\): ([\d.]+) ms", re.M),
}
SCENE_LINE = re.compile(
    r"(\d+) objects, (\d+) instances \((\d+) transparent\), (\d+) triangles, (\d+) meshes")


# --------------------------------------------------------------------- sweeps
#
# Each sweep is a list of (series, x, extra arguments). The x value is what the
# chart puts on its horizontal axis.

def sweep_objects(quick):
    counts = [100, 1000, 10000] if quick else [100, 300, 1000, 3000, 10000, 30000, 100000]
    return [("opaque boxes", n, ["--scene", "perf-objects", "--boxes", str(n)]) for n in counts]


def sweep_lights(quick):
    # Shading cost alone: no light casts a shadow, so the shadow pass is a
    # clear of one cube and every extra light is one more BRDF per fragment.
    counts = [1, 4, 8] if quick else range(1, 9)
    return [("no shadows", n, ["--scene", "perf-lights", "--lights", str(n),
                               "--shadow-lights", "0"]) for n in counts]


def sweep_shadow_lights(quick):
    # Eight lights shade every frame; this many of them also render a cube.
    counts = [0, 3, 8] if quick else range(0, 9)
    rows = []
    for n in counts:
        base = ["--scene", "perf-lights", "--lights", "8", "--shadow-lights", str(n)]
        # Multiview takes at most five cubes (30 of 32 view-mask bits); past
        # that the renderer falls back to a pass per face on its own, so the
        # series is labelled for what actually ran.
        rows.append(("multiview (6 passes per light past 5)", n, base))
        rows.append(("6 passes per light", n, base + ["--no-multiview"]))
    return rows


def sweep_transparent(quick):
    counts = [10, 100, 1000] if quick else [1, 10, 30, 100, 300, 1000, 3000]
    rows = []
    for n in counts:
        rows.append(("clear glass", n, ["--scene", "perf-transparent", "--boxes", str(n)]))
        rows.append(("frosted glass", n, ["--scene", "perf-frosted", "--boxes", str(n)]))
        rows.append(("opaque (reference)", n, ["--scene", "perf-objects", "--boxes", str(n)]))
    return rows


def sweep_materials(quick, work):
    counts = [1, 16, 256] if quick else [1, 4, 16, 64, 256, 1024]
    rows = []
    for n in counts:
        rows.append(("scene-file materials (untextured)", n,
                     ["--scene", str(write_scatter_scene(work, n))]))
        rows.append(("glTF materials, untextured", n,
                     ["--scene", str(write_gltf_scene(work, n, textured=False))]))
        rows.append(("glTF materials, textured", n,
                     ["--scene", str(write_gltf_scene(work, n, textured=True))]))
    return rows


# ------------------------------------------------------------ material scenes

MATERIAL_OBJECTS = 1024  # constant across the sweep: only the material count moves
GRID = 32                # 32 x 32 boxes
SPACING = 6.0


def hue_rgb(i, n):
    h = (i / max(n, 1)) % 1.0
    k = lambda m: (m + h * 6.0) % 6.0
    f = lambda m: 0.75 - 0.45 * max(0.0, min(k(m), 4.0 - k(m), 1.0))
    return [round(f(5), 4), round(f(3), 4), round(f(1), 4)]


def write_scatter_scene(work, n):
    """Untextured materials from the scene file: N named materials, one scatter.

    The PBR factors travel per instance, so this should cost the same at any N.
    """
    path = work / f"materials-scatter-{n}.json"
    materials = {"floor": {"color": [0.40, 0.41, 0.43], "metallic": 0.0, "roughness": 0.85}}
    names = []
    for i in range(n):
        name = f"m{i}"
        names.append(name)
        materials[name] = {"color": hue_rgb(i, n), "metallic": (i % 3) * 0.5,
                           "roughness": 0.2 + 0.6 * ((i * 7) % 11) / 10.0}
    scene = {
        "name": f"Profiling: {n} scene-file materials",
        "materials": materials,
        "objects": [{"primitive": "plane", "material": "floor", "scale": [260, 1, 260],
                     "grid": True}],
        "scatter": [{"primitive": "box", "count": MATERIAL_OBJECTS, "seed": 4242, "area": 95,
                     "materials": names, "randomYaw": True, "sitOnGround": True,
                     "scale": {"min": [2, 2, 2], "max": [2, 2, 2]}}],
    }
    path.write_text(json.dumps(scene, indent=1))
    return path


def png_bytes(width, height, rgb_a, rgb_b):
    """A two-colour checker as an RGB PNG, written with zlib alone."""
    rows = bytearray()
    for y in range(height):
        rows.append(0)  # filter: none
        for x in range(width):
            rows.extend(rgb_a if ((x // 16) + (y // 16)) % 2 == 0 else rgb_b)

    def chunk(kind, data):
        body = kind + data
        return struct.pack(">I", len(data)) + body + struct.pack(">I", zlib.crc32(body))

    header = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) +
            chunk(b"IDAT", zlib.compress(bytes(rows), 6)) + chunk(b"IEND", b""))


def cube_geometry():
    """A unit cube with per-face normals and UVs: 24 vertices, 36 indices."""
    faces = [((1, 0, 0), (0, 0, -1), (0, 1, 0)), ((-1, 0, 0), (0, 0, 1), (0, 1, 0)),
             ((0, 1, 0), (1, 0, 0), (0, 0, -1)), ((0, -1, 0), (1, 0, 0), (0, 0, 1)),
             ((0, 0, 1), (1, 0, 0), (0, 1, 0)), ((0, 0, -1), (-1, 0, 0), (0, 1, 0))]
    pos, nrm, uv, idx = [], [], [], []
    for n, u, v in faces:
        base = len(pos)
        for su, sv in ((-1, -1), (1, -1), (1, 1), (-1, 1)):
            pos.append(tuple(0.5 * (n[i] + su * u[i] + sv * v[i]) for i in range(3)))
            nrm.append(n)
            uv.append(((su + 1) / 2, (1 - sv) / 2))
        idx += [base, base + 1, base + 2, base, base + 2, base + 3]
    return pos, nrm, uv, idx


def write_gltf_scene(work, n, textured):
    """A glTF of 1024 cubes on a grid, cycling through N materials.

    Static nodes are baked and merged per material by the loader, so N
    materials become N draws whatever the node count. Textured, each material
    also has its own base colour map, so its own descriptor set.
    """
    tag = "textured" if textured else "plain"
    gltf_path = work / f"materials-{tag}-{n}.gltf"
    pos, nrm, uv, idx = cube_geometry()
    blob = bytearray()

    def append(fmt, values):
        offset = len(blob)
        for v in values:
            blob.extend(struct.pack(fmt, *v) if isinstance(v, tuple) else struct.pack(fmt, v))
        while len(blob) % 4:
            blob.append(0)
        return offset, len(blob) - offset

    views, accessors = [], []
    for data, fmt, kind, target in ((pos, "<3f", "VEC3", 34962), (nrm, "<3f", "VEC3", 34962),
                                    (uv, "<2f", "VEC2", 34962), (idx, "<I", "SCALAR", 34963)):
        offset, length = append(fmt, data)
        views.append({"buffer": 0, "byteOffset": offset, "byteLength": length, "target": target})
        accessor = {"bufferView": len(views) - 1, "count": len(data),
                    "componentType": 5125 if kind == "SCALAR" else 5126, "type": kind}
        if data is pos:
            accessor["min"], accessor["max"] = [-0.5] * 3, [0.5] * 3
        accessors.append(accessor)

    materials, textures, images, meshes = [], [], [], []
    for i in range(n):
        rgb = hue_rgb(i, n)
        material = {"name": f"m{i}", "pbrMetallicRoughness": {
            "metallicFactor": (i % 3) * 0.5, "roughnessFactor": 0.2 + 0.6 * ((i * 7) % 11) / 10.0}}
        if textured:
            png = work / f"tex-{i}.png"
            if not png.exists():
                a = bytes(int(c * 255) for c in rgb)
                b = bytes(int(c * 140) for c in rgb)
                png.write_bytes(png_bytes(128, 128, a, b))
            images.append({"uri": png.name})
            textures.append({"source": i})
            material["pbrMetallicRoughness"]["baseColorTexture"] = {"index": i}
        else:
            material["pbrMetallicRoughness"]["baseColorFactor"] = rgb + [1.0]
        materials.append(material)
        meshes.append({"primitives": [{"attributes": {"POSITION": 0, "NORMAL": 1,
                                                      "TEXCOORD_0": 2},
                                       "indices": 3, "material": i}]})

    nodes = []
    half = (GRID - 1) * SPACING / 2
    for k in range(MATERIAL_OBJECTS):
        x, z = k % GRID, k // GRID
        nodes.append({"mesh": k % n, "translation": [x * SPACING - half, 1.0, z * SPACING - half],
                      "scale": [2.0, 2.0, 2.0]})

    gltf = {
        "asset": {"version": "2.0", "generator": "scripts/perf/bench.py"},
        "scene": 0, "scenes": [{"nodes": list(range(len(nodes)))}],
        "nodes": nodes, "meshes": meshes, "materials": materials,
        "accessors": accessors, "bufferViews": views,
        "buffers": [{"byteLength": len(blob),
                     "uri": "data:application/octet-stream;base64," +
                            base64.b64encode(bytes(blob)).decode()}],
    }
    if textured:
        gltf["textures"], gltf["images"] = textures, images
        gltf["samplers"] = [{}]
    gltf_path.write_text(json.dumps(gltf))

    scene_path = work / f"materials-{tag}-{n}.json"
    scene = {
        "name": f"Profiling: {n} glTF materials ({tag})",
        "materials": {"floor": {"color": [0.40, 0.41, 0.43], "metallic": 0.0,
                                "roughness": 0.85}},
        "objects": [{"primitive": "plane", "material": "floor", "scale": [260, 1, 260],
                     "grid": True},
                    {"model": gltf_path.name, "position": [0, 0, 0]}],
    }
    scene_path.write_text(json.dumps(scene, indent=1))
    return scene_path


# --------------------------------------------------------------------- runner

def run_once(exe, args, frames, width, height):
    command = [str(exe), "--width", str(width), "--height", str(height), "--no-ui",
               "--no-vsync", "--stats", "--frames", str(frames)] + args
    start = time.perf_counter()
    done = subprocess.run(command, capture_output=True, text=True, cwd=ROOT)
    elapsed = time.perf_counter() - start
    out = done.stdout + done.stderr
    if done.returncode != 0:
        raise RuntimeError(f"{' '.join(command)} failed:\n{out[-2000:]}")
    result = {"wall_s": elapsed}
    for key, pattern in STATS.items():
        match = pattern.search(out)
        result[key] = float(match.group(1)) if match else float("nan")
    scene = SCENE_LINE.search(out)
    if scene:
        result["instances"] = int(scene.group(2))
        result["triangles"] = int(scene.group(4))
    result["fallback"] = "falling back to one pass per cube face" in out
    return result


TARGET_BATCH_MS = 25.0


def pick_repeat(exe, args, width, height):
    """K such that K frames' GPU work fills ~25 ms, from a short saturated probe."""
    probe = run_once(exe, args + ["--bench-repeat", "8"], 60, width, height)
    return max(1, min(64, round(TARGET_BATCH_MS / max(probe["gpu_ms"], 0.05))))


def sample(exe, args, frames, width, height, repeat):
    result = run_once(exe, args + ["--bench-repeat", str(repeat)], frames, width, height)
    result["frame_ms"] /= repeat
    result["repeat"] = repeat
    return result


def summarise(samples):
    median = lambda key: statistics.median(s[key] for s in samples)
    return {
        "shadow_ms": median("shadow_ms"), "scene_ms": median("scene_ms"),
        "gpu_ms": median("gpu_ms"), "frame_ms": median("frame_ms"),
        "frame_ms_min": min(s["frame_ms"] for s in samples),
        "frame_ms_max": max(s["frame_ms"] for s in samples),
        "instances": samples[0].get("instances", ""),
        "triangles": samples[0].get("triangles", ""),
        "fallback": samples[0]["fallback"],
        "repeat": samples[0]["repeat"],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--exe", default=str(ROOT / "build" / "vulkan_shadow_demo"))
    parser.add_argument("--out", default=str(ROOT / "docs" / "perf" / "results.csv"))
    parser.add_argument("--work", default=str(ROOT / "build" / "perf"))
    parser.add_argument("--sweeps", default="objects,lights,shadow_lights,transparent,materials")
    parser.add_argument("--reps", type=int, default=5)
    parser.add_argument("--frames", type=int, default=150, help="presented frames per run")
    # Window size in points: on a 2x Retina display 640x360 is a 1280x720 surface.
    parser.add_argument("--width", type=int, default=640)
    parser.add_argument("--height", type=int, default=360)
    parser.add_argument("--quick", action="store_true", help="three points per sweep")
    options = parser.parse_args()

    work = Path(options.work)
    work.mkdir(parents=True, exist_ok=True)
    out = Path(options.out)
    out.parent.mkdir(parents=True, exist_ok=True)

    builders = {
        "objects": lambda: sweep_objects(options.quick),
        "lights": lambda: sweep_lights(options.quick),
        "shadow_lights": lambda: sweep_shadow_lights(options.quick),
        "transparent": lambda: sweep_transparent(options.quick),
        "materials": lambda: sweep_materials(options.quick, work),
    }
    fields = ["sweep", "series", "x", "shadow_ms", "scene_ms", "gpu_ms", "frame_ms",
              "frame_ms_min", "frame_ms_max", "instances", "triangles", "fallback", "repeat", "args"]

    # Rewrite only the sweeps being run, keeping rows from any others.
    selected = [s.strip() for s in options.sweeps.split(",") if s.strip()]
    kept = []
    if out.exists():
        with out.open() as f:
            kept = [r for r in csv.DictReader(f) if r["sweep"] not in selected]

    configs = [(sweep, series, x, args) for sweep in selected
               for series, x, args in builders[sweep]()]
    exe = Path(options.exe)
    print(f"{len(configs)} configurations x {options.reps} reps; warming up", flush=True)
    run_once(exe, ["--scene", "perf-lights"], 600, options.width, options.height)

    repeats = []
    for sweep, series, x, args in configs:
        repeats.append(pick_repeat(exe, args, options.width, options.height))
        print(f"[{sweep}] {series} x={x}: --bench-repeat {repeats[-1]}", flush=True)

    samples = [[] for _ in configs]
    for rep in range(options.reps):
        for i, (sweep, series, x, args) in enumerate(configs):
            samples[i].append(sample(exe, args, options.frames, options.width,
                                     options.height, repeats[i]))
            last = samples[i][-1]
            print(f"rep {rep + 1}/{options.reps} [{sweep}] {series} x={x}: "
                  f"gpu {last['gpu_ms']:.3f} ms (shadow {last['shadow_ms']:.3f}, "
                  f"scene {last['scene_ms']:.3f}), frame {last['frame_ms']:.3f} ms", flush=True)

        # Rewrite after every repetition, so an interrupted run keeps the
        # medians of the repetitions it finished.
        rows = list(kept)
        for (sweep, series, x, args), taken in zip(configs, samples):
            rows.append({"sweep": sweep, "series": series, "x": x, **summarise(taken),
                         "args": " ".join(os.path.relpath(a, ROOT) if os.path.isabs(a) else a
                                          for a in args)})
        with out.open("w", newline="") as f:
            writer = csv.DictWriter(f, fieldnames=fields)
            writer.writeheader()
            for row in rows:
                writer.writerow({k: (f"{v:.4f}" if isinstance(v, float) else v)
                                 for k, v in row.items() if k in fields})
    print(f"wrote {out}")


if __name__ == "__main__":
    sys.exit(main())
