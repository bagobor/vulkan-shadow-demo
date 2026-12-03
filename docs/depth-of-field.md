# Depth of field and bokeh

The design iteration behind this is in [dof-design.md](dof-design.md).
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
[vsd-render](https://github.com/bagobor/vsd-render)'s `tests/dof_lens_check.cpp` checks on the CPU that every ring keeps its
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
