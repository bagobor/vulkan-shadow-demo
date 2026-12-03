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
| `R` | Reset the camera to its start: the orbit, or the `--camera` view |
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
--lights N           animated point lights, 1-8 (default 3)
--shadow-lights N    how many of them (the first ones) cast shadows, 0 to --lights
                     (default: all). Past 5, multiview's 32-bit view mask is full
                     and the shadow pass falls back to a pass per cube face
--no-multiview       render the 6 shadow faces in 6 passes, not 1
--no-culling         draw every instance, not only those the camera or a
                     shadow face can see (frustum culling never changes pixels;
                     --stats reports how many draws it saved)
--no-transparent-shadows  transparent objects cast no shadow at all
--no-shadow-softening     frosted materials cast sharp-edged shadows
--frost-radius N     scatter width at full frosting, in shadow texels (default 40;
                     clamped up to 2x the PCF kernel, 0 or less means off)
--hdr                present in an HDR colour space if the surface offers one
--camera X,Y,Z       start the camera here, still, instead of orbiting
--look-at X,Y,Z      point the camera faces (default 0,3,0, the orbit's target)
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
--stats              report average GPU time per pass, and steady-state frame
                     time, on exit
--bench-repeat N     benchmarking: render each frame's shadow and scene passes N
                     times, so the GPU stays saturated; --stats divides by N
                     (see docs/performance.md)
--no-vsync           prefer IMMEDIATE present mode
--validation         force validation layers on (with synchronization checks)
--no-validation      force validation layers off
--no-sync-validation validation without the synchronization checks
--gpu-validation     add GPU-assisted validation (implies --validation; not
                     through MoltenVK, where it is skipped with a warning)
--strict-validation  validation on, print the error count on exit, and exit 1
                     if the layer reported any error or could not be loaded
--frames N           render N frames then exit (fixed 60Hz timestep)
--screenshot FILE    write the final frame as a 24-bit BMP
```

The scene is fully deterministic for a given `--seed`, and `--frames` switches to
a fixed timestep *and* ignores keyboard/mouse input (other than Escape), so
`--frames N --screenshot out.bmp` reproduces the same image every run — a stray
keypress landing on the window cannot perturb the capture. That combination also doubles as a non-interactive smoke test:

```bash
./build/vulkan_shadow_demo --strict-validation --frames 60 --screenshot out.bmp
```

On macOS the loader finds the Homebrew layer's manifest but not its library;
add `DYLD_LIBRARY_PATH=/opt/homebrew/lib` in front.

## Camera

By default the camera orbits the origin, 58 m out and 22 m up, facing a point
3 m above the ground, and the first movement or look input takes over from
wherever it has got to. `--camera X,Y,Z` replaces the orbit with a fixed start:
the camera sits at that point, faces `--look-at` (or the orbit's target when
that is absent) and holds still until you move it. `--look-at` on its own keeps
the orbit and changes only what it faces. `R` returns to whichever start was
given.

A fixed start is what makes a capture of a model framable, since the orbit
puts the camera wherever the frame count leaves it:

```bash
./build/vulkan_shadow_demo --scene sponza --camera 42,9,0 --look-at -40,13,0 \
    --exposure 2.4 --no-ui --frames 450 --screenshot sponza.bmp
```

The frame count still matters there, because it moves the lights. Both points
are in world metres, Y up. The height has to be at least 0.6, the ground clamp
that manual movement applies, or the first frame would lift the camera and the
capture would not be the view asked for; the two points also have to differ.
