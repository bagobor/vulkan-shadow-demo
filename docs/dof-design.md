# Depth of field and bokeh from a physical lens, gathered at half resolution

Design iteration for depth of field with camera focus distance and aperture control.

Ranked designs: quality (190.75), camera (172), risk (170.5), simple (157), as weighted judge totals

## Decision

Each pixel gets a signed circle of confusion (CoC). It comes from the scene's own depth buffer through a thin-lens model whose focal length is read out of the projection matrix. The blur is a scatter-as-gather at half resolution, split into a near field and a far field:

- A prefilter weighted by CoC and by sparkle.
- Near radii dilated over 24-pixel tiles.
- A ring-table gather into two layers.
- A small fill.
- A full-resolution composite, folded into the existing tonemap pass as a second pipeline on the same render pass.

The "quality" design is the base. No judge found a fatal flaw in it, and it is the only design that handles the two cases that make depth of field read as optical rather than as a blur filter:

- a defocused foreground spilling over a sharp subject;
- bright highlights turning into visible, shaped bokeh.

The other three designs contribute grafts, which the rest of this document adopts in place.

**From "risk": the machinery that makes "off" mean off.**
- An availability gate decided in `pickFormats()`, before any layout exists.
- The DoF techniques join the reflected set-0 layout only when that gate passes, so an unavailable run creates exactly today's Vulkan objects.
- Twin scene render passes instead of an edited scene pass, with a debug `memcmp` of their dependency arrays against the originals.
- A `--no-dof` kill switch.
- `--dof-force-passes` and `--dof-cycle N`, so validation can reach every path.
- A Metal go/no-go step before anything is built on sampled depth.

**From "camera": the lens user model.**
- Header-only lens maths shared by App and Renderer and checked on the CPU.
- Planar focus distances computed from the existing picker's hit.
- Deterministic autofocus, smoothed in diopters.
- Alt+click, middle-click and F focusing that never touch the selection.
- Format presets with a "sharp from X to Y, hyperfocal H" readout.

**From "simple": reuse wherever it is free.**
- Every new pass is the tonemap pass's fullscreen triangle, built by one helper factored out of the tonemap pipeline block.
- The sharp colour comes through the existing `hdrScene` binding.
- The one linear sampler is the existing `backdropSampler_`.

Where the judges disagreed, this document decides as follows.

1. **Scale.** One judge wanted a "scene scale" knob, another a sensor-format knob. They are the same control: at a fixed field of view the focal length is proportional to sensor height, and the blur scale K is proportional to it too (section "CoC model"). So there is exactly one knob, sensor height, offered as presets. The default is Miniature (1200 mm) so that turning DoF on visibly does something: K = 5.28 px at f/2.8 on the default orbit, against 0.104 px for full frame (both at a 2560×1600 framebuffer). Full frame is one click away.
2. **Sampler budget.**
   - This design: every DoF input is a separate `Texture2D`, and the only new sampler is one LINEAR `SamplerState`. That is 10 of the device's 16 fragment-stage samplers.
   - Rejected: one judge's layout with a combined image sampler per DoF input, which uses 13 of 16.
   - Rejected: another judge's pair of LINEAR and NEAREST sampler objects, which uses 11 of 16. The NEAREST sampler is unnecessary because every point fetch is a `Load`, and `Load` takes no sampler.
3. **Bit-exactness.** The composite has an explicit in-focus branch that returns exactly what `tonemapFragmentMain` would return, computed by the same expression. The one documented fallback, if Metal's compiler still moves an LSB in the copied encode tail, is in "Verification".

## The algorithm

The frame becomes:

```
shadow → scene [twin pass, stores depth] → (backdrop blit → refract half [twin]) →
DOF_PREFILTER (half) → DOF_TILE_ROWS (tiles.w × half.h) → DOF_TILE_MAX (tiles) →
DOF_GATHER (half, MRT near+far) → DOF_FILL (half, MRT) →
tonemap pass [tonemapDof pipeline: composite + encode, then ImGui]
```

`recordTonemap` moves out of `recordScenePass` (today it is called at `renderer.cpp:2643` and `2667`) into `drawFrame`, so the DoF passes can sit between the two. The command stream then depends on whether DoF was built:
- **DoF not built:** exactly today's stream, in today's order (scene, tonemap, then the timestamp that closes both).
- **DoF built but inactive this frame:** today's passes, plus two timestamp writes into a query pool of five instead of three (section "Timestamps").

Throughout, CoC is a **signed radius in pixels**: negative is nearer than the focus plane, positive is farther.
- Full-resolution consumers (the depth helpers and the composite) work in full-res pixels.
- Everything stored in a half-res target is in half-res pixels.
- The ×0.5 happens in exactly one place, the prefilter's output. The ×2 happens in exactly one place, the composite's far-layer bilateral test.

**Extents.**
- Half extent = `((W + 1) / 2, (H + 1) / 2)` (ceil). An odd full extent still has every full-res row and column covered by some half-res texel.
- Tile extent = `ceil(half / 24)`.
- At 2560×1600 that is 1280×800 half and 54×34 tiles.
- `--width`/`--height` are window points, and the swapchain extent is framebuffer pixels (`swapchain.cpp:115-122`), 2× apart on this display. So a 641×401 window is a 1282×802 framebuffer, giving an **odd half extent** of 641×401 and 27×17 tiles, both with a partial last tile.
- On a 2× display every full extent is even. The `W-1, H-1` clamp below is therefore reached only on a 1× display, or any surface whose framebuffer size is odd. It stays because it costs nothing and such surfaces exist.

**Prefilter (full → half).** Each half-res texel reads its 2×2 full-res footprint, clamped to `W-1, H-1` so the last column and row of an odd extent are not read out of bounds. For each of the four texels it:
1. Fetches the sharp colour from `hdrScene`.
2. Scrubs NaN and Inf to 0 and clamps negatives to 0. The non-finite test is a **bit test** on the exponent, not `isnan`/`isinf`. MoltenVK here runs with `MVK_CONFIG_FAST_MATH_ON_DEMAND`, and the module declares no float-controls execution modes, so Metal compiles with fast math. Fast math may assume no NaN or Inf and fold `isnan`/`isinf` to false. It has no such licence over integer arithmetic on `bit_cast<uint>`. The global setting is not touched, because that would change the DoF-off output.
3. Scales the colour down so its luma is at most 64 (`kDofColourClamp`).
4. Computes the CoC from the **nearest** depth among that pixel's MSAA samples.

The stored CoC is the **front-most** (minimum) of the four, which keeps thin foreground features in the near field. The colour is a weighted mean, where each weight is the product of two terms:
- A soft Karis weight, `1 / (1 + luma / 16)` (`kDofSparkleKnee`). It stops a single hot texel from becoming a flickering bokeh disc without flattening highlights the way a hard Karis average would.
- A CoC-similarity term, `saturate(1 - |coc - front| / max(1, 0.5·|front|))`. It keeps background colour out of a texel whose CoC is the foreground's.

The front texel always has similarity 1, so the weight sum is never zero. Output is `(Σw·c / Σw, front · 0.5)`.

**Tiles (half → tiles).** Two separable max passes over `-a`, the near radius, clamped at 0.
- `DOF_TILE_ROWS` writes a `tiles.w × half.h` image. Each texel is the maximum over a 72-texel (3 × 24) horizontal window centred on its tile column, clamped to the image.
- `DOF_TILE_MAX` takes the vertical maximum over the same 3-tile window.

The result is the near radius dilated by one tile in every direction. The tile size is not arbitrary: one tile of dilation is 24 half-res pixels, which is exactly the largest near radius the cap allows (48 full-res pixels). A near-field disc can therefore never reach a pixel whose tile does not know about it. `dof_lens.hpp` has a `static_assert(2 * kDofTileSize >= kDofMaxRadiusPx)` for this. Each output texel costs at most 72 fetches, about 3.2 M fetches at 2560×1600 for the rows pass and 0.1 M for the max pass.

**Gather (half → two half-res layers, MRT).** A pixel does no gathering when both of these hold:
- its tile's near radius is below 0.25;
- its own CoC magnitude `|c0|` is below 0.5.

Such a pixel costs two fetches (tile and centre) and writes near = 0 and far = the prefilter texel.

Otherwise the gather reads a CPU-built tap table through `dofLinear`, with `SampleLevel(…, 0)`, which gives each tap a free 2×2 average. The table holds up to four concentric rings:
- `ringCount(R) = clamp(ceil(R / 6), 1, 4)`, so rings are at most 6 half-res pixels apart.
- `n` rings is `1 + 4n(n+1)` taps: 9, 25, 49 or 81.
- All four tables live in one 164-entry array starting at `kDofTableStart = {0, 0, 9, 34, 83}`. Index 0 is unused.

The **near** layer uses the tile's radius as its gather radius, `R = tile`. A tap at ring radius `ρ` gathers sample `s` with near radius `cs = -s.a`, weighted by the product of these factors:

| Factor | Why |
|---|---|
| `spread(ρ·R, cs)` | The sample's disc must reach this pixel. `spread(d, r) = saturate(r - d + 1)` is a one-pixel soft edge. |
| `saturate((cs - 0.25) · 2)` | In-focus samples do not count. |
| `t.w` | The tap's area weight. Each ring `k`'s weights sum to exactly `8k`. |
| `1 / tapsWithin(R, cs)` | The sample's energy, shared among the taps its disc actually covers. |

The last factor is the number of taps that the sample's own disc covers, with the same soft edge as `spread`. With `n` rings:

```
tapsWithin(R, cs) = 1 + Σ_{k=1..n} 8k · spread(k·R / (n + 0.5), cs)
```

For `cs ≥ 0` the centre term is 1, so the factor never divides by zero.

**Why not the continuous area ratio.** The first draft used `R² / (count · cs²)`, the tap's area over the sample's disc area. That is exact only when `cs = R`. For a smaller disc, the discrete taps inside it cover less than `π·cs²`. At `R = 24`, a uniform foreground with `cs = 4.3` reaches only the centre tap and sums to 0.38, and one with `cs = 9.7` sums to 0.68. `R` is constant per tile, so that shortfall would jump along the tile grid.

**With `tapsWithin`, the sum is exact for any `cs`.** Every tap on ring `k` has the same `spread` and ring `k`'s weights sum to `8k`. So a pixel inside a uniform near region sums to `tapsWithin / tapsWithin` = exactly 1 for `cs ≥ 0.75`, however `cs` compares with the tile's `R`. `dof_lens.hpp` carries the same formula, and the CPU check proves the identity.

The output is **premultiplied**: `(Σw·s.rgb / Σw · a, a)` with `a = saturate(Σw)`.

The **far** layer runs when `|c0| ≥ 0.5`, with `R = min(|c0|, cap/2)`.

**Tap classification.** Colour taps stay bilinear, but CoC tests do not use the blended value. The stored CoC is a hard per-texel value, and a bilinear blend of it lies across a silhouette. Take a tap 40% over a foreground at −3.3 and 60% over sky at +2.4:
- the blend reads about +0.1, which passes a `< 0` test;
- `1 / max(s.a², 0.25)` then gives it the largest weight in the loop.

So each off-centre tap also reads the four texels its colour came from, with `GatherAlpha` through the same sampler, and takes their minimum, `cmin`. The centre tap sits on an exact texel centre and uses `c0.a` directly. A tap with `cmin < 0` is skipped. Part of its colour is foreground, which belongs to the near layer, and letting it into the far layer is what produces dark halos.

**Weights and reach**, depending on the centre pixel:
- **Centre is background (`c0 > 0`).** A tap contributes only if the disc of its least-blurred texel reaches: `reach = min(cmin, R)`, and `w = spread(ρ·R, reach) · t.w / max(cmin², 0.25)`. A tap touching a sharp texel reaches only as far as that texel's own CoC. A sharp object therefore spreads into the blurred background behind it by no more than `spread`'s one-pixel soft edge.
- **Centre is a near pixel (`c0 < 0`).** The pass is **inpainting**, and every all-background tap counts with `w = t.w`. The result is a plain average of the background around the foreground, so the semi-transparent edge of the near layer has something plausible behind it, and no single tap can dominate that average.

The sum is normalised by `Σw`, and `far.a` keeps the centre's signed CoC for the composite. The classification costs a second fetch per off-centre far tap: at most 161 fetches per far pixel at 81 taps, plus the tile and centre reads.

**Tap table (CPU, `buildBokehTaps`).** The shape is built in **y-up lens space**, with `θ` measured counter-clockwise from +x as seen on screen. For each `n = 1..4`:
1. Emit the centre tap `(0, 0, 0, 1)`.
2. For rings `k = 1..n`, emit `8k` taps at `θ = 2π(j + 0.5·[k even]) / 8k`, with ring radius `ρ = k / (n + 0.5)`. Every tap then represents the same area, `π/4` of a ring pitch squared (`πR²/count` in all), including the centre tap. The half-step stagger on even rings stops the rings lining up radially.
3. For a `B`-bladed aperture (`B ≥ 3`), scale each tap by the polygon factor `f = cos(π/B) / cos(mod(θ - φ0, 2π/B) - π/B)`, with `φ0 = π/2 + rot`. This places the polygon's vertices on the unit circle at `φ0 + 2πm/B` and puts `f` in `[cos(π/B), 1]`.
4. Blend with the circle: `f = mix(f, 1, roundness)`.
5. Store `(-ρ·f·cosθ, +ρ·f·sinθ, ρ, f²/A_k)`.

**Convention.** Rotation 0 puts a vertex at 12 o'clock; for odd `B` that leaves a flat edge at 6 o'clock. Positive rotation turns the shape counter-clockwise on screen. The panel's rotation readout means exactly this.

