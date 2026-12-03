# glTF models, variants, textures and animation

## glTF 2.0 models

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

## Material variants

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
  switches — so it is the direction the library's tests check hardest.

The same reasoning decides the refraction and frosted-caster passes, which are
also built once: they ask `SceneData::hasFrostedSurface()`, which looks at every
variant rather than the one showing, so selecting a frosted variant later does
not need a renderer that was never built.

A switch replaces the whole material, so it also replaces anything the sliders
had done to it — the values come from the file, not from what was last edited.
Editing after a switch works exactly as before; it is only that switching away
and back is a reload rather than an undo.

[vsd-render](https://github.com/bagobor/vsd-render)'s `tests/variant_check.cpp` covers the parts of a switch that fail quietly — that
the arrays keep their shape across one, that it leaves the shadow-pass copy of a
transparent surface holding the same bytes as the scene-pass copy, that the grid
flag survives, that two placements on different variants never share a
re-pointable batch, and that every opaque instance is drawn by a batch binding
its own maps in each of the sixteen states it walks its three dropdowns
through — not only in the one the scene was built in, which is the state a
build-time check would agree with by construction. That those same two copies
stay in step across a
*frame* rather than across a switch — the other side of the invariant, and the
one animation can break — is `tests/shadow_twin_check.cpp`, beside it. Both run
under that repository's `ctest`.

## Textures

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

## Animation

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
