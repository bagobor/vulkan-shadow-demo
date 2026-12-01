# Scene files and the material model

## Scene files

A scene is a JSON document with three optional sections. `materials` names
reusable materials, `objects` places them, and `scatter` generates objects
procedurally — the demo's field of random boxes would be unreadable as 170
literal entries:

```json
{
  "materials": {
    "gold":  { "color": [1.0, 0.78, 0.34], "metallic": 1.0, "roughness": 0.22 },
    "glass": { "color": [0.6, 0.8, 0.88],  "roughness": 0.06, "transparency": 0.8 }
  },
  "objects": [
    { "primitive": "plane",    "material": "gold", "scale": [220, 1, 220], "grid": true },
    { "primitive": "cylinder", "material": "glass", "position": [0, 6, 0], "scale": [5, 12, 5] },
    { "primitive": "sphere",   "position": [8, 4, 0], "scale": [8, 8, 8],
      "material": { "color": [0.9, 0.2, 0.2], "metallic": 0.0, "roughness": 0.3 } }
  ],
  "scatter": [
    { "primitive": "box", "count": 170, "seed": 1337, "area": 95,
      "materials": ["gold", "glass"], "randomHue": true, "randomYaw": true,
      "scale": { "min": [0.9, 1.0, 0.9], "max": [4.0, 9.0, 4.0] } }
  ]
}
```

An object is a `primitive` or a `model`, placed by `position`, `rotation` and
`scale`, with an optional `material`, an optional `grid`, and — for a model whose
file declares them — an optional `variant`.

A `material` is either a name from the library or an inline object. Every field
is optional and defaults sensibly, but **unknown fields are rejected** — a
typo'd `"metalic"` would otherwise silently leave the surface a dielectric:

```
error: scene file: materials.m: unknown field "metalic"
       (allowed: color metallic roughness transparency blur)
```

JSON has no comments, so a `"//"` key is ignored anywhere, as is a bare string
inside an array — which is how the shipped scenes annotate themselves.

Seven scenes are included. Three are written in primitives alone: `default` (the
box field, plus material and transparency examples), `materials`, a clean sweep
of metallic, roughness and transparency, and `transparency`, which exercises
transparent objects casting and receiving shadows. `frosted` adds the see-through
blur to that last one. The remaining three place glTF files: `models` for their
geometry, `textured` for their maps as well, and `variants` for one file worn
four ways.

```bash
./build/vulkan_shadow_demo --scene materials
./build/vulkan_shadow_demo --scene transparency
```

## Material model

| field | meaning |
| --- | --- |
| `color` | base colour, linear. Albedo for dielectrics; reflectance tint for metals |
| `metallic` | 0 = dielectric (4% reflectance, coloured diffuse), 1 = metal (no diffuse, coloured reflection) |
| `roughness` | microfacet spread: 0 is a tight mirror highlight, 1 is fully matte |
| `transparency` | 0 = opaque; above 0 the object is alpha-blended and drawn in the sorted pass |
| `blur` | frosting: how much light passing *through* is scattered — it both softens the shadow and blurs the view through the surface. 0 = clear glass, 1 = fully diffused. Only meaningful with `transparency` above 0 |

Direct lighting is Cook-Torrance: GGX distribution, Smith geometry and Schlick
Fresnel. Ambient is a two-tone gradient standing in for an environment map — the
fog colour below the horizon and the sky colour above. It is crude, but without
*something* to reflect, metals have no diffuse response and would read as flat
dark blobs with roughness invisible.

`roughness` and `blur` are deliberately separate: one scatters what reflects
*off* the surface, the other what passes *through* it. Etched glass is usually
both a sharp mirror and a frosted window, and one number cannot say that.

Transparent objects cast partial, tinted, optionally soft-edged shadows — see
below.

Three of the five are editable at runtime from the Selection window: `color`,
`metallic` and `roughness`. `blur` joins them on a transparent material in a run
where something still reads it. `transparency` never does — it is what decided
the scene's array layout, batching and pass structure, and those are fixed when
the renderer is built. A variant switch writes all five at once and is bound by
the same rule, which is why a slot is latched transparent if *any* of its
variants is. All five reach an instance through one function,
`applyMaterialToInstance`, whether they arrive from a scene file at load or from
a slider mid-frame, so the roughness floor, the transparency-to-alpha inversion
and the blur gate exist once and cannot drift apart.