Notes on the stored values:
- **Offset signs.** A gather at `p` receives a sample at `p + o` exactly when `p - q = -o` lies inside that sample's shape, where `q` is the sample's position. So the lens-space offset is negated, giving `(-ρf·cosθ, -ρf·sinθ)`.
  - uv and framebuffer y point **down** (`tonemapVertexMain`'s flipped projection, `OriginUpperLeft`), so the y component is negated once more on the way to uv, which leaves `+ρf·sinθ`.
  - Negating both components alone would only reflect the shape through the origin. Without the y flip, positive rotation would turn clockwise on screen, and rotation 0 would put the vertex at 6 o'clock.
- **`t.z` is `ρ`, not `ρ·f`.** Spread compares a sample's radius with the distance measured in its own polygon's metric.
- **`A_k`** is the mean of `f²` over ring `k`'s taps. It approaches the area ratio `(B/2)·sin(2π/B) / π` for a sharp polygon (0.757 for B=5, 0.827 for B=6).
  - Normalising per ring, not per table, makes each ring's weights sum to exactly `8k`, which is what lets the near gather's `tapsWithin` be a closed form. Each table still sums to its tap count.
  - `B = 0` means circular: `f = 1`, `w = 1`.
- **Uploads.** The table is rebuilt only when blades, rotation or roundness change, and is uploaded inside `DofUniforms` each active frame.

**Fill (half → half, MRT).** A 3×3 tent, `(1,2,1) × (1,2,1) / 16`, through `dofLinear` with a step of half the ring pitch actually used (`0.5·R / ringCount(R)`). This removes the ring pattern without widening the kernel noticeably.
- **Near:** a plain average of premultiplied texels, run where the tile radius is at least 0.25.
- **Far:** bilateral on the signed CoC, `saturate(1 - |s.a - c.a| / max(1, 0.5·R))`, run where `|c.a| ≥ 0.5`. The centre tap reads the texel exactly and always has similarity 1.

**Composite (in the tonemap pass).**
1. `sharp` is fetched by the exact expression `tonemapFragmentMain` uses: `hdrScene.SampleLevel(input.uv, 0)` through the NEAREST `hdrSampler_`.
2. `c` is the **mean** CoC over the pixel's MSAA samples, matching the resolved colour, which is itself a mean over those samples.
3. The half-res layers are upsampled with a manual bilinear built from four `Load`s: `hp = (p + 0.5)·0.5 - 0.5`, with texel indices clamped to `half - 1`.
   - The near layer is plain bilinear, because it is premultiplied.
   - Each far texel's bilinear weight is multiplied by `saturate(1 - |2·s.a - c| / max(2, 0.5·|c|))`, so a background texel never lands on a foreground pixel. If every weight vanishes, the result falls back to `sharp`.
4. Then:
   - `tBlur = smoothstep(0.5, 1.5, |c|)`
   - `behind = lerp(sharp, far, tBlur)`
   - `hdr = (behind · (1 - nearA) + nearRGB) · exposure`
5. Before any of that, **if `|c| < 0.5` and `nearA == 0`, the pixel returns `encodeForDisplay(sharp · exposure)`**. That is the same arithmetic `tonemapFragmentMain` performs. Both conditions are exact where nothing blurs, because every layer texel with no contributor is written as literal zero.

`encodeForDisplay` is a **copy** of `tonemapFragmentMain`'s tail (`demo.slang:955-980`). `tonemapFragmentMain` is not touched.

**Debug views** (`lens.w`):

| Value | View |
|---|---|
| 0 | Final image. |
| 1 | CoC: red = near/48, blue = far/48, green = in focus. |
| 2 | Near layer over magenta: `nearRGB + (1 - nearA)·magenta`. Any coverage below 1 shows magenta through the layer. |
| 3 | Behind / far layer. |
| 4 | Tile radii (tile/24), with a faint tile grid. |
| 5 | Focus plane: the sharp image tinted green where in focus, red nearer, blue farther. |

Views 1 and 5 read only depth, so build step 4 can check them before the layers exist. Debug colours pass through `encodeForDisplay(v / max(1 - v, 0.05))`, so an sRGB swapchain shows `v` itself.

## CoC model

**Thin lens.**
- `f`: focal length. `N`: f-number. `s`: focus distance. `z`: planar distance along the view axis.
- The blur disc on the sensor has diameter `(f/N) · f/(s - f) · |z - s| / z`.
- Converting diameter to radius, and sensor height `h` to framebuffer rows `H`:

```
r(z) = K · (z - s) / z                     signed: negative in front of the focus plane
K    = f² / (2·N·(s - f)) · (H / h)       pixels
```

**Focal length from the projection.** The field of view is fixed (`kFovY = 55°`, private to `camera.cpp:11`, and staying private). So the focal length is not an input: it is whatever lens gives that field of view on a sensor of height `h`:

```
P     = |proj[1][1]| = 1 / tan(fovY / 2) = 1.92098    (abs: camera.cpp:77 negates it)
f     = 0.5 · h · P
K     = h · P² · H / (8 · N · (s - f))                 so K ∝ h (nearly), K ∝ 1/N, K ∝ H
s_eff = max(s, 2f, zNear)                                 2f = 1:1 magnification; below it s → f diverges
Rmax  = min(maxBlurPx, 48)                                full-res pixels; the shader clamps r to ±Rmax
```

`zNear` and `zFar` also come from the matrix, so `Camera` gains no public constants: `zNear = proj[3][2] / proj[2][2]` and `zFar = proj[3][2] / (proj[2][2] + 1)`.

**Depth linearisation.** `GLM_FORCE_DEPTH_ZERO_TO_ONE` is set (`vk_common.hpp:4`), and `glm::perspective` is right-handed. So device depth `d = -P22 + P32 / z`, which gives:

```
z(d) = P32 / (d + P22)          P32 = proj[3][2] = -0.1000125,  P22 = proj[2][2] = -1.000125
                                z(0) = 0.1,  z(1) = 800  (d + P22 < 0 always: no division by zero)
```

The shader receives `(P32, P22)` in `DofUniforms.depth.xy`. At 61 m a float depth step is about 2 mm, and at 400 m about 0.1 m, which is ample for a CoC.

**Planar focus.** The depth buffer measures along the view axis, so the focus distance must too. A picked point is converted with `-(view · (origin + dir · t)).z`, never with `t`. The picker's ray also starts at the near plane rather than the eye (`picking.cpp:76-89`), so `t` is off by about 0.1 m even on-axis.

**Acceptable CoC and readouts.** The circle of confusion treated as "sharp" is `c = sensor diagonal / 1500`, with diagonal `h · sqrt(1 + aspect²)`. It drives the readout only, never the image:
- hyperfocal distance: `Hf = f² / (N·c) + f`
- sharp range: `s·(Hf - f) / (Hf + s - 2f)` to `s·(Hf - f) / (Hf - s)`, or infinity when `s ≥ Hf`

**Numeric sanity check for the default camera.** The default orbit (`camera.hpp:31-37`) puts the eye at height 22 and radius 58 from a target at y = 3, so `s = sqrt(58² + 19²) = 61.03 m`.
- **Sky:** the depth buffer's cleared value `d = 1`, so `z = 800 m`.
- **Ground at the bottom edge of the screen:** the camera pitches down 18.14° and the half field of view adds 27.5°, so the ray leaves at 45.64°. It is 22 / sin 45.64° = 30.77 m long, which is planar 30.77 · cos 27.5° = 27.30 m.

All figures below assume a 2560×1600 framebuffer (H = 1600, aspect 1.6). That is a `--width 1280 --height 800` window on this 2× display, and verification pins that size. It is **not** the project default: 1600×900 points is a 3200×1800 framebuffer at 16:9 (see the second table).

| Format (h) | f | N | s | K (px) | sky r | ground r | r(zNear) | sharp range | hyperfocal |
|---|---|---|---|---|---|---|---|---|---|
| Full frame (24 mm) | 23.05 mm | 2.8 | 61.03 m | 0.1037 | +0.096 | −0.128 | −63.2 → −cap | 5.70 m – ∞ | 6.31 m |
| Full frame | 23.05 mm | 1.4 | 61.03 m | 0.2074 | +0.192 | −0.256 | −cap | | |
| Full frame, close-up | 23.05 mm | 1.4 | 1.5 m | 8.566 | +8.55 | +8.10 | −cap | | |
| APS-C (15.6 mm) | 14.98 mm | 2.8 | 61.03 m | 0.0674 | +0.062 | −0.083 | −cap | | |
| Medium format (33 mm) | 31.70 mm | 2.8 | 61.03 m | 0.1426 | +0.132 | −0.176 | −cap | | |
| Large format (97 mm) | 93.17 mm | 2.8 | 61.03 m | 0.4196 | +0.388 | −0.519 | −cap | | |
| **Miniature (1200 mm), default** | 1152.6 mm | **2.8** | 61.03 m | **5.282** | **+4.88** | **−6.53** | −cap | 51.3 – 75.4 m | 315 m |
| Miniature | 1152.6 mm | 1.4 | 61.03 m | 10.56 | +9.76 | −13.06 | −cap | 55.7 – 67.5 m | 630 m |

**At the default window.** K scales linearly with rows, ×1.125 at 1800. The readouts do not scale that way, because the acceptable CoC depends on the aspect ratio through the sensor diagonal (`sqrt(1 + (16/9)²) = 2.040` instead of 1.887). At 3200×1800:

| Format (h) | N | K (px) | sky r | ground r | sharp range | hyperfocal |
|---|---|---|---|---|---|---|
| Full frame (24 mm) | 2.8 | 0.1167 | +0.108 | −0.144 | 5.31 m – ∞ | 5.84 m |
| Miniature (1200 mm) | 2.8 | 5.943 | +5.49 | −7.34 | 50.6 – 76.9 m | 291.9 m |

Reading the table:
- **The default is Miniature because full frame is physically sharp here.** At f/2.8, full frame blurs less than a tenth of a pixel everywhere except within a few metres of the lens. Its sub-pixel CoC is still passed through honestly, and full frame is right for close-up work. With Miniature, a 1:50 scale model, the same shot shows a sharp band 51–75 m around the target, a background at 4.9 px and a foreground at 6.5 px.
- **The near plane usually saturates the cap, but not always.** `r(zNear)` is −63 px for full frame at f/2.8, yet only about −8 px at f/22, and about −0.33 px for a 1 mm sensor at f/22.
  - So the skip rule uses the real bound, not the cap alone: `min(cap, max(|r(zNear)|, |r(zFar)|))`. `r` is monotonic in `z`, so the two ends of the depth range bound it.
  - The bound falls below 0.5 px in two cases: when the cap does (`--max-blur 0`, the deterministic test), or when the lens is that sharp over the whole depth range (a tiny sensor stopped down).
  - Both skips are correct, since nothing in the frame could blur by half a pixel.
- **Pinned by the CPU check:** the 23.05 mm, K = 0.104 and 5.28 px figures, the 3200×1800 readouts above, the −8 px and −0.33 px bounds, and the fact that negating `proj[1][1]` changes nothing.

## Depth source

The CoC comes from `depthTarget_` itself, sampled after the scene pass. The alternatives each fail on this renderer:
- **Resolving depth in the pass** (`VK_KHR_depth_stencil_resolve`) needs `vkCreateRenderPass2`. The renderer is Vulkan 1.1 with classic render passes.
- **Writing linear depth into HDR alpha** changes the scene shaders and the transparent blend state, which puts the DoF-off image at risk. It stays as the last fallback, below.
- **Reading sample 0** is wrong at every MSAA edge: half the edge pixels get the other surface's CoC.

**How the depth is read.**
- The **prefilter** takes the **minimum** depth over the pixel's samples, because a thin foreground edge must stay in the near field.
- The **composite** takes the **mean CoC** over the samples, because the sharp colour it blends with is the mean of those samples. Taking the minimum would leave a sharp halo of background around blurred foreground, and taking the maximum would blur the edge of an in-focus object.

Both reads go through a Slang interface with two implementations:
- `DofDepthMs`, over `Texture2DMS<float>` at binding 7.
- `DofDepthSingle`, over `Texture2D<float>` at binding 8.

The DoF entry points are two concrete wrappers per multisampling mode around one generic body. Only the variant matching `msaaSamples_` is listed in the set-0 techniques, so only its binding enters the layout.

**Keeping the depth.** Today the last scene half discards depth: `storeOp = DONT_CARE` (`renderer.cpp:549-550`) and `finalLayout = DEPTH_STENCIL_ATTACHMENT_OPTIMAL` (`555`). DoF does not change those passes. `buildScenePass` gains a `keepDepthForDof` parameter, and for the half that is last (`lastHalf`) the twin differs in exactly two fields:

```cpp
// buildScenePass(bool secondHalf, bool keepDepthForDof, std::vector<VkSubpassDependency>* depsOut)
depth.storeOp     = (split && !secondHalf) || (keepDepthForDof && lastHalf)
                        ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
depth.finalLayout = (keepDepthForDof && lastHalf)
                        ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                        : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
// ... everything else unchanged ...
if (depsOut) *depsOut = dependencies;

// createRenderPasses():
std::vector<VkSubpassDependency> normalDeps, twinDeps;
if (!useRefraction_) {
    sceneRenderPass_ = buildScenePass(false, false, &normalDeps);
    if (dofAvailable_) sceneDofRenderPass_ = buildScenePass(false, true, &twinDeps);
} else {
    sceneRenderPass_   = buildScenePass(false, false, nullptr);
    refractRenderPass_ = buildScenePass(true, false, &normalDeps);
    if (dofAvailable_) refractDofRenderPass_ = buildScenePass(true, true, &twinDeps);
}
// Render-pass compatibility ignores load/store ops and initial/final layouts but
// not dependencies. The twins must be usable with framebuffers and pipelines
// created against the originals, so their dependencies must be byte-identical.
assert(!dofAvailable_ || (normalDeps.size() == twinDeps.size() &&
       std::memcmp(normalDeps.data(), twinDeps.data(),
                   normalDeps.size() * sizeof(VkSubpassDependency)) == 0));
```

With refraction, the first half already stores depth and is used unchanged. Only the second half has a twin. Existing framebuffers and pipelines are used with the twins as-is. The scene pass's dependencies stay byte-for-byte as they are, including the load-bearing `dependencies[0]` (`renderer.cpp:608-626`), which already lists `FRAGMENT_SHADER / SHADER_READ` as a source and so already orders the next frame's clear after this frame's depth reads.

**Where the depth-producer bits go.** `LATE_FRAGMENT_TESTS` / `DEPTH_STENCIL_ATTACHMENT_WRITE` go only on the **consumers**:
- the DoF passes' `dep0`;
- the tonemap pass's `dependencies[1]` (`726-732`), and only when `dofAvailable_`.

**Image usage and layouts.**
- `depthTarget_` (`2003-2005`) gains `VK_IMAGE_USAGE_SAMPLED_BIT` only when `dofAvailable_`. The depth format query (`360-362`) is **not** changed, so no device ever picks a different depth format because of this feature.
- The descriptor is `{VK_NULL_HANDLE, depthTarget_.view, DEPTH_STENCIL_READ_ONLY_OPTIMAL}`, with the view's aspect already DEPTH (`2006-2008`).
- On a DoF frame the image ends in `READ_ONLY`. The next frame's first scene half has `initialLayout = UNDEFINED` (`553-554`), so toggling needs no transition.
- The tonemap framebuffer never references depth, so reading it there is not a feedback loop.

**Known limitation.** Glass writes no depth, so a transparent surface takes the CoC of whatever is behind it. A frosted pane in front of a sharp subject stays sharp. This is recorded under "Open questions", not fixed.

**Metal go/no-go (build step 4)** runs before any of the blur passes exist. It samples depth at MSAA 1 and 4 under `MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1` and checks debug views 1 and 5. The fallbacks, in order:

1. **Texture type.** If Metal complains that a depth texture is bound to `texture2d_ms<float>` / `texture2d<float>`, switch the two declarations to Slang's shadow-flagged texture type (`DepthTexture2DMS<float>` / `DepthTexture2D<float>` in current Slang, or the `_Texture<…, isShadow = 1, …>` spelling for the pinned version). The SPIR-V `OpTypeImage` then carries `Depth = 1` and SPIRV-Cross emits `depth2d_ms` / `depth2d`. Reflection still maps it to `SAMPLED_IMAGE`, and `Load` is unchanged.
2. **Sampled multisampled depth is unusable altogether.** The last resort writes linear depth into HDR alpha from the opaque scene shaders and gives the glass pipelines an RGB-only write mask. This needs its own design pass, because it touches the DoF-off path.
3. **Byte drift from new entry points.** If adding entry points to `demo.slang` moves a single byte of a DoF-off screenshot, the DoF code moves to `shaders/dof.slang` with a second `ShaderCatalog`. That is not the default.

## Passes and resources

| # | Pass | Render pass | Framebuffer, extent | Pipeline (technique) | Reads (set-0 bindings) | Writes |
|---|---|---|---|---|---|---|
| 1 | scene, last half | `sceneDofRenderPass_` or `refractDofRenderPass_` | `sceneFramebuffer_` / `refractFramebuffer_`, full | unchanged | unchanged | `hdrResolve_`, `depthTarget_` (now stored) |
| 2 | prefilter | `dofColorPass_` | `dof_.prefilterFb`, half | `dofPrefilterMs` / `dofPrefilterSingle` | 5, 6, 7 or 8 | `dof_.prefilter` |
| 3 | tile rows | `dofTilePass_` | `dof_.tileRowsFb`, tiles.w × half.h | `dofTileRows` | 6, 9 | `dof_.tileRows` |
| 4 | tile max | `dofTilePass_` | `dof_.tileMaxFb`, tiles | `dofTileMax` | 6, 10 | `dof_.tileMax` |
| 5 | gather | `dofMrtPass_` | `dof_.gatherFb`, half | `dofGather` | 6, 9, 11, 16 | `dof_.nearGather`, `dof_.farGather` |
| 6 | fill | `dofMrtPass_` | `dof_.fillFb`, half | `dofFill` | 6, 11, 12, 13, 16 | `dof_.nearLayer`, `dof_.farLayer` |
| 7 | tonemap + UI | `tonemapRenderPass_` | `tonemapFramebuffers_[i]`, full | `tonemapDofMs` / `tonemapDofSingle` | 0, 5, 6, 7 or 8, 11, 14, 15 | swapchain image |

No pass statically reads the image it renders into. That is an invariant, and it is the reason the gather and the fill write to different images.

**Images** (`DofTargets dof_`). All are `DEVICE_LOCAL`, one mip, one sample, and 2D views with COLOR aspect. As with `hdrResolve_`, there is a single copy shared by both frames in flight; the DoF passes' `dep0` orders frame N against frame N−1.

| Image | Extent | Format | Usage | Binding |
|---|---|---|---|---|
| `depthTarget_` (existing) | full, `msaaSamples_` | `depthFormat_` (D32_SFLOAT here) | DEPTH_STENCIL_ATTACHMENT, + SAMPLED when `dofAvailable_` | 7 (MSAA) or 8 |
| `prefilter` | half | `hdrFormat_` (RGBA16F) | COLOR_ATTACHMENT \| SAMPLED | 9 |
| `tileRows` | tiles.w × half.h | `dofTileFormat_` (R16F, else R32F) | COLOR_ATTACHMENT \| SAMPLED | 10 |
| `tileMax` | tiles | `dofTileFormat_` | COLOR_ATTACHMENT \| SAMPLED | 11 |
| `nearGather`, `farGather` | half | `hdrFormat_` | COLOR_ATTACHMENT \| SAMPLED | 12, 13 |
| `nearLayer`, `farLayer` | half | `hdrFormat_` | COLOR_ATTACHMENT \| SAMPLED | 14, 15 |

Five half-res RGBA16F images cost 39 MB at 2560×1600 (55 MB at 3200×1800), and the tile images under 0.1 MB. Alpha holds a CoC of at most ±24 half-res pixels, well inside half-float range.

**Creating the targets.** When `dofAvailable_`, `createDofTargets()` is called **inside** `createSwapchainDependents()`, and its position matters. It goes directly after the backdrop's transition block (`2028-2038`), before the framebuffers (`2040-2076`) and before the descriptor-write loop (`2090-2111`):
- That loop writes bindings 7–15 from `depthTarget_.view` and `dof_`'s views, so the views must exist when it runs. Otherwise the writes carry `VK_NULL_HANDLE`, which is invalid without the `nullDescriptor` feature (VUID-VkWriteDescriptorSet-descriptorType-02997), or a destroyed view after a resize.
- The loop does run on the first call. `createFrameResources()` (`245`) allocates the sets before `createSwapchainDependents()` (`246`) is first called. The loop's comment "first call: sets do not exist yet" (`2091`) is stale, and is corrected to say the guard is defensive in the same edit.

`destroyDofTargets()` is the first thing `destroySwapchainDependents()` does. `createDofTargets()` follows the backdrop's pattern: every image is transitioned `UNDEFINED → SHADER_READ_ONLY_OPTIMAL` once, so no descriptor ever points at an undefined layout, even for a binding the bound pipeline does not use.

```cpp
void Renderer::createDofTargets() {
    const VkExtent2D full = swapchain_.extent();
    dof_.half  = {(full.width + 1) / 2, (full.height + 1) / 2};
    dof_.tiles = {(dof_.half.width + kDofTileSize - 1) / kDofTileSize,
                  (dof_.half.height + kDofTileSize - 1) / kDofTileSize};
    const VkImageUsageFlags usage =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    auto make = [&](Image& image, VkExtent2D extent, VkFormat format) {
        image = device_.createImage(extent, format, VK_IMAGE_TILING_OPTIMAL, usage,
                                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        image.view = device_.createImageView(image.handle, format, VK_IMAGE_ASPECT_COLOR_BIT,
                                             VK_IMAGE_VIEW_TYPE_2D);
    };
    make(dof_.prefilter, dof_.half, hdrFormat_);
    make(dof_.tileRows, {dof_.tiles.width, dof_.half.height}, dofTileFormat_);
    make(dof_.tileMax, dof_.tiles, dofTileFormat_);
    for (Image* image : {&dof_.nearGather, &dof_.farGather, &dof_.nearLayer, &dof_.farLayer})
        make(*image, dof_.half, hdrFormat_);

    VkCommandBuffer setup = device_.beginOneTimeCommands();
    for (Image* image : dof_.all())  // the seven above
        transitionImageLayout(setup, image->handle, VK_IMAGE_LAYOUT_UNDEFINED,
                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0,
                              VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                              VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 1);
    device_.endOneTimeCommands(setup);

    auto framebuffer = [&](VkRenderPass pass, std::initializer_list<VkImageView> views,
                           VkExtent2D extent) {
        VkFramebufferCreateInfo info{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        info.renderPass      = pass;
        info.attachmentCount = static_cast<uint32_t>(views.size());
        info.pAttachments    = views.begin();
        info.width           = extent.width;
        info.height          = extent.height;
        info.layers          = 1;
        VkFramebuffer fb = VK_NULL_HANDLE;
        VK_CHECK(vkCreateFramebuffer(device_.handle(), &info, nullptr, &fb));
        return fb;
    };
    dof_.prefilterFb = framebuffer(dofColorPass_, {dof_.prefilter.view}, dof_.half);
    dof_.tileRowsFb  = framebuffer(dofTilePass_, {dof_.tileRows.view},
                                   {dof_.tiles.width, dof_.half.height});
    dof_.tileMaxFb   = framebuffer(dofTilePass_, {dof_.tileMax.view}, dof_.tiles);
    dof_.gatherFb    = framebuffer(dofMrtPass_, {dof_.nearGather.view, dof_.farGather.view},
                                   dof_.half);
    dof_.fillFb      = framebuffer(dofMrtPass_, {dof_.nearLayer.view, dof_.farLayer.view},
                                   dof_.half);
}
```

`transitionImageLayout` (`135-153`) is COLOR-aspect only, which is correct here. The depth target is never transitioned by hand.

**DoF render passes.** Three passes, built in `createRenderPasses()` by one lambda, only when `dofAvailable_`.
- Every attachment has `samples = 1`, `loadOp = DONT_CARE` (the triangle overwrites every texel), `storeOp = STORE`, `initialLayout = UNDEFINED`, `finalLayout = SHADER_READ_ONLY_OPTIMAL`, and reference layout `COLOR_ATTACHMENT_OPTIMAL`.
- MRT blend state is identical per attachment, so `independentBlend` is not required.

```cpp
auto buildDofPass = [&](std::initializer_list<VkFormat> formats) {
    std::vector<VkAttachmentDescription> attachments;
    std::vector<VkAttachmentReference>   refs;
    for (VkFormat format : formats) {
        VkAttachmentDescription a{};
        a.format         = format;
        a.samples        = VK_SAMPLE_COUNT_1_BIT;
        a.loadOp         = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        a.storeOp        = VK_ATTACHMENT_STORE_OP_STORE;
        a.stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        a.initialLayout  = VK_IMAGE_LAYOUT_UNDEFINED;
        a.finalLayout    = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        refs.push_back({static_cast<uint32_t>(attachments.size()),
                        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL});
        attachments.push_back(a);
    }
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint    = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = static_cast<uint32_t>(refs.size());
    subpass.pColorAttachments    = refs.data();

    std::array<VkSubpassDependency, 2> deps{};
    // Everything this pass reads was written earlier this frame by a colour
    // output (scene colour, earlier DoF targets) or by late depth tests (the
    // stored scene depth); its own attachment was last read by a fragment
    // shader in the previous frame. Access bits too, not just stages: these
    // images are shared by both frames in flight, exactly like hdrResolve_.
    deps[0].srcSubpass    = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass    = 0;
    deps[0].srcStageMask  = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                            VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    deps[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                            VK_ACCESS_SHADER_READ_BIT;
    deps[0].dstStageMask  = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    // ...and the next pass samples what this one wrote.
    deps[1].srcSubpass    = 0;
    deps[1].dstSubpass    = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask  = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].dstStageMask  = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    deps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

    VkRenderPassCreateInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    info.attachmentCount = static_cast<uint32_t>(attachments.size());
    info.pAttachments    = attachments.data();
    info.subpassCount    = 1;
    info.pSubpasses      = &subpass;
    info.dependencyCount = static_cast<uint32_t>(deps.size());
    info.pDependencies   = deps.data();
    VkRenderPass pass = VK_NULL_HANDLE;
    VK_CHECK(vkCreateRenderPass(device_.handle(), &info, nullptr, &pass));
    return pass;
};
if (dofAvailable_) {
    dofColorPass_ = buildDofPass({hdrFormat_});
    dofTilePass_  = buildDofPass({dofTileFormat_});
    dofMrtPass_   = buildDofPass({hdrFormat_, hdrFormat_});
}
// tonemap pass, dependencies[1] (renderer.cpp:727-732): the composite also reads
// the stored depth - only when it can.
if (dofAvailable_) {
    dependencies[1].srcStageMask  |= VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    dependencies[1].srcAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
}
```

**Set-0 bindings.** Bindings 0–5 are unchanged. Binding 2 belongs to the separate shadow set layout and is not reused.

| Binding | Slang declaration | Descriptor type (reflected) | Written | Statically used by |
|---|---|---|---|---|
| 6 | `ConstantBuffer<DofUniforms> dofUbo` (2704 B) | UNIFORM_BUFFER | `createFrameResources`, `frame.dofUniforms` | all DoF techniques |
| 7 | `Texture2DMS<float> sceneDepthMs` | SAMPLED_IMAGE | swapchain dependents, `depthTarget_.view`, `DEPTH_STENCIL_READ_ONLY_OPTIMAL` | `dofPrefilterMs`, `tonemapDofMs` |
| 8 | `Texture2D<float> sceneDepth` | SAMPLED_IMAGE | same, when `msaaSamples_ == 1` | `dofPrefilterSingle`, `tonemapDofSingle` |
| 9 | `Texture2D<float4> dofPrefilter` | SAMPLED_IMAGE | swapchain dependents, `SHADER_READ_ONLY` | `dofTileRows`, `dofGather` |
| 10 | `Texture2D<float> dofTileRows` | SAMPLED_IMAGE | same | `dofTileMax` |
| 11 | `Texture2D<float> dofTileMax` | SAMPLED_IMAGE | same | `dofGather`, `dofFill`, `tonemapDof*` (view 4) |
| 12, 13 | `Texture2D<float4> dofNearGather`, `dofFarGather` | SAMPLED_IMAGE | same | `dofFill` |
| 14, 15 | `Texture2D<float4> dofNearLayer`, `dofFarLayer` | SAMPLED_IMAGE | same | `tonemapDof*` |
| 16 | `SamplerState dofLinear` | SAMPLER | `createFrameResources`, `backdropSampler_` | `dofGather`, `dofFill` |

`backdropSampler_` (`867-876`) is LINEAR/LINEAR, mip LINEAR, CLAMP_TO_EDGE, `maxLod` NONE. The DoF images have one mip and are only read with `SampleLevel(…, 0)`, and CLAMP is exactly what edge taps need. The pool needs no code: sizes are reflected from the layout (`1044-1056`), so it gains `2 × (1 UBO + 8 SAMPLED_IMAGE + 1 SAMPLER)` by itself.

**Descriptor budget.** It is documented next to `sceneSetTechniques()` and checked by the gate. These are fragment-stage counts across the scene pipeline layout (both set layouts):

| Limit | Today | With DoF |
|---|---|---|
| Samplers | 9 combined (set 0: 1, 3, 4, 5; set 1: 1–5) | 10, against `maxPerStageDescriptorSamplers` = 16 on this device |
| Sampled images (combined samplers count here too) | 9 | 17, against `maxPerStageDescriptorSampledImages`, whose Vulkan minimum is 16. **That is why this is a gate, not an assumption.** |
| UBOs | 2 | 3 |
| Resources: every descriptor except SAMPLER, plus the fragment colour outputs | 11 + 1 output = 12 | 20 + 2 outputs (the MRT passes) = 22, against `maxPerStageResources`, whose Vulkan minimum is 128 |

The Resources row follows the spec's definition of `maxPerStageResources`. SAMPLER descriptors are excluded (VUID-VkPipelineLayoutCreateInfo-descriptorType-03022). For the fragment stage, the colour attachments a pipeline writes count as well.

`sceneSetTechniques()` becomes `static std::vector<std::string> sceneSetTechniques(bool withDof, bool multisampled)`:
- base list unchanged, in the same order;
- when `withDof`, append `dofPrefilter{Ms|Single}`, `dofTileRows`, `dofTileMax`, `dofGather`, `dofFill`, `tonemapDof{Ms|Single}`.

`createDescriptors()` (`1011`, `1015`) passes `(dofAvailable_, msaaSamples_ != 1)`. An unavailable run therefore reflects today's exact list and gets today's exact layout and pool.

**Availability gate.** The gate goes at the end of `pickFormats()`, after `msaaSamples_`, `hdrFormat_` and `depthFormat_` are settled and before any render pass or layout exists:

```cpp
dofAvailable_ = false;
const bool wanted = !config_.noDof &&
                    (config_.ui || config_.dof.enabled || config_.dofStandby);
const bool loud   = config_.dof.enabled || config_.dofStandby;  // asked for it by flag
auto refuse = [&](std::string why) {
    dofUnavailableReason_ = std::move(why);
    if (loud) std::cerr << "note: depth of field unavailable: " << dofUnavailableReason_ << "\n";
};
const bool msaa = msaaSamples_ != VK_SAMPLE_COUNT_1_BIT;
const VkPhysicalDeviceLimits& limits = device_.properties().limits;

auto techniquesPresent = [&] {
    const auto all = sceneSetTechniques(true, msaa);
    return std::all_of(all.begin(), all.end(), [&](const std::string& t) {
        return shaders_->hasTechnique(t, kGraphicsStages);
    });
};
auto depthSampleable = [&] {
    VkImageFormatProperties props{};
    const VkResult r = vkGetPhysicalDeviceImageFormatProperties(
        device_.physicalDevice(), depthFormat_, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 0, &props);
    return r == VK_SUCCESS && (props.sampleCounts & msaaSamples_) &&
           device_.formatSupports(depthFormat_, VK_IMAGE_TILING_OPTIMAL,
                                  VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) &&
           (!msaa || (limits.sampledImageDepthSampleCounts & msaaSamples_));
};
auto withinStageLimits = [&] {
    // maxPerStageResources also counts a fragment stage's colour outputs, which
    // reflection cannot see. The DoF MRT passes write two; every other pipeline
    // on this layout writes one.
    constexpr uint32_t kMaxColourOutputs = 2;
    const auto techniques = sceneSetTechniques(true, msaa);
    uint32_t samplers = 0, images = 0, ubos = 0, resources = 0;
    for (uint32_t set : {0u, 1u}) {
        for (const VkDescriptorSetLayoutBinding& b :
             shaders_->descriptorBindingsFor(techniques, set)) {
            if (!(b.stageFlags & VK_SHADER_STAGE_FRAGMENT_BIT)) continue;
            const uint32_t n = b.descriptorCount;
            switch (b.descriptorType) {
                case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER: samplers += n; images += n; break;
                case VK_DESCRIPTOR_TYPE_SAMPLER:                samplers += n; break;
                case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:          images += n;   break;
                case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:         ubos += n;     break;
                default: break;
            }
            // The spec's resource count excludes plain SAMPLER descriptors.
            if (b.descriptorType != VK_DESCRIPTOR_TYPE_SAMPLER) resources += n;
        }
    }
    return samplers <= limits.maxPerStageDescriptorSamplers &&
           images <= limits.maxPerStageDescriptorSampledImages &&
           ubos <= limits.maxPerStageDescriptorUniformBuffers &&
           resources + kMaxColourOutputs <= limits.maxPerStageResources;
};

if (!wanted) {
    dofUnavailableReason_ = config_.noDof ? "disabled by --no-dof" : "not requested";
} else if (!techniquesPresent()) {
    refuse("shader module has no depth-of-field techniques");
} else if (!device_.formatSupports(hdrFormat_, VK_IMAGE_TILING_OPTIMAL,
                                   VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) {
    refuse("HDR format cannot be filtered linearly");
} else if (!pickDofTileFormat()) {  // R16_SFLOAT, else R32_SFLOAT: COLOR_ATTACHMENT | SAMPLED_IMAGE
    refuse("no single-channel float render target");
} else if (!depthSampleable()) {
    refuse("depth buffer cannot be sampled at " + std::to_string(msaaSamples_) + "x MSAA");
} else if (!withinStageLimits()) {
    refuse("per-stage descriptor limits too low");
} else {
    dofAvailable_ = true;
}
```

The `wanted` clause is what keeps a `--screenshot` run on today's objects: `App` forces `config_.ui = false` there (`app.cpp:70`), so unless `--dof` or `--dof-standby` is given, DoF is not built at all.

**Pipelines.** The tonemap block (`1666-1729`) becomes a **lambda inside `createPipelines()`**, not a member function:

```cpp
auto makeFullscreenPipeline = [&](const char* technique, VkRenderPass pass,
                                  uint32_t attachmentCount, VkPipeline& out) -> VkResult;
```

The block reads four locals of `createPipelines()`:
- `declaredAttributes` (`1313`);
- `inputAssembly` (`1319`);
- `viewportState` (`1323`);
- `dynamicStates` / `dynamicState` (`1328-1333`).

A lambda captures them by reference. A member function with this signature could not see them, and rebuilding them inside the helper would create a second copy of shared state that could drift.

The lambda must reproduce the block's state field for field:
- `vertexAttributesFor(technique, declaredAttributes)`, with `vertexBindingsFor` over the result;
- `stagesFor(technique, kGraphicsStages)`;
- FILL, cull NONE, CCW, line width 1;
- `rasterizationSamples = 1`;
- a zeroed depth state with `maxDepthBounds = 1`;
- `attachmentCount` copies of the RGBA-write, no-blend attachment;
- the captured `inputAssembly`, `viewportState` and `dynamicState`;
- `layout = scenePipelineLayout_`, subpass 0.

It returns the `vkCreateGraphicsPipelines` result, and the caller decides what a failure means. `tonemapPipeline_` becomes `VK_CHECK(makeFullscreenPipeline(kTonemapTechnique, tonemapRenderPass_, 1, tonemapPipeline_))`, and step 3 proves the refactor byte-identical. The DoF pipelines are:
- `dofPrefilterPipeline_` (Ms or Single technique, `dofColorPass_`, 1)
- `dofTileRowsPipeline_`, `dofTileMaxPipeline_` (`dofTilePass_`, 1)
- `dofGatherPipeline_`, `dofFillPipeline_` (`dofMrtPass_`, 2)
- `tonemapDofPipeline_` (Ms or Single, `tonemapRenderPass_`, 1)

For DoF pipelines the caller checks the returned `VkResult` instead of using `VK_CHECK`. On failure it prints `note: depth of field unavailable: pipeline <technique> failed (<result>)`, destroys what it built and clears `dofAvailable_`. The layout keeps its DoF bindings, which is harmless and documented. New technique constants join `renderer.cpp:39-49`. `tonemapVertexMain`'s annotation grows to list every new technique, on one line.

**Recording.**

```cpp
void Renderer::recordFullscreen(VkCommandBuffer cmd, FrameResources& frame, VkRenderPass pass,
                                VkFramebuffer framebuffer, VkExtent2D extent,
                                VkPipeline pipeline) {
    VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    begin.renderPass  = pass;
    begin.framebuffer = framebuffer;
    begin.renderArea  = {{0, 0}, extent};
    vkCmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport viewport{0.0f, 0.0f, float(extent.width), float(extent.height), 0.0f, 1.0f};
    VkRect2D   scissor{{0, 0}, extent};
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    vkCmdSetScissor(cmd, 0, 1, &scissor);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, scenePipelineLayout_, 0, 1,
                            &frame.descriptorSet, 0, nullptr);
    const VkBuffer     buffers[] = {vertexBuffer_.handle};
    const VkDeviceSize offsets[] = {0};
    vkCmdBindVertexBuffers(cmd, 0, 1, buffers, offsets);
    vkCmdDraw(cmd, 3, 1, scene_.fullscreenFirstVertex, 0);
    vkCmdEndRenderPass(cmd);
}

void Renderer::recordDof(VkCommandBuffer cmd, FrameResources& frame) {
    const VkExtent2D rows{dof_.tiles.width, dof_.half.height};
    recordFullscreen(cmd, frame, dofColorPass_, dof_.prefilterFb, dof_.half, dofPrefilterPipeline_);
    recordFullscreen(cmd, frame, dofTilePass_,  dof_.tileRowsFb,  rows,      dofTileRowsPipeline_);
    recordFullscreen(cmd, frame, dofTilePass_,  dof_.tileMaxFb,   dof_.tiles, dofTileMaxPipeline_);
    recordFullscreen(cmd, frame, dofMrtPass_,   dof_.gatherFb,    dof_.half, dofGatherPipeline_);
    recordFullscreen(cmd, frame, dofMrtPass_,   dof_.fillFb,      dof_.half, dofFillPipeline_);
}

// drawFrame(), replacing renderer.cpp:2998-3004
recordScenePass(cmd, frame, imageIndex, frameContext, frameDofActive_);  // tonemap no longer inside
if (!dofAvailable_) {
    // Today's order exactly: scene, tonemap, then the stamp that closes both.
    recordTonemap(cmd, frame, imageIndex, tonemapPipeline_);
    stamp(2);
} else {
    stamp(2);
    if (frameDofActive_) recordDof(cmd, frame);
    stamp(3);
    recordTonemap(cmd, frame, imageIndex,
                  frameDofActive_ ? tonemapDofPipeline_ : tonemapPipeline_);
    stamp(4);
}
frame.timestampsQueued = timestampsEnabled_;
frame.timestampsDof    = frameDofActive_;
```

Stamps 3 and 4 exist only when DoF was built, so a run without DoF records the same commands in the same order as today.

In `recordScenePass`:
- The first `begin.renderPass` is `frameDofActive_ && !useRefraction_ ? sceneDofRenderPass_ : sceneRenderPass_`.
- The second half uses `frameDofActive_ ? refractDofRenderPass_ : refractRenderPass_`.
- The two `recordTonemap` calls (`2643`, `2667`) are deleted.
- `recordTonemap` takes the pipeline to bind instead of hard-coding `tonemapPipeline_` at `2715`.

**Timestamps.**
- **The pool size depends on whether DoF was built.** `kTimestampCount` stays 3 (`renderer.hpp:424`), and `kDofTimestampCount = 5` is added next to it. A private `uint32_t timestampCount() const { return dofAvailable_ ? kDofTimestampCount : kTimestampCount; }` replaces the constant at its three uses:
  - `poolCreate.queryCount` (`renderer.cpp:1877`);
  - `vkCmdResetQueryPool` (`2986`);
  - `vkGetQueryPoolResults` in `collectTimestamps` (`2916-2919`), whose `ticks` array is sized `kDofTimestampCount` and whose `dataSize` is `timestampCount() * sizeof(uint64_t)`.
- Without this, an unconditional 5 would give a `--no-dof` or refused run a different query pool and reset call from today's. `dofAvailable_` is final before `createFrameResources()` creates the pools: a DoF pipeline failure clears it in `createPipelines()`, which runs earlier.
- `stamp(i)` is the existing `BOTTOM_OF_PIPE` write, guarded by `timestampsEnabled_`.
- **What `collectTimestamps` computes.**
  - `shadow = t1 - t0`, as today.
  - `scene = t2 - t1` when DoF was not built, as today. Otherwise `scene = (t2 - t1) + (t4 - t3)`, so "scene pass" still includes the tonemap, as it always has.
  - `dof = t3 - t2`, only for frames with `timestampsDof`. That term goes into `accumulatedDofNs_`, and `dofSamples_` counts those frames.
- `GpuTimings` gains `double dofMs` (averaged over all samples, so `total` stays a mean frame) and `uint64_t dofSamples`. The latter is `uint64_t`, like the existing `samples` and `timestampSamples_`.

## Shader code

All of this goes into `shaders/demo.slang`:
- the resource block under the existing bindings (`78-94`);
- everything else after `tonemapFragmentMain`.

`half` and `near`/`far` are reserved words in HLSL-family syntax, hence `halfRes`, `nearField` and `farField`.

```slang
// ------------------------------------------------------- depth of field resources

// Must match DofUniforms in src/renderer.hpp (std140, 2704 bytes) and the
// constants in src/dof_lens.hpp.
struct DofUniforms
{
    float4 lens;       // x = K (px), y = focus distance (m), z = radius cap (full px), w = debug view
    float4 depth;      // x = proj[3][2], y = proj[2][2], z = MSAA sample count, w = tile size (half px)
    float4 halfRes;    // xy = half extent, zw = 1 / half extent
    float4 fullRes;    // xy = full extent, zw = 1 / full extent
    float4 tiles;      // xy = tile extent
    float4 taps[164];  // xy = offset in radii (pre-reflected), z = ring radius, w = area weight
};

[[vk::binding(6, 0)]]  ConstantBuffer<DofUniforms> dofUbo;        // dof*, tonemapDof*
// Scene depth after the twin scene pass, in DEPTH_STENCIL_READ_ONLY_OPTIMAL. Only
// the variant matching the MSAA mode is in the layout. Metal fallback: the
// shadow-flagged texture types, so SPIRV-Cross emits depth2d_ms / depth2d.
[[vk::binding(7, 0)]]  Texture2DMS<float>          sceneDepthMs;  // dofPrefilterMs, tonemapDofMs
[[vk::binding(8, 0)]]  Texture2D<float>            sceneDepth;    // dofPrefilterSingle, tonemapDofSingle
[[vk::binding(9, 0)]]  Texture2D<float4>           dofPrefilter;  // rgb, a = front CoC (half px)
[[vk::binding(10, 0)]] Texture2D<float>            dofTileRows;   // horizontal max of near radius
[[vk::binding(11, 0)]] Texture2D<float>            dofTileMax;    // dilated near radius per tile
[[vk::binding(12, 0)]] Texture2D<float4>           dofNearGather; // premultiplied
[[vk::binding(13, 0)]] Texture2D<float4>           dofFarGather;  // a = signed CoC (half px)
[[vk::binding(14, 0)]] Texture2D<float4>           dofNearLayer;
[[vk::binding(15, 0)]] Texture2D<float4>           dofFarLayer;
// The only new sampler: LINEAR, CLAMP (backdropSampler_). Point reads use Load.
[[vk::binding(16, 0)]] SamplerState                dofLinear;

// ------------------------------------------------------- depth of field

static const int   kDofTileSize      = 24;     // >= radius cap / 2, see dof_lens.hpp
static const float kDofRingSpacing   = 6.0;    // half px between rings
static const int   kDofTableStart[5] = { 0, 0, 9, 34, 83 };
static const float kDofColourClamp   = 64.0;
static const float kDofSparkleKnee   = 16.0;

float dofViewDepth(float d)   { return dofUbo.depth.x / (d + dofUbo.depth.y); }

// Signed radius in FULL-res pixels; negative in front of the focus plane.
float dofSignedCoc(float d)
{
    float z = dofViewDepth(d);
    return clamp(dofUbo.lens.x * (z - dofUbo.lens.y) / z, -dofUbo.lens.z, dofUbo.lens.z);
}

float dofSpread(float dist, float reach) { return saturate(reach - dist + 1.0); }
int   dofRingCount(float radius) { return clamp(int(ceil(radius / kDofRingSpacing)), 1, 4); }
int   dofTapCount(int rings)     { return 1 + 4 * rings * (rings + 1); }
float dofLuma(float3 c)          { return dot(c, float3(0.2126, 0.7152, 0.0722)); }

// How many taps of an n-ring table a sample's disc of radius `coc` covers, with
// spread's soft edge. Ring k sits at k*R/(n+0.5) and its weights sum to 8k
// (buildBokehTaps normalises per ring), so this is exact for any blade count.
// Dividing by it, not by the continuous R^2/cs^2, is what makes a uniform near
// region sum to 1 when its CoC is smaller than the tile's R. Mirrors
// tapsWithin() in dof_lens.hpp.
float dofTapsWithin(float R, int rings, float coc)
{
    float n = 1.0;  // the centre tap: spread(0, coc) = 1 for coc >= 0
    for (int k = 1; k <= rings; ++k)
        n += float(8 * k) * dofSpread(float(k) * R / (float(rings) + 0.5), coc);
    return n;
}

// Exponent bits all ones = Inf or NaN. Integer arithmetic on purpose: MoltenVK
// compiles this module with Metal fast math (no float-controls modes are
// declared), which may fold isnan/isinf to false; it cannot fold a bit test.
bool dofFinite(float x) { return (bit_cast<uint>(x) & 0x7F800000u) != 0x7F800000u; }

// NEAREST through the existing combined sampler, at an exact texel centre.
float3 dofSharpTexel(int2 p)
{
    return hdrScene.SampleLevel((float2(p) + 0.5) * dofUbo.fullRes.zw, 0.0).rgb;
}

interface IDofDepth
{
    static float nearestDepth(int2 pixel);  // min over samples
    // x = mean signed CoC over samples, full px; y = mean |CoC| (see "As built")
    static float2 cocStats(int2 pixel);
}

struct DofDepthMs : IDofDepth
{
    static float nearestDepth(int2 pixel)
    {
        int   n = int(dofUbo.depth.z);
        float d = 1.0;
        for (int i = 0; i < n; ++i) d = min(d, sceneDepthMs.Load(pixel, i));
        return d;
    }
    static float2 cocStats(int2 pixel)
    {
        int    n   = int(dofUbo.depth.z);
        float2 sum = float2(0.0);
        for (int i = 0; i < n; ++i)
        {
            float c = dofSignedCoc(sceneDepthMs.Load(pixel, i));
            sum += float2(c, abs(c));
        }
        return sum / float(n);
    }
}

struct DofDepthSingle : IDofDepth
{
    static float nearestDepth(int2 pixel) { return sceneDepth.Load(int3(pixel, 0)); }
    static float2 cocStats(int2 pixel)
    {
        float c = dofSignedCoc(sceneDepth.Load(int3(pixel, 0)));
        return float2(c, abs(c));
    }
}

// ---- prefilter: full -> half, a = front-most CoC in HALF px
float4 dofPrefilterBody<D : IDofDepth>(float2 fragCoord)
{
    int2   h        = int2(fragCoord);
    int2   lastFull = int2(dofUbo.fullRes.xy) - 1;
    float3 colour[4];
    float  coc[4];
    float  front = dofUbo.lens.z;
    for (int i = 0; i < 4; ++i)
    {
        int2   q = min(h * 2 + int2(i & 1, i >> 1), lastFull);
        float3 c = dofSharpTexel(q);
        if (!(dofFinite(c.r) && dofFinite(c.g) && dofFinite(c.b))) c = float3(0.0);
        c = max(c, float3(0.0));
        float l = dofLuma(c);
        if (l > kDofColourClamp) c *= kDofColourClamp / l;
        colour[i] = c;
        coc[i]    = dofSignedCoc(D.nearestDepth(q));
        front     = min(front, coc[i]);
    }
    float3 sum  = float3(0.0);
    float  wsum = 0.0;
    for (int i = 0; i < 4; ++i)
    {
        float karis   = 1.0 / (1.0 + dofLuma(colour[i]) / kDofSparkleKnee);
        float similar = saturate(1.0 - abs(coc[i] - front) / max(1.0, 0.5 * abs(front)));
        sum  += colour[i] * (karis * similar);
        wsum += karis * similar;
    }
    return float4(sum / max(wsum, 1e-6), front * 0.5);  // the single full -> half conversion
}

[shader("fragment")]
[[technique("dofPrefilterMs")]]
float4 dofPrefilterMsMain(TonemapVaryings input) : SV_Target
{
    return dofPrefilterBody<DofDepthMs>(input.clipPosition.xy);
}

[shader("fragment")]
[[technique("dofPrefilterSingle")]]
float4 dofPrefilterSingleMain(TonemapVaryings input) : SV_Target
{
    return dofPrefilterBody<DofDepthSingle>(input.clipPosition.xy);
}

// ---- tiles: x = tile column, y = half-res row, then x = tile column, y = tile row
[shader("fragment")]
[[technique("dofTileRows")]]
float dofTileRowsMain(TonemapVaryings input) : SV_Target
{
    int2  t  = int2(input.clipPosition.xy);
    int   x0 = max((t.x - 1) * kDofTileSize, 0);
    int   x1 = min((t.x + 2) * kDofTileSize, int(dofUbo.halfRes.x)) - 1;
    float r  = 0.0;
    for (int x = x0; x <= x1; ++x) r = max(r, -dofPrefilter.Load(int3(x, t.y, 0)).a);
    return r;
}

[shader("fragment")]
[[technique("dofTileMax")]]
float dofTileMaxMain(TonemapVaryings input) : SV_Target
{
    int2  t  = int2(input.clipPosition.xy);
    int   y0 = max((t.y - 1) * kDofTileSize, 0);
    int   y1 = min((t.y + 2) * kDofTileSize, int(dofUbo.halfRes.y)) - 1;
    float r  = 0.0;
    for (int y = y0; y <= y1; ++y) r = max(r, dofTileRows.Load(int3(t.x, y, 0)));
    return r;
}

// ---- gather: half -> near (premultiplied) + far (a = centre CoC)
struct DofLayers
{
    float4 nearField : SV_Target0;
    float4 farField  : SV_Target1;
};

// [require] silences slangc 2026.17's warning E41012, which assumes any Gather
// might need ImageGatherExtended. The emitted module still declares only
// Capability Shader: OpImageGather with a constant component and no offset is
// core. The attribute sits BEFORE [[technique]] because ExtractTechniques takes
// the first call-shaped token after the annotation as the entry name.
[shader("fragment")]
[require(spvImageGatherExtended)]
[[technique("dofGather")]]
DofLayers dofGatherMain(TonemapVaryings input)
{
    int2   p    = int2(input.clipPosition.xy);
    float2 uv   = input.clipPosition.xy * dofUbo.halfRes.zw;
    float  tile = dofTileMax.Load(int3(p / kDofTileSize, 0));
    float4 c0   = dofPrefilter.Load(int3(p, 0));

    DofLayers o;
    o.nearField = float4(0.0);  // literal zero: the composite's in-focus test relies on it
    o.farField  = c0;
    bool doNear = tile >= 0.25;
    bool doFar  = abs(c0.a) >= 0.5;
    if (!doNear && !doFar) return o;  // two fetches

    if (doNear)
    {
        float  R     = tile;
        int    rings = dofRingCount(R);
        int    first = kDofTableStart[rings];
        int    count = dofTapCount(rings);
        float3 sum   = float3(0.0);
        float  wsum  = 0.0;
        for (int i = 0; i < count; ++i)
        {
            float4 t  = dofUbo.taps[first + i];
            float4 s  = dofPrefilter.SampleLevel(dofLinear, uv + t.xy * R * dofUbo.halfRes.zw, 0.0);
            float  cs = -s.a;
            // Share the sample's energy among the taps its disc actually covers.
            // tapsWithin >= 1 whenever the in-focus factor is non-zero.
            float  w  = dofSpread(t.z * R, cs) * saturate((cs - 0.25) * 2.0) * t.w
                      / dofTapsWithin(R, rings, max(cs, 0.0));
            sum  += s.rgb * w;
            wsum += w;
        }
        float a = saturate(wsum);
        o.nearField = wsum > 0.0 ? float4(sum / wsum * a, a) : float4(0.0);
    }

    if (doFar)
    {
        float  R       = min(abs(c0.a), 0.5 * dofUbo.lens.z);
        bool   inpaint = c0.a < 0.0;
        int    rings   = dofRingCount(R);
        int    first   = kDofTableStart[rings];
        int    count   = dofTapCount(rings);
        float3 sum     = float3(0.0);
        float  wsum    = 0.0;
        for (int i = 0; i < count; ++i)
        {
            float4 t   = dofUbo.taps[first + i];
            float2 tuv = uv + t.xy * R * dofUbo.halfRes.zw;
            float3 rgb = c0.rgb;
            float  cmin = c0.a;  // the centre tap is an exact texel: nothing blended
            if (i > 0)
            {
                rgb = dofPrefilter.SampleLevel(dofLinear, tuv, 0.0).rgb;
                // The four texels that colour came from, unblended. A blended CoC
                // lies at a silhouette: 40% foreground at -3.3 over sky at +2.4
                // reads +0.1, passes a sign test and takes the largest weight.
                float4 texels = dofPrefilter.GatherAlpha(dofLinear, tuv);
                cmin = min(min(texels.x, texels.y), min(texels.z, texels.w));
            }
            if (cmin < 0.0) continue;  // any foreground in it: the near layer's job
            // Inpainting averages the background plainly. Otherwise the tap's
            // least-blurred texel decides both how far it reaches and its weight,
            // so a sharp texel spreads no further than spread's soft edge.
            float w = inpaint ? t.w
                              : dofSpread(t.z * R, min(cmin, R)) * t.w / max(cmin * cmin, 0.25);
            sum  += rgb * w;
            wsum += w;
        }
        o.farField = wsum > 1e-6 ? float4(sum / wsum, c0.a) : c0;
    }
    return o;
}

// ---- fill: 3x3 tent at half the ring pitch; near plain, far bilateral
[shader("fragment")]
[[technique("dofFill")]]
DofLayers dofFillMain(TonemapVaryings input)
{
    int2   p    = int2(input.clipPosition.xy);
    float2 uv   = input.clipPosition.xy * dofUbo.halfRes.zw;
    float  tile = dofTileMax.Load(int3(p / kDofTileSize, 0));

    DofLayers o;
    o.nearField = dofNearGather.Load(int3(p, 0));
    o.farField  = dofFarGather.Load(int3(p, 0));

    if (tile >= 0.25)
    {
        float  step = 0.5 * tile / float(dofRingCount(tile));
        float4 sum  = float4(0.0);
        for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x)
        {
            float tent = float((2 - abs(x)) * (2 - abs(y))) / 16.0;
            sum += tent * dofNearGather.SampleLevel(
                              dofLinear, uv + float2(x, y) * step * dofUbo.halfRes.zw, 0.0);
        }
        o.nearField = sum;
    }

    float c = o.farField.a;
    float R = abs(c);
    if (R >= 0.5)
    {
        float  step = 0.5 * R / float(dofRingCount(R));
        float3 sum  = float3(0.0);
        float  wsum = 0.0;
        for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x)
        {
            float4 s = dofFarGather.SampleLevel(
                           dofLinear, uv + float2(x, y) * step * dofUbo.halfRes.zw, 0.0);
            float w = float((2 - abs(x)) * (2 - abs(y))) / 16.0
                    * saturate(1.0 - abs(s.a - c) / max(1.0, 0.5 * R));
            sum  += s.rgb * w;
            wsum += w;
        }
        o.farField = float4(sum / max(wsum, 1e-6), c);
    }
    return o;
}

// ---- composite: full res, inside the tonemap pass

// A COPY of tonemapFragmentMain's tail, kept in step by hand. tonemapFragmentMain
// itself is not refactored to call this: that would change the SPIR-V of the one
// entry point every DoF-off screenshot goes through.
float4 encodeForDisplay(float3 hdr)
{
    uint mode = (uint)(ubo.tonemap.y + 0.5);
    if (mode == 0) return float4(hdr / (hdr + float3(1.0)), 1.0);
    float3 open = min(hdr, float3(kHdrPeak));
    if (mode == 1) return float4(open, 1.0);
    float3 rec2020 = mul(kRec709ToRec2020, open);
    return float4(encodePq(rec2020 * (kReferenceWhiteNits / 10000.0)), 1.0);
}

float4 dofDebugColour(float3 v)
{
    v = saturate(v);
    return encodeForDisplay(v / max(float3(1.0) - v, float3(0.05)));
}

float4 tonemapDofBody<D : IDofDepth>(TonemapVaryings input)
{
    // Exactly tonemapFragmentMain's fetch: same varyings, same sampler, same LOD.
    float3 sharp = hdrScene.SampleLevel(input.uv, 0.0).rgb;
    int2   p     = int2(input.clipPosition.xy);
    float2 stats = D.cocStats(p);
    float  c     = stats.x;
    int    view  = int(dofUbo.lens.w + 0.5);
    // Samples on both sides of focus: take the background unrejected.
    bool   straddle = stats.y - abs(c) >= 1.0;

    if (view == 1)
        return dofDebugColour(float3(-c / 48.0, abs(c) < 0.5 ? 1.0 : 0.0, c / 48.0));
    if (view == 5)
    {
        float3 tint = abs(c) < 0.5 ? float3(0.5, 1.0, 0.5)
                    : (c < 0.0 ? float3(1.0, 0.5, 0.5) : float3(0.5, 0.5, 1.0));
        return encodeForDisplay(sharp * ubo.tonemap.x * tint);
    }

    // Manual bilinear over the half-res layers.
    float2 hp   = input.clipPosition.xy * 0.5 - 0.5;  // (p + 0.5) * 0.5 - 0.5
    int2   base = int2(floor(hp));
    float2 fr   = hp - float2(base);
    int2   last = int2(dofUbo.halfRes.xy) - 1;
    float4 nearSum = float4(0.0);
    float3 farSum  = float3(0.0);
    float  farW    = 0.0;
    for (int i = 0; i < 4; ++i)
    {
        int2  o  = int2(i & 1, i >> 1);
        int2  q  = clamp(base + o, int2(0), last);
        float bw = (o.x == 1 ? fr.x : 1.0 - fr.x) * (o.y == 1 ? fr.y : 1.0 - fr.y);
        nearSum += bw * dofNearLayer.Load(int3(q, 0));
        float4 s = dofFarLayer.Load(int3(q, 0));
        float  w = straddle ? bw
                            : bw * saturate(1.0 - abs(2.0 * s.a - c) / max(2.0, 0.5 * abs(c)));  // the one x2
        farSum += w * s.rgb;
        farW   += w;
    }
    float  nearA = nearSum.a;
    float3 far   = farW > 1e-4 ? farSum / farW : sharp;

    // Magenta shows through wherever coverage is short of 1: a see-through
    // foreground or a tile seam is visible at a glance.
    if (view == 2)
        return encodeForDisplay(nearSum.rgb * ubo.tonemap.x + (1.0 - nearA) * float3(1.0, 0.0, 1.0));
    if (view == 3) return encodeForDisplay(far * ubo.tonemap.x);
    if (view == 4)
    {
        int2  hpix = p / 2;
        float r    = dofTileMax.Load(int3(hpix / kDofTileSize, 0)) / 24.0;
        float grid = any((hpix % kDofTileSize) == int2(0)) ? 0.25 : 0.0;
        return dofDebugColour(float3(r, grid, grid));
    }

    // In focus and uncovered: the plain tonemap's arithmetic, bit for bit.
    if (abs(c) < 0.5 && nearA <= 0.0)
        return encodeForDisplay(sharp * ubo.tonemap.x);

    float  tBlur  = smoothstep(0.5, 1.5, stats.y);
    float3 behind = lerp(sharp, far, tBlur);
    float3 hdr    = (behind * (1.0 - nearA) + nearSum.rgb) * ubo.tonemap.x;
    return encodeForDisplay(hdr);
}

[shader("fragment")]
[[technique("tonemapDofMs")]]
float4 tonemapDofMsMain(TonemapVaryings input) : SV_Target
{
    return tonemapDofBody<DofDepthMs>(input);
}

[shader("fragment")]
[[technique("tonemapDofSingle")]]
float4 tonemapDofSingleMain(TonemapVaryings input) : SV_Target
{
    return tonemapDofBody<DofDepthSingle>(input);
}
```

`tonemapVertexMain`'s annotation (`demo.slang:941`) becomes a single line:

```slang
[[technique("tonemap", "dofPrefilterMs", "dofPrefilterSingle", "dofTileRows", "dofTileMax", "dofGather", "dofFill", "tonemapDofMs", "tonemapDofSingle")]]
```

**Why this fits the build tooling.**
- `cmake/ExtractTechniques.cmake` needs no change. Every entry point is concrete, and the first call-shaped token after each annotation is the entry name.
- The generic bodies are not annotated.
- No new `[[...]]` attribute is introduced. The one new single-bracket attribute, `[require(spvImageGatherExtended)]` on `dofGatherMain`, is placed between `[shader(...)]` and `[[technique(...)]]`. Placed after the annotation, `require(` would be taken as the entry name.
  - A scratch module laid out this way compiled with the project's `SLANGC_FLAGS` with no warning, and still declared only `OpCapability Shader`.
  - The script extracted the right entry names from it.
  - Fallback, if Metal or SPIRV-Cross rejects the gather: four `Load`s of the bilinear footprint, as in the composite.
- The catalog's call-graph walk attributes each binding to the entry points that actually reach it.
- Both depth bindings reflect as `SAMPLED_IMAGE`, and no binding number carries two types across the techniques.

## Runtime toggling and parameter flow

Settings live in `App` (`DofSettings dof_`) and survive scene reloads, which recreate the renderer. The renderer holds no DoF settings, only the per-frame decision.

**Each frame.**
1. `App::run()` services the panel and focus clicks inside the ImGui block.
2. `updateFocus()` runs autofocus outside that block, so `--screenshot --dof` runs get it too.
3. `frameContext.dof = dof_` is copied next to `exposure` (`app.cpp:619`).
4. `Renderer::updateUniforms()` finishes with `updateDofUniforms(frame, ctx)`. `SceneUniforms` is not touched.

```cpp
void Renderer::updateDofUniforms(FrameResources& frame, const FrameContext& ctx) {
    frameDofActive_ = false;
    if (!dofAvailable_ || !ctx.dof.enabled) return;

    const VkExtent2D extent = swapchain_.extent();
    const LensModel  lens   = evaluateLens(ctx.dof, ctx.proj, float(extent.height),
                                           swapchain_.aspectRatio());
    // Skip rule: if no depth in [zNear, zFar] could produce half a pixel of blur,
    // the frame is recorded exactly as with DoF off. r(z) is monotonic, so the
    // bound is min(cap, max(|r(zNear)|, |r(zFar)|)). It drops below 0.5 either
    // with --max-blur 0 or with a lens that is sharp everywhere (a 1 mm sensor
    // at f/22 peaks at 0.33 px); the cap alone does not decide it.
    frameDofActive_ = config_.dofForcePasses || maxPossibleCocPx(lens) >= 0.5f;
    if (!frameDofActive_) return;

    if (tapKey_ != TapKey::from(ctx.dof)) {
        tapKey_ = TapKey::from(ctx.dof);
        const auto taps = buildBokehTaps(ctx.dof.blades, glm::radians(ctx.dof.bladeRotationDeg),
                                         ctx.dof.roundness);
        std::copy(taps.begin(), taps.end(), dofUniforms_.taps);
    }
    DofUniforms& u = dofUniforms_;
    u.lens    = {lens.cocScalePx, lens.focusM, lens.maxRadiusPx, float(ctx.dof.debugView)};
    u.depth   = {ctx.proj[3][2], ctx.proj[2][2], float(msaaSamples_), float(kDofTileSize)};
    u.halfRes = {float(dof_.half.width), float(dof_.half.height),
                 1.0f / float(dof_.half.width), 1.0f / float(dof_.half.height)};
    u.fullRes = {float(extent.width), float(extent.height),
                 1.0f / float(extent.width), 1.0f / float(extent.height)};
    u.tiles   = {float(dof_.tiles.width), float(dof_.tiles.height), 0.0f, 0.0f};
    std::memcpy(frame.dofUniforms.mapped, &u, sizeof(u));
}
```

`frame.dofUniforms` is allocated for both frames in flight in `createFrameResources()` whenever `dofAvailable_`. It is `sizeof(DofUniforms)`, `UNIFORM_BUFFER`, `HOST_VISIBLE | HOST_COHERENT`, and mapped. Bindings 6 and 16 are written there too, because neither depends on the swapchain. The buffer is written only on active frames, and nothing reads binding 6 on any other frame. The decision is made after the acquire's `OUT_OF_DATE` early return (`2949-2952`) and read by `drawFrame` in the same call, so it can never be stale.

**Toggling.** Toggling costs nothing: everything was built at startup, and the next frame simply picks the twin pass, `recordDof` and `tonemapDofPipeline_`. There is no lazy mid-run rebuild.

**Descriptor writes, first call and resize alike.** `recreateSwapchain()` (`2144-2153`) waits for idle and then runs the swapchain dependents again:
1. `destroySwapchainDependents()` starts with `destroyDofTargets()`.
2. `createSwapchainDependents()` recreates `depthTarget_`.
3. It calls `createDofTargets()` after the backdrop block ("Creating the targets").
4. It then writes bindings 7–15 in the existing loop (`2090-2111`).

That same order serves the very first call, because the sets already exist then. The loop therefore never sees a null or destroyed view. The additions sit next to `backdropInfo` / `hdrInfo` and inside the loop:

```cpp
// Before the frame loop, next to backdropInfo / hdrInfo: the infos must outlive
// vkUpdateDescriptorSets (2108-2111). The views were created a few lines up by
// createDofTargets(), so none of them is VK_NULL_HANDLE here.
const VkDescriptorImageInfo depthInfo{VK_NULL_HANDLE, depthTarget_.view,
                                      VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
std::array<VkDescriptorImageInfo, 7> dofInfos{};
if (dofAvailable_) {
    const std::array<const Image*, 7> dofImages{&dof_.prefilter, &dof_.tileRows, &dof_.tileMax,
                                                &dof_.nearGather, &dof_.farGather,
                                                &dof_.nearLayer, &dof_.farLayer};
    for (size_t i = 0; i < dofImages.size(); ++i)
        dofInfos[i] = {VK_NULL_HANDLE, dofImages[i]->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
}

// Inside the loop, after the binding 3 / 5 writes:
if (dofAvailable_) {
    VkWriteDescriptorSet image{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    image.dstSet          = frame.descriptorSet;
    image.descriptorCount = 1;
    image.descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    image.dstBinding      = msaaSamples_ != VK_SAMPLE_COUNT_1_BIT ? 7 : 8;
    image.pImageInfo      = &depthInfo;
    writes.push_back(image);
    for (uint32_t i = 0; i < dofInfos.size(); ++i) {
        image.dstBinding = 9 + i;
        image.pImageInfo = &dofInfos[i];
        writes.push_back(image);
    }
}
// createFrameResources(), per frame:
//   binding 6:  {frame.dofUniforms.handle, 0, sizeof(DofUniforms)}, UNIFORM_BUFFER
//   binding 16: {backdropSampler_, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED}, SAMPLER
```

The loop's `if (!frame.descriptorSet) continue;` stays as a guard. Its comment is corrected, because `createFrameResources()` always runs first.

**Validation cycling.** `--dof-cycle N` flips `dof_.enabled` in `App::run()` every N frames. With `--frames` and `--validation`, one run then crosses on→off→on boundaries: twin to normal pass, DoF pipelines bound and unbound, depth ending the frame in `READ_ONLY` and then being cleared from `UNDEFINED`.

## Controls

**Panel.** `drawDofUi()` adds a "Depth of field" section to the existing "Scene controls" window, directly after Exposure (`app.cpp:293-299`), since both are camera controls.

If `!renderer_->usesDof()`, the section shows only a disabled "Enabled" checkbox, with a tooltip naming `dofUnavailableReason()`. It uses the `BeginDisabled` + `IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)` + `SetTooltip` pattern `drawMaterialControls` already uses. Otherwise, in order:

1. **Enabled.**
2. **Autofocus / Manual** radio buttons.
3. **Focus.** Logarithmic slider, 0.1–800 m, `"%.2f m"`. Dragging it switches to Manual. In Autofocus it displays the live value.
4. **Aperture.** Logarithmic slider, f/0.95–f/22, `"f/%.2g"`. After an edit it snaps to the nearest full stop (0.95, 1, 1.4, 2, 2.8, 4, 5.6, 8, 11, 16, 22) in log space, unless Shift is held.
5. **Format.** Combo: Full frame 24 mm, APS-C 15.6 mm, Medium format 33 mm, Large format 97 mm, Miniature 1200 mm, or Custom. Custom is shown whenever the height matches no preset.
6. **Sensor height.** Logarithmic slider, 1–2000 mm.
7. **Readouts**, from `evaluateLens` at the current framebuffer height and aspect. The example values are Miniature at f/2.8 on a 2560×1600 framebuffer; the default 3200×1800 window shows the second table in "CoC model":
   - `Lens 1153 mm f/2.8 (field of view fixed at 55°)`
   - `Sharp 51.3 m – 75.4 m, hyperfocal 315 m`, with a tooltip explaining the diagonal/1500 criterion and why a smaller format looks sharper
   - `Background blur 4.9 px (cap 24 px)`, which is `min(cap, |r(zFar)|)` and tells the user at a glance whether the current format blurs anything at all
8. **Max blur.** Slider, 1–48 px.
9. **Blades.** 0 shows "circular", otherwise 3–9. **Rotation** runs 0 to 360/B degrees, and **Roundness** 0–1. Both are disabled while circular.
10. **View.** Combo: Final, CoC, Near field, Behind, Tiles, Focus plane.

**CLI** (`main.cpp`). The eleven flags, using the existing `floatOption` / `uintOption` lambdas (`85-93`):

| Flag | Effect | Validation |
|---|---|---|
| `--dof` | `dof.enabled = true` | |
| `--no-dof` | kill switch: nothing DoF is built | wins over the flags below, with a `note:` |
| `--dof-standby` | build everything, start off | |
| `--dof-force-passes` | bypass the skip rule | |
| `--dof-cycle N` | toggle every N frames | N ≥ 1 |
| `--focus-distance M` | manual focus, implies autofocus off | M > 0 |
| `--aperture N` | f-number | 0.95 ≤ N ≤ 22 |
| `--sensor-height MM` | format | 1 ≤ MM ≤ 2000 |
| `--max-blur PX` | radius cap | 0 ≤ PX ≤ 48. 0 is allowed, and it is the skip-rule test. |
| `--blades N` | aperture blades | 0 or 3–9 |
| `--dof-debug N` | debug view | 0–5 |

**Integer flags.** `uintOption` takes a `uint32_t&` (`main.cpp:85-88`), which cannot bind to an `int` field. So `--dof-cycle`, `--blades` and `--dof-debug` use the pattern `--frames` already uses (`113-116`): parse into a `uint32_t` temporary, then `static_cast<int>` into `config.dofCycle`, `config.dof.blades` and `config.dof.debugView`. The fields stay `int`, because the panel's `ImGui::SliderInt` / `Combo` take `int*`.

Validation joins the block at `157-171` in the same `error:` style, and `printUsage` gains the eleven lines. Config gains `DofSettings dof`, `bool noDof`, `bool dofStandby`, `bool dofForcePasses` and `int dofCycle`. `App` copies `config_.dof` into `dof_` in its constructor, next to `exposure_` (`app.cpp:61`).

**Click-to-focus.** Focus clicks are handled in `servicePick()`, which keeps its existing guards: `frameLimit`, `WantCaptureMouse`, `looking_` and `DisplaySize`. A middle click, or Alt+click, is a focus click. Alt+click is the trackpad route, and ImGui's `io.KeyAlt` is Option on macOS. A focus click never changes the selection, hit or miss, and a selection click never changes focus.

```cpp
const ImGuiIO& io = ImGui::GetIO();
const bool leftClick   = ImGui::IsMouseClicked(ImGuiMouseButton_Left);
const bool focusClick  = ImGui::IsMouseClicked(ImGuiMouseButton_Middle) || (leftClick && io.KeyAlt);
const bool selectClick = leftClick && !io.KeyAlt;
if (!focusClick && !selectClick) return;
// ... existing guards, ndc, view, proj, ray, hit ...
if (focusClick) {
    // Not `hit`: glass and smoke have no depth, so focus goes to what is behind them.
    const PickHit target = renderer_->usesDof() ? opaqueHit(renderer_->scene(), ray) : PickHit{};
    if (target) {
        dof_.focusDistance = planarDepth(view, ray.origin + ray.direction * target.distance);
        dof_.autofocus     = false;
    }
    return;  // never touches selectedObject_ / selectedMaterial_
}
selectedObject_   = hit.object;  // selection still picks glass, as today
selectedMaterial_ = hit.material;
```

**Focusing past transparent surfaces.** `pickScene` returns the nearest hit of either kind, and transparent instances are pickable (`PickableInstance::transparentIndex`). But the transparent and refract pipelines write no depth (`renderer.cpp:1580`, `1615`), so the CoC pass never sees those surfaces. Focusing on one would put the focus plane on a surface the blur cannot know about, and blur the thing actually aimed at. A file-local helper in `app.cpp` therefore casts again from just past each transparent hit. `picking.*` is unchanged.

```cpp
// Glass and smoke write no depth, so the depth of field cannot see them; focus on
// the first opaque surface along the ray instead. The distance returned is along
// the ORIGINAL ray, so callers convert it with the ray they already hold.
static PickHit opaqueHit(const SceneData& scene, PickRay ray) {
    constexpr int   kMaxHops = 16;     // a closed volume costs two; no scene nests eight
    constexpr float kPastHit = 1e-3f;  // 1 mm, so the surface just hit is not hit again
    float travelled = 0.0f;
    for (int hop = 0; hop < kMaxHops; ++hop) {
        PickHit hit = pickScene(scene, ray);
        if (!hit) return hit;         // a miss (sky)
        if (!scene.materials[hit.material].transparent) {
            hit.distance += travelled;
            return hit;
        }
        const float step = hit.distance + kPastHit;
        ray.origin += ray.direction * step;
        travelled  += step;
    }
    return PickHit{};                 // give up: treated as a miss, focus holds
}
```

A scratch probe on the default scene shows what this changes. It follows the orbit at 1/60 s steps and casts the centre ray every sixth frame.
- **Nearest hit, which the first draft used:** smoke (planar 38.55 m) through frame 54, then the glass sphere (46.1–46.35 m) from frame 60. Neither has depth.
- **With `opaqueHit`:** the ground behind them at 70.67 m through frame 102, then a box at about 68 m from frame 108 (67.86 m at frame 119).
- **Consequence:** autofocus never lands on the 61.03 m orbit target, which is why verification pins `--focus-distance 61.03` wherever it states CoC values.

**Autofocus.**

```cpp
// app.cpp, in run(), after the ImGui block and before the FrameContext is filled.
void App::updateFocus(float delta, int frameIndex) {
    if (!renderer_->usesDof() || !dof_.enabled) return;
    const bool oneShot = std::exchange(focusCentreRequested_, false);
    if (!dof_.autofocus && !oneShot) return;

    const glm::mat4 view = camera_.view();
    const glm::mat4 proj = camera_.projection(swapchain_->aspectRatio());
    if (oneShot || frameIndex % kAutofocusInterval == 0) {           // every 6 frames
        const PickRay ray = cameraRay(view, proj, glm::vec2(0.0f));  // screen centre
        const PickHit hit = opaqueHit(renderer_->scene(), ray);      // past glass and smoke
        if (hit) {                                                   // a miss (sky) holds
            focusTarget_ = planarDepth(view, ray.origin + ray.direction * hit.distance);
            if (oneShot || !focusLocked_) {                          // first lock snaps
                dof_.focusDistance = focusTarget_;
                focusLocked_       = true;
            }
        }
    }
    if (oneShot) { dof_.autofocus = false; return; }
    if (!focusLocked_) return;
    // Smooth in diopters: equal steps of 1/s are equal steps of blur, so a rack
    // from 2 m to 60 m neither jumps at the start nor crawls at the end.
    const float alpha = 1.0f - std::exp(-delta / kFocusTimeConstant);  // 0.12 s
    dof_.focusDistance = 1.0f / glm::mix(1.0f / dof_.focusDistance, 1.0f / focusTarget_, alpha);
}
```

Autofocus is deterministic under `--frames`, because `delta` is the fixed step and the probe cadence is the frame index. `focusLocked_` is cleared by `loadScene()` and by switching to Autofocus. The probe is the existing CPU picker through `opaqueHit`, every sixth frame, and `picking.*` is unchanged.

**F key.** `F` sets `focusCentreRequested_`: a one-shot centre focus that then switches to Manual. In `keyCallback` it sits behind the existing `frameLimit` guard (`app.cpp:268`), and additionally does nothing when `renderer_->usesUi() && ImGui::GetIO().WantTextInput`, so typing an "f" into a widget does not refocus.

**Output.**
- `loadScene()`'s banner gains a line after "UI:": `DoF:      on, f/2.8, autofocus, Miniature 1200 mm (1153 mm lens), cap 24 px`. The alternatives are `available, off`, `off (--no-dof)` and `unavailable: <reason>`.
- The Controls text (`215-217`) gains `F focus centre, Alt/middle-click focus`.
- `--stats` gains `  dof passes   %7.3f ms  (half-res gather, up to N taps)` when `dofSamples > 0`, and `total` adds it in.

## Invariants

**DoF off must mean the renderer is unchanged.**
- When the gate is off (no `--dof` / `--dof-standby` on a `--screenshot` or `--stats` run, `--no-dof`, or any refusal), the renderer creates exactly today's objects:
  - the same set-0 technique list, and hence the same layout and pool sizes;
  - the same scene and refract passes;
  - the same tonemap pass dependencies;
  - the same `depthTarget_` usage;
  - a tonemap pipeline whose create-info matches today's field for field, because it comes from the refactored helper;
  - the same three-query timestamp pools, because `timestampCount()` is 3 unless DoF was built.

  It also records today's command stream in today's order: tonemap, then stamp 2.

  Every `--screenshot` is byte-identical to a pre-change capture.
- When DoF is available but inactive for a frame, that frame records today's passes plus two timestamp writes, in a five-query pool.

**Existing code that stays as it is.**
- `SceneUniforms`, `tonemapFragmentMain`, `Camera`, `picking.*`, the scene shaders, and the scene passes' dependency arrays are unchanged.
- A twin pass differs from its original only in the last half's depth `storeOp` and `finalLayout`. Their dependency arrays are asserted byte-equal.

**Depth handling.**
- `depthTarget_` is sampled only in `DEPTH_STENCIL_READ_ONLY_OPTIMAL`, only by DoF pipelines, and only after a twin pass in the same command buffer.
- The depth-producer dependency bits appear only on consumers.

**Passes and descriptors.**
- No DoF entry point statically uses the binding its pass renders into.
- Every DoF image is in `SHADER_READ_ONLY_OPTIMAL` from its creation onward, except while it is being rendered.
- Every DoF descriptor write names a live view: the targets are created before the write loop in `createSwapchainDependents()`, on the first call and after every resize.
- The per-stage budget follows the spec's definitions: SAMPLER descriptors are excluded from resources, and fragment colour outputs are included.

**Units and constants.**
- Full-res pixels on the full-res side, half-res pixels in every half-res texel. The ×0.5 happens once, in the prefilter output, and the ×2 once, in the composite's far test.
- `2 × kDofTileSize ≥ kDofMaxRadiusPx`, statically asserted.
- The Slang constants (`kDofTileSize`, `kDofRingSpacing`, `kDofTableStart`, 164 taps) match `dof_lens.hpp`, and `sizeof(DofUniforms) == 2704` is statically asserted.
- The CPU lens model and the shader agree on the same K, the same depth transform and the same `tapsWithin`, and the CPU check proves it.
- Each tap ring's weights sum to `8k`, so a uniform near region with `cs ≥ 0.75` sums to exactly 1 at any tile radius.
- No far-layer weight or reach is computed from a bilinearly blended CoC.
- Non-finite colour is detected with integer bit tests, never with `isnan`/`isinf`.

**Focus and selection.**
- Focus clicks never change the selection, and selection clicks never change focus.
- Autofocus is a pure function of frame index, fixed delta and scene state under `--frames`.
- DoF settings live in `App` and survive reloads.
- Focus distances are always planar, and always come from an opaque surface: transparent hits are stepped past.

## Deliberately out of scope

**Not built.**
- Per-pixel jitter or noise on the tap pattern.
- Sprite-based scatter for highlights.
- Temporal accumulation of any kind, since this renderer has no history buffers or motion vectors.
- Depth for transparent surfaces (glass keeps the CoC behind it).
- Other lens effects: chromatic aberration in the bokeh, cat's-eye / optical vignetting, anamorphic ovals, focus breathing.
- Tilt-shift focus planes.
- Inverting the aperture shape for foreground bokeh. A real lens images an out-of-focus point in front of the focus plane with the aperture shape inverted relative to one behind it. Here both layers use the same orientation, the one the convention under "Tap table" defines.
- Compute pipelines. There are none in the renderer, and five fullscreen triangles cost the same on this GPU.
- A resolution-relative blur cap.

**Rejected, with the reason each lost.**
- **Storing depth in place on the real scene pass.** It would pay a 4× MSAA depth store on every frame, DoF or not, and change the DoF-off pass.
- **Appending the DoF parameters to `SceneUniforms`.** It changes the struct every existing shader reads.
- **Extracting `encodeForDisplay` out of `tonemapFragmentMain`.** It changes the SPIR-V of the entry point every screenshot runs through.
- **Using sample-0 depth.** Wrong at every MSAA edge.
- **A gather with no tiles and no early-out.** Full cost on every in-focus pixel, and a near field that cannot reach past its own pixel.
- **The risk design's full-resolution `dofResult_` image, fed to the tonemap through `VkCopyDescriptorSet`.** An extra full-res RGBA16F image and a copy path, where folding the composite into the tonemap pass costs neither.
- **Lazily building DoF resources mid-run.** A layout change, pipeline rebuilds and a descriptor-pool resize while frames are in flight, to save 39 MB.
- **Dependency bits added to passes that do not consume depth.**
- **A second `ShaderCatalog` by default.** Kept only as the byte-drift fallback.
- **A 16 half-px radius cap.** It stops short of the 24 px the tile size already pays for.
- **Dropping the Karis weighting.** Highlights flicker as single-texel discs.
- **HDR-alpha CoC as the primary depth source.**
- **Keeping `isnan`/`isinf` honest by declaring float controls (`VK_KHR_shader_float_controls`) or by turning MoltenVK fast math off.** The first is outside the project's Vulkan 1.1 core policy. The second changes every DoF-off shader and so the byte-identical output. A bit test needs neither.
- **Moving the focus probe into `picking.*` (a "skip transparent" flag).** Re-casting in `App` gets the same answer and leaves the picker and its design doc untouched.
- **A fixed 43-tap kernel.** Too sparse at large radii and wasted at small ones.
- **The camera design's extra scope:**
  - autofocus that follows the selection;
  - a `PickHit::pickable` field;
  - public `Camera` constants;
  - aperture driving exposure;
  - its thirteen flags;
  - README and `picking.*` edits.
- **Circular-only bokeh.**
- **A physically sharp full-frame default.**

## New types

```cpp
// src/dof_lens.hpp - header-only, shared by App, Renderer and the CPU check.
// Includes "vk_common.hpp" first: GLM_FORCE_DEPTH_ZERO_TO_ONE must precede every glm include.

inline constexpr uint32_t kDofTileSize      = 24;   // half px; one tile of dilation
inline constexpr float    kDofMaxRadiusPx   = 48.0f; // full px
inline constexpr float    kDofRingSpacing   = 6.0f;  // half px
inline constexpr uint32_t kDofTapCount      = 164;   // 9 + 25 + 49 + 81
inline constexpr std::array<uint32_t, 5> kDofTableStart{0, 0, 9, 34, 83};  // [rings]
static_assert(2 * kDofTileSize >= kDofMaxRadiusPx);
// The default orbit's distance to its target (camera.hpp:31-37), so manual focus
// starts where the camera is looking. Not read from Camera: its constants stay private.
inline constexpr float kDofDefaultFocusM = 61.03f;

struct DofSettings {
    bool  enabled          = false;
    bool  autofocus        = true;
    float fNumber          = 2.8f;
    float focusDistance    = kDofDefaultFocusM;  // metres, planar
    float sensorHeightMm   = 1200.0f;            // Miniature: visible blur at this scene's scale
    float maxBlurPx        = 24.0f;              // full-res radius cap, clamped to kDofMaxRadiusPx
    int   blades           = 0;                  // 0 = circular, else 3..9 (parsed via a uint32_t temporary)
    float bladeRotationDeg = 0.0f;               // 0 = vertex at 12 o'clock, positive = counter-clockwise
    float roundness        = 0.0f;               // 0 = straight blades, 1 = circle
    int   debugView        = 0;                  // 0 final, 1 CoC, 2 near over magenta, 3 behind, 4 tiles, 5 focus
};

struct LensModel {
    float focalM      = 0.0f;  // 0.5 * h * |proj[1][1]|
    float focusM      = 0.0f;  // s_eff = max(s, 2f, zNear)
    float cocScalePx  = 0.0f;  // K
    float maxRadiusPx = 0.0f;  // Rmax
    float zNear = 0.0f, zFar = 0.0f;
    float hyperfocalM = 0.0f, nearSharpM = 0.0f, farSharpM = 0.0f;  // readout only (diag / 1500)
};

LensModel evaluateLens(const DofSettings&, const glm::mat4& proj, float heightPx, float aspect);
float signedCocPx(const LensModel&, float viewDepthM);        // clamped to +-Rmax
float maxPossibleCocPx(const LensModel&);                     // min(Rmax, max(|r(zNear)|, |r(zFar)|))
float viewDepthFromDevice(const glm::mat4& proj, float d);    // proj[3][2] / (d + proj[2][2])
float planarDepth(const glm::mat4& view, const glm::vec3& p); // -(view * vec4(p, 1)).z
// y-up lens space, stored as (-rho*f*cos, +rho*f*sin, rho, f^2/A_k): ring k's w sums to 8k.
std::array<glm::vec4, kDofTapCount> buildBokehTaps(int blades, float rotationRad, float roundness);
// 1 + sum_k 8k * spread(k*R/(rings+0.5), coc); the near gather's normaliser.
float tapsWithin(float radius, int rings, float coc);

// src/renderer.hpp
// Must match DofUniforms in shaders/demo.slang (std140).
struct DofUniforms {
    glm::vec4 lens;     // K, focus distance, radius cap (full px), debug view
    glm::vec4 depth;    // proj[3][2], proj[2][2], MSAA sample count, tile size
    glm::vec4 halfRes;  // half extent, 1 / half extent
    glm::vec4 fullRes;  // full extent, 1 / full extent
    glm::vec4 tiles;    // tile extent, unused, unused
    glm::vec4 taps[kDofTapCount];
};
static_assert(sizeof(DofUniforms) == 2704, "DofUniforms must match the std140 block");

struct FrameContext {
    // ... existing fields ...
    DofSettings dof{};  // owned by App; copied per frame like exposure
};

// Renderer, private
struct DofTargets {
    VkExtent2D half{}, tiles{};
    Image prefilter, tileRows, tileMax, nearGather, farGather, nearLayer, farLayer;
    VkFramebuffer prefilterFb = VK_NULL_HANDLE, tileRowsFb = VK_NULL_HANDLE,
                  tileMaxFb = VK_NULL_HANDLE, gatherFb = VK_NULL_HANDLE, fillFb = VK_NULL_HANDLE;
    std::array<Image*, 7> all();
};
// FrameResources gains: Buffer dofUniforms; bool timestampsDof = false;
// GpuTimings gains:     double dofMs = 0.0; uint64_t dofSamples = 0;   // uint64_t like samples
// Renderer gains:       bool usesDof() const; const std::string& dofUnavailableReason() const;
//                       static constexpr uint32_t kDofTimestampCount = 5;  (kTimestampCount stays 3)
//                       uint32_t timestampCount() const;                   (private)
//                       uint64_t dofSamples_ = 0;                          (like timestampSamples_)
```

## File changes

- **`src/dof_lens.hpp`** (~220 lines). New. Constants, `DofSettings`, `LensModel`, `evaluateLens`, `signedCocPx`, `maxPossibleCocPx`, `viewDepthFromDevice`, `planarDepth`, `buildBokehTaps` (y-up, per-ring `A_k`) and `tapsWithin`, all inline, with the thin-lens derivation and the Miniature rationale in comments.
- **`tests/dof_lens_check.cpp`** (~170 lines). New. A plain `main()` that returns non-zero on failure. It checks the numbers in "Verification, step 1" against `Camera::projection`.
- **`CMakeLists.txt`** (~8 lines).
  - `add_executable(dof_lens_check tests/dof_lens_check.cpp src/camera.cpp)`, linked to `Vulkan::Vulkan` (headers only, through `vk_common.hpp`) and `glm::glm`, with the same warning flags.
  - `enable_testing()` and `add_test(NAME dof_lens COMMAND dof_lens_check)`.
- **`src/config.hpp`** (~20 lines). Include `dof_lens.hpp`. Add `DofSettings dof`, `noDof`, `dofStandby`, `dofForcePasses` and `dofCycle` with comments.
- **`src/main.cpp`** (~85 lines). Eleven usage lines, eleven parse branches (the three integer flags through a `uint32_t` temporary, as `--frames` does), and the validation above.
- **`shaders/demo.slang`** (~370 lines). Everything under "Shader code", including `dofTapsWithin`, `dofFinite` and the `[require]` attribute on `dofGatherMain`. The only edit to existing text is `tonemapVertexMain`'s technique list.
- **`src/renderer.hpp`** (~75 lines).
  - Add `DofUniforms` with its `static_assert`, and `FrameContext::dof`.
  - Extend `GpuTimings` (`uint64_t dofSamples`) and `FrameResources` as above. Keep `kTimestampCount = 3`; add `kDofTimestampCount = 5` and the private `timestampCount()`.
  - Change `sceneSetTechniques(bool withDof, bool multisampled)` to return by value, with the budget comment.
  - Add `usesDof()` and `dofUnavailableReason()`.
  - Declare `createDofTargets`, `destroyDofTargets`, `updateDofUniforms`, `recordDof`, `recordFullscreen`, `pickDofTileFormat` and `timestampCount`; change `recordScenePass` and `recordTonemap` to take the DoF flag or pipeline. `makeFullscreenPipeline` is a lambda in `createPipelines()` and is not declared here.
  - New members: `dofAvailable_`, `dofUnavailableReason_`, `dofTileFormat_`, the three DoF passes, the two twin passes, `dof_`, six pipelines, `frameDofActive_`, `dofUniforms_`, `tapKey_`, `accumulatedDofNs_` and `uint64_t dofSamples_`.
- **`src/renderer.cpp`** (~520 lines).
  - New technique constants (`39-49`) and the gate at the end of `pickFormats`, with the spec-conformant `withinStageLimits`.
  - `buildScenePass(secondHalf, keepDepthForDof, depsOut)` with the twins and the `memcmp` assert, `buildDofPass`, and the conditional tonemap `dependencies[1]` bits.
  - `sceneSetTechniques` flags in `createDescriptors`.
  - The `makeFullscreenPipeline` lambda in `createPipelines()` replacing `1666-1729`, capturing `declaredAttributes`, `inputAssembly`, `viewportState` and `dynamicState`, plus the six DoF pipelines with degrade-on-failure.
  - `dofUniforms` buffers and bindings 6 and 16 in `createFrameResources`.
  - In `createSwapchainDependents`:
    - SAMPLED on `depthTarget_`;
    - the `createDofTargets()` call after the backdrop block (`2028-2038`), before the framebuffers and the write loop;
    - the binding 7–15 infos before the loop and the writes inside it;
    - the stale "first call" comment at `2091` corrected.
  - `destroyDofTargets` first in `destroySwapchainDependents`.
  - `updateDofUniforms` called from `updateUniforms`.
  - Twin selection in `recordScenePass`, with both `recordTonemap` calls removed.
  - `recordTonemap(pipeline)`, `recordFullscreen`, `recordDof`, and `drawFrame`'s two-branch sequence (today's order when DoF was not built).
  - `timestampCount()` at the pool creation (`1877`), the reset (`2986`) and the readback (`2916-2919`); `collectTimestamps` and `gpuTimings` for `dofMs`.
  - Destructor cleanup for every new handle.
