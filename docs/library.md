# Using the renderer in another project

Everything under `src/vsd/` builds as one static library, `vsd::render`: the
Vulkan device and swapchain, the renderer with its shadows, transparency,
frosted glass, HDR and depth of field, the scene builder, the glTF loader and a
builder for meshes made in code. The demo (`src/app.*`, `src/main.cpp`), its
ImGui panel and the browser build are users of that library, not part of it.

[`examples/mesh_viewer`](../examples/mesh_viewer/main.cpp) is a complete program
of about 250 lines that uses nothing else from this repository.

## Adding it to a CMake project

```cmake
include(FetchContent)
FetchContent_Declare(vsd
    GIT_REPOSITORY https://github.com/bagobor/vulkan-shadow-demo.git
    GIT_TAG        main)            # pin a commit for reproducible builds
FetchContent_MakeAvailable(vsd)     # or add_subdirectory(path/to/vulkan-shadow-demo)

add_executable(my_app main.cpp)
target_link_libraries(my_app PRIVATE vsd::render glfw)
vsd_copy_shaders(my_app)            # puts shaders/ next to the executable
```

Included as a subproject, it builds only the library and its compiled shaders:
the demo, the example and the tests are off (`VSD_BUILD_DEMO`,
`VSD_BUILD_EXAMPLES`, `VSD_BUILD_TESTS`), and neither GLFW nor Dear ImGui is
fetched. Bring your own windowing; GLFW is what the example uses. The library
needs the Vulkan SDK headers and loader, links `Vulkan::Vulkan` and `glm::glm`
publicly, and builds as C++23 while asking only C++20 of the code that
includes it. CMake 3.21 or newer. Slang is found or downloaded as for the demo
([building.md](building.md)).

Headers are included as `<vsd/renderer.hpp>`, `<vsd/model_builder.hpp>` and so
on; everything is in namespace `vsd`.

### Shaders at run time

The renderer loads `demo.spv`, `demo_single.spv` and their `.techniques`
manifests at construction. It looks, in order, in `Config::shaderDir` (and only
there, if set), `$VSD_SHADER_DIR`, the build tree it was compiled in,
`./shaders` and `./build/shaders`. `vsd_copy_shaders(target)` copies them to
`$<TARGET_FILE_DIR:target>/shaders` after every build; for an installed program
copy that folder and point `Config::shaderDir` at it.

## The pieces

| Class | Owns | Lifetime |
| --- | --- | --- |
| `vsd::Device` | instance, surface, physical and logical device, queues, command pool | the whole program |
| `vsd::Swapchain` | swapchain images and views | the window |
| `vsd::Renderer` | every pass, pipeline and buffer, and the scene's GPU copies | one scene |

Destroy them in reverse order. `~Renderer` waits for the GPU.

```cpp
vsd::Config config;
config.ui             = false;  // the library has no UI of its own
config.dynamicObjects = true;   // if you will move objects (see below)
config.lightCount = config.shadowLightCount = 2;

vsd::Device device(config, glfwInstanceExtensions,
                   [window](VkInstance instance) {
                       VkSurfaceKHR surface;
                       VK_CHECK(glfwCreateWindowSurface(instance, window, nullptr, &surface));
                       return surface;
                   });
vsd::Swapchain swapchain(device, framebufferExtent(), config.vsync, /*hdr*/ false);
vsd::Renderer  renderer(device, swapchain, config, vsd::buildScene("level", objects),
                        framebufferExtent);   // called again when the window resizes
```

`Device` takes a surface factory rather than a window, so it does not depend on
GLFW. Forward window resizes with `renderer.notifyResize()`.

### Each frame

```cpp
vsd::FrameContext frame;
frame.view      = camera.view();
frame.proj      = camera.projection(aspect);   // Vulkan clip space, Y flipped
frame.cameraPos = camera.position();
frame.lights[0] = {.position = {3, 8, 2}, .color = {1, 0.95f, 0.85f}, .intensity = 3};
frame.exposure  = 1.0f;
renderer.drawFrame(frame);                     // acquires, renders, presents
```

