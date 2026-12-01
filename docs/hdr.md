# HDR: composite in linear, tonemap once

The scene renders into an `R16G16B16A16_SFLOAT` target and is tonemapped **once**
by a fullscreen pass at the end. It used to tonemap per fragment, inside
`sceneFragmentMain`, and that was not merely inelegant — it was the wrong space
to composite in:

- **Transparent blending happened after the curve.** Glass was blended against
  colour that had already been squashed into `[0,1]`, so a bright highlight seen
  through a pane lost its punch twice over. It now blends in linear light.
- **Fog was applied after the curve too**, mixing a tonemapped colour towards a
  sky colour, which is not a physical mix of anything.
- Emissive light markers bypassed the curve entirely. They now go through it like
  everything else and are simply written above white (`kMarkerEmissive = 6`),
  which is what the extra range is *for*.

The refraction backdrop falls out of this nicely: it is now copied from the
renderer's own HDR resolve rather than from the swapchain image, so it is linear
too — and the guard that used to disable refraction when the swapchain could not
be a transfer source is gone, because nothing reads the swapchain any more.

**HDR output** is a separate, opt-in thing: `--hdr` asks for an HDR swapchain and
the tonemap pass encodes for whichever it gets.

| mode | what the pass writes |
| --- | --- |
| sRGB (default) | Reinhard into `[0,1]`; the `_SRGB` format does the gamma encode |
| scRGB (`EXTENDED_SRGB_LINEAR`) | linear Rec.709, values above 1 kept as headroom |
| HDR10 (`ST2084`) | Rec.2020 primaries and the PQ curve, display white at 200 nits |

Both HDR paths **skip the curve** rather than applying a different one. That is
the point of them: highlights Reinhard would have compressed towards white stay
bright, and the display runs out of range instead of the framebuffer.

This surface offers HDR10 with `A2B10G10R10_UNORM_PACK32`, so that is what
`--hdr` picks here.

**Verifying an HDR path without an HDR display.** The screenshot writer decodes
what it captures: PQ inverse, Rec.2020 back to Rec.709, then the same Reinhard
the sRGB path would have applied. If the encode is right, an HDR capture and an
sRGB render of the same frame should land on top of each other — and they do, to
a **mean absolute difference of 0.27/255** with a maximum of 11. The residual is
10-bit quantisation plus PQ's deliberately non-uniform precision in the darks.
That checks the transfer function, the primaries matrix and the reference-white
scaling in one measurement, none of which a screenshot of a tonemapped SDR frame
could have caught.

`--exposure N` scales linearly before the curve, and is monotone: mean luminance
47.6 / 66.8 / 90.4 / 118.4 / 149.1 at 0.25× through 4×.

**What it costs, honestly.** Scene pass plus tonemap measured 5.737 ms against
4.289 ms before the change (minimum of six runs, 1280×720) — an RGBA16F target
is twice the colour bandwidth, and the tonemap pass reads all of it back. But the
*shadow* pass, which this change does not touch at all, moved from 0.444 to
0.594 ms across the same runs, so a chunk of that is machine drift rather than
the change. Difference-of-differences puts the real cost near **1.3 ms**.

**What it changes visually.** 69% of pixels differ from the pre-HDR build, but
only 0.11% by 16 levels or more: fog and transparency compositing in linear moves
almost everything a little and a few things a lot. The sky is marginally darker
because the clear colour now goes through the curve like any other colour.

**Two bugs this change introduced, and how they were found.**

The first was a missing *memory* dependency. `hdrResolve_`, `colorTarget_` and
`depthTarget_` are single images shared by every frame in flight, and nothing
fences frame *N* against frame *N-1* for them — so the scene pass's external
subpass dependency is the only thing ordering the next frame's clear and layout
transition against the previous frame's attachment writes. The stage masks gave
an execution dependency; a write-after-write needs the *access* bits too, and
those were only set on the second half of the split. The shadow pass had this
right all along, with a comment saying why (six faces sharing one depth image);
the scene pass simply did not.

It was invisible because **synchronization validation is off unless you ask for
it**, and a fifty-config sweep of the core layer says nothing about it. The
renderer now enables it through `VkValidationFeaturesEXT` whenever `--validation`
is on, which turns the sweep from "no API misuse" into something that also
covers cross-frame hazards. A partial fix is a trap here: with `--depth-prepass`
the colour attachment's first use is subpass *1*, and the external dependency
targets subpass 0, so it needs a second dependency of its own.

The second was the screenshot buffer. The scRGB HDR swapchain is
`R16G16B16A16_SFLOAT` — eight bytes per texel — while the readback buffer was
still sized at four, a 2× out-of-bounds device write plus a garbage capture. It
is unreachable on this surface, because MoltenVK offers HDR10 and HDR10 wins the
preference order, so it took an adversarial review forcing the fallback to
surface it. Buffer size and row stride now come from the format, and there is a
half-float decode path beside the 10-bit one: an scRGB capture lands within a
**mean of 0.36/255** of the sRGB render, matching HDR10's 0.27.
