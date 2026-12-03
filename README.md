# vulkan-shadow-demo

[![CI](https://github.com/bagobor/vulkan-shadow-demo/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/bagobor/vulkan-shadow-demo/actions/workflows/ci.yml)
[![Web demo](https://github.com/bagobor/vulkan-shadow-demo/actions/workflows/pages.yml/badge.svg?branch=main)](https://bagobor.github.io/vulkan-shadow-demo/)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)
[![C++23](https://img.shields.io/badge/C%2B%2B-23-00599C.svg?logo=cplusplus&logoColor=white)](https://en.cppreference.com/w/cpp/23)
[![Vulkan 1.1](https://img.shields.io/badge/Vulkan-1.1-AC162C.svg?logo=vulkan&logoColor=white)](https://www.vulkan.org/)
[![Slang](https://img.shields.io/badge/shaders-Slang-5C2D91.svg)](https://github.com/shader-slang/slang)
![Platforms](https://img.shields.io/badge/platforms-Linux%20%7C%20Windows%20%7C%20macOS-lightgrey.svg)

A small, self-contained C++23 Vulkan test project: a JSON-defined scene of
PBR-shaded primitives on a huge ground plane, lit by an ambient term plus three
animated coloured point lights, each casting real omnidirectional shadows
through its own slice of a shadow cube array.

Shaders are written in [Slang](https://github.com/shader-slang/slang) and
compiled to SPIR-V.

**Run it in the browser:** <https://bagobor.github.io/vulkan-shadow-demo/>,
the same demo compiled to WebAssembly and drawn with WebGPU (a recent Chrome,
Edge or Firefox, or Safari 26). Straight to a scene:
[materials](https://bagobor.github.io/vulkan-shadow-demo/?scene=materials),
[transparency](https://bagobor.github.io/vulkan-shadow-demo/?scene=transparency),
[frosted glass](https://bagobor.github.io/vulkan-shadow-demo/?scene=frosted),
[depth of field](https://bagobor.github.io/vulkan-shadow-demo/?dof),
[DamagedHelmet](https://bagobor.github.io/vulkan-shadow-demo/?scene=damaged-helmet),
[FlightHelmet](https://bagobor.github.io/vulkan-shadow-demo/?scene=flight-helmet),
[Sponza](https://bagobor.github.io/vulkan-shadow-demo/?scene=sponza).
See [docs/web.md](docs/web.md) for URL options and how it differs.

![screenshot](docs/screenshot.png)

| | | |
| --- | --- | --- |
| ![material test](docs/materials.png) | ![transparent shadows](docs/transparency.png) | ![depth of field](docs/depth-of-field.png) |
| Metallic and roughness sweeps | Partial shadows from transparent objects | Depth of field, Miniature format |

The three most widely used Khronos glTF sample models, rendered by the demo
under its own three shadow-casting lights:

| | | |
| --- | --- | --- |
| ![DamagedHelmet](docs/damaged-helmet.png) | ![FlightHelmet](docs/flight-helmet.png) | ![Sponza](docs/sponza.jpg) |
| DamagedHelmet: all five texture maps, emissive glyphs | FlightHelmet: six textured materials, glass lenses | Sponza: 262k triangles, 69 textures |

More screenshots, with what each one shows and how to reproduce them, are in
the [gallery](docs/features.md#gallery).

## Features

- Omnidirectional point-light shadows in a cube array, with 20-tap PCF and a
  single-pass multiview path
- Cook-Torrance GGX materials from JSON scene files, plus glTF 2.0 models with
  textures, `KHR_materials_variants` and animation
- Sorted transparency that casts coloured, partial and frosted shadows
- Depth of field from a physical thin-lens model, with shaped bokeh
- HDR rendering with a single tonemap, optional HDR presentation
- Instanced draws, an optional depth prepass and per-pass GPU timing
- Every pass in one Slang module, picked by `[[technique(...)]]` annotations
- macOS support through MoltenVK

The full list is in [docs/features.md](docs/features.md).

## Quick start

You need CMake 3.20+, a C++23 compiler and the Vulkan headers and loader. The
build finds or downloads Slang, GLFW, GLM and the other libraries itself.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build
```

```bash
./build/vulkan_shadow_demo
```

Add `-DVSD_SAMPLE_MODELS=ON` to download the Khronos sample models that the
`textured`, `variants` and `damaged-helmet` scenes use, and run
`scripts/fetch-sample-model.sh FlightHelmet Sponza` for the `flight-helmet` and
`sponza` scenes. Pick a scene with `--scene NAME`, for example
`--scene materials`, and a fixed viewpoint with `--camera X,Y,Z --look-at X,Y,Z`.

`WASD` moves, the right mouse button looks around, left click picks an object,
`F1` toggles the controls panel and `Esc` quits.

## Documentation

| Topic | |
| --- | --- |
| [Features and gallery](docs/features.md) | What the demo shows, with screenshots |
| [Using the renderer in another project](https://github.com/bagobor/vsd-render) | The `vsd::render` library: CMake, scenes, meshes and materials in code, properties for UIs, drawing offscreen or inside another engine |
| [Building and running](docs/building.md) | Requirements, platform packages, Slang, sample models |
| [The browser version](docs/web.md) | Live links, URL options, the Emscripten + WebGPU build |
| [Controls and options](docs/usage.md) | Key bindings and every command-line flag |
| [Source layout and conventions](docs/architecture.md) | Where things live; cube face orientation and winding |
| [Shadows, transparency and frosted glass](docs/shadows-and-transparency.md) | The cube array, coloured transparent shadows, frosted scattering and refraction |
| [HDR output](docs/hdr.md) | Compositing in linear and tonemapping once |
| [Depth of field and bokeh](docs/depth-of-field.md) | The lens model and the half-resolution gather |
| [glTF models](docs/gltf.md) | Loading, material variants, textures and animation |
| [Scene files and materials](docs/scenes-and-materials.md) | The JSON scene format and the material model |
| [Shaders](docs/shaders.md) | Technique annotations, pipeline interfaces and Slang notes |
| [The controls panel](docs/ui.md) | How the ImGui panel fits into the renderer |
| [Performance](docs/performance.md) | How cost scales with objects, lights, shadow-casting lights, transparency and materials; the depth prepass and multiview measured |

The design iterations for [click-to-pick](docs/picker-design.md) and
[depth of field](docs/dof-design.md) are kept alongside.

## License

The code, shaders, scene files and the hand-written `monument.gltf` are under
the [MIT License](LICENSE). Libraries fetched at configure time (GLFW, GLM,
nlohmann/json, cgltf, stb_image, Dear ImGui, Slang) and the optional Khronos
sample models keep their own licenses. The variants screenshot shows the Khronos
[ChronographWatch](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/main/Models/ChronographWatch)
sample asset, licensed [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/).
The model screenshots show the Khronos
[DamagedHelmet](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/main/Models/DamagedHelmet)
(CC BY 4.0, with CC BY-NC 4.0 for the earlier version it rebuilds),
[FlightHelmet](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/main/Models/FlightHelmet)
(CC0) and Crytek's
[Sponza](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/main/Models/Sponza)
(CRYENGINE Limited License Agreement). Full credits are in the
[gallery](docs/features.md#gallery).
