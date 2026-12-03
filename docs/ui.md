# The controls panel

Dear ImGui draws into the **tonemap pass, after the curve**, so the UI is not
itself tonemapped or exposed — a slider does not change colour as you drag the
exposure it controls. The renderer library knows nothing of ImGui: it offers
an overlay hook, `Renderer::setOverlay`, called inside that pass, and exposes the
pass as `overlayRenderPass()`. `App` initialises ImGui's Vulkan backend against
that pass and installs a callback that records the draw data. The backend lives
and dies with each renderer (`App::startUiBackend` / `stopUiBackend`); the
context and the GLFW half outlive any one renderer.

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
  frames**. Replacing the renderer also shuts down ImGui's Vulkan backend, and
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
[Material variants](gltf.md#material-variants).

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
[vsd-render](https://github.com/bagobor/vsd-render)'s `tests/shadow_twin_check.cpp` is that test.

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
