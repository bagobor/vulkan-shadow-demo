# Source layout and core conventions

## Layout

```
assets/scenes/*.json  scene definitions: materials, objects, scatter blocks
                      (default, frosted, materials, models, textured,
                      transparency, variants)
cmake/VsdRender.cmake the renderer library, target vsd::render, fetched from
                      github.com/bagobor/vsd-render at a pinned commit: its
                      sources, the Slang shader (shaders/vsd.slang), the
                      technique manifests and the CPU tests all live there
src/app.*             the demo: window, input, ImGui panel, light animation,
                      focus, main loop
src/main.cpp          the demo's command line
src/web/              the browser build (WebGPU), docs/web.md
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
