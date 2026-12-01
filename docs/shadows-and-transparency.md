# Shadows, transparency and frosted glass

## Three lights, one cube array

Every light casts its own omnidirectional shadow, so `kLightCount` (in
[`src/config.hpp`](../src/config.hpp)) is also how many six-face cubes the shadow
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

## Coloured transparent shadows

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

## Frosted glass: softening the shadow, not the scene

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

## Seeing through frosted glass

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
