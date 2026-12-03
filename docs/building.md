# Building and running

## Requirements

- CMake 3.20+, and a compiler with C++23 support — GCC 13+, Clang 17+, or
  MSVC 19.35+ (developed against Apple Clang 21 / libc++ 21). The code compiles
  clean at `-Wall -Wextra`; nothing in it needs a C++23 *library* feature that
  a conforming libstdc++ 13 or libc++ 17 lacks.
- The Vulkan headers and loader. The renderer needs the `imageCubeArray` device
  feature (for the shadow cube array) and `independentBlend` (for the frosted
  scatter channel); it degrades gracefully without the latter.
- `slangc`, the Slang compiler
- GLFW 3.3+, GLM, nlohmann/json, cgltf (glTF 2.0),
  [cpp-props-nonintrusive](https://github.com/bagobor/cpp-props-nonintrusive)
  (fetched), and Dear ImGui (fetched; it
  ships no build system, so its sources and the GLFW/Vulkan backends are
  compiled here)

Only the Vulkan headers/loader are strictly required up front. CMake looks for
`slangc` on `PATH`, then under `$SLANG_ROOT/bin` and `$VULKAN_SDK/bin` (recent
Vulkan SDKs ship it); if it still isn't found, the matching prebuilt release is
downloaded into the build tree and checksum-verified. GLFW and GLM are fetched
the same way when missing, as is nlohmann/json (a single header).

On macOS:

```bash
brew install cmake glfw molten-vk vulkan-headers vulkan-loader vulkan-validationlayers
```

On Debian/Ubuntu:

```bash
sudo apt install cmake build-essential libglfw3-dev libglm-dev vulkan-tools libvulkan-dev vulkan-validationlayers
```

Pin a different Slang release with `-DSLANG_VERSION=...`, or point the build at
an existing install with `-DSLANGC_EXE=/path/to/slangc`.

The renderer itself is [vsd-render](https://github.com/bagobor/vsd-render),
fetched at the commit pinned in `cmake/VsdRender.cmake`. To build against a
local checkout instead, for changing the renderer and the demo together:

```bash
cmake -S . -B build -DFETCHCONTENT_SOURCE_DIR_VSD_RENDER=../vsd-render
```

The library's tests (`ctest`) live and run in that repository.

## Build and run

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build
```

```bash
./build/vulkan_shadow_demo
```

Every scene that ships here runs with nothing else fetched, with two exceptions:
`textured`, which places two Khronos sample models, and `variants`, which places
four copies of one of those same two. They are 11 MB of third-party assets under
[CC BY 4.0](https://creativecommons.org/licenses/by/4.0/), so they are downloaded
on request rather than committed:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DVSD_SAMPLE_MODELS=ON
```

That drops them into `assets/models/gltf/`, verified against pinned SHA-256
hashes at a pinned upstream commit. Putting the `.glb` files there by hand works
just as well.

The `damaged-helmet` scene uses the same download. `flight-helmet` and `sponza`
place models that ship as a `.gltf` with dozens of separate textures (46 MB and
50 MB), which the single-file download does not cover; fetch them with

```bash
scripts/fetch-sample-model.sh FlightHelmet Sponza
```

which sparse-checks-out their `glTF/` folders at the same pinned commit into
`assets/models/gltf/FlightHelmet/` and `assets/models/gltf/Sponza/`. FlightHelmet
is CC0; Sponza is Crytek's, under the
[CRYENGINE Limited License Agreement](https://www.cryengine.com/ce-terms).
