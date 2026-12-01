# Performance measurements

## Does the depth prepass actually help?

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

## Does multiview actually help?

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