- **`src/app.hpp`** (~20 lines). Add `DofSettings dof_`, `focusTarget_`, `focusLocked_` and `focusCentreRequested_`. Declare `drawDofUi()` and `updateFocus(float, int)`. Add the constants `kAutofocusInterval = 6` and `kFocusTimeConstant = 0.12f`.
- **`src/app.cpp`** (~240 lines).
  - Copy `config_.dof` in the constructor.
  - Clear `focusLocked_` and print the DoF banner line and controls text in `loadScene`.
  - `F` in `keyCallback`; the `drawDofUi()` call in `drawUi`; focus clicks in `servicePick`.
  - The file-local `opaqueHit`, used by focus clicks and `updateFocus`.
  - `updateFocus` plus the `--dof-cycle` flip in `run()`, and `frameContext.dof = dof_`.
  - The `--stats` DoF line.

**Unchanged:**
- `camera.*`, `picking.*`, `scene.*`, `shader_catalog.*`
- `cmake/ExtractTechniques.cmake`
- `README.md`

## Build order

1. **Lens maths and plumbing, nothing rendered.**
   - Write `dof_lens.hpp` (including `tapsWithin`, and `buildBokehTaps` for circular taps) and `tests/dof_lens_check.cpp`, and add the CMake test target.
   - Add the Config fields, and the `main.cpp` flags (integer flags through a `uint32_t` temporary) and validation.
   - Add `App::dof_`, copied from config and passed through `FrameContext::dof`, which the renderer ignores for now.
