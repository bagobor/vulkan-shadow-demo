# Features

What the demo shows, with a gallery of the bundled scenes.

## What it demonstrates

- **Omnidirectional shadows from a point light.** Each frame the scene is
  rendered from the light's position into a float cubemap that stores *radial
  distance to the light* rather than rasteriser depth (`R32_SFLOAT`, or
  `R16G16B16A16_SFLOAT` when the scene has transparent casters — see
  [Coloured transparent shadows](shadows-and-transparency.md#coloured-transparent-shadows)).
  The main pass then samples that cube with the direction to the fragment and compares distances. Filtering is a 20-tap PCF kernel whose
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
  without vertex tangents. See [Textures](gltf.md#textures) for why they arrive in a per-material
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
  memory. Off by default — see [the measurement](performance.md#does-the-depth-prepass-actually-help).
- **GPU timing.** `--stats` reports average per-pass GPU time from timestamp
  queries, rather than inferring cost from wall-clock frame time.
- **Multiview.** With `VK_KHR_multiview` all six cube faces are rendered in a
  single render pass and a single draw call: the view mask broadcasts the draw
  to six layers and the vertex shader reads `SV_ViewID` to pick its face matrix.
  `--no-multiview` switches to the six-pass path, which is also the automatic
  fallback on devices without the feature. Both paths produce bit-identical
  images.
- **Every technique in one Slang file, declared by annotation.** Slang allows
  any number of entry points per module, so vsd-render's `shaders/vsd.slang` holds every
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

## Gallery

![screenshot](screenshot.png)

The `materials` scene: metallic and roughness sweeps, and rising transparency.

![material test](materials.png)

The `transparency` scene: a transparent slab casting a partial shadow on the
ground while receiving the pillars' shadows on itself, with an opaque block on
the right for comparison.

![transparent shadows](transparency.png)

Depth of field (`--dof --aperture 1.4 --blades 6 --focus-distance 45
--max-blur 32`): the default Miniature format turns the scene into a tabletop
model, with a sharp band between a blurred foreground and background.

![depth of field](depth-of-field.png)

Bokeh from one light marker: circular, five blades, six blades, five blades
rotated 20°, and five blades at roundness 0.5.

![bokeh shapes](bokeh.png)

The `variants` scene: one glTF file placed four times, each placement wearing a
different `KHR_materials_variants` assignment — as authored, Surgical White,
Commerce Green, Khronos Red. The dropdown in the Selection panel changes them
live.

![material variants](variants.png)

The watch is the Khronos [ChronographWatch](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/main/Models/ChronographWatch)
sample asset: © 2025 Darmstadt Graphics Group GmbH, adapted by Eric Chadwick
from *Chronograph Watch Mudmaster* by graphiccompressor, licensed
[CC BY 4.0](https://creativecommons.org/licenses/by/4.0/). The image above is a
render of it under this demo's own materials and lighting. The asset itself is
downloaded rather than committed, as described under
[Build and run](building.md#build-and-run).

### Khronos sample models

The three most widely used Khronos glTF sample models, each in its own scene
and captured from a fixed viewpoint (see [Camera](usage.md#camera)). The
`damaged-helmet` scene needs `-DVSD_SAMPLE_MODELS=ON`; the other two need
`scripts/fetch-sample-model.sh FlightHelmet Sponza`, because they ship as a
`.gltf` with separate textures rather than a single `.glb`.

`damaged-helmet`: one material carrying all five maps, its emissive map lighting
only the glyphs on the side panel.

```bash
./build/vulkan_shadow_demo --scene damaged-helmet --camera 14,10.5,17 --look-at 0,8,0 \
    --no-ui --frames 60 --screenshot damaged-helmet.bmp
```

![DamagedHelmet](damaged-helmet.png)

`flight-helmet`: six textured materials over leather, rubber, metal, wood and
the glass of the goggles, with the stand's shadow thrown across the floor by
the green light.

```bash
./build/vulkan_shadow_demo --scene flight-helmet --camera 30,20,25 --look-at 0,13,0 \
    --no-ui --frames 300 --screenshot flight-helmet.bmp
```

![FlightHelmet](flight-helmet.png)

`sponza`: the atrium at five times its authored size, so the three lights sweep
the courtyard at roughly gallery height; 262,279 triangles and 69 textures. Its
foliage and chains use `alphaMode: MASK`, which this renderer draws opaque (see
[glTF models](gltf.md#gltf-20-models)), so the viewpoint stays down the middle
of the courtyard.

```bash
./build/vulkan_shadow_demo --scene sponza --camera 42,9,0 --look-at -40,13,0 \
    --exposure 2.4 --no-ui --frames 450 --screenshot sponza.bmp
```

![Sponza](sponza.jpg)

Credits: [DamagedHelmet](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/main/Models/DamagedHelmet)
is © 2018 ctxwing, a rebuild of *Battle Damaged Sci-fi Helmet* © 2016
theblueturtle_, licensed [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/)
and, for the earlier version,
[CC BY-NC 4.0](https://creativecommons.org/licenses/by-nc/4.0/).
[FlightHelmet](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/main/Models/FlightHelmet),
converted from Maya by Gary Hsu, is
[CC0](https://creativecommons.org/publicdomain/zero/1.0/).
[Sponza](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/main/Models/Sponza)
is © 2016 Crytek under the
[CRYENGINE Limited License Agreement](https://www.cryengine.com/ce-terms). The
images are renders under this demo's own lighting; the assets themselves are
downloaded, not committed.

