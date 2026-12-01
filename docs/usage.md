# Controls and options

## Controls

| Input | Action |
| --- | --- |
| `W` `A` `S` `D` | Move (takes over from the default auto-orbit) |
| `Q` / `E` | Move down / up |
| Left click | Pick the object under the cursor; empty space clears |
| Middle click, or `Option`+click | Focus on the point under the cursor (depth of field) |
| `F` | Focus once on the centre of the screen, then hold it (Manual) |
| Hold right mouse | Look around |
| `Shift` | Move faster |
| `Space` | Pause/resume the light animation |
| `R` | Reset to the orbiting camera |
| `P` | Write `screenshot.bmp` |
| `F1` | Show/hide the controls panel |
| `Esc` | Quit |

The panel takes the mouse and keyboard while it has them, so dragging a slider
does not also fly the camera — and for the same reason a click that lands on a
panel picks nothing. Picking, focus clicks and `F` are off during a `--frames`
run, which keeps a capture reproducible even though the panel is deliberately
left up. A focus click never changes the selection, and a selection click never
moves the focus.

## Options

```
--width N            window width           (default 1600)
--height N           window height          (default 900)
--scene NAME|PATH    JSON scene to load    (default "default")
--boxes N            override a scatter block's object count
--seed N             override a scatter block's RNG seed
--shadow-size N      shadow cube face size, per light (default 512)
--msaa N             1, 2, 4 or 8           (default 4)
--no-multiview       render the 6 shadow faces in 6 passes, not 1
--no-transparent-shadows  transparent objects cast no shadow at all
--no-shadow-softening     frosted materials cast sharp-edged shadows
--frost-radius N     scatter width at full frosting, in shadow texels (default 40;
                     clamped up to 2x the PCF kernel, 0 or less means off)
--hdr                present in an HDR colour space if the surface offers one
--no-ui              do not draw the ImGui panel
--animation-time N   hold the glTF animation clock at N seconds
--exposure N         linear exposure applied before the tonemap curve (default 1)
--no-refraction      frosted materials do not blur the view through them
--dof                start with depth of field on
--no-dof             build no depth of field at all (wins over the flags below)
--dof-standby        build depth of field, start with it off (a run with the
                     panel does this anyway; --screenshot and --stats do not)
--dof-force-passes   run the blur passes even when nothing would blur
--dof-cycle N        toggle depth of field every N frames (validation coverage;
                     without the panel, also give --dof or --dof-standby)
--focus-distance M   manual focus at M metres (default: autofocus)
--aperture N         f-number, 0.95 to 22     (default 2.8)
--sensor-height MM   sensor format, 1 to 2000 (default 1200, a "miniature")
--max-blur PX        blur radius cap in pixels, 0 to 48 (default 24)
--blades N           aperture blades, 0 = circular or 3 to 9 (default 0)
--dof-debug N        0 final, 1 CoC, 2 near field, 3 behind, 4 tiles, 5 focus plane
--depth-prepass      add a depth-only subpass before shading
--stats              report average GPU time per pass on exit
--no-vsync           prefer IMMEDIATE present mode
--validation         force validation layers on
--no-validation      force validation layers off
--frames N           render N frames then exit (fixed 60Hz timestep)
--screenshot FILE    write the final frame as a 24-bit BMP
```

The scene is fully deterministic for a given `--seed`, and `--frames` switches to
a fixed timestep *and* ignores keyboard/mouse input (other than Escape), so
`--frames N --screenshot out.bmp` reproduces the same image every run — a stray
keypress landing on the window cannot perturb the capture. That combination also doubles as a non-interactive smoke test:

```bash
./build/vulkan_shadow_demo --validation --frames 60 --screenshot out.bmp
```