2. **Shaders and layout, nothing recorded.**
   - Add the whole "Shader code" block and the `tonemapVertexMain` annotation.
   - Change `sceneSetTechniques(withDof, multisampled)` and add the gate in `pickFormats`, with the spec-conformant `withinStageLimits`, `usesDof()` and `dofUnavailableReason()`.
   - Add the banner line.
   - With the gate on, the layout and pool now include bindings 6–16. Nothing writes or uses them yet, so the gate is forced off unless `--dof-standby` is given, for this step only.
3. **Vulkan objects, still nothing recorded.**
   - SAMPLED on `depthTarget_`.
   - The twin scene passes with the `memcmp` assert, the three DoF passes, and the tonemap dependency bits.
   - The `makeFullscreenPipeline` lambda, with `tonemapPipeline_` moved onto it, and the six DoF pipelines.
   - `DofTargets` creation and destruction with setup transitions and framebuffers. `createDofTargets()` goes after the backdrop block and before the framebuffers and the descriptor-write loop; `destroyDofTargets()` goes first in `destroySwapchainDependents()`.
   - `dofUniforms` buffers and all descriptor writes, with the stale comment at `2091` corrected.
   - Remove step 2's temporary force.
4. **Depth on Metal (go/no-go).**
   - `updateDofUniforms` and the skip rule.
   - Move `recordTonemap` into `drawFrame`, with the pipeline parameter and the two-branch order.
   - `timestampCount()` for the pool, reset and readback; stamps 3 and 4; `collectTimestamps` / `gpuTimings` for `dofMs`; the `--stats` DoF line.
   - Twin selection in `recordScenePass`.
   - `recordDof`, recording **only the prefilter** for now.
   - `tonemapDof*` bound when active, run only with `--dof-debug 1` or `5`, which read nothing but depth.
   - Apply the Metal fallbacks here if needed, before anything else is built on them.
