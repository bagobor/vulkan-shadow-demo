# The browser version

The same demo, compiled to WebAssembly with Emscripten and drawn through
WebGPU, runs at **<https://bagobor.github.io/vulkan-shadow-demo/>**. It needs a
browser with WebGPU: a recent Chrome, Edge or Firefox, or Safari 26 or
later.

| Scene | Link |
| --- | --- |
| Materials on a plane (the default) | [open](https://bagobor.github.io/vulkan-shadow-demo/) |
| Material test | [open](https://bagobor.github.io/vulkan-shadow-demo/?scene=materials) |
| Transparency and shadows | [open](https://bagobor.github.io/vulkan-shadow-demo/?scene=transparency) |
| Frosted glass | [open](https://bagobor.github.io/vulkan-shadow-demo/?scene=frosted) |
| Depth of field | [open](https://bagobor.github.io/vulkan-shadow-demo/?dof) |
| DamagedHelmet | [open](https://bagobor.github.io/vulkan-shadow-demo/?scene=damaged-helmet) |
| FlightHelmet | [open](https://bagobor.github.io/vulkan-shadow-demo/?scene=flight-helmet) |
| Sponza | [open](https://bagobor.github.io/vulkan-shadow-demo/?scene=sponza) |
| Material variants | [open](https://bagobor.github.io/vulkan-shadow-demo/?scene=variants) |

The scene picker in the page's top bar lists the rest, the profiling scenes
included.

## Options in the URL

Every query parameter becomes a command-line option, so the flags in
[usage.md](usage.md) work as they do natively: `?scene=sponza&lights=6`,
`?camera=14,8,18&look-at=0,3,0`, `?msaa=1&no-ui`. A parameter without a value
is a bare flag (`?dof`). The helmet and Sponza scenes start from the README
screenshots' viewpoints unless the URL names its own.

The Khronos sample models are not part of the page. A scene that places them
downloads them first, from the same pinned commit of
[glTF-Sample-Assets](https://github.com/KhronosGroup/glTF-Sample-Assets) the
native build uses; Sponza is about 50 MB.

## What differs from the Vulkan build

- The six faces of each shadow cube are six passes: WebGPU has no multiview.
- No depth prepass, HDR presentation or `--bench-repeat`, and no GPU
  timestamps, so `--stats` has no per-pass times.
- `P` and `--screenshot` download a PNG instead of writing a BMP.
- Loading another scene reloads the page, so its models can download first.

Everything else is the same code: the scene loader, camera, picking, ImGui
panel and the shaders. sfxc cooks `vsd.slang` into a WGSL package
(`vsd_web.sfxpkg`), as the native build cooks it to SPIR-V, and the WebGPU
renderer makes its pipelines and bind groups from it with
[slang-effects](https://github.com/bagobor/slang-effects)' `sfx_wgpu`: blend,
depth and culling come from the shader's passes, bind group layouts from the
bindings each pass reads, and bind groups are filled by binding name.
[`src/web/`](../src/web) holds the WebGPU renderer, which keeps the public
interface of `src/renderer.hpp` so `App` builds against either one.

## Building it

You need [Emscripten](https://emscripten.org/) 7.0 or later, Ninja and a C++20
compiler for the build machine: the build compiles sfxc for it on the way,
and sfxc downloads the Slang release vsd-render pins for the native build.
`-DSFXC_EXE=<path>` uses an sfxc already built instead, and
`-DFETCHCONTENT_SOURCE_DIR_SLANG_EFFECTS=<dir>` a local slang-effects checkout.

```bash
emcmake cmake -S web -B build-web -G Ninja
```

```bash
cmake --build build-web
```

```bash
scripts/serve-web.py
```

Then open <http://localhost:8080/>. Browsers only offer WebGPU on secure
pages: `https`, or `http` on `localhost`. Over plain `http` from another
machine, `navigator.gpu` does not exist and the page says so. To test from a
phone or another computer, serve over HTTPS with a self-signed certificate
made for this machine's addresses, and accept the browser's warning once:

```bash
scripts/serve-web.py --https --lan
```

The [Web demo workflow](../.github/workflows/pages.yml) builds the page on
every pull request and publishes it to GitHub Pages from `main`.
