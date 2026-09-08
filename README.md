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
- GLFW 3.3+, GLM, and nlohmann/json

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

## Controls

| Input | Action |
| --- | --- |
| `W` `A` `S` `D` | Move (takes over from the default auto-orbit) |
| `Q` / `E` | Move down / up |
| Hold right mouse | Look around |
| `Shift` | Move faster |
| `Space` | Pause/resume the light animation |
| `R` | Reset to the orbiting camera |
| `P` | Write `screenshot.bmp` |
| `Esc` | Quit |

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
--exposure N         linear exposure applied before the tonemap curve (default 1)
--no-refraction      frosted materials do not blur the view through them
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
                      (default, materials, transparency)
src/scene.*           primitive meshes, material/instance types, packing
src/scene_file.*      JSON parsing and validation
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
src/renderer.*        render passes, shadow cubemap, pipelines, frame submission
src/app.*             window, input, light animation, main loop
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

A `material` is either a name from the library or an inline object. Every field
is optional and defaults sensibly, but **unknown fields are rejected** — a
typo'd `"metalic"` would otherwise silently leave the surface a dielectric:

```
error: scene file: materials.m: unknown field "metalic"
       (allowed: color metallic roughness transparency)
```

JSON has no comments, so a `"//"` key is ignored anywhere, as is a bare string
inside an array — which is how the shipped scenes annotate themselves.

Three scenes are included: `default` (the box field, plus material and
transparency examples), `materials`, a clean sweep of metallic, roughness and
transparency, and `transparency`, which exercises transparent objects casting
and receiving shadows:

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