5. **The blur.**
   - `recordDof` records all five passes.
   - The near gather's `tapsWithin` normalisation and the far gather's `GatherAlpha` classification.
   - The composite's full path and debug views 2–4 (view 2 over magenta).
   - The tap table with blades 0 only.
6. **Controls.**
   - `drawDofUi` with presets and readouts.
   - `opaqueHit`, and `updateFocus` with autofocus, the first-lock snap and diopter smoothing.
   - Focus clicks in `servicePick`, the `F` key, `--dof-cycle` and the Controls text.
7. **Bokeh shape.** Polygonal taps (y-up convention, per-ring `A_k`), rotation and roundness in `buildBokehTaps`, their CPU checks, and the panel widgets that drive them.

## Verification

**Byte-identity.** "Byte-identical" means the BMPs are compared with `cmp` against captures taken before step 1. Every capture uses the regression harness's flags (`--frames 40 --animation-time 2.5 --width 640 --height 400 --screenshot`) unless a line says otherwise. The comparison set is:
- the six scenes (default, materials, frosted, transparency, models, textured);
- the same six with `--msaa 1`;
- frosted with `--no-refraction`;
- default with `--depth-prepass`;
- the six scenes at `--width 641 --height 401`, for step 5. On this 2× display that is a 1282×802 framebuffer, whose half extent (641×401) is odd.