Only the first `Config::lightCount` lights are read, and the first
`Config::shadowLightCount` of them cast shadows (point lights, cube shadow
maps). Ambient light, exposure, the animation clock and depth of field settings
also arrive per frame. `vsd::Camera` is an optional orbit/fly camera; any
`view` and `proj` will do as long as `proj` has the Y flip
(`proj[1][1] *= -1`) and a 0..1 depth range (`GLM_FORCE_DEPTH_ZERO_TO_ONE`,
which `vsd/vk_common.hpp` defines).

## Scenes: meshes and materials

A scene is a list of `vsd::SceneObject`s turned into GPU-ready arrays by
`vsd::buildScene(name, objects)`. Each object is placed by its `model` matrix
and is one of:

- a built-in primitive: `primitive = vsd::Primitive::Box`, `Sphere`, `Cylinder`
  or `Plane`;
- a glTF 2.0 file: `modelPath = "assets/chair.glb"`, with its own materials and
  textures unless `materialGiven` is set;
- a mesh built in code: `mesh = builder.build()`.

Objects that name the same file, or hold the same `mesh` pointer, share one
upload of the geometry and textures.

### Materials

```cpp
vsd::Material m;
m.color        = {0.8f, 0.2f, 0.1f};  // linear base colour
m.metallic     = 0.0f;
m.roughness    = 0.4f;
m.transparency = 0.0f;                // > 0 goes through the transparent path
m.blur         = 0.0f;                // frosting, for transparent surfaces
```

Transparent surfaces cast coloured, partial shadows and, when blurred, soften
them and blur what is seen through them. Textures follow glTF's
metallic-roughness model: base colour, metallic-roughness, normal, occlusion and
emissive maps, each with its own sampler and UV set, and the material's numbers
multiply the maps.

### Meshes built in code

```cpp
vsd::ModelBuilder builder;
const int32_t image = builder.addImage(256, 256, rgbaPixels, "bricks");  // RGBA8
vsd::MaterialTextures maps;
maps.slots[vsd::MaterialTextures::BaseColor].image = image;
const uint32_t textured = builder.addTextureSet(maps);

vsd::computeNormals(vertices, indices);           // if you have none
builder.addPart(vertices, indices, material, textured, "brick wall");
builder.addPart(glassVertices, glassIndices, glass);  // untextured, transparent

vsd::SceneObject wall;
wall.mesh  = builder.build();       // std::shared_ptr<const vsd::Model>
wall.model = glm::translate(glm::mat4(1.0f), {0, 0, -5});
```

`vsd::Vertex` is a position, a normal and two UV sets (`uv.xy`, `uv.zw`). Indices
are a triangle list, wound counter-clockwise as seen from the front. A model
can have any number of parts, each with its own material and texture set; parts
sharing a texture set are drawn in one batch. The builder refuses (with
`std::invalid_argument`) an image of the wrong size, a texture set naming an
image it was not given, and indices that are not a triangle list or point past
the vertices.

A file can be loaded the same way and adjusted before placing it:
`auto model = std::make_shared<vsd::Model>(vsd::loadGltfFile(path));`.

## Changing things after construction

| Call | Does | Needs |
| --- | --- | --- |
| `renderer.setObjectTransform(object, matrix)` | moves object `object` (its index in the list given to `buildScene`), every part and shadow copy | `Config::dynamicObjects` (or `ui`, or an animated scene) |
| `renderer.editMaterial(index, material)` | changes one material's colour, metallic, roughness and blur; not transparency | per-frame instance buffers, as above; throws `std::logic_error` without them |
| `renderer.selectVariant(set, variant)` | switches a `KHR_materials_variants` set | as above, and throws the same way |
| `renderer.requestScreenshot(path)` | writes the next frame to a BMP | |
| `vsd::pickScene(scene, vsd::cameraRay(...))` | CPU raycast against what is drawn | |

What a scene contains decides which passes the renderer builds: transparency,
frosted glass and refraction each add passes only when some object needs them.
Adding or removing objects, or making an opaque material transparent, therefore
means building a new `Renderer` with a new `SceneData`; keep the `Device` and
`Swapchain`.

