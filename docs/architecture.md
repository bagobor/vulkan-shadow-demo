# Source layout and core conventions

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
docs/*.md             topic notes (this file and its siblings), plus
                      *-design.md iterations for the picker and depth of field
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