**Pinned camera size and focus.** The CoC figures and readouts below come from the first table in "CoC model", which assumes a 2560×1600 framebuffer. Every check that states one therefore runs at `--width 1280 --height 800`. Wherever it states CoC values it also uses `--focus-distance 61.03` (or Manual focus at 61.03 m), because autofocus correctly looks past the glass and lands at 68–71 m, not on the orbit target.

**Step 1: lens maths and plumbing.**
- `ctest` (or `dof_lens_check`) passes, checking:
  - `f` = 23.05 mm ± 0.01 for h = 24 mm, from `Camera::projection(1.6f)`;
  - `K` = 0.1037 ± 0.0005 at (24 mm, f/2.8, 61.03 m, 1600 rows), and 5.282 ± 0.005 for 1200 mm;
  - at 1800 rows and aspect 16/9, Miniature gives `K` = 5.943 ± 0.005, `hyperfocalM` 291.9 ± 0.2 and a sharp range of 50.6–76.9 m (± 0.1). Full frame gives 5.84 m and 5.31 m (± 0.01);
  - `K` is unchanged when `proj[1][1]` is negated;
  - `focusM` clamps to `2f` (2.305 m) for Miniature at s = 0.5, and to 0.1 for a 0.05 mm sensor at s = 0.01;
  - `viewDepthFromDevice` inverts `Camera::projection` to within 1e-3 relative at z ∈ {0.1, 1, 27.3, 61.03, 400, 800};
  - `planarDepth` returns 10 for an on-axis point at 10 m and `10·cos θ` for a point 10 m away at θ off-axis;
  - `maxPossibleCocPx` is:
    - 24 at defaults, and 0 with a cap of 0;
    - 8.04 ± 0.05 for full frame at f/22, which is below the cap;
    - 0.33 ± 0.01 (below 0.5) for a 1 mm sensor at f/22 with the cap at 24;
  - for circular taps, each ring `k` of each table sums its `w` to `8k` within 1e-4 (so each table sums to its tap count), and every `|xy| ≤ 1`;
  - the near-weight identity, for every table: for `R` ∈ {1, 3, 6.5, 10, 24}, `n = ringCount(R)`, and uniform `cs` stepped through [0.75, R], `Σ_i spread(ρ_i·R, cs) · w_i / tapsWithin(R, n, cs)` is 1 within 1e-4.