## Properties: editing by name

The library's editable types are described with
[cpp-props-nonintrusive](https://github.com/bagobor/cpp-props-nonintrusive)
(fetched with the library, target `props::props`), so a UI, a console or a
settings file can list, read and change their fields by name without code for
each type:

```cpp
#include "vsd/properties.hpp"

vsd::registerProperties();   // once; later calls do nothing
const props::property& p = props::registry::get<vsd::Material>("roughness");
p.set(&material, 0.25f);      // or p.set(&material, "0.25")

for (const props::property* q : vsd::orderedProperties<vsd::Material>()) {
    const vsd::PropertyAttributes a = vsd::propertyAttributes(*q);
    // a.label, a.min, a.max, a.help, a.fixed ... pick a widget
}
```

| Class name | Properties |
| --- | --- |
| `vsd::Material` | colour, metallic, roughness, transparency, frost (`blur`) |
| `vsd::LightState` | position, colour, intensity |
| `vsd::FrameContext` | ambient colour and intensity, exposure, animation time |
| `vsd::DofSettings` | the lens and bokeh controls |
| `vsd::Config` | the renderer settings; all `fixed=1` |

A class can also be found by its name, `props::registry::find("vsd::Config")`,
and bound to an object with `.bind(&config)`.

Each property carries an attribute string, `key=value;key=value`, parsed by
`vsd::propertyAttributes`:

| Key | Means |
| --- | --- |
| `label` | what to call it on screen (otherwise the field name) |
| `help` | a sentence for a tooltip |
| `min`, `max` | limits; with both, a slider |
| `step` | drag speed when there are not both limits |
| `format` | printf format, e.g. `%.2f m` |
| `log=1` | a logarithmic slider |
| `editor=color` | a `glm::vec3` that is a linear RGB colour |
| `hdr=1` | a colour that may exceed 1 |
| `fixed=1` | read when the `Renderer` is built; changing it later does nothing until a new one is made |
| `order` | position in a panel |

props itself lists a class's properties by name; `vsd::orderedProperties<T>()`
sorts them by `order`, which `registerProperties()` numbers in declaration
order. `glm::vec3` values are read and written in their own type
(`get<T, glm::vec3>`, `set(&object, glm::vec3{...})`); they have no text form.

### A Dear ImGui panel

[`src/vsd/imgui_properties.hpp`](../src/vsd/imgui_properties.hpp) builds Dear
ImGui widgets from those attributes. It is header-only and not part of
`vsd::render`, which has no UI; include it from code that already builds ImGui.

```cpp
#include "vsd/imgui_properties.hpp"

vsd::Material edited = renderer.scene().materials[index].material;
vsd::ui::PropertyEditOptions options;
options.lockFixed = true;   // grey out fixed=1 ones, with their help as the reason
if (vsd::ui::editProperties(edited, options)) renderer.editMaterial(index, edited);
```

`options.disabledReason` can grey out one property with a tooltip of your own;
the demo uses it for frost on a surface nothing in the run reads it from. Your
own classes work too: register them with `props::registry::class_<T>()` and the
same keys.

## Drawing on top: UI and debug overlays

```cpp
renderer.setOverlay([](VkCommandBuffer cmd) {
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cmd);
});
```

The overlay is recorded inside the final pass, after tonemapping and before
present, so it is neither tonemapped nor exposed. Pipelines it binds are built
against `renderer.overlayRenderPass()`, subpass 0, one sample. That pass belongs
to the renderer, so an overlay backend is initialised after creating a renderer
and shut down before destroying it; [`src/app.cpp`](../src/app.cpp)
(`startUiBackend` / `stopUiBackend`) does this for the demo's panel.

## Limits

- The renderer presents to its own swapchain. Rendering into an image you own,
  or into another engine's command buffer, is not supported yet.
- Vulkan 1.1, one graphics queue, one renderer per device at a time.
- Point lights only; at most `vsd::kMaxLights` (`frame_types.hpp`).
- The scene's material count and texture sets are fixed at construction.
