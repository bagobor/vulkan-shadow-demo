# Shaders: techniques, interfaces and Slang

## Declaring techniques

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
attribute). So vsd-render's `cmake/ExtractTechniques.cmake` reads the annotations from the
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

## Pipeline interfaces come from the module, not from C++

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
error: entry point 'sceneVertexMain' in build/shaders/vsd.spv reads vertex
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

## Slang specifics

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
  compiled a second time with `-DVSD_NO_MULTIVIEW` as `vsd_single.spv`, and the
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