- Every new flag parses. `--aperture 0.5`, `--blades 2`, `--max-blur 49` and `--dof-debug 6` each fail with an `error:` line.
- The byte-identity set passes.

**Step 2: shaders and layout.**
- The generated `demo.techniques` lists every new entry point under its technique, and `tonemapVertexMain` under all nine.
- The byte-identity set passes, which proves the new entry points did not perturb the old ones. If it fails, stop and take the `dof.slang` fallback.
- `--screenshot --dof-standby` on default, at MSAA 4 and 1, is byte-identical too, which proves unused bindings in the layout change nothing.
- `slangc` prints no new warning; in particular, no E41012 for `dofGatherMain`. `spirv-dis` of both modules shows no capability that was not there before, and in particular no `ImageGatherExtended`.
- Record the device's `maxPerStageDescriptorSampledImages` and `maxPerStageResources` in the step notes. The gate must pass on this device; if it refuses, its reason is printed.
- `--no-dof --dof` prints the kill-switch note and builds nothing.

**Step 3: Vulkan objects.**
- `--frames 120 --dof-standby --validation` is silent at `--msaa 4` and `--msaa 1`, on default and on frosted (whose refract twin is the other twin). The first frame's writes to bindings 7–15 are part of this: they must name live views.
- The `memcmp` assert holds in a Debug build.
- The byte-identity set passes with and without `--dof-standby`. This proves `makeFullscreenPipeline` reproduces the tonemap pipeline.
- Resize the window repeatedly with the panel up and `--validation` (the gate is on in UI runs). There must be no validation message, in particular none about destroyed or null image views, and no leak warning at exit.

