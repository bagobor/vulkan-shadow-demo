# vulkan-shadow-demo

A small, self-contained C++23 Vulkan test project: a JSON-defined scene of
PBR-shaded primitives on a huge ground plane, lit by an ambient term plus three
animated coloured point lights, each casting real omnidirectional shadows
through its own slice of a shadow cube array.

Shaders are written in [Slang](https://github.com/shader-slang/slang) and
compiled to SPIR-V.

![screenshot](docs/screenshot.png)

The `materials` scene: metallic and roughness sweeps, and rising transparency.

![material test](docs/materials.png)

The `transparency` scene: a transparent slab casting a partial shadow on the
ground while receiving the pillars' shadows on itself, with an opaque block on
the right for comparison.

![transparent shadows](docs/transparency.png)

Depth of field (`--dof --aperture 1.4 --blades 6 --focus-distance 45
--max-blur 32`): the default Miniature format turns the scene into a tabletop
model, with a sharp band between a blurred foreground and background.

![depth of field](docs/depth-of-field.png)

Bokeh from one light marker: circular, five blades, six blades, five blades
rotated 20°, and five blades at roundness 0.5.

![bokeh shapes](docs/bokeh.png)

The `variants` scene: one glTF file placed four times, each placement wearing a
different `KHR_materials_variants` assignment — as authored, Surgical White,
Commerce Green, Khronos Red. The dropdown in the Selection panel changes them
live.

![material variants](docs/variants.png)

The watch is the Khronos [ChronographWatch](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/main/Models/ChronographWatch)
sample asset: © 2025 Darmstadt Graphics Group GmbH, adapted by Eric Chadwick
from *Chronograph Watch Mudmaster* by graphiccompressor, licensed
[CC BY 4.0](https://creativecommons.org/licenses/by/4.0/). The image above is a
render of it under this demo's own materials and lighting. The asset itself is
downloaded rather than committed, as described under
[Build and run](#build-and-run).

## What it demonstrates

- **Omnidirectional shadows from a point light.** Each frame the scene is
  rendered from the light's position into a float cubemap that stores *radial
  distance to the light* rather than rasteriser depth (`R32_SFLOAT`, or
  `R16G16B16A16_SFLOAT` when the scene has transparent casters — see below). The main pass then samples that cube with the direction to
  the fragment and compares distances. Filtering is a 20-tap PCF kernel whose
  radius tracks the shadow texel's world size, plus a normal-offset bias.
- **JSON scene files with PBR materials.** Objects are instances of built-in
  primitives (`plane`, `box`, `sphere`, `cylinder`) placed by an
  `assets/scenes/*.json` file, each carrying a material of **colour, metallic,
  roughness and transparency**. Shading is Cook-Torrance GGX with a
  metallic-roughness workflow.
- **glTF 2.0 PBR textures.** A model's materials bring their own base colour,
  metallic-roughness, normal, occlusion and emissive maps, decoded with
  stb_image, mipped on the GPU and sampled per material. Colour maps are
  uploaded as sRGB formats and everything else as UNORM, both texture coordinate
  sets are carried, `KHR_texture_transform` is applied, and normal mapping works
  without vertex tangents. See below for why they arrive in a per-material
  descriptor set rather than a per-instance index.
- **Material variants, switched live.** `KHR_materials_variants` alternatives
  are loaded alongside the assignment a file ships with, and a dropdown in the
  Selection panel swaps between them — the watch's four looks reach seventeen
  materials no primitive references by default. A switch rewrites the material
  entries, the instance bytes and the descriptor set each opaque draw binds;
  nothing is rebuilt, because the command buffers are re-recorded every frame
  anyway. A scene file can also name a starting variant per placement.
- **Depth of field and shaped bokeh from a physical lens.** Focus distance,
  f-number and sensor format drive a thin-lens circle of confusion read from
  the scene's own depth buffer. The blur is a half-resolution scatter-as-gather
  with separate near and far layers, so a defocused foreground spills over a
  sharp subject, and bright highlights become circular or 3-9 bladed polygonal
  bokeh. Autofocus, click-to-focus and a "sharp from X to Y" readout make up
  the camera side. Off means off: the frame is then byte-identical to a renderer
  without the feature.
- **Sorted transparency, with partial shadows.** Objects with `transparency > 0`
  are held back, depth-sorted against the camera every frame, and blended after
  everything opaque with depth writes off. They both *receive* shadows and
  *cast* partial ones — a 75%-transparent slab dims what is under it by 75%
  rather than blacking it out.
- **Instanced rendering.** Every primitive's geometry shares one vertex/index
  buffer, and opaque instances are grouped by primitive, so the opaque scene is
  one `vkCmdDrawIndexed` per primitive rather than per object.
- **Optional depth prepass.** `--depth-prepass` adds a depth-only subpass before
  shading, so occluded fragments are rejected before the 20-tap PCF loop runs.
  It is a subpass rather than a separate render pass, keeping depth in tile
  memory. Off by default — see the measurement below.
- **GPU timing.** `--stats` reports average per-pass GPU time from timestamp
  queries, rather than inferring cost from wall-clock frame time.
- **Multiview.** With `VK_KHR_multiview` all six cube faces are rendered in a
  single render pass and a single draw call: the view mask broadcasts the draw
  to six layers and the vertex shader reads `SV_ViewID` to pick its face matrix.
  `--no-multiview` switches to the six-pass path, which is also the automatic
  fallback on devices without the feature. Both paths produce bit-identical
  images.
- **Every technique in one Slang file, declared by annotation.** Slang allows
  any number of entry points per module, so `shaders/demo.slang` holds every
  stage of every pass and they share their vertex-input layout, instance
  transform and constants. Each entry point declares its membership with
  `[[technique("scene", "depth")]]`, and one entry point may serve several
  techniques — so adding a pass needs no matching list of shader names in C++.
- **A complete, readable Vulkan setup**: instance/device selection, swapchain
  creation and recreation on resize, MSAA with a resolve attachment, render
  passes with explicit subpass dependencies, descriptor sets, push constants,
  staged uploads to device-local memory, and frames-in-flight synchronisation.
- **macOS/MoltenVK support** via `VK_KHR_portability_enumeration` and
  `VK_KHR_portability_subset`.

## Requirements

- CMake 3.20+, and a compiler with C++23 support — GCC 13+, Clang 17+, or
  MSVC 19.35+ (developed against Apple Clang 21 / libc++ 21). The code compiles
  clean at `-Wall -Wextra`; nothing in it needs a C++23 *library* feature that
  a conforming libstdc++ 13 or libc++ 17 lacks.
- The Vulkan headers and loader. The renderer needs the `imageCubeArray` device
  feature (for the shadow cube array) and `independentBlend` (for the frosted
  scatter channel); it degrades gracefully without the latter.
- `slangc`, the Slang compiler
- GLFW 3.3+, GLM, nlohmann/json, cgltf (glTF 2.0), and Dear ImGui (fetched; it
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

## Controls

| Input | Action |
| --- | --- |
| `W` `A` `S` `D` | Move (takes over from the default auto-orbit) |
| `Q` / `E` | Move down / up |
| Left click | Pick the object under the cursor; empty space clears |
| Middle click, or `Option`+click | Focus on the point under the cursor (depth of field) |
| `F` | Focus once on the centre of the screen, then hold it (Manual) |
| Hold right mouse | Look around |
| `Shift` | Move faster |
| `Space` | Pause/resume the light animation |
| `R` | Reset to the orbiting camera |
| `P` | Write `screenshot.bmp` |
| `F1` | Show/hide the controls panel |
| `Esc` | Quit |

The panel takes the mouse and keyboard while it has them, so dragging a slider
does not also fly the camera — and for the same reason a click that lands on a
panel picks nothing. Picking, focus clicks and `F` are off during a `--frames`
run, which keeps a capture reproducible even though the panel is deliberately
left up. A focus click never changes the selection, and a selection click never
moves the focus.

## Options

```
--width N            window width           (default 1600)
--height N           window height          (default 900)
--scene NAME|PATH    JSON scene to load    (default "default")
--boxes N            override a scatter block's object count
--seed N             override a scatter block's RNG seed
--shadow-size N      shadow cube face size, per light (default 512)
--msaa N             1, 2, 4 or 8           (default 4)
--no-multiview       render the 6 shadow faces in 6 passes, not 1
--no-transparent-shadows  transparent objects cast no shadow at all
--no-shadow-softening     frosted materials cast sharp-edged shadows
--frost-radius N     scatter width at full frosting, in shadow texels (default 40;
                     clamped up to 2x the PCF kernel, 0 or less means off)
--hdr                present in an HDR colour space if the surface offers one
--no-ui              do not draw the ImGui panel
--animation-time N   hold the glTF animation clock at N seconds
--exposure N         linear exposure applied before the tonemap curve (default 1)
--no-refraction      frosted materials do not blur the view through them
--dof                start with depth of field on
--no-dof             build no depth of field at all (wins over the flags below)
--dof-standby        build depth of field, start with it off (a run with the
                     panel does this anyway; --screenshot and --stats do not)
--dof-force-passes   run the blur passes even when nothing would blur
--dof-cycle N        toggle depth of field every N frames (validation coverage;
                     without the panel, also give --dof or --dof-standby)
--focus-distance M   manual focus at M metres (default: autofocus)
--aperture N         f-number, 0.95 to 22     (default 2.8)
--sensor-height MM   sensor format, 1 to 2000 (default 1200, a "miniature")
--max-blur PX        blur radius cap in pixels, 0 to 48 (default 24)
--blades N           aperture blades, 0 = circular or 3 to 9 (default 0)
--dof-debug N        0 final, 1 CoC, 2 near field, 3 behind, 4 tiles, 5 focus plane
--depth-prepass      add a depth-only subpass before shading
--stats              report average GPU time per pass on exit
--no-vsync           prefer IMMEDIATE present mode
--validation         force validation layers on
--no-validation      force validation layers off
--frames N           render N frames then exit (fixed 60Hz timestep)
--screenshot FILE    write the final frame as a 24-bit BMP
```

The scene is fully deterministic for a given `--seed`, and `--frames` switches to
a fixed timestep *and* ignores keyboard/mouse input (other than Escape), so
`--frames N --screenshot out.bmp` reproduces the same image every run — a stray
keypress landing on the window cannot perturb the capture. That combination also doubles as a non-interactive smoke test:

```bash
./build/vulkan_shadow_demo --validation --frames 60 --screenshot out.bmp
```

## Layout

```
assets/scenes/*.json  scene definitions: materials, objects, scatter blocks
                      (default, frosted, materials, models, textured,
                      transparency, variants)
src/scene.*           primitive meshes, material/instance types, packing
src/scene_file.*      JSON parsing and validation
src/gltf_loader.*     glTF 2.0 parsing: geometry, materials, texture sets
src/gltf_animation.*  node hierarchies and TRS animation sampling
src/texture_loader.*  image decoding (stb_image), data URIs, percent-decoding
shaders/demo.slang    all techniques, each entry point tagged with
                      [[technique(...)]]; one may serve several
cmake/ExtractTechniques.cmake
                      extracts those annotations into a .techniques manifest
                      and validates every [[...]] attribute
src/shader_catalog.*  reads the manifest for membership, and the module
                      itself for which entry points exist and their stages
src/device.*          instance, physical/logical device, queues, allocation helpers
src/swapchain.*       surface format/present mode selection, (re)creation
src/scene.*           unit cube mesh, random box instances, vertex input layout
src/camera.*          auto-orbit + free-fly camera
src/dof_lens.hpp      thin-lens maths and the bokeh tap tables, shared by the
                      app, the renderer and tests/dof_lens_check.cpp
src/picking.*         camera ray, mesh AABB reject, Moller-Trumbore raycast
src/renderer.*        render passes, shadow cubemap, pipelines, frame submission
src/app.*             window, input, light animation, focus, main loop
tests/dof_lens_check.cpp
                      CPU checks of the lens model and tap tables (ctest)
tests/animation_check.cpp
                      CPU checks that malformed keyframe times are refused
                      and that sampling stays inside its arrays (ctest)
tests/variant_check.cpp
                      CPU checks of a KHR_materials_variants switch (ctest)
tests/shadow_twin_check.cpp
                      CPU checks that a transparent instance and its
                      shadow-pass twin are published from one animation
                      state (ctest)
docs/*-design.md      design iterations for the picker and depth of field
```

## Implementation notes

Two details are easy to get wrong and are worth calling out:

- **Cube face orientation.** The six light views use the conventional
  `+X -X +Y -Y +Z -Z` order with up vectors `(0,-1,0)`, `(0,-1,0)`, `(0,0,1)`,
  `(0,0,-1)`, `(0,-1,0)`, `(0,-1,0)`, and a projection that is deliberately *not*
  Y-flipped. That combination is what makes rendered texels line up with the
  directions the cubemap sampler will later use.
- **Winding.** Cube faces are wound counter-clockwise as seen from outside. The
  scene projection flips clip-space Y (Vulkan's framebuffer origin is top-left),
  and the scene pipeline culls back faces with
  `VK_FRONT_FACE_COUNTER_CLOCKWISE`. The opaque shadow pipeline disables
  culling entirely, so the depth test alone picks the surface nearest the light.
  The transparent-caster pipeline *does* cull, with `VK_FRONT_FACE_CLOCKWISE` —
  the cube-face projection is deliberately not Y-flipped, so outward faces reach
  the rasteriser the opposite way round from the scene pass.

The shadow cubemap is allocated per frame in flight, because frame *N+1* would
otherwise overwrite the map frame *N* is still sampling.

### The controls panel

Dear ImGui draws into the **tonemap pass, after the curve**, so the UI is not
itself tonemapped or exposed — a slider does not change colour as you drag the
exposure it controls. Its Vulkan backend is compiled against that render pass,
so the renderer owns it and it lives and dies with the renderer; the context and
the GLFW half live in `App` and outlive any one renderer.

Ambient colour, ambient intensity and exposure moved out of compile-time
constants into `FrameContext`, alongside the light state — they are decided
outside the renderer and arrive per frame, which is the separation the class
already had. Exposure's slider is logarithmic, because it is a multiplier: the
interesting range either side of 1 is symmetric in stops, not in linear units.

**Loading a scene means rebuilding the renderer.** Scene contents decide formats,
techniques and whole render passes — whether there is a transmittance channel, a
scatter channel, a refraction split — so there is no "refill the buffers" path
and pretending otherwise would be the bug. Two things make that safe:

- The new scene is **resolved, parsed and built before the old renderer is
  retired**, so a typo in a scene file is a message in the panel and a line on
  stderr, with the current scene still on screen. Verified by loading a name
  that does not exist mid-run: it reports the failure and the next load succeeds.
- The Load button only records what was asked for; the swap happens **between
  frames**. Destroying the renderer also shuts down ImGui's Vulkan backend, and
  doing that inside an ImGui frame the backend is already recording into is the
  obvious way to get a crash.

The panel is suppressed for the two things it would falsify: a `--screenshot`
capture, which has to be reproducible, and a `--stats` run, whose numbers should
be the renderer's rather than the renderer's plus a UI. A plain `--frames` run
keeps it, which is what makes it testable without a human at the keyboard — five
scene reloads plus a deliberate failure run clean under validation that way.

`F1` hides it; `--no-ui` never creates it.

**Picking and the Selection window.** A left click casts a CPU ray through the
scene's own vertex and index buffers — geometry is never freed after upload, so
the copy in RAM is the one the GPU draws — and the nearest triangle names the
authored object it belongs to. There is no ID buffer and no depth readback: the
scene target is 4x MSAA with no integer resolve, and the depth target has no
transfer-source usage, so neither can be read back on the CPU without building
something new. (Depth of field makes depth sampleable on the GPU, and a
blurring frame stores it, but that is still only per-sample depth.) And
neither would answer the actual question, because `buildScene` groups instances by mesh and texture set and
throws authorship away — so authorship is now *recorded on the way past*
instead, in four tables the draw path never reads.

Two details in that raycast are load-bearing:

- The click is serviced **inside** the ImGui frame rather than from a GLFW mouse
  callback. That gets the press edge, a `WantCaptureMouse` belonging to *this*
  frame, and a cursor and window measured in the same units — window points, not
  framebuffer pixels, which are 2x apart on a Retina display. Dividing points by
  points is what makes the ratio cancel.
- The object-space ray direction is **not** renormalised after
  `mat3(inverse(model)) * direction`. Möller-Trumbore does not need a unit
  direction, and leaving it alone keeps `t` in world units. Renormalising would
  be a real bug: `default.json` scales the ground plane by 220, so a sphere at
  world distance 100 would report 14.3 and beat a box at 30.

The picked object gets a second window rather than a section of `Scene controls`
— the watch alone contributes twelve material nodes, which would swamp a panel
that already holds ambient, exposure, animation and scene loading. Its title is
the fixed string `Selection`, never the object's name: ImGui keys the geometry it
saves in `imgui.ini` on the window title, so a per-object title would mint an ini
entry per click.

Above those nodes, and only for a model whose file declares them, sits the
variant dropdown — above rather than below because it decides *which* materials
the nodes are showing, names included. See
[Material variants](#material-variants).

Each node's albedo, metallic and roughness are live. Two sliders are shown
**disabled with a reason** rather than hidden, because hiding them leaves the
panel quietly incomplete:

- `Transparency` is permanently fixed. It decides `isTransparent()`, which
  decides which instance array a surface lives in, how it is batched, and whether
  a shadow transmittance pass was built at all — none of which can change between
  frames.
- `Frost` is live only on a transparent material in a run where something reads
  blur. `--no-refraction` leaves it live because shadow softening still reads it;
  `--no-shadow-softening` leaves it live because refraction still does; with both
  off, nothing does. The tooltip names whichever half is dead.

Edits go through one function, `Renderer::editMaterial`, which re-stamps every
instance the material owns and then marks both frames in flight dirty. That it is
a single function is the point: a transparent surface exists twice, once in the
camera-sorted scene array and once in the primitive-grouped copy the shadow pass
reads, and the caster writes a transmittance the receiver divides back out. Write
one and not the other and the glass shadows itself. The two index lists are
filled in the same loop iteration at build time for exactly that reason.

Build time is only half of it. Every frame both arrays are read back out of the
scene again — the scene-pass one re-sorted by camera distance and copied slot by
slot, the shadow-pass one `memcpy`'d wholesale — and animation rewrites the
matrices they read. So the two copies also have to be taken from one animation
state, not one on either side of `applySceneAnimation`. They are: all three
per-frame copies live inside `publishFrameInstances` (`src/scene.cpp`), which
animates first and then writes every destination from what that left behind. The
renderer hands it three mapped pointers and does none of the copying itself,
which is the whole reason the function exists — move a copy back out to either
side of that call and an animated transparent caster skews against itself by one
frame.

What that breaks is the divide named just above, and it is worth being exact
about why, because the obvious answer is wrong. The transmittance a receiver
divides back out is a value, and animation never touches it — `applySceneAnimation`
writes `model` and nothing else, so both copies carry the same colour and the same
alpha. The divide is exact for a geometric reason instead: the texel a receiver
samples is the one its own caster wrote. The lookup direction is built from the
matrix the scene pass drew with, and the texel was accumulated from the matrix the
transmittance pass cast with. A frame apart, those address different texels, and
the receiver divides out a contribution that is not in what it read. It is also
specifically *not* the depth compare in the same expression: the transmittance
pipeline masks R off (`renderer.cpp`, the GBA-only write mask) and the caster
returns `0.0` there anyway, so a transparent surface never writes a distance and
can never be its own occluder in that channel.

Nothing shipped is both animated and transparent, so the artefact is invisible
today and a test is the only thing that would catch it;
`tests/shadow_twin_check.cpp` is that test.

The dirty flag is one `bool` **per frame in flight**, not a countdown, and it
starts `true`. Both halves matter. `drawFrame` returns early on an out-of-date
swapchain before the upload and without advancing the frame index, so a counter
can be spent twice on one frame and drop an edit made while the window is being
resized. And the per-frame instance buffers are allocated and mapped but never
written, so without the `true` initialiser a still scene with the panel up would
bind unwritten memory into the shadow pass, the depth prepass and the scene pass
at once — while the transparent array, which is rewritten every frame anyway,
stayed correct. Verified by forcing the host-visible path on for every scene and
re-running the whole six-scene capture matrix: byte-identical output, which also
proves vertex fetch from `HOST_VISIBLE|HOST_COHERENT` yields the same floats as
from device-local memory.

**One trap worth recording.** The CMake first said
`target_compile_definitions(imgui PUBLIC IMGUI_IMPL_VULKAN_NO_PROTOTYPES=0)`.
The backend tests that with `#if defined(...)`, so defining it to *zero* still
switched it to a function-pointer table that nothing filled, and every Vulkan
call inside ImGui became a null pointer — an instant segfault before the first
frame. Worse, the crash produced no output, so a `grep -c` for validation
messages returned a perfectly healthy `0`. The lesson is not about ImGui: it is
that a count of zero from a process you never checked the exit code of means
nothing at all.

### HDR: composite in linear, tonemap once

The scene renders into an `R16G16B16A16_SFLOAT` target and is tonemapped **once**
by a fullscreen pass at the end. It used to tonemap per fragment, inside
`sceneFragmentMain`, and that was not merely inelegant — it was the wrong space
to composite in:

- **Transparent blending happened after the curve.** Glass was blended against
  colour that had already been squashed into `[0,1]`, so a bright highlight seen
  through a pane lost its punch twice over. It now blends in linear light.
- **Fog was applied after the curve too**, mixing a tonemapped colour towards a
  sky colour, which is not a physical mix of anything.
- Emissive light markers bypassed the curve entirely. They now go through it like
  everything else and are simply written above white (`kMarkerEmissive = 6`),
  which is what the extra range is *for*.

The refraction backdrop falls out of this nicely: it is now copied from the
renderer's own HDR resolve rather than from the swapchain image, so it is linear
too — and the guard that used to disable refraction when the swapchain could not
be a transfer source is gone, because nothing reads the swapchain any more.

**HDR output** is a separate, opt-in thing: `--hdr` asks for an HDR swapchain and
the tonemap pass encodes for whichever it gets.

| mode | what the pass writes |
| --- | --- |
| sRGB (default) | Reinhard into `[0,1]`; the `_SRGB` format does the gamma encode |
| scRGB (`EXTENDED_SRGB_LINEAR`) | linear Rec.709, values above 1 kept as headroom |
| HDR10 (`ST2084`) | Rec.2020 primaries and the PQ curve, display white at 200 nits |

Both HDR paths **skip the curve** rather than applying a different one. That is
the point of them: highlights Reinhard would have compressed towards white stay
bright, and the display runs out of range instead of the framebuffer.

This surface offers HDR10 with `A2B10G10R10_UNORM_PACK32`, so that is what
`--hdr` picks here.

**Verifying an HDR path without an HDR display.** The screenshot writer decodes
what it captures: PQ inverse, Rec.2020 back to Rec.709, then the same Reinhard
the sRGB path would have applied. If the encode is right, an HDR capture and an
sRGB render of the same frame should land on top of each other — and they do, to
a **mean absolute difference of 0.27/255** with a maximum of 11. The residual is
10-bit quantisation plus PQ's deliberately non-uniform precision in the darks.
That checks the transfer function, the primaries matrix and the reference-white
scaling in one measurement, none of which a screenshot of a tonemapped SDR frame
could have caught.

`--exposure N` scales linearly before the curve, and is monotone: mean luminance
47.6 / 66.8 / 90.4 / 118.4 / 149.1 at 0.25× through 4×.

**What it costs, honestly.** Scene pass plus tonemap measured 5.737 ms against
4.289 ms before the change (minimum of six runs, 1280×720) — an RGBA16F target
is twice the colour bandwidth, and the tonemap pass reads all of it back. But the
*shadow* pass, which this change does not touch at all, moved from 0.444 to
0.594 ms across the same runs, so a chunk of that is machine drift rather than
the change. Difference-of-differences puts the real cost near **1.3 ms**.

**What it changes visually.** 69% of pixels differ from the pre-HDR build, but
only 0.11% by 16 levels or more: fog and transparency compositing in linear moves
almost everything a little and a few things a lot. The sky is marginally darker
because the clear colour now goes through the curve like any other colour.

**Two bugs this change introduced, and how they were found.**

The first was a missing *memory* dependency. `hdrResolve_`, `colorTarget_` and
`depthTarget_` are single images shared by every frame in flight, and nothing
fences frame *N* against frame *N-1* for them — so the scene pass's external
subpass dependency is the only thing ordering the next frame's clear and layout
transition against the previous frame's attachment writes. The stage masks gave
an execution dependency; a write-after-write needs the *access* bits too, and
those were only set on the second half of the split. The shadow pass had this
right all along, with a comment saying why (six faces sharing one depth image);
the scene pass simply did not.

It was invisible because **synchronization validation is off unless you ask for
it**, and a fifty-config sweep of the core layer says nothing about it. The
renderer now enables it through `VkValidationFeaturesEXT` whenever `--validation`
is on, which turns the sweep from "no API misuse" into something that also
covers cross-frame hazards. A partial fix is a trap here: with `--depth-prepass`
the colour attachment's first use is subpass *1*, and the external dependency
targets subpass 0, so it needs a second dependency of its own.

The second was the screenshot buffer. The scRGB HDR swapchain is
`R16G16B16A16_SFLOAT` — eight bytes per texel — while the readback buffer was
still sized at four, a 2× out-of-bounds device write plus a garbage capture. It
is unreachable on this surface, because MoltenVK offers HDR10 and HDR10 wins the
preference order, so it took an adversarial review forcing the fallback to
surface it. Buffer size and row stride now come from the format, and there is a
half-float decode path beside the 10-bit one: an scRGB capture lands within a
**mean of 0.36/255** of the sRGB render, matching HDR10's 0.27.

### Three lights, one cube array

Every light casts its own omnidirectional shadow, so `kLightCount` (in
[`src/config.hpp`](src/config.hpp)) is also how many six-face cubes the shadow
pass fills each frame. Rather than three images and three descriptors, they
share **one cube array** of `kLightCount * 6 = 18` layers, sampled as
`shadowCube.SampleLevel(float4(direction, light), lod)`. That needs the
`imageCubeArray` device feature, which the renderer requests.

The whole thing is still **one render pass**. Multiview's view mask widens from
six bits to eighteen, `SV_ViewID` gives `0..17`, and the shadow uniform block
holds eighteen face matrices laid out light-major — so `view / 6` is the light
and `view % 6` the face. This device reports `maxMultiviewViewCount = 32`, so
there is headroom; the fallback path renders eighteen passes instead.

The fragment stage needs whichever light its view belongs to, and only the
vertex stage knows the view index, so the light's position rides across as a
`nointerpolation` varying rather than being looked up again. That also made the
push block vertex-only — and the `vkCmdPushConstants` call site, which still
named both stages by hand, promptly failed validation. It now takes its stages
from the same reflection that builds the range, so the two cannot drift again.

**Shadow resolution defaults to 512, not 1024**, precisely because there are
eighteen faces: at 1024 the cube array alone would be 300 MB across both frames
in flight. At 512 it is 37.7 MB per frame, and eighteen faces at 512² is
*less* total shadow area than six faces at 1024² was — the shadow pass measures
**0.444 ms** (min of six runs, 1280×720), which is no worse than the single
light at 1024² used to be. The scene pass pays the real price, since every
fragment now runs three PCF loops.

Intensities sum to roughly what the single lamp was, not three times it. Three
lights arriving from three directions already flatten the shading; matching the
old per-light brightness washed the scene out and left almost nothing fully
shadowed.

### Coloured transparent shadows

A transparent object has to do two things: receive shadows, and cast a *partial*
one. Receiving is free — transparent surfaces run the same fragment shader as
everything else, so they were already lit and shadowed correctly. Casting is the
hard half, because the shadow cubemap stores one opaque distance per texel and
has nowhere to record "40% of the light gets through, and it comes out amber".

Scenes that contain transparency therefore allocate the cube as
`R16G16B16A16_SFLOAT` rather than `R32_SFLOAT`:

| channel | holds |
| --- | --- |
| R | opaque radial distance, exactly as before (now half precision) |
| G B A | per-channel product of the transmittance of the transparent surfaces in front of it |

Transparent casters draw in the *same* shadow render pass, right after the
opaque ones, with `colorWriteMask = G|B|A` and a multiplicative blend
(`srcColor = ZERO`, `dstColor = SRC_COLOR`) — plus the matching `SRC_ALPHA` on
the *separate* alpha factors, because A is the blue channel here and not a spare.
They depth-test `LESS` against the opaque distance but never write depth. Three
things fall out of that:

- **No sorting.** Multiplication commutes, so casters accumulate in any order —
  unlike the blended *scene* pass, which must be sorted back to front. The
  shadow pass therefore draws from its own primitive-grouped instance buffer,
  one instanced draw per primitive, and never touches the camera-sorted order.
  (Verified: batching them produced a byte-identical image.)
- **The depth test does the geometry.** Because a caster behind the nearest
  opaque surface fails `LESS`, GBA end up being exactly "the transparent
  surfaces between the light and the first opaque hit". A receiver nearer the
  light than the glass is itself the nearest opaque surface, so it is never
  falsely tinted.
- **No extra sample.** The 20-tap PCF loop already fetches that texel;
  transmittance rides along in `.gba` for no extra bandwidth.

**What the tint actually is.** `surfaceTransmittance()` in `demo.slang` is the
single definition, called by the caster and the receiver both:

```hlsl
float3 tint = albedo / max(peak_channel(albedo), 1e-4);
return max((1.0 - alpha) * lerp(float3(1.0), tint, alpha), float3(kMinTransmittance));
```

Two decisions are packed into that. The albedo is **normalised to its brightest
channel** first, so shadow density keeps following `transparency` alone and a
dark grey pane shadows exactly as a white one does — only hue and saturation
survive into the shadow. Then `(1 - alpha)` is the energy that gets through and
`lerp(1, tint, alpha)` is the filtering it picks up on the way, so a
barely-there pane barely tints and a white one collapses to the plain
`(1 - alpha)` this used to be. The product is a cheap stand-in for Beer-Lambert
with absorption proportional to `(1 - tint)`: exact at `tint = 0` and
`tint = 1`, within 0.03 between.

**A receiver must discount itself.** A transparent surface multiplies its own
transmittance into GBA at its own texels, and nothing masks that out — so it
would shade *itself*, and a transparency sweep would render as an inverted
brightness ramp. The fix costs nothing, because the receiver's own colour and
alpha are right there in the fragment: run the same function and divide it back
out, per channel. That makes a single pane exact, and the rear of an overlapping
pair exact too, since `(T_near · T_far) / T_far = T_near`.

**Measured.** A pure-red pane at `transparency 0.6` must transmit `0.6` of the
red channel — the same as a *white* pane at 0.6 — and `0.6 × 0.6 = 0.36` of green
and blue, the same as a *white* pane at 0.36. Rendering all three and comparing
the floor under the pane:

| prediction | result |
| --- | --- |
| red@0.6 red channel == white@0.6 red channel | **100.00%** of 377 620 shadowed pixels, bit-exact |
| red@0.6 green+blue == white@0.36 green+blue | **100.00%** of the pixels the pane does not itself cover |
| red@0.6 green < white@0.6 green | 98.8% (the remainder is the pane's own footprint) |

The 25% that fail the second row are *exactly* the pane's own screen footprint —
where the two images differ because one pane is red and the other is white —
verified by intersecting with a `--no-transparent-shadows` render of the same
pair: zero mismatches outside it.

### Frosted glass: softening the shadow, not the scene

A `blur` on a transparent material says how much light is *scattered* passing
through it. The tint above says how much and what colour gets through; frosting
says how sharply it arrives. A frosted pane must therefore cast a soft-edged
shadow — while any opaque shadow in the same frame stays crisp, because nothing
scattered it.

Those two live in different channels of the shadow map, so they can be filtered
differently. The visibility term keeps its twenty narrow PCF taps of `R`; the
tint is taken instead from a **mip level** of `GBA`.

**How much to blur** comes from a second attachment written in the same shadow
pass: an `R8_UNORM` scatter cube holding how frosted the blurriest caster in
front of each texel is. It is **MAX**-blended, which is order-independent for
the same reason the transmittance product is — so frosted casters keep drawing
unsorted. `VK_BLEND_OP_MAX` next to the transmittance attachment's
multiplicative blend is what needs the `independentBlend` device feature; the
renderer checks for it and falls back to sharp shadows without it.

Two things that look like details and are not:

- **The lookup has to be dilated.** Asking the scatter cube along the fragment's
  own direction finds frosting only *inside* the caster's footprint, so the soft
  edge eats inwards and the shadow shrinks instead of blurring. Reading a coarse
  mip of the scatter cube *is* the dilation — an average over roughly the widest
  reach any scattering has — and it falls off smoothly outside the caster. It
  costs one fetch where a ring of MAX taps would cost eight.
- **Widening the tap loop does not work.** The first attempt scaled the existing
  twenty taps by the scatter radius. Twenty taps across a large radius do not
  blur; they stamp twenty shifted copies of the caster, and the ghosting is
  obvious on a flat floor. A mip chain is an actual low-pass, and one trilinear
  fetch replaces the whole widened loop. Both cubes are mipped by a
  successive-halving `vkCmdBlitImage` chain after the shadow pass — successive,
  because downscaling straight from level 0 is a 2×2 bilinear fetch over a much
  larger footprint, which aliases rather than filters.

A blur of *r* texels is what level `log2(r)` already holds, so the shader is:

```hlsl
float dilateLod = log2(max(ubo.frost.x, 1.0));
float scatter   = shadowScatter.SampleLevel(toFragment, dilateLod).r;
if (scatter > 0.0) {
    scatteredTint = shadowCube.SampleLevel(
        toFragment, log2(max(scatter * ubo.frost.x, 1.0))).gba;
    scatterMix = saturate(scatter * ubo.frost.y);
}
...
float3 tint = lerp(tap.gba, scatteredTint, scatterMix);   // lerp by 0 is exact
```

The caster side splits into two technique pairs rather than one shader writing a
target that may not be there: `shadowXmit` for clear glass (one attachment, no
`blur` attribute) and `shadowXmitFrost` for frosted (two attachments, reads
location 8). A fragment stage writing to an attachment the subpass lacks is a
pipeline diagnostic, and so is a vertex stage passing a varying its fragment
stage never reads — a scene of clear glass has neither, so it gets the pair that
has neither. Picking between them is a technique name, and reflection derives
the differing vertex attributes on its own.

**Measured.** Four panes, identical but for `blur` 0 / 0.25 / 0.5 / 1, give a
monotone softening with no banding. The gate is exact: an opaque-only scene, a
tinted-but-unfrosted scene, and a `blur = 0` pane all render **byte-identically**
to the same scene with `--no-shadow-softening` — `ubo.frost.x` is 0 there, the
branch is on a uniform, and `lerp` by 0 is exact.

The shipped `transparency` scene is *not* in that list, and used to be: it now
ships a frosted pane precisely so the feature is reachable without hand-writing
a scene, so it renders differently with softening on (8.2% of pixels, up to
11/255) — as designed. A scene that contains a frosted material cannot also be a
byte-identity check for the path that material turns on.

The cost is not free. At 1280×720, median over six interleaved paired runs:

| pass | sharp | softened |
| --- | --- | --- |
| shadow (incl. mip chain) | 0.471 ms | 0.664 ms |
| scene | 2.439 ms | 3.133 ms |

Softening cost more in **5 of 6** paired runs for both passes; the one reversal
flipped both passes at once, which reads as machine noise rather than a result.
Run-to-run spread within a single configuration was 0.153 ms on the shadow pass,
a large fraction of the 0.193 ms difference — so treat the shadow-pass number as
"roughly two tenths of a millisecond", not as three significant figures.

**Costs and limits.**

- `--no-shadow-softening` turns just this off, leaving the tint; a scene with no
  frosted material never allocates the scatter cube or the mip chains at all.
- Softening scales with the receiver's distance from the light, not with the gap
  between caster and receiver. Real frosted glass throws a sharper shadow onto a
  surface just behind it than onto one far away; this does not, because the
  scatter cube has one value per texel and no room for the caster's own
  distance. A pane held high above the floor and one resting just over it soften
  by the same amount.
- A caster smaller than the dilation footprint gets less blur than its `blur`
  asks for, because the coarse scatter level averages it down. Self-limiting
  rather than wrong — a small caster's shadow cannot blur much wider than itself
  without disappearing — but it means frosting reads more strongly on large
  panes.
- Mip levels are generated per face, so the filter does not cross cube-face
  boundaries. At the widest radii a shadow straddling a face edge can show a
  seam.
- `--frost-radius` has a floor of twice the PCF kernel. Below that the softened
  lookup is *narrower* than the sharp tap it replaces, so it hardens the shadow
  edge and rings around it — measurably worse than switching the feature off. A
  review caught this; rather than let the knob invert below its useful range,
  the renderer clamps into it and says so.
- Extra memory: the scatter cube plus both mip chains, about a third on top of
  the cube sizes below, and only in scenes that actually have a frosted
  material.

### Seeing through frosted glass

Softening the shadow was half of frosting. The other half is that a frosted pane
shows a *blurred* view of what is behind it, and that needs the scene behind the
surface as a texture — which the ordinary alpha blend does not have.

**The blurred half is the only half that needs one.** The sharp view through
clear glass is the framebuffer's own `dst`, and the hardware blend already
delivers it exactly. So the shader outputs premultiplied and lets one blend do
both:

```
final = a·surface + (1-a)·[ (1-blur)·dst + blur·backdrop ]
```

is exactly `srcColor = ONE`, `dstColor = ONE_MINUS_SRC_ALPHA` over

```hlsl
return float4(alpha * shaded.rgb + (1.0 - alpha) * blur * behind,
              1.0 - (1.0 - alpha) * (1.0 - blur));
```

Two things follow. Clear glass never touches the refraction path at all — it
keeps the original pipeline even inside a refracting scene, so it stays bit-for-
bit what it was. And the texture is **only ever read blurred**, so it never has
to be sharp: the backdrop is the opaque scene at half width and height with a
mip chain, and `blur` picks the level.

Half, not a quarter, and that is deliberate. Going straight to a quarter in one
blit is a 2×2 bilinear tap over a 4×4 footprint — it drops half the pixels, and
the ground grid crawls as the camera moves. An exact halving followed by the mip
chain aliases nowhere, and costs almost nothing extra because reading the
full-resolution source dominates either way.

**The cost is the split, not the texture.** Sampling the opaque colour means the
opaque and transparent halves cannot share a render pass, so the scene pass
becomes two passes over the same attachments, and the multisampled colour and
depth have to be STOREd and LOADed across the boundary — a real flush on a
tile-based GPU. That only happens in scenes that contain a frosted material;
everything else still renders in one pass.

| | scene pass |
| --- | --- |
| `--no-refraction` | 1.971 ms |
| refracting | 2.506 ms |

Minimum of ten interleaved runs each at 1280×720, 4× MSAA (the minimum, not the
median, because this machine's run-to-run spread reached 2.5 ms — the first
attempt at six runs reported +1.75 ms, which was noise). Refracting cost more in
**8 of 10** paired runs, and the honest reading is "about half a millisecond".

**Verified.** The split changes nothing on its own: a scene of clear glass and a
copy of it with one tiny frosted speck added — enough to force two passes —
render **byte-identically**. So does an opaque scene, a tinted-but-unfrosted
scene, and `--no-refraction` against the build from before refraction existed.

**Limits.**

- Screen-space, and no reprojection: the backdrop is sampled at the fragment's
  own screen position, so a thick pane scatters what is behind it but does not
  refract it sideways. There is no index of refraction here.
- The backdrop holds the **opaque** scene only. A frosted pane in front of
  another transparent surface shows the opaque world blurred but not that
  surface, which is the same class of approximation as the sorted blend itself.
- At high blur the lookup reaches outside the pane's own silhouette, so colour
  bleeds in from beside it. Bounding the chain at `kMaxBackdropLod` keeps that
  to a few percent of screen width rather than the whole frame.
- The backdrop is blitted out of the swapchain image at every sample count —
  without MSAA it is the colour attachment, with MSAA the resolve target, and
  `vkCmdBlitImage` cannot read a multisampled image — so refraction needs the
  swapchain usable as a transfer source, and falls back to sharp glass if it is
  not. (This guard was at first written to apply only without MSAA, on the wrong
  premise that the MSAA path copied from somewhere else. A review caught it by
  forcing the flag off and watching the *default* configuration emit two spec
  violations a frame.)

**Costs and limits of the tint itself.**

- Extra memory: the cube goes from 4 to **8 bytes per texel** — at the default
  `512²`, eighteen layers and two frames in flight, 75 MB rather than 37.5.
  Only scenes that actually contain transparency pay it; everything else keeps
  `R32_SFLOAT`.
- Half-precision distance costs sub-pixel shadow-edge movement, not acne: on an
  identical scene forced to each format, 0.05% of pixels shift by ≥10 levels and
  91% of those sit in runs up to 42px along shadow edges.
- Opaque-only scenes take the untouched `R32_SFLOAT` path and `params.w = 0`
  collapses the sampling maths to exactly what it was, but the PCF accumulator
  is a `float3` now and the compiler reassociates it differently: a fully opaque
  scene renders **2–4 pixels of 1 600 000 one LSB apart** from the pre-tint
  build, measured at four light positions and across `--no-multiview` and
  `--depth-prepass`. Recovering literal bit-equality would mean a second scalar
  PCF loop in every opaque scene; that is not worth 0.0003% of pixels at 1/255.
- Back faces are culled, so a closed object transmits once rather than twice.
  The `plane` primitive is one-sided, so a transparent plane facing away from
  the light casts nothing.
- Glass behind glass is approximate beyond the one layer the self-divide
  removes. GBA is one triple per texel with no depth stratification, so the
  product covers the whole stack in front of the nearest opaque surface — which
  means the pane *nearest* the light is also dimmed and tinted by the one behind
  it, which is not physical. Fixing it properly needs a depth-stratified
  transmittance (deep shadow maps), not a wider format.
- For the same reason, a PCF tap can import a transmittance that was bounded by
  a different opaque surface than the one under the receiver. It shows up only
  as slight softening at shadow boundaries.
- Caster and receiver clamp transmittance with the same floor (`0.02`) by
  calling the same function. Without a *shared* definition a near-opaque caster
  writes one value and the receiver divides by another, and shades itself to a
  fraction of its own light.
- The tint is a filter on the *direct* light only. There is no coloured indirect
  bounce, and the ambient term is unaffected — a red pane does not wash red onto
  the wall beside its shadow.
- Frosting does two separate things — softens the shadow a transparent object
  casts, and blurs the view through it. `--no-shadow-softening` and
  `--no-refraction` switch them off independently.

`--no-transparent-shadows` turns the whole thing off: transparent objects cast
nothing and the cube stays `R32_SFLOAT`, which is what makes it usable as a
regression check.

A scene consisting *only* of transparent objects is legal and is exercised in
the test matrix: it leaves the opaque draw empty, which previously left a vertex
binding unbound for the light-marker draw.

### Depth of field and bokeh

The design iteration behind this is in [docs/dof-design.md](docs/dof-design.md).
In short:

**One lens, one knob for scale.** The field of view is fixed, so the focal
length is not an input: it is `f = 0.5 * sensorHeight * |proj[1][1]|`. The blur
radius of a surface at planar depth `z`, in framebuffer pixels, is the thin-lens

```
r(z) = K * (z - s) / z,     K = f^2 / (2 N (s - f)) * H / h
```

for focus distance `s`, f-number `N`, framebuffer height `H` and sensor height
`h`. It is signed: negative in front of the focus plane. Sensor height is the
only scale control, because at a fixed field of view "how big is this scene"
and "how big is the sensor" are the same question. A full-frame camera blurs
this scene's background by 0.1 px at f/2.8 from 60 m. So the default format is
**Miniature** (a 1.2 m "sensor"). It blurs the background by 5.5 px at the
default 3200x1800 framebuffer (4.9 px at 2560x1600) and gives the tilt-shift
look. Real formats are one click away in the panel. The panel's "Sharp X - Y,
hyperfocal H" readout ("Sharp X to infinity" when nothing far is ever soft)
uses the usual sensor-diagonal / 1500 criterion, which explains at a glance why
a small format looks sharp everywhere.

**The passes.** All of them are fullscreen triangles on the tonemap pass's
vertex path:

1. **Prefilter** (half resolution). Downsamples colour with a Karis-style
   sparkle weight, so a single bright texel does not flicker as a disc. Luma
   above 64 is clamped. Alpha stores the *front-most* CoC among the four samples.
2. **Tile rows, tile max.** The largest foreground radius over 24-half-pixel
   tiles, dilated by one tile, so a blurred foreground reaches past its own
   silhouette.
3. **Gather** (two render targets). Up to 81 taps on up to four concentric
   rings. It writes two layers:
   - a premultiplied **near** layer, gathered at the tile's radius;
   - a **far** layer, gathered at the pixel's own CoC, which inpaints behind
     foreground texels rather than smearing them.
4. **Fill.** A 3x3 tent that closes the gaps between rings.
5. **Composite**, folded into the tonemap pass as a second pipeline on the
   same render pass. It reads the per-sample depth again at full resolution.
   The far layer is weighted per texel against this pixel's CoC, so the
   background never bleeds onto the subject, and the near layer goes over the
   top.

The scene's depth buffer is the depth source. The DoF pass needs to sample it,
so a **twin** of the scene render pass stores depth and ends it in
`DEPTH_STENCIL_READ_ONLY_OPTIMAL`. The twin is used only on frames that run
the DoF passes. The two passes must stay render-pass compatible, so their subpass dependencies
are compared with `memcmp` at startup. The final layout transition needs a
dependency on the depth write, and synchronisation validation caught that
before anything else did. Both twins carry that dependency, which keeps them
identical.

At MSAA, one pixel can hold samples on both sides of the focus plane. Their
mean CoC is near zero, but the resolved colour is still part foreground. The
composite therefore also takes the mean *absolute* CoC. Where the two disagree,
the pixel straddles focus, and the background behind it is taken unrejected.
Without that, a sharp one-pixel outline showed through every blurred
foreground edge.

**Shaped bokeh.** A polygonal aperture scales each tap's radius by the
polygon's distance function at that angle. `Roundness` blends that towards
1, and `Rotation` turns it counter-clockwise. Each ring's weights are
renormalised to the same total, so the shape changes but the energy does not:
an isolated highlight carries the same light as a disc to within 2.3% for
three to nine blades. Five blades put a vertex at 12 o'clock. The table is
rebuilt only when blades, rotation or roundness change, and
`tests/dof_lens_check.cpp` checks on the CPU that every ring keeps its
weight, that the near gather's weights sum to one, and which way the shape
points.

**Off means off.** Whether depth of field *can* run is decided once, before any
layout exists. It is withdrawn later only if the driver refuses one of its
pipelines, and the layout then keeps its unused bindings. Some runs don't want
depth of field:
- a `--no-dof` run;
- a run without the panel (`--screenshot`, `--stats` or `--no-ui`) that has
  neither `--dof` nor `--dof-standby`.

These create exactly the Vulkan objects the renderer created before the feature
existed.

A frame whose lens cannot blur anything between the clip planes by half a pixel
is recorded exactly as with DoF off: the plain pass, no DoF passes, the plain
tonemap. The test includes the 0.1 m near plane, where almost any lens reaches
the cap. So in practice the skip comes from `--max-blur 0`, or from a lens as
small as a 1 mm sensor at f/22. A full-frame camera still runs the passes, for
its close-ups, although its background blurs by only 0.1 px.

The capture matrix is byte-identical to the pre-feature renderer in all three
of these cases:
- DoF off;
- `--dof --max-blur 0`;
- `--dof --max-blur 0 --dof-force-passes`, which runs all five passes and still
  has to reproduce every in-focus pixel bit for bit.

`--dof-cycle N` toggles it every N frames, so one validation run crosses every
on/off boundary. It toggles only what is built, so a run without the panel
needs `--dof` or `--dof-standby` as well.

**Focus.** Distances are planar (along the view axis), because that is what the
depth buffer measures. Autofocus casts the existing CPU picker's ray through
the screen centre every sixth frame. It skips transparent hits: glass and smoke
write no depth, so focusing on them would blur the thing actually aimed at. The
first hit snaps focus there. After that, focus follows in **diopters** with a
0.12 s time constant, because equal steps of `1/s` are equal steps of blur, so a
rack from 2 m to 60 m neither jumps nor crawls. Under `--frames` the cadence is
the frame index and the step is fixed, so autofocused captures reproduce.

A middle click or `Option`+click focuses on the point under the cursor and
switches to Manual. A click on the sky changes nothing. `F` focuses once on the
centre and always switches to Manual; on the sky, it keeps the current focus
distance.

**Cost**, `--stats` at the default 3200x1800 framebuffer on an Apple M5:

| settings | DoF passes | frame total |
| --- | --- | --- |
| off | - | 8.3 ms |
| Miniature, f/2.8, 24 px cap (25 taps) | 2.73 ms | 10.7 ms |
| 48 px cap (81 taps) | 3.33 ms | |
| 48 px cap, f/1.4 | 3.52 ms | |

**Known limitations.**
- Transparent surfaces take the blur of whatever is behind them.
- The foreground bokeh is not inverted relative to the background's.
- Non-finite scene colour is blurred as black, except under MSAA, where the
  resolve turns an infinite value into a huge finite one. That value is then
  clamped and blurred like any other highlight.
- On this GPU, the split of time between the scene pass and the DoF passes is
  approximate.

### Does the depth prepass actually help?

No — not on this GPU. Average scene-pass GPU time from `--stats`, best of four
runs:

| scene | prepass | no prepass | delta |
| --- | --- | --- | --- |
| 1280x720, 220 boxes | 1.81 ms | 1.22 ms | **-48%** |
| 1280x720, 2000 boxes | 1.79 ms | 1.21 ms | **-48%** |
| 1600x900, 2000 boxes | 2.32 ms | 1.98 ms | **-17%** |

That is the expected result on a tile-based deferred GPU: Apple hardware already
performs hidden surface removal, so overdraw is discarded before the fragment
shader runs and the prepass only adds a second pass over all the geometry. On an
immediate-mode desktop GPU, where an expensive fragment shader really does run
for every overdrawn fragment, the trade usually goes the other way — which is
why the code is here and one flag away.

Two things worth knowing if you enable it:

- Output differs from the single-pass path by ~113 pixels in 2M (0.005%, max
  channel delta 21). Not a defect: where two triangles of a cube meet, samples
  can carry *exactly* equal depth, and the tie-break flips from "first draw
  wins" (`LESS`) to "last draw wins" (`LESS_OR_EQUAL`). With MSAA off it drops
  to 28 pixels, scaling with edge samples as expected.
- The prepass shares the scene's vertex entry point rather than using a
  dedicated depth-only one, so its depth is not merely similar but identical.

A caveat on the measurement: `--stats` times whole render passes, not subpasses.
A timestamp written between subpasses cannot split a tile-based render pass —
the tile work is flushed at the end — so an attempt to bill "prepass" and
"shading" separately reads as 100%/0%. Comparing the whole scene pass with and
without the flag is the honest test. Wall-clock frame timing was tried first and
was useless here: window-server pacing produced 2x run-to-run swings and even
impossible values.

### Does multiview actually help?

Measured on an Apple M5 through MoltenVK, 320x240 window so the shadow pass
dominates, `--no-vsync`, marginal cost per frame (timing 200 and 800 frames and
taking the slope, so process startup cancels out), median of 3:

| scene | multiview | 6 passes | delta |
| --- | --- | --- | --- |
| 220 boxes, 256² cube | 1.53 ms | 1.20 ms | **-27%** |
| 220 boxes, 1024² cube | 2.03 ms | 2.07 ms | +2% |
| 2000 boxes, 2048² cube | 2.99 ms | 2.99 ms | ±0% |

So on this hardware multiview is a wash at realistic shadow map sizes (the
run-to-run ranges overlap), and measurably *slower* for small ones. It removes
seventeen render pass begins and seventeen draw calls per frame, but MoltenVK
does not turn that into GPU time here, and it costs eighteen times the shadow
depth memory (each view needs its own depth slice). The numbers in the table
above were measured with a single light and a 1024² cube, before the renderer
grew to three lights at 512²; the shape of the result held when re-measured,
but treat the exact milliseconds as historical.

It is left on by default because it is the better-scaling structure on native
desktop drivers and it is what the six-face problem naturally wants to be — but
if you are targeting Apple hardware, `--no-multiview` is not leaving anything on
the table. Measure on your own target before assuming either way.

### glTF 2.0 models

An object names a file instead of a built-in primitive:

```json
{ "model": "../models/monument.gltf", "position": [0, 0, 0], "scale": [5, 5, 5] }
```

`.gltf` and `.glb` both work, and the path is resolved **relative to the scene
file** that names it — which is what anyone editing the pair expects — falling
back to the working directory. Parsing is [cgltf](https://github.com/jkuhlmann/cgltf),
which handles glTF **2.0 and nothing else**: a 1.0 file is reported as a
different format rather than half-read.

**One mesh per material, not one mesh per file.** This renderer draws one
material per draw call — material data rides in the per-instance vertex
attributes — so merging a model into a single mesh would force it to pick one
material and lose the rest. A file's primitives are instead grouped by material,
each group becoming a mesh, and a placed object expands into one instance per
group sharing its transform. The shipped `models` scene has a two-material file:
its pedestal stays stone and its orb stays brass, from one line of JSON.

Give the object a `material` and it overrides *every* part of the model —
useful, and how the same file appears again in that scene as a single frosted
jade piece. That override replaces the model's maps too, so the file is read
without them and none are decoded; see [Textures](#textures).

glTF's own material model is metallic-roughness, which this renderer already
speaks, so `baseColorFactor`, `metallicFactor` and `roughnessFactor` map
directly, and the five texture slots that scale them are read too — see
[Textures](#textures). `alphaMode: BLEND` becomes `transparency` (glTF's alpha
is opacity, this renderer's knob is its complement), and so does
`KHR_materials_transmission`. What is ignored is ignored rather than
approximated: `alphaMode: MASK` is a cutout needing a `discard` this renderer
has no path for, so it is treated as opaque. `BLEND` has a narrower version of
the same limit — opaque-versus-blended is decided when the scene is built, before
any image is decoded, so it follows `baseColorFactor`'s alpha alone; a material
that leaves that at 1 and carries its coverage in the base colour map's alpha
draws opaque.

Node transforms are baked into the vertices as the file is read, with normals
taken through the inverse transpose so non-uniform scale in the node hierarchy
does not shear them. Primitives that are not triangles are skipped with a count
on stderr; a primitive without normals gets flat ones, which is what the spec
says to do; a non-indexed primitive gets indices generated.

**Geometry is addressed by mesh id, not by the `Primitive` enum.** The four
built-ins simply occupy ids 0–3 and anything loaded appends after them, so
batching, depth sorting and the shadow passes never learn that models exist. A
file is loaded once however many objects place it — the `models` scene reports
**6 meshes** for four placements of a two-material file.

**Tested against the Khronos samples.** `DamagedHelmet` (15,452 triangles, one
material) and `ChronographWatch` (14 nodes, 19 primitives, 100,002 triangles,
29 declared materials) both load from `.glb` and render. Together with the
ground plane that is 115,468 triangles — exactly 2 + 15,452 + 100,002 + 12 for
the light marker, which is the arithmetic worth checking, because a loader that
drops or duplicates a primitive still produces a plausible picture.

The watch resolves to **12** submeshes, not 29: the other seventeen materials
are `KHR_materials_variants` alternatives that no primitive references by
default, and grouping is by the material actually assigned. They are reachable —
see [Material variants](#material-variants). Reading the geometry of both
costs **6 ms**: the demo reaches its first frame in 162 ms on the floor-only
scene and 168 ms with both models placed and their materials overridden, which
is the placement that reads geometry and nothing else. Their maps cost thirty
times that — see [Textures](#textures). At 1280×720 the `textured` scene's
shadow pass — 115k triangles through eighteen views — is 3.2 ms and its scene
pass 9.0 ms.

`KHR_materials_transmission` **is** read, and it matters here: the watch's glass
face declares transmission rather than alpha, so ignoring the extension would
render it solid, which is the one reading that is certainly wrong. The factor
becomes `transparency`, and roughness carries over as `blur`, because in glTF
the number that blurs a reflection is the number that blurs what is seen
through.

Both models bring their maps with them, which is what the helmet needs to look
like anything: its `baseColorFactor` is white and every bit of its colour lives
in a texture. The `textured` scene places the pair.

The sample files are not committed — 11 MB of third-party CC-BY assets — but
they are not a manual step either: configure with `-DVSD_SAMPLE_MODELS=ON` and
CMake fetches both against pinned hashes, or point a scene's `model` at wherever
you already have them.

### Material variants

`KHR_materials_variants` lets a file ship several material assignments and name
them. The watch declares four — Surgical White, Midnight Gold, Commerce Green,
Khronos Red — and they are why it has 29 materials and 12 submeshes. The
`variants` scene places the same file four times, each placement on a different
one:

```bash
./build/vulkan_shadow_demo --scene variants
```

This is one of the two scenes that needs the optional model download — it places
the watch four times — so it wants a tree configured with
`-DVSD_SAMPLE_MODELS=ON`. Without it the scene file fails to resolve the
placement and the run exits rather than starting.

Pick one from the dropdown at the top of the Selection panel, or name it in the
scene file:

```json
{ "model": "../models/gltf/ChronographWatch.glb", "variant": "Commerce Green",
  "position": [7.5, 8, -11], "scale": [4.5, 4.5, 4.5] }
```

The first entry is **as authored**, not a fifth variant: glTF has no concept of a
default one — a file that wants a particular look writes it into its primitives —
so what the primitives themselves assign is a real choice the dropdown offers
back. A `variant` naming something the file does not declare says so on stderr
and renders as authored, and combining `variant` with `material` is an error
rather than a precedence question, because an object's own material replaces
every part of the model and so replaces all four variants at once.

**Switching is a per-frame operation, not a rebuild.** A variant swaps the whole
material, maps included, and that lands in three places: the `SceneMaterial`
entries the panel edits, the instance bytes in the opaque and transparent arrays,
and — for opaque geometry — the descriptor set its draw binds. The third is the
one the descriptor model forces. Without `VK_EXT_descriptor_indexing` a texture
set is bound per draw, so an opaque instance carries no maps of its own; its
batch does. Command buffers are re-recorded every frame and read `opaqueBatches`
as they go, so re-pointing a batch is enough and nothing is rebuilt.

Three things have to hold at build time for that to work, and none of them is
free:

- **Every variant's texture set exists before the renderer does.** The descriptor
  sets are allocated once from `SceneData::textureSets` and indexed unchecked, so
  the loader decodes the maps of materials nothing is showing yet. The `textured`
  scene reports 24 material sets for what is visibly two models.
- **A slot is transparent if *any* of its variants is.** Which array an instance
  lives in, how it is batched, and whether a transmittance pass exists at all are
  decided at build; a switch must not be able to reopen that. So a slot that is
  glass in one variant draws through the blend path in all of them — at alpha 1
  when the variant showing is opaque, which composites identically but neither
  writes depth nor occludes.
- **Two placements that can switch apart cannot share a draw.** A batch binds one
  descriptor set for every instance in it, so the batch key carries a per-placement
  scope — but only on the headings a switch can actually re-point. Six of the
  watch's twelve wear one material in all four variants (its backplate, clasp,
  glass, both hands and the dial), and those keep scope 0 and go on batching
  across placements, as does every part of a model that declares no variants.
  The four watches come to 31 opaque draws rather than 52, and the scene 32
  rather than 53 once its ground plane is counted. Splitting too little is the
  dangerous direction — it binds another placement's maps the moment anything
  switches — so it is the direction `ctest` checks hardest.

The same reasoning decides the refraction and frosted-caster passes, which are
also built once: they ask `SceneData::hasFrostedSurface()`, which looks at every
variant rather than the one showing, so selecting a frosted variant later does
not need a renderer that was never built.

A switch replaces the whole material, so it also replaces anything the sliders
had done to it — the values come from the file, not from what was last edited.
Editing after a switch works exactly as before; it is only that switching away
and back is a reload rather than an undo.

`tests/variant_check.cpp` covers the parts of a switch that fail quietly — that
the arrays keep their shape across one, that it leaves the shadow-pass copy of a
transparent surface holding the same bytes as the scene-pass copy, that the grid
flag survives, that two placements on different variants never share a
re-pointable batch, and that every opaque instance is drawn by a batch binding
its own maps in each of the sixteen states it walks its three dropdowns
through — not only in the one the scene was built in, which is the state a
build-time check would agree with by construction. That those same two copies
stay in step across a
*frame* rather than across a switch — the other side of the invariant, and the
one animation can break — is `tests/shadow_twin_check.cpp`. Both run under
`ctest`.

### Textures

All five slots of glTF's metallic-roughness material are read and sampled — base
colour, metallic-roughness, normal, occlusion and emissive — each with its own
`KHR_texture_transform` and its own choice of `TEXCOORD` set. The `textured`
scene is the one that exercises them:

```bash
./build/vulkan_shadow_demo --scene textured
```

```
Scene:    "textured glTF" from assets/scenes/textured.json
          3 objects, 16 instances (1 transparent), 115468 triangles, 19 meshes
Textures: 13 images -> 13 GPU textures, 176 MB with mips
          24 material sets, 2 samplers
```

**A descriptor set per material, not a texture index per instance.** The
tempting design is an array of samplers with each instance carrying an index
into it — one draw for the whole scene. Vulkan 1.1 without
`VK_EXT_descriptor_indexing` forbids it: a descriptor index has to be
*dynamically uniform*, and an index that varies per instance inside an
instanced draw is the definition of not being that. So the maps live in **set 1,
bound per draw**, and the batching key in `scene.cpp` grew a second half to
match — a batch is now one mesh *and* one texture set. `DrawBatch` says so in
its own comment, because a key that quietly stops splitting is a bug that looks
like a performance win.

The cost of that split is bounded by making entry 0 of the texture-set array the
**untextured default**. Every built-in primitive and every material written in a
scene file names it, so a scene with no models still batches exactly as it did
before textures existed — and binds set 1 once for the whole frame, not once per
draw. That is checked rather than asserted: `default`, `materials`,
`transparency` and `frosted` render **byte-identical** BMPs to a build of the
last commit that predates both glTF loading and this feature.

**The shadow pass must not bind set 1 — and this is not an optimisation.** Two
pipeline layouts are compatible for set *N* only when sets 0…*N* match *and*
their push-constant ranges match. The shadow layout has neither: it defines set
0 differently and takes a push constant the scene layout does not. Binding set 1
with the scene layout while the shadow pipeline is bound therefore *disturbs*
set 0, and the next shadow draw finds nothing valid at binding 0 — which is
exactly the validation error this shortcut produced before `recordOpaque` grew
its `textured` argument. The shadow pass shades nothing, so it walks the same
batches and binds none of them.

**sRGB is a property of the format, not a decision in the shader.** Base colour
and emissive carry colour and are uploaded as `R8G8B8A8_SRGB`, so the hardware
decodes to linear on every fetch — for free, and correctly filtered, which a
`pow()` in the shader is not. Normal, metallic-roughness and occlusion carry
numbers rather than colours and are `UNORM`. Because the choice belongs to the
image view, a file that used one image as both would need it uploaded twice, and
the texture cache is keyed on `(image, colour space)` for that reason. Neither
sample file does it, which is why the banner above reads 13 → 13.

**Emission is the one term that is not lit.** `emissiveFactor` times the emissive
map, scaled by `KHR_materials_emissive_strength`, is added to the shaded colour
after the light loop and after ambient occlusion — occlusion darkens indirect
light, and a surface that emits does not care how enclosed it is. Nothing else
touches it: not `NdotL`, not the shadow lookup, not `metallic`. It lands in the
linear `R16G16B16A16_SFLOAT` target, so a factor above 1 — which
`emissive_strength` exists to produce — rolls off through the tonemap instead of
clipping, the same path the light markers take at `kMarkerEmissive = 6`. The
helmet's material is the case in the box: `emissiveFactor` is `[1, 1, 1]` and its
map is what confines the glow to the rings and glyphs on its side panel, some
10% of its pixels.

Which is also why a missing emissive map is not treated like the others. Every
slot that fails to decode falls back to its factor, because a factor is a fair
stand-in for a map — except here, where the factor is white and the map is the
only thing saying *where* the glow is. Falling back would turn that helmet into a
solid white lamp, so an emissive slot that names an image it could not read
(unreadable file, or a Basis Universal or WebP payload this build cannot decode)
takes its factor to black instead, which is glTF's own value for no emission.

**Normal mapping without vertex tangents.** `Vertex` carries no tangent, and
glTF supplies one only when it feels like it — the helmet's normal-mapped mesh
has none, the watch's band does. Rather than carry an attribute that is
sometimes absent and sometimes ignored, the tangent frame is rebuilt in the
fragment shader from `ddx`/`ddy` of the world position and of the texture
coordinate, which is the same information a baked tangent encodes. Degenerate
frames are real — a primitive whose UVs are all zero yields one with no length —
so the frame is length-checked and the interpolated normal returned unchanged
rather than normalized into a black surface.

That derivative frame is also why `hasMap()` reads from the **uniform buffer**
and not from a per-instance attribute. Derivatives inside non-uniform control
flow are undefined; a flag that is constant for the whole draw keeps the branch
around `ddx` uniform. It reads like a free optimisation waiting to be made, and
it is not.

**Both texture coordinate sets ride in one `float4`.** glTF lets each slot pick
its set, and the watch actually uses the freedom: its band and clasp read baked
occlusion off `TEXCOORD_1` while everything else reads `TEXCOORD_0`. Packing
them as `xy` and `zw` keeps that to one vertex attribute and one varying instead
of two of each.

**An empty slot still points at something.** The shader branches around missing
maps, but a descriptor must be valid whether or not it is sampled, so unused
slots get one of two 1×1 textures: white, the identity for every map that
multiplies, and a flat +Z normal. Choosing defaults that are also the right
answer means a mis-set `hasMap` flag degrades instead of exploding.

**Mips are not optional here.** A 2048-square map on a hundred-pixel object
aliases into crawling noise without them, so each texture gets a full chain
built on the GPU by a `vkCmdBlitImage` ladder — after a format query, because
blitting needs linear filtering support and a class of corruption that only
appears on some driver is worth one query to avoid. Sampling is trilinear with
16× anisotropy and `VK_LOD_CLAMP_NONE`; magnification is the one filter glTF
gets to choose, since a pixel-art texture asking for `NEAREST` means it. One
`VkSampler` is made per distinct addressing mode rather than per texture — the
watch's eight images share two.

**What it costs, and how not to pay it.** The two sample models are 190 ms of
decode and upload (162 ms to first frame without them, 358 ms with) and 176 MB
of device memory once mipped. Both are skipped entirely when a scene file gives
a model its own `material`: that override replaces the model's maps, so the
loader is told up front not to decode them, and the same scene starts in 168 ms
with no `Textures:` line at all. The decision is per *file*, taken before the
first load — a file placed once with an override and once without still gets its
maps, since one of the two placements will sample them. The decoded pixels are
freed as soon as they are on the GPU — 131 MB that would otherwise sit in RAM
for the life of the process with nothing left to read them.

### Animation

TRS animation plays: `translation`, `rotation` and `scale` channels with
`LINEAR`, `STEP` and `CUBICSPLINE` interpolation, looped per animation over its
own duration. Rotations **slerp** rather than lerp, or a hand visibly slows in
the middle of every keyframe interval.

The obstacle was not parsing. It was that the loader baked node transforms into
the vertices and merged geometry by material across nodes — so an animated
node's transform had stopped existing, and its geometry had been mixed in with
everything sharing its material. In `ChronographWatch`, `Hand Hours`,
`Hand Minutes` and `Hand Seconds` are three nodes sharing two materials: merged,
the seconds hand was not addressable any more.

So the grouping is now **conditional**. A channel target and everything beneath
it is marked animated (propagated to a fixed point, because glTF does not
promise parents come before children). Static geometry still merges by material
with its transform baked, exactly as before — the `models` scene is
**byte-identical**. Animated geometry is kept in node-local space and grouped
per (node, material), with its world matrix evaluated each frame and folded into
the instance transform. Splitting only what moves keeps the batching that
matters: the watch gains two meshes out of nineteen.

Instance buffers follow the same rule. The opaque and shadow-caster arrays are
uploaded once and shared between frames in flight; an animated scene allocates a
copy per frame instead, because rewriting a shared buffer while an earlier frame
still reads it is a race. A scene with no animation allocates neither.

**Verified by where the pixels changed, not that they changed.** Holding the
camera, lights and clock fixed with `--animation-time` and varying only the
animation time, the difference between t=0 and t=15 s is **1,748 pixels inside a
51×107 box** on the watch face, and the rest of a 1000×600 frame is byte-
identical. That is the check worth making: it says the hand moved *and* that
nothing else did, which a whole-image diff cannot distinguish from a bug that
nudges the world.

`--animation-time N` pins the clock so a capture shows a chosen pose; the panel
gains play/pause, a speed slider and a scrub bar. Animated scenes stay
reproducible under `--frames` because the clock runs on the same fixed timestep
as everything else — three runs of an animated capture are byte-identical.

**Not implemented, and said so at load:** vertex skinning and morph targets.
A file using either gets a note on stderr naming the count, rather than quietly
rendering its bind pose — which is exactly how the watch's frozen second hand
went unnoticed before.

Error paths name the problem rather than the symptom:

| input | message |
| --- | --- |
| glTF 1.0 | `glTF 1.0 is not supported, only 2.0` |
| corrupt or non-glTF | `malformed JSON` |
| valid 2.0, no meshes | `contains no triangle geometry` |
| wrong path | `no such file 'nope.gltf' (looked beside <scene>, then relative to the working directory)` |

### Scene files

A scene is a JSON document with three optional sections. `materials` names
reusable materials, `objects` places them, and `scatter` generates objects
procedurally — the demo's field of random boxes would be unreadable as 170
literal entries:

```json
{
  "materials": {
    "gold":  { "color": [1.0, 0.78, 0.34], "metallic": 1.0, "roughness": 0.22 },
    "glass": { "color": [0.6, 0.8, 0.88],  "roughness": 0.06, "transparency": 0.8 }
  },
  "objects": [
    { "primitive": "plane",    "material": "gold", "scale": [220, 1, 220], "grid": true },
    { "primitive": "cylinder", "material": "glass", "position": [0, 6, 0], "scale": [5, 12, 5] },
    { "primitive": "sphere",   "position": [8, 4, 0], "scale": [8, 8, 8],
      "material": { "color": [0.9, 0.2, 0.2], "metallic": 0.0, "roughness": 0.3 } }
  ],
  "scatter": [
    { "primitive": "box", "count": 170, "seed": 1337, "area": 95,
      "materials": ["gold", "glass"], "randomHue": true, "randomYaw": true,
      "scale": { "min": [0.9, 1.0, 0.9], "max": [4.0, 9.0, 4.0] } }
  ]
}
```

An object is a `primitive` or a `model`, placed by `position`, `rotation` and
`scale`, with an optional `material`, an optional `grid`, and — for a model whose
file declares them — an optional `variant`.

A `material` is either a name from the library or an inline object. Every field
is optional and defaults sensibly, but **unknown fields are rejected** — a
typo'd `"metalic"` would otherwise silently leave the surface a dielectric:

```
error: scene file: materials.m: unknown field "metalic"
       (allowed: color metallic roughness transparency blur)
```

JSON has no comments, so a `"//"` key is ignored anywhere, as is a bare string
inside an array — which is how the shipped scenes annotate themselves.

Seven scenes are included. Three are written in primitives alone: `default` (the
box field, plus material and transparency examples), `materials`, a clean sweep
of metallic, roughness and transparency, and `transparency`, which exercises
transparent objects casting and receiving shadows. `frosted` adds the see-through
blur to that last one. The remaining three place glTF files: `models` for their
geometry, `textured` for their maps as well, and `variants` for one file worn
four ways.

```bash
./build/vulkan_shadow_demo --scene materials
./build/vulkan_shadow_demo --scene transparency
```

### Material model

| field | meaning |
| --- | --- |
| `color` | base colour, linear. Albedo for dielectrics; reflectance tint for metals |
| `metallic` | 0 = dielectric (4% reflectance, coloured diffuse), 1 = metal (no diffuse, coloured reflection) |
| `roughness` | microfacet spread: 0 is a tight mirror highlight, 1 is fully matte |
| `transparency` | 0 = opaque; above 0 the object is alpha-blended and drawn in the sorted pass |
| `blur` | frosting: how much light passing *through* is scattered — it both softens the shadow and blurs the view through the surface. 0 = clear glass, 1 = fully diffused. Only meaningful with `transparency` above 0 |

Direct lighting is Cook-Torrance: GGX distribution, Smith geometry and Schlick
Fresnel. Ambient is a two-tone gradient standing in for an environment map — the
fog colour below the horizon and the sky colour above. It is crude, but without
*something* to reflect, metals have no diffuse response and would read as flat
dark blobs with roughness invisible.

`roughness` and `blur` are deliberately separate: one scatters what reflects
*off* the surface, the other what passes *through* it. Etched glass is usually
both a sharp mirror and a frosted window, and one number cannot say that.

Transparent objects cast partial, tinted, optionally soft-edged shadows — see
below.

Three of the five are editable at runtime from the Selection window: `color`,
`metallic` and `roughness`. `blur` joins them on a transparent material in a run
where something still reads it. `transparency` never does — it is what decided
the scene's array layout, batching and pass structure, and those are fixed when
the renderer is built. A variant switch writes all five at once and is bound by
the same rule, which is why a slot is latched transparent if *any* of its
variants is. All five reach an instance through one function,
`applyMaterialToInstance`, whether they arrive from a scene file at load or from
a slider mid-frame, so the roughness floor, the transparency-to-alpha inversion
and the blur gate exist once and cannot drift apart.

### Declaring techniques

A "technique" is not a Slang or Vulkan concept — it is the bundle of pipeline
state this renderer assembles (entry points, descriptor layout, render pass,
vertex attributes, cull mode, sample count). Rather than hardcode a list of
entry point names in C++, each entry point declares what it belongs to, and the
interface half of that bundle is then read back out of the compiled module (see
below):

```hlsl
[shader("vertex")]
[[technique("scene", "depth")]]
SceneVaryings sceneVertexMain(SceneVertexInput input) { ... }

[shader("fragment")]
[[technique("shadow", "shadowMultiview")]]
float shadowFragmentMain(ShadowVaryings input) : SV_Target { ... }
```

So the C++ names only techniques, and selecting the multiview path is a
technique name rather than a pair of entry point names:

```cpp
shaders_->stagesFor(useMultiview_ ? "shadowMultiview" : "shadow",
                    VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT);
```

Listing an entry point under several techniques is not only about avoiding
duplication. A depth prepass is only sound if it writes exactly the depth the
shading pass computes, and running literally the same entry point guarantees
that where two look-alike functions would merely be likely to agree. Techniques
may also omit stages: `depth` has a vertex stage and no fragment stage, which is
what a depth-only pass wants.

**How the annotation survives the compiler.** It doesn't — Slang has no
user-defined attribute mechanism that reaches SPIR-V or its reflection JSON
(verified: `-reflection-json` emits entry point *name and stage only*, with no
attribute fields anywhere, and `[[technique(...)]]` is reported as an unknown
attribute). So `cmake/ExtractTechniques.cmake` reads the annotations from the
source at build time and writes a `<module>.techniques` manifest beside the
`.spv`:

```
shadowFragmentMain shadow shadowMultiview
sceneVertexMain scene depth
```

At load, membership comes from that manifest while **which entry points exist
and what stage each one is come from the module itself**. The manifest can
therefore never disagree with the compiled code about stages, and an entry point
nobody annotated is rejected rather than silently unreachable.

Because slangc only *warns* about the unknown attribute, the build disables
warning 31000 — and the extractor validates every `[[...]]` attribute against a
whitelist in its place, so the typo protection that suppression would have cost
is not merely restored but upgraded from a warning to a hard error:

| mistake | when | message |
| --- | --- | --- |
| `[[vk::bindng(0,0)]]` | build | unknown `[[vk::bindng]]` attribute … Allowed: … |
| entry point with no annotation | load | entry point 'sceneFragmentMain' … has no `[[technique(...)]]` annotation |
| two entry points claim one technique+stage | load | technique 'scene' … has two vertex entry points: … |
| C++ asks for a technique that isn't there | load | no technique 'scen' … (found: depth scene shadow shadowMultiview shadowXmit shadowXmitMultiview) |

Adding a pass is therefore: write the entry points, tag them
`[[technique("myPass")]]`, and ask the catalog for `"myPass"`.

### Pipeline interfaces come from the module, not from C++

Naming the entry points by technique still left two lists to keep in step with
the shader by hand: which vertex attributes a pipeline declares, and which
descriptors its layout contains. Both are now read out of the compiled module.

The same sweep that finds `OpEntryPoint` also records each entry point's Input
variables and their `Location` decorations, so `ShaderCatalog` can answer *which
locations does this technique's vertex stage read*:

| technique | locations read |
| --- | --- |
| `scene`, `depth` | 0 1 2 3 4 5 6 7 |
| `shadow`, `shadowMultiview` | 0 2 3 4 5 |
| `shadowXmit`, `shadowXmitMultiview` | 0 2 3 4 5 6 |

C++ keeps exactly one statement of *where* each location lives —
`allVertexAttributeDescriptions()`, one entry per location giving buffer
binding, format and byte offset — and each pipeline takes the subset its own
entry point declares. The four parallel hand-written attribute lists are gone.
A type wider than one location claims the whole run: a `float4x4` input is asked
for its span rather than assumed to be one location, so it cannot silently
contribute one attribute instead of four.

Descriptors are harder, and the reason is worth stating: at **SPIR-V 1.3** —
which is what Vulkan 1.1 gets — `OpEntryPoint` lists only Input and Output
variables, so the module does *not* attribute descriptors to an entry point.
They are found instead by walking `OpFunctionCall` out from the entry point's
own function and collecting the globals it can reach. That yields, with no C++
list at all:

| set | derived bindings |
| --- | --- |
| scene | `0` uniform buffer (vertex+fragment), `1` combined sampler (fragment) |
| shadow | `2` uniform buffer (vertex) |

which is byte for byte what the hand-written layouts said. Descriptor pool sizes
and the push-constant range's `stageFlags` follow from the same reflection; the
push block's *size* still comes from C++, because that is the struct's business
and not the module's.

**What this buys.** A shader that starts reading a new location or sampling a
new texture needs no matching edit in the renderer. When it reads something the
renderer never declared, it fails at load with the location named:

```
error: entry point 'sceneVertexMain' in build/shaders/demo.spv reads vertex
input location 7, which the renderer's attribute table does not declare
```

rather than as an obscure pipeline-creation or validation failure — which is the
same class of mistake as the unbound vertex binding that a review caught in the
transparent-shadow work, moved from runtime to load time.

**What it does not buy.** Only the *interfaces* are data-driven. Render passes,
attachments, blend and depth state and draw order are still C++, and for a
renderer with two passes that is the right place for them: a general frame-graph
interpreter would carry more machinery than the two passes it configures, and
the special cases (cube-face matrices, multiview view masks, MSAA resolve
targets) would become named built-ins inside it rather than disappearing.

### Slang specifics

- `slangc` runs with `-fvk-use-entrypoint-name` so entry point names reach the
  SPIR-V verbatim. (Slang preserves real names anyway when a module has several
  entry points — it can only fall back to `main` when there is exactly one — but
  the flag makes that a property of the build rather than of the entry point
  count.) The renderer loads **one** module for the whole demo and selects each
  stage via `VkPipelineShaderStageCreateInfo::pName`.
- `-warnings-disable 31000` suppresses the unknown-attribute warning that
  `[[technique(...)]]` would otherwise produce on every build.
- The two techniques use disjoint descriptor bindings (scene at 0 and 1, shadow
  at 2) so each pipeline layout declares only what its own entry points touch.
- Referencing `SV_ViewID` makes the module declare `OpCapability MultiView`,
  which is invalid on a device without that feature — so the same source is
  compiled a second time with `-DVSD_NO_MULTIVIEW` as `demo_single.spv`, and the
  renderer loads whichever variant the device can accept.
- `SamplerCube` is Slang's combined texture+sampler type, which maps to the
  `VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER` binding the renderer creates.
- Instance model matrices arrive as four `float4` vertex attributes and are
  applied column by column rather than reassembled into a `float4x4`, so the
  transform does not depend on any matrix storage convention. The normal matrix
  is built from the cofactor columns (`cross(b,c)`, `cross(c,a)`, `cross(a,b)`),
  which is the inverse transpose up to a determinant that normalisation cancels.
- `slangc` is invoked with `-matrix-layout-column-major` so uniform-block
  matrices match GLM's memory layout.

## License

The code, shaders, scene files and the hand-written `monument.gltf` are under
the [MIT License](LICENSE). Libraries fetched at configure time (GLFW, GLM,
nlohmann/json, cgltf, stb_image, Dear ImGui, Slang) and the optional Khronos
sample models keep their own licenses.