**Step 4: depth on Metal.**
- Run `MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1 ./vulkan_shadow_demo --dof --dof-debug 1 --focus-distance 61.03 --width 1280 --height 800 --frames 120 --validation` at `--msaa 4` and `--msaa 1`. It must be clean.
- On default with the default camera, the CoC view must show:
  - the in-focus band green, around the orbit target;
  - the ground at the bottom edge red, at about 6.5/48;
  - the sky blue, at about 4.9/48;
  - a near box redder than the ground behind it.
- At the default window (3200×1800) the same run reads about 7.3/48 and 5.5/48.
- `--dof-debug 5` tints the same regions.
- Without `--focus-distance` (autofocus), the green band must sit behind the glass sphere, on the ground or boxes near 68–71 m, and never at the sphere's own depth (about 46 m).
- If Metal rejects the depth binding, apply fallback 1 and repeat. If sampled MSAA depth fails outright, stop here: the HDR-alpha fallback needs its own design.
- The skip rule: `--screenshot --dof --max-blur 0` is byte-identical to the baseline for the whole set, since the frame is recorded as DoF-off.
- Timestamps. The `--stats` DoF line is built in this step.
  - `--stats` and `--stats --no-dof` print today's lines and no DoF line.
  - `--stats --dof-standby` (built, never active) prints no DoF line, and shadow and scene are within noise of `--stats`.
  - `--stats --dof --focus-distance 61.03 --width 1280 --height 800` prints the DoF line. Shadow is within noise.
  - Scene is **expected to rise**: it now includes the twin pass's 4× MSAA depth store and the composite's depth reads. Record the rise in the step notes.
  - Scene includes the tonemap, as before.

**Step 5: the blur.**
- The in-focus branch: `--screenshot --dof --max-blur 0 --dof-force-passes` must be byte-identical to the baseline for the whole set. Every pass runs, but every CoC is clamped to 0 and every near texel is literal zero, so every pixel takes the in-focus branch. Repeat against the 641×401-window captures. That run has a 1282×802 framebuffer, with an odd 641×401 half extent and 27×17 tiles, so it exercises the composite's and gather's half-extent clamps and a partial last tile. The full-res `W-1, H-1` clamp cannot be reached on this 2× display. It is exercised only on a 1× display, where the same flags give a 641×401 framebuffer.
  - If this fails only by an LSB in a handful of pixels, the copied `encodeForDisplay` tail has been compiled differently from `tonemapFragmentMain`'s. That is the single accepted difference, and it must be recorded with its pixel count.
  - Any larger difference is a bug.
- Visual checks, default scene, `--dof --focus-distance 61.03 --width 1280 --height 800`:
  - Debug view 4 shows tiles lit only around near geometry, and one tile beyond it.
  - View 2 shows foreground discs with soft edges.
  - **Near coverage.** In view 2, a foreground object whose CoC is at least 1.5 px shows **no magenta inside its silhouette**. This must hold where it crosses a tile boundary (view 4's grid) with a CoC below that tile's maximum, and at `--aperture 1.4`. Magenta is allowed only in the soft band at the object's edge. There must be no hard tile seams.
  - View 3 shows a smooth background with no dark rim where foreground meets it.
  - In view 3, a box inside the in-focus band, seen against blurred ground or sky, leaves no halo of its own colour wider than about one pixel in the blurred background beside it.
  - The final image has a sharp band at the target, and a blurred foreground spilling over the sharp boxes behind it rather than being cut off at their silhouette.
- Look at the light marker cubes and the textured scene's highlights. They must become discs that stay steady as the camera orbits, not flickering points; a flicker means the Karis weight is missing.
- On transparency and frosted, glass keeps the CoC of what is behind it. This is expected and noted.
- **Non-finite colour, via a scratch patch that is not committed.** Make one defocused box's scene colour non-finite at run time, by dividing by an unused uniform component that is zero, which the compiler cannot fold. The box's own pixels may show it, but no black or saturated disc may spread from it through the gather. Revert the patch.
- `--frames 300 --dof --dof-cycle 7 --validation` is silent at MSAA 4 and 1, on default and frosted.
- `--stats --dof` at the default framebuffer (3200×1800) records the DoF cost in the step notes, and so does `--max-blur 48`, where the gather reaches 81 taps and each far tap costs two fetches.

**Step 6: controls.** The manual checks run at `--width 1280 --height 800`, except where a line names the default window.
- Alt+click a box: focus jumps to it, the mode becomes Manual, and **Selected: must not change**.
- Middle-click the ground: the same.
- Plain-click a box: Selected changes and focus does not.
- Alt+click the sky: nothing changes.
- Alt+click the glass sphere or the smoke: focus lands on the opaque surface behind it, not on the glass (the CoC view shows the band there). Plain-click the sphere: Selected becomes the glass, as today.
- Clicks on the panel do nothing, and clicks while right-dragging do nothing.
- Press F with the orbit running: focus snaps to the first opaque surface at the centre, through the glass sphere when it is in the way.
- Type into a panel text field containing "f": focus does not change.
- Switch to Autofocus while the orbit sweeps from a near box to the far ground. Focus follows smoothly with no jump and no crawl at the end.
- Load another scene: settings survive, and autofocus re-locks with a snap.
- **Determinism.**
  - `--screenshot --dof --focus-distance 61.03` run twice gives byte-identical captures.
  - `--screenshot --dof` (autofocus) run twice does too, which proves autofocus is deterministic.
  - The two differ from each other, and that is expected. At the harness's 40 frames autofocus has locked, through the smoke and glass, on the ground at 70.67 m (the scratch probe's value), not the 61.03 m orbit target.
  - Only the pinned run is expected to match the CoC figures. With `--dof-debug 1 --width 1280 --height 800` added, its capture must show the step 4 values. At the harness's 640×400 window, K is half as large.
- **Format presets**, with Manual focus at 61.03 m, must match the first table:
  - Full frame reads `Lens 23 mm`, `Sharp 5.70 m – ∞, hyperfocal 6.31 m` and `Background blur 0.1 px`.
  - Miniature reads `Lens 1153 mm`, `Sharp 51.3 m – 75.4 m, hyperfocal 315 m` and `Background blur 4.9 px`.
  - The Full-frame readouts must also show no visible blur beyond a few metres.
- **At the default window (3200×1800)**, the same presets must match the second table:
  - Full frame reads `Sharp 5.31 m – ∞, hyperfocal 5.84 m` and `Background blur 0.1 px`.
  - Miniature reads `Sharp 50.6 m – 76.9 m, hyperfocal 292 m` and `Background blur 5.5 px`.
- The aperture slider snaps to full stops and moves freely with Shift held.

**Step 7: bokeh shape.**
- `dof_lens_check` gains the polygon cases. For B ∈ {5, 6, 9} and roundness ∈ {0, 0.5}:
  - each ring `k` sums its `w` to `8k` within 1e-4;
  - every `|xy| ≤ 1`;
  - the near-weight identity from step 1 holds.
- `dof_lens_check` also pins the orientation. For B = 5 and rotation 0, the first ring's tap at θ = 90° has `f` = 1 and stored `xy` = (0, +ρ), and its tap at θ = 270° has `f` = cos 36° (0.809).
- `--blades 5` with a bright highlight in the background, at rotation 0, shows pentagons with a vertex at 12 o'clock and a flat edge at 6 o'clock, in view 3 and in the final image.
- Positive rotation turns them counter-clockwise, and roundness 1 turns them back into discs.
- **Normalisation, checked where it is observable.** Comparing the brightness of a uniform blurred area across blade counts proves nothing: both layers divide a constant shape factor away. Instead:
  - repeat step 5's near-coverage check in view 2 for `--blades 0`, `5` and `6`: no magenta inside a foreground object whose CoC is at least 1.5 px;
  - optionally, compare the integrated brightness of an isolated highlight on a dark background across those blade counts.
- Re-run the step 5 byte-identity and validation checks.

## As built

The implementation follows this design, with the differences below. The shader listings above have been updated where the shader changed. The C++ listings for the twin check, the availability gate and `updateFocus` still show the plan, and the shipped versions are described below. The prose elsewhere also describes the plan as it was.

**Differences from the design.**
- **CoC statistics in place of `meanCoc`.** At MSAA, a silhouette pixel can hold samples on both sides of the focus plane. The mean signed CoC is then near zero, but the resolved colour is still part foreground. With the planned composite, that pixel took the sharp colour and rejected the far layer, so a one-pixel sharp outline showed through every blurred foreground edge. `IDofDepth::cocStats` returns the mean signed CoC and the mean |CoC|. Where they differ by at least 1 px, the pixel **straddles** focus, and the far layer is taken without CoC rejection: every far texel around it is a background estimate, and the near ones are inpainted. `tBlur` uses the mean |CoC|. Only 421 pixels changed in the test frame, and the outline disappeared.
- **Scene pass dependencies.** "Depth source" planned to leave the scene pass's dependencies byte-for-byte unchanged. Synchronisation validation disagreed: the twin's final transition of depth to `DEPTH_STENCIL_READ_ONLY_OPTIMAL` must wait for the depth store. So the last subpass's `after` dependency gains `LATE_FRAGMENT_TESTS` and `DEPTH_STENCIL_ATTACHMENT_WRITE` on its source side, but only when `dofAvailable_`. Both twins carry the bits, because compatibility requires identical dependencies. A run that does not build depth of field creates exactly the pre-feature render passes.
- **The twin check runs in every build**, not only in debug builds. A mismatch throws `std::logic_error` at startup.
- **The technique check skips the base set.** The shipped `dofTechniquesPresent` asks for vertex and fragment stages. The base scene techniques include the depth prepass's vertex-only technique, which would fail that test. So only the techniques that depth of field adds, `sceneSetTechniques(true, msaa)` beyond `sceneSetTechniques(false, msaa)`, are checked.
- **Non-finite colour depends on the sample count.** The prefilter's bit test works as designed, but under MSAA it sees the resolved colour.
  - At 1x, a NaN or Inf scene colour is replaced by black before the blur. The near and far layers match a black-colour control exactly.
  - At 4x, a NaN resolves to the same image as the black control.
  - At 4x, an Inf resolves to a large *finite* value. It passes the bit test, is clamped to luma 64 like any other highlight, and blurs as one.
  - Nothing produces non-finite colour today; this was measured with a scratch shader patch, since reverted.
- **ASCII readouts.** The app loads no font, so ImGui uses its embedded default font, which has no en dash (U+2013) and no infinity sign (U+221E). The readouts avoid both, and write the degree sign out as "deg" to match. The shipped strings are:
  - `Lens 1153 mm f/2.8 (55 deg view, fixed)`;
  - `Sharp 51.3 m - 75.4 m, hyperfocal 315 m`, or `Sharp 5.70 m to infinity, ...`;
  - `Background blur 4.9 px (cap 24 px)`.
  - Its tooltip says a background below half a pixel stays sharp, and no longer implies that the passes are skipped: the skip test also takes the near plane, where almost any lens reaches the cap.
- **F works whenever depth of field is built, and the request is always consumed.** In the listing above, `updateFocus` returned before consuming `focusCentreRequested_` when depth of field was unavailable or off. A press made then stayed pending and fired whenever depth of field was next turned on. The shipped version consumes the request first. While depth of field is built, it acts even with depth of field off. A hit sets the focus and switches to Manual, as a focus click does. Unlike a focus click, F also switches to Manual when the centre ray finds only sky, keeping the current distance, as the planned listing already did.

  ```cpp
  const bool oneShot = std::exchange(focusCentreRequested_, false);
  if (!renderer_->usesDof()) return;
  if (!oneShot && (!dof_.enabled || !dof_.autofocus)) return;
  ```
- **Rotation wraps.** With a polygonal aperture, the Rotation slider's value is reduced modulo the polygon's period (360/B degrees), so switching blade count never leaves it out of range.

**Verification results** (Apple M5, MoltenVK):
- `dof_lens_check` passes: the lens figures, the tap tables for circular and 3 to 9 blades at roundness 0 and 0.5, the near-weight identity, and the orientation.
- **Byte identity** against pre-feature captures, 20 of 20 each:
  - depth of field off;
  - `--dof --max-blur 0`;
  - `--dof --max-blur 0 --dof-force-passes`.

  These checks were rerun after steps 5, 6 and 7.
- **The textured scene's capture is slightly nondeterministic, independent of depth of field.** One capture in one run differed from the baseline by 15 pixels, by at most 3 levels. Five repeats each of the plain run and `--dof-force-passes` all matched the baseline.
- **Validation:** `--dof --dof-cycle 7 --frames 200 --validation` on default and frosted, at `--msaa 4` and `--msaa 1`, reported no messages.
- **Autofocus and F:**
  - pinned-focus and autofocused captures are each reproducible;
  - the autofocus trace matches the probe in "Controls";
  - F's paths (DoF on, DoF off, DoF unavailable) behave as described above.
- **Panel readouts** match the tables in "CoC model" at both framebuffer sizes.
- **Bokeh:**
  - five blades put a vertex at 12 o'clock, in view 3 and in the final image;
  - positive rotation turns the shape counter-clockwise;
  - roundness 1 reproduces the circular image exactly;
  - near coverage (view 2) is solid inside foreground objects for 0, 5 and 6 blades.
- **Energy of an isolated highlight** at low exposure, relative to the circular aperture: 3 blades 0.977, 5 blades 0.994, 6 blades 0.996, 9 blades 0.998.
- **Cost:** `--stats` at the default 3200x1800 framebuffer.

  | Setting | DoF passes | Frame total |
  |---|---|---|
  | Off | - | 8.3 ms |
  | Miniature f/2.8, 24 px cap (25 taps) | 2.725 ms | 10.69 ms |
  | 48 px cap (81 taps) | 3.328 ms | |
  | 48 px cap at f/1.4 | 3.521 ms | |

## Open questions

- **Which aperture should Miniature open at?** f/2.8 gives 4.9 px of background blur. f/1.4 doubles it to 9.8 px, which reads more obviously as a "miniature" but leaves a sharp band only 12 m deep. *Shipped:* f/2.8.
- **Should DoF start enabled in interactive runs?** It is built there anyway, so enabling it costs nothing technically. It starts off because the demo's subject is its shadows, and blurring them on launch hides what the demo is for. *Shipped:* off; `--dof` turns it on.
- **Should a focus click also turn DoF on?** When DoF is off, a focus click, or F, that hits something quietly sets the distance and switches to Manual without enabling anything. That is consistent, but arguably surprising. *Shipped:* it does not turn DoF on.
- **Glass.** Glass has no depth, so a frosted pane in front of a sharp subject stays sharp. Writing depth for glass would break the refraction pass's assumptions. The HDR-alpha route could carry a glass CoC but touches the DoF-off path. Neither is attempted here.
- **Should the radius cap scale with resolution?** It is in framebuffer pixels, so the same setting looks half as strong on a 2× display as on a 1× one. A cap expressed as a fraction of the image height would travel better, but 48 px is also the cost bound the tile size is built around.
- **What if a device reports only 16 sampled images per stage?** The gate refuses DoF there. The cheapest way back under the limit would be to drop `tileRows` from the layout, by packing both tile passes into one image's two channels. Not needed on this device.
