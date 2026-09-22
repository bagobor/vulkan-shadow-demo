# Click-to-pick with a live material tree, built on retained scene identity

Design iteration for the object picker and live material editor.

Ranked designs: data-model (23/30), minimal-diff (22.5/30), gpu-id-pass (22/30), ux-first (22/30)

## Decision

A left click inside the ImGui frame casts a CPU ray through the scene's own vertex and index buffers and returns the authored object under the cursor; a second ImGui window then lists that object's materials as a collapsible tree whose sliders write straight into the flattened instance arrays. The "data-model" angle won because identity, not picking, is the hard part: `buildScene` flattens objects into mesh/texture-set-keyed batches and throws authorship away, so an ID attachment or a depth readback would still have to solve the same lookup afterwards while additionally fighting 4x MSAA with no integer resolve and `depthTarget_` created with `DEPTH_STENCIL_ATTACHMENT` usage only and `storeOp = DONT_CARE`. Two grafts from the other angles survive: the single shared material-to-instance funnel, so build-time and edit-time clamps cannot drift, and the retained `shadowIndexOf` map that `scene.cpp:452-463` already computes in full and then discards, which is the only thing that keeps a transparent caster's `surfaceTransmittance` in step with the receiver's `selfTransmittance`. Against the reviewed draft this version fixes four real defects and drops one unnecessary change: `FrameResources::instancesDirty` now starts `true` (without it every UI run binds never-written host-visible memory into three passes), the object-space ray direction is explicitly left unnormalised so `t` stays comparable across instances scaled from 1 to 220, `materialGiven` model objects collapse to one material instead of masquerading as the model's, and the frost gate reads both `usesRefraction()` and `usesShadowSoftening()` rather than one latch. The camera no longer stops orbiting on a pick, which removes the `camera.hpp` change entirely.

## Picking

A CPU raycast in new `src/picking.{hpp,cpp}`, with no GPU involvement. `SceneData::vertices` and `indices` are never freed - `renderer.cpp:1167-1168` frees only decoded texture pixels - so the geometry the GPU draws is still in RAM and is authoritative. The click is serviced inside the existing ImGui block (`app.cpp:442-448`), between `ImGui::NewFrame()` and `drawUi()`, on `ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !ImGui::GetIO().WantCaptureMouse && !looking_ && config_.frameLimit == 0`. This is deliberately not a `glfwSetMouseButtonCallback` and not a `pollInput()` change. It gets four things for free that the callback route does not: ImGui's own press-edge detection, so no `leftWasDown_` member and no edge bookkeeping to forget on the capture path; a `WantCaptureMouse` that is current for this frame rather than the one-frame-stale value `pollInput()` reads at `app.cpp:342-350`; `io.MousePos` and `io.DisplaySize`, which are the cursor and the window in the same units; and the fact that the block is gated on `renderer_->usesUi()`, so a run with no panel does no picking at all. The `frameLimit` guard mirrors `keyCallback`'s at `app.cpp:258-260` and is required, because a plain `--frames N` run keeps the UI on purpose (`app.cpp:65-69`). `!looking_` matters because a right-drag sets `GLFW_CURSOR_DISABLED` and `MousePos` stops being a screen position. NDC is `2 * io.MousePos / io.DisplaySize - 1`, in points, with no y flip: GLFW reports y downward and `camera.cpp:76-78` already applies `proj[1][1] *= -1.0f`, so Vulkan clip-space y is downward too and the two agree. The scene-semantics critique's suggestion to divide by `glfwGetFramebufferSize` instead is wrong and would halve every coordinate on this display: `glfwGetCursorPos` (`app.cpp:361-362`) returns points while `glfwGetFramebufferSize` (`app.cpp:88-90`) returns pixels, measured 2x apart here. Dividing points by points is what makes the Retina ratio cancel. `cameraRay` unprojects that NDC point through `glm::inverse(proj * view)` at clip z = 0 and z = 1, correct because `GLM_FORCE_DEPTH_ZERO_TO_ONE` is set at `vk_common.hpp:4`. `view` and `proj` are recomputed in `servicePick` exactly as `app.cpp:452-453` will recompute them a few lines later, so the ray is aimed at the frame about to be drawn. `pickScene` then walks `SceneData::pickables`; for each, it reads the instance's live model matrix out of `opaqueInstances[i].model` or `transparentInstances[i].data.model` - never a cached copy, so `applySceneAnimation` keeps the watch's seconds hand pickable where it is actually drawn - inverts it, and transforms the ray. The object-space direction is `glm::mat3(inverse) * ray.direction` and is deliberately NOT renormalised: an unnormalised direction keeps `t` in world units, and Moller-Trumbore does not need a unit direction. Renormalising would be a real bug, not a nicety - `default.json:22` scales the plane by `[220, 1, 220]` and its spheres by `[7,7,7]`, so a sphere at world t=100 would report t≈14.3 and beat a box at world t=30. Each mesh is then rejected against `SceneData::meshBounds[mesh]`, inflated at test time by 1e-4 in each axis and tested with the clamped slab form (`tmin = max(tmin, min(min(t1,t2), tmax))`), because `makePlane` (`scene.cpp:45-51`) puts all four corners at y = 0, so the ground plane - the largest click target in all six shipped scenes - has a zero-thickness box that a naive slab test drops on a NaN comparison. Surviving meshes are walked triangle by triangle as `vertices[range.vertexOffset + indices[range.firstIndex + i]]`; dropping `vertexOffset` silently picks another mesh's triangles, which is the same CPU-side offset `recordOpaque` passes at `renderer.cpp:2322` and which `scene.hpp:248-249` explains. Nearest positive world-space t wins; transparent instances are hit-testable like any other. Worst measured case is `textured.json` at 115,468 triangles, single-threaded, once per click. The camera is left alone: the draft called `camera_.takeManualControl()`, which does not compile because it is private at `camera.hpp:27` - the critique was right - but the fix is to drop it rather than widen the class. Freezing the auto-orbit as a side effect of a click is surprising, and picking does not need it: each click re-picks against the current view, and the selection is an index that survives any camera motion.

## Identity

`SceneData` gains four retained tables that `buildScene` fills while flattening, mirroring the `PendingAnimated` precedent at `scene.cpp:350-356` of recording a slot and fixing the index up after grouping. `objects` holds one `SceneObjectInfo` per authored `SceneObject`, with a display name from the model path stem or `primitiveName()`, and its material indices. `materials` holds one `SceneMaterial` per (object, material) group, carrying a name, its texture set, the editable `Material`, a latched `transparent` flag, and three index lists naming every row of `opaqueInstances`, `transparentInstances` and `transparentShadowInstances` that came from it. `pickables` is one `PickableInstance` per drawable instance - mesh id, owning object, owning material, and the two array indices - carrying no model matrix precisely so an animated instance cannot go stale. `meshBounds` is one object-space AABB per `MeshId`, accumulated in `appendMesh` (`scene.cpp:242-252`), which is also why it stays index-aligned with `meshes`: the fullscreen triangle is pushed straight into `scene.vertices` at `scene.cpp:262-266` and never goes through `appendMesh`, so it produces no phantom entry. The grouping rule has three cases, and the draft got the third wrong. A primitive object is one material. A model object with `materialGiven` is ALSO one material, because `scene.cpp:411-415` places every part with `object.material` and texture set 0 and `scene.hpp:138-141` says the scene file wins for every part - grouping such an object by glTF material, as the draft did, would give `models.json`'s jade monument two nodes named `stone` and `brass` both holding jade's values, independently editable into a state the scene file cannot express. A model object without an override groups by glTF material index, not by part: ChronographWatch has fourteen parts but twelve materials, because `gltf_loader.cpp:491-493` keys on `{animated ? node : -1, primitive.material}` and the animated seconds hand splits `Hand Plastic` and `Hand Metal` across nodes. Names come from two sources that both already exist and are both thrown away one frame too early. `GltfPart` gains `name` and `materialIndex`; `cgltf_material::name` is parsed by cgltf and never read here (the only `->name` reads in `gltf_loader.cpp` are lines 177 and 288), and `primitive.material` is legitimately null for glTF's default material, so `materialIndex` uses -1 as its sentinel and the name falls back to `material N` or `default`. `SceneObject` gains `materialName`, filled by `resolveMaterial` (`scene_file.cpp:100-118`), which already knows the library key and currently returns only the value; this needs no scene-file schema change and no edit to any shipped asset, unlike the object `"name"` key the draft rejected. It matters because only two of the six shipped scenes place a model at all - without it, every node in `default.json`, `frosted.json`, `materials.json` and `transparency.json` would read `material 0`, and those files already name `concrete`, `steel`, `glass`, `roseFrost`, `clear`, `hazy`, `milky` and eighteen others. Inline material objects have no name and fall back to `material`. `readScatter` (`scene_file.cpp:225-234`) carries a parallel name vector for its palette. Two placements of the same model file get separate `SceneMaterial` entries even though they share a `textureSet`, because their instances are distinct rows: editing one placement does not disturb the other.

## Mutation

Edits flow through one function, `Renderer::editMaterial(uint32_t, const Material&)`, which stores the new values into `scene_.materials[i].material`, calls `applyMaterialToInstance` for every index in all three lists, and calls `markInstancesDirty()`. `toInstance` is promoted out of the anonymous namespace at `scene.cpp:162-174`, declared in `scene.hpp`, and refactored to set `model` and `surface.w` (the grid flag) and then delegate to `applyMaterialToInstance` - the draft claimed a single funnel while describing two functions that would each carry the clamps, which the implementability critique correctly called decoration. `applyMaterialToInstance` writes `color` (rgb plus `1 - clamp(transparency)`), `surface.x`, `surface.y` and `blur` individually. It must not assign `surface` as a whole vec4: `.w` is the grid flag and the ground plane sets `"grid": true` in all six shipped scenes, and `.z` is the unlit marker the light cubes use. It also never touches `model`, which belongs to `applySceneAnimation`; stamping a build-time transform back would pin an animated part in place. Getting the bytes to the GPU needs no new Vulkan machinery. `frame.transparentInstances` is already rewritten from `scene_.transparentInstances[...].data` every frame at `renderer.cpp:2198-2201` for the camera sort, so transparent scene-pass edits are live for free. The other two arrays are static device-local uploads, so the per-frame host-visible allocation predicate at `renderer.cpp:1857` widens from `scene_.hasAnimation()` to `scene_.hasAnimation() || config_.ui`, `FrameResources` gains `bool instancesDirty = true`, and the re-upload at `renderer.cpp:2209` becomes `if (applySceneAnimation(scene_, frameContext.animationTime) | frame.instancesDirty)` - an OR, not a replacement, or an animated scene freezes after two frames - with `frame.instancesDirty = false` after the memcpys. The initialiser is load-bearing and both the gpu-hazards and scene-semantics critiques were right that the draft omitted it. `animatedOpaque_` and `animatedShadow_` are assigned unconditionally at `renderer.cpp:2207-2208`, before the upload condition; `Device::createBuffer` (`device.cpp:393-418`) only allocates and maps and never writes; and `applySceneAnimation` returns false immediately on a still scene (`scene.cpp:200`). So with `instancesDirty` defaulting false, every still scene with the panel on would bind never-written memory into three passes - `recordOpaque` from `recordShadowPass` at `renderer.cpp:2275`, from the depth prepass at `:2579` and from the scene pass at `:2587`, plus `recordShadowTransmittance` at `:2394` - and the shadow cubemap would be built from garbage while `frame.transparentInstances` stayed correct, which is exactly the caster/receiver disagreement the whole design exists to prevent. `markInstancesDirty()` sets the flag on all `kFramesInFlight` frames; each frame clears its own. It must be a per-frame bool and not a countdown, because `drawFrame` returns early on `VK_ERROR_OUT_OF_DATE_KHR` at `renderer.cpp:2900-2906` before `updateUniforms` and without advancing `currentFrame_` at `:2996`, so a counter can be spent twice on one frame index and lose an edit during a resize; `recreateSwapchain` (`renderer.cpp:2103-2112`) does not recreate `FrameResources`, so the flag and the buffer contents survive. `recordOpaque` at `:2302` and `recordShadowTransmittance` at `:2394` already select `animatedX_ ? animatedX_ : static`, so no record function changes. Writes land in `updateUniforms` after `vkWaitForFences(frame.inFlight)` at `:2896`, into per-frame `HOST_VISIBLE|HOST_COHERENT` memory whose visibility `vkQueueSubmit` guarantees: zero new barriers, consistent with a codebase containing no `VkBufferMemoryBarrier` at all. Nothing shared between frames in flight is ever written, so the descriptor pool's zero headroom at `renderer.cpp:1058-1059` and its missing `FREE_DESCRIPTOR_SET_BIT` never come into it, and `materialUniformBuffer_` stays read-only. `config_.ui` is forced false for screenshot and `--stats` runs at `app.cpp:65-69`, before the Renderer is constructed, so those runs allocate nothing extra and keep the single `createDeviceLocalBuffer` path.

## UI

A second ImGui window drawn by a new `App::drawSelectionUi()`, called from `drawUi()` and shown only while `selectedObject_ >= 0`, positioned top-right on first use. Keeping it out of `Scene controls` matters: the watch contributes twelve tree nodes, which would swamp a panel that already holds ambient, exposure, animation and scene loading, and `imgui.ini` records that panel at 323x599 already. Its `Begin()` title is the fixed string `Selection`, never the object's name: ImGui keys saved geometry on the title, so a per-object title would mint an ini entry per click. The object name goes in the body's first line, with its index, since `default.json` has 170 scattered boxes all called `box`. The body is one `ImGui::TreeNodeEx` per entry of `SceneObjectInfo::materials`, labelled with the material name and suffixed `(transparent)` where `SceneMaterial::transparent` is set, each wrapped in `PushID(index)` because twelve nodes share widget labels. On the frame a pick lands, `SetNextItemOpen(true, ImGuiCond_Always)` opens the node the ray actually hit - `PickHit` already carries `material`, and the draft computed it and then opened "the first node" instead; `ImGuiCond_Once` would be wrong here because it fires once per session, not once per selection. `Renderer::scene()` is const (`renderer.hpp:149`), so every widget is copy-and-commit: `Material edited = m.material; if (ImGui::SliderFloat(...)) renderer_->editMaterial(i, edited);` - the widgets cannot bind to the live struct. Inside each node: `ColorEdit3("Albedo", ImGuiColorEditFlags_Float)`, matching the linear-colour convention at `app.cpp:281-283` but without `_HDR`, since albedo is bounded; `SliderFloat("Metallic", 0..1)`; and `SliderFloat("Roughness", 0.02..1)`, whose lower bound is the CPU clamp, with a tooltip noting the shader floors it again at 0.03 (`demo.slang:634`) so the last sliver is intentionally inert. Two controls are shown disabled with tooltips rather than hidden, because hiding them leaves the panel silently incomplete. `Transparency` is disabled permanently: it crosses `Material::isTransparent()`'s 0.001 threshold, which decides array membership, batch keys and whether a transmittance pass is built at all, none of which can change between frames. `Frost` is enabled only when `SceneMaterial::transparent && (renderer_->usesRefraction() || renderer_->usesShadowSoftening())`, and this is the correction both critiques converged on. The draft gated on refraction alone and would have lied twice: `useScatter_` is latched independently at `renderer.cpp:412-446` from `useTransmittance_ && config_.shadowSoftening && any_of(blur > 0)` with three further degrade paths, while `useRefraction_` is latched at `:452-461` from `config_.refraction && any_of(blur > 0)`, so `--no-refraction` leaves blur live on the shadow side while the draft greyed it out, and `--no-shadow-softening` leaves it dead there while the draft enabled it. The `transparent &&` half is equally necessary: `toInstance` writes `isBlurred() ? blur : 0`, and `isBlurred()` requires transparency, so on an opaque material the slider would set a value the funnel immediately zeroes - eleven of the watch's twelve nodes. The tooltip names whichever half is dead. Note the gate is on the scene-level latches, not on this material's authored blur: a clear glass in a scene that contains some frosted material really can be made frosty live, because `recordTransparent` picks the pipeline per instance at `renderer.cpp:2364` and the frosted-caster shadow pipeline reads blur per instance too. Also new: the draft's `refractionActive()` is deleted. `renderer.hpp:125-126` already has `usesRefraction()` and `:123-124` already has `usesShadowSoftening()`, in the family of accessors the startup banner prints - the implementability critique was right, and declaring a third synonym would have been noise. `Scene controls` gains one `Selected: <name> #<index>` / `Selected: none` line so there is feedback when the Selection window is scrolled away. Clicking empty space clears the selection; `App::loadScene` clears it too, or the index would address a retired `SceneData`.

## Invariants

toInstance and applyMaterialToInstance are the only writers of an InstanceData's colour, surface.x/.y and blur, and toInstance reaches the material only through applyMaterialToInstance, so the 0.02 roughness floor, the 1 - transparency alpha inversion and the isBlurred() blur gate exist exactly once. Neither ever writes InstanceData::model, which belongs to applySceneAnimation - which is why PickableInstance stores indices rather than a matrix. Neither ever assigns the whole surface vector: .z is the unlit marker and .w is the grid flag, and the ground plane in all six shipped scenes sets grid. A transparent instance and its shadow-pass twin always receive byte-identical data, because transparentIndices[k] and transparentShadowIndices[k] are written in the same loop iteration; this is the shadow self-transmittance invariant, and breaking it makes glass shadow itself. Material::transparency never changes at runtime: it decides isTransparent(), which decides array membership, batch keys, and whether a shadow-transmittance pass is built at all. Blur is editable only where the scene-level latches - useScatter_ and useRefraction_, both fixed at construction - already made some pipeline read it, and only on a transparent material, because the funnel zeroes blur on an opaque one. BatchKey is {MeshId, textureSet, variantScope} and no material edit touches any of the three, so opaqueBatches and transparentShadowBatches stay valid across any edit. Selecting a material variant does write a batch's textureSet, which is why the key grew its third member: scope is the placement that owns the dropdown, so a batch is only ever re-pointed by the object whose parts are all of its instances. It changes which descriptor set that draw binds, never which instances the draw covers, so every index into opaqueInstances survives it too. Nothing shared between the two frames in flight is ever written after construction - not opaqueInstanceBuffer_, not transparentShadowInstanceBuffer_, not materialUniformBuffer_, not any descriptor set - which is what makes the whole mutation path barrier-free and keeps the zero-headroom descriptor pool a non-issue. Every per-frame instance buffer that exists is uploaded before its frame's first submission, which is what instancesDirty starting true buys. selectedObject_, selectedMaterial_ and every retained index are valid only against the SceneData that produced them, so loadScene clears the selection before the swap. And a run with config_.ui == false allocates no per-frame instance buffers, does no picking, and takes the original single-upload path unchanged, which is what keeps screenshot and --stats runs reproducible.

## Deliberately out of scope

No selection outline or highlight pipeline. Drawing one means a new pipeline in the last scene pass, and sceneRenderPass_ gains a depth-only subpass under --depth-prepass while refractRenderPass_ never does, so the two are render-pass incompatible and it would need the same conditional rebuild transparentPipeline_ already carries at renderer.cpp:1598-1606, plus a depth bias against z-fighting and a fillModeNonSolid probe with the house note:-and-degrade fallback. Three failure modes for a demo whose scenes hold between three and 195 authored objects and where naming the selection is sufficient feedback. No MaterialUniforms editing, so emissive, normalScale and occlusionStrength stay fixed: the descriptor pool is sized exactly maxSets = kFramesInFlight * 2 + materialSetCount with no FREE_DESCRIPTOR_SET_BIT, and the alternative of committing on IsItemDeactivatedAfterEdit with a device waitIdle puts a stall in a demo that measures its own frame times. No per-instance emissive slider either, even though InstanceData::surface.z is plumbed to the shader, because Material has no emissive field and adding one obliges materialFrom() to read glTF's emissive factor, which would change how every shipped scene renders. No transparency editing. No editing of the shared texture side at all: textureSets[0] is used by every built-in primitive, every scene-file material, every materialGiven model part and four of the watch's twelve materials, so a write through it would touch the ground plane in every scene. The light-marker cubes are not pickable and are not listed - they live in frame.lightMarker, never in SceneData, which is also why drawnInstanceCount() is instanceCount() + 1. No picking at all when the panel is off, since the whole path lives inside the block gated on usesUi(). No transform editing, no gizmo, no adding or deleting objects, no saving edits back to a scene file, no multi-select, no marquee, no hover highlight, no undo. Picking stays single-threaded and unaccelerated - no BVH - because a linear pass over 115,468 triangles once per click on an otherwise idle frame is imperceptible. One known rough edge, stated rather than fixed: WantCaptureMouse is computed in NewFrame from the previous frame's hover state, so a click made in the same frame the cursor leaves the panel is swallowed. One frame at 60 Hz, and the alternative is to duplicate ImGui's hit-testing.

## New types

```cpp
// ---------------------------------------------------------- scene.hpp additions

// An object-space bounding box per mesh, so the picker can reject most of a
// scene without touching a triangle. Accumulated while the geometry is
// appended, which is the only moment it is grouped by mesh anyway.
//
// Some of these are flat: the plane primitive is a quad at y = 0, so its box
// has no thickness at all. The picker inflates by an epsilon before testing
// rather than fattening them here, because the bounds themselves are true.
struct MeshBounds {
    glm::vec3 min{0.0f};
    glm::vec3 max{0.0f};
};

// One material as the UI sees it: a name to show, the values to edit, and
// every place those values have to be written back to.
//
// The three index lists are the point of this struct. Flattening scatters one
// authored material across up to three arrays - the opaque batch array, the
// camera-sorted transparent array, and the primitive-grouped copy of that
// array the shadow pass reads - and buildScene() is the last moment anything
// knows they belong together.
struct SceneMaterial {
    // The scene file's library key, or the glTF material's own name. Empty
    // only for an inline material object, which has no name to give.
    std::string name;
    uint32_t    textureSet = 0;  // index into SceneData::textureSets
    Material    material;        // authoritative after an edit
    // True when this material's transparency put its instances in the
    // transparent array. Latched at build: crossing the 0.001 threshold at
    // runtime would change array membership, batch keys and whether a
    // transmittance pass exists at all, so the UI disables that slider.
    bool        transparent = false;

    std::vector<uint32_t> opaqueIndices;
    // Parallel: transparentIndices[k] and transparentShadowIndices[k] are the
    // same surface seen by the scene pass and by the shadow pass. They must
    // always receive identical bytes - the caster writes
    // surfaceTransmittance(color.rgb, color.a) and the receiver divides its
    // own selfTransmittance back out, so any disagreement shows up as a
    // surface shadowing itself.
    std::vector<uint32_t> transparentIndices;
    std::vector<uint32_t> transparentShadowIndices;
};

// One authored SceneObject, kept so a click can name what it hit. buildScene()
// groups instances by mesh and texture set and loses this; the picker needs it
// back and nothing else does.
struct SceneObjectInfo {
    std::string name;  // model path stem, or the primitive's name

    // Indices into SceneData::materials. A primitive has exactly one. A model
    // has one per glTF material - the watch has fourteen parts but twelve
    // materials, because its animated seconds hand splits Hand Plastic and
    // Hand Metal across nodes - unless the scene file gave the object a
    // material, which replaces the model's for every part, and then it has one
    // as well.
    std::vector<uint32_t> materials;
};

// One drawable instance. Deliberately carries no model matrix: an animated
// instance's transform is rewritten every frame by applySceneAnimation(), so
// the picker reads it back through the indices below and cannot test a stale
// pose. The light-marker cubes are not here and are not pickable - they live
// in a per-frame buffer of the renderer's own, never in SceneData.
struct PickableInstance {
    MeshId   mesh     = 0;
    uint32_t object   = 0;  // index into SceneData::objects
    uint32_t material = 0;  // index into SceneData::materials
    // Exactly one is set; the other stays -1.
    int32_t  opaqueIndex      = -1;
    int32_t  transparentIndex = -1;
};

// ...added to SceneData:
//
//     std::vector<MeshBounds>       meshBounds;  // indexed by MeshId
//     std::vector<SceneObjectInfo>  objects;
//     std::vector<SceneMaterial>    materials;
//     std::vector<PickableInstance> pickables;
//
// ...and added to SceneObject:
//
//     // The scene file's material library key, empty for an inline material.
//     // Carried only so the UI has something to call it.
//     std::string materialName;
//
// ...and objectCount() becomes instanceCount(), because it always counted
// instances and there is now a real object count to confuse it with.

// The live model matrix of a pickable, whichever array it lives in.
const glm::mat4& instanceModel(const SceneData& scene, const PickableInstance& pickable);

// The one place a Material becomes instance bytes. buildScene() reaches it
// through toInstance() while flattening and the UI reaches it directly after
// an edit, so the roughness floor, the transparency-to-alpha inversion and the
// blur gate exist once and cannot drift.
//
// Writes color, surface.x, surface.y and blur, and nothing else. surface.z is
// the unlit marker flag and surface.w is the grid flag, so this must set the
// components it owns rather than assign the vector - the ground plane in every
// shipped scene sets grid, and assigning would erase it.
void applyMaterialToInstance(const Material& material, InstanceData& instance);

// Placement and presentation, then the material through the funnel above.
InstanceData toInstance(const SceneObject& object);

// ------------------------------------------------------------------ picking.hpp

// A world-space ray. The direction is normalised here and deliberately NOT
// renormalised after being transformed into an instance's object space:
// glm::mat3(inverse(model)) * direction keeps t in world units, which is what
// makes hits comparable between a box at scale 1 and a plane at scale 220.
// Moller-Trumbore needs no unit direction, so there is nothing to gain by it.
struct PickRay {
    glm::vec3 origin{0.0f};
    glm::vec3 direction{0.0f, 0.0f, -1.0f};
};

struct PickHit {
    int32_t object   = -1;  // index into SceneData::objects, -1 for a miss
    int32_t material = -1;  // index into SceneData::materials, so the UI can
                            // open the node the ray actually hit
    float   distance = 0.0f;
    explicit operator bool() const { return object >= 0; }
};

// `ndc` is the cursor in [-1,1] with y pointing DOWN, which is both what GLFW
// and ImGui report and what Vulkan clip space uses once camera.cpp has applied
// its proj[1][1] flip - so there is no y inversion here, and none is missing.
// Taking normalised coordinates rather than pixels is what keeps the picker
// indifferent to the 2x ratio between window points and framebuffer pixels:
// the cursor and the window it is measured against are both in points, so the
// ratio cancels before it ever arrives.
PickRay cameraRay(const glm::mat4& view, const glm::mat4& projection, glm::vec2 ndc);

// Nearest triangle the ray meets, over the same vertex and index data the GPU
// draws - geometry is never freed after upload, so this is the authoritative
// copy rather than a shadow of one that might have gone stale.
PickHit pickScene(const SceneData& scene, const PickRay& ray);

// ------------------------------------------------------------ renderer.hpp additions

// In FrameResources, beside the two per-frame instance copies:
//
//     // Starts true: the buffers above are allocated but never written, so
//     // every frame in flight has to upload once before its first submission
//     // or the opaque pass, the depth prepass and the shadow pass all fetch
//     // undefined memory. Cleared after the upload, set again by an edit.
//     bool instancesDirty = true;

// Replaces one material's editable values and re-stamps every instance that
// uses it. The only mutation path the UI has, and single on purpose: it is
// what guarantees a transparent surface's shadow-pass copy is rewritten in the
// same breath as its scene-pass copy.
void editMaterial(uint32_t materialIndex, const Material& value);

// Marks the two otherwise-static instance buffers for re-upload on every frame
// in flight. A flag per frame rather than a countdown: drawFrame() returns
// early on an out-of-date swapchain before updateUniforms() and without
// advancing currentFrame_, so a counter can be spent twice on one frame index
// and silently drop an edit made while the window is being resized.
void markInstancesDirty();
```

## File changes

- **`src/scene.hpp`** (~95 lines) — Add MeshBounds, SceneMaterial, SceneObjectInfo and PickableInstance; add meshBounds/objects/materials/pickables to SceneData; add materialName to SceneObject; declare toInstance, applyMaterialToInstance and instanceModel as free functions; rename objectCount() to instanceCount().
- **`src/scene.cpp`** (~170 lines) — Move toInstance out of the anonymous namespace and split applyMaterialToInstance out of it so the clamps live once; accumulate object-space AABBs in appendMesh; give LoadedModel parallel materialIndex and name vectors and fill them in modelFor; have place() take an object index and a material index and record a PendingPickable; group materials per object (one for a primitive, one for a materialGiven model, one per glTF material otherwise); after batching, resolve pickable opaque indices and populate SceneMaterial's three index lists, writing the already-computed shadowIndexOf into transparentShadowIndices for every transparent instance rather than only the animated ones.
- **`src/picking.hpp`** (~50 lines) — New. PickRay, PickHit, cameraRay() and pickScene() declarations, with the unnormalised-direction and NDC-units contracts stated in comments.
- **`src/picking.cpp`** (~150 lines) — New. Inverse view-projection unprojection at clip z 0 and 1; per-instance object-space ray transform with the direction left unnormalised; epsilon-inflated clamped-slab AABB reject; Moller-Trumbore over vertices[vertexOffset + indices[firstIndex + i]]; nearest positive t wins.
- **`src/gltf_loader.hpp`** (~8 lines) — Add std::string name and int32_t materialIndex (-1 for glTF's default material) to GltfPart.
- **`src/gltf_loader.cpp`** (~20 lines) — Where the part is created (~line 495), fill materialIndex from the cgltf material's position in data->materials with -1 for null, and name from cgltf_material::name falling back to "material N" or "default".
- **`src/scene_file.cpp`** (~30 lines) — Give resolveMaterial an out-parameter for the library key it already looks up (empty for an inline object); set SceneObject::materialName in readObject, and carry a parallel palette-name vector through readScatter.
- **`src/renderer.hpp`** (~14 lines) — Add bool instancesDirty = true to FrameResources; declare editMaterial() and markInstancesDirty(). No new accessor - usesRefraction() and usesShadowSoftening() already exist at lines 123-126.
- **`src/renderer.cpp`** (~45 lines) — Widen the per-frame instance allocation predicate at line 1857 to scene_.hasAnimation() || config_.ui; OR frame.instancesDirty into the re-upload condition at line 2209 and clear it after the memcpys; implement editMaterial() and markInstancesDirty(); update the drawnInstanceCount()/instanceCount() rename.
- **`src/app.hpp`** (~12 lines) — Add selectedObject_ and selectedMaterial_; declare servicePick() and drawSelectionUi().
- **`src/app.cpp`** (~140 lines) — Call servicePick() between ImGui::NewFrame() and drawUi() in the run loop; implement servicePick() (IsMouseClicked && !WantCaptureMouse && !looking_ && frameLimit == 0, NDC from io.MousePos/io.DisplaySize, cameraRay, pickScene, set or clear the selection); implement drawSelectionUi(); add the Selected: line to drawUi(); clear the selection in loadScene(); update the scene summary at lines 150-158 to print authored objects and instances separately, and updateWindowTitle at line 397 for the rename.
- **`CMakeLists.txt`** (~1 lines) — Add src/picking.cpp to the flat source list at lines 254-266.
- **`README.md`** (~55 lines) — Controls table: a left-click row, and the note that a click on the panel does not pick. The controls panel: the Selection window, why it is a second window, and the two deliberately disabled sliders with their reasons. Material model: which of the five fields are live at runtime and why transparency never is. Layout: src/picking.*.

## Build order

1. Retained identity, nothing reads it yet. Add MeshBounds, SceneMaterial, SceneObjectInfo and PickableInstance to scene.hpp, the four vectors to SceneData, materialName to SceneObject. Split toInstance into toInstance + applyMaterialToInstance and move both out of the anonymous namespace. Accumulate object-space AABBs in appendMesh. Add GltfPart::name and ::materialIndex. Give resolveMaterial its name out-parameter and thread it through readObject and readScatter. Have place() record object/material/pickable slots, group materials per object with the three cases (primitive, materialGiven model, glTF-material model), and after the batching loops resolve the pickable opaque indices and fill SceneMaterial's three index lists from the already-computed shadowIndexOf. Rename objectCount() to instanceCount() in the same step and update its three callers, and change the scene summary at app.cpp:150-158 to print authored objects and instances as separate numbers - doing the rename later would leave the summary printing '16 objects' and '3 objects' in the same block for three build steps. Nothing in the draw path moves, so every screenshot must still be byte-identical.
2. Picking with no UI beyond one line. Add src/picking.{hpp,cpp} and the CMakeLists entry. Implement cameraRay and pickScene, including the epsilon-inflated clamped slab test and the vertexOffset-relative index walk. Add selectedObject_ and selectedMaterial_ to App and App::servicePick(), called between ImGui::NewFrame() and drawUi(). Clear the selection in loadScene(). Show 'Selected: <name> #<n>' in the existing Scene controls panel. Checkable by clicking; no renderer change at all.
3. Read-only material tree. Add App::drawSelectionUi() and call it from drawUi(). One TreeNodeEx per entry of SceneObjectInfo::materials, wrapped in PushID, labelled with the material name and suffixed (transparent) where the flag is set, showing albedo, metallic, roughness and blur as text. Open the hit node with SetNextItemOpen(true, ImGuiCond_Always) on the frame a pick lands. Still no renderer change.
4. Live edits. Add bool instancesDirty = true to FrameResources, widen the allocation predicate at renderer.cpp:1857 to scene_.hasAnimation() || config_.ui, OR the flag into the re-upload condition at renderer.cpp:2209 and clear it after the memcpys. Implement Renderer::editMaterial and markInstancesDirty. Turn the tree's text into ColorEdit3 and SliderFloat with the copy-and-commit shape, calling editMaterial on change. Albedo, metallic and roughness go live on opaque and transparent objects alike.
5. Gating, honesty and docs. Disable Frost unless transparent && (usesRefraction() || usesShadowSoftening()), with a tooltip naming which half is dead. Disable Transparency permanently with a tooltip naming array membership and pass structure. Add the roughness-floor tooltip. Update the README's Controls table, The controls panel and Material model sections, and the Layout block.

## Verification

- Step 1: run --screenshot over default, materials, frosted, transparency, models and textured and diff the PNGs byte-for-byte against pre-change captures. Nothing in the draw path moved, so any difference is a bug.
- Step 1: the scene summary printed by loadScene (app.cpp:150-158, NOT the --stats block at app.cpp:485-499, which prints only GPU timings and which forces config_.ui = false anyway) must read 3 objects / 16 instances / 19 meshes / 115,468 triangles for textured, and 195 objects / 195 instances / 4 meshes for default. The watch must contribute 12 materials, not 14: fourteen means the grouping is still per-part and the animated seconds-hand split is being counted twice.
- Step 1: select-equivalent check on models.json - the jade monument placement must report ONE material named jade, while the three un-overridden placements each report two, stone and brass. Two jade-valued nodes called stone and brass means materialGiven was not special-cased.
- Step 2: click the ground plane in each of the six scenes. It must select every time. This is the check on the degenerate y = 0 AABB; a plane that never selects means the slab test is dropping a NaN comparison.
- Step 2: in default.json, click a scattered box that stands in front of a large sphere. The box must win. If the sphere wins, the object-space ray direction is being renormalised and t is no longer in world units.
- Step 2: click a box, the plane and the watch in turn and confirm the Selected: line names each; click empty sky and confirm it clears. Click on the Scene controls panel: no selection may change. Hold the right mouse button and left-click while orbiting: no selection may change. Confirm the camera keeps auto-orbiting after a pick - the selection is an index and must survive the camera moving.
- Step 2: with the watch animation playing, click the seconds hand where it is now. It must select; clicking where it stood at t = 0 must not. This proves the picker reads live matrices rather than cached ones.
- Step 3: select the watch and confirm twelve named nodes, with Glass Face marked (transparent). Select a materials.json sphere and confirm one node. Select a default.json box and confirm its node is named concrete, steel, copper, gold, paint or rubber rather than 'material 0'. Select a second object without closing the window and confirm the newly hit node opens - proof of ImGuiCond_Always over Once, and of PickHit::material being used rather than 'the first node'.
- Step 4, before anything else: with the panel on, load default.json and look at it. If the opaque scene is garbage or black, instancesDirty was left defaulting to false and three passes are fetching unwritten memory. This is the first thing to check after widening the allocation predicate, because the reproducible-capture runs cannot see it - --screenshot and --stats both force config_.ui = false, so the entire byte-diff matrix takes the old path.
- Step 4: prove the host-visible path is equivalent rather than assuming it. Temporarily force the allocation predicate to plain true in a local build, re-run all six --screenshot captures, and diff. Byte-identical output proves vertex fetch from HOST_VISIBLE|HOST_COHERENT yields the same floats as from DEVICE_LOCAL; then restore the predicate. This is the only runnable check on the config_.ui == true path, since a plain --frames run writes no file.
- Step 4: drag a bezel Roughness slider and hold the mouse still mid-drag. The highlight must change and then stay steady. A two-frame alternation means the dirty flag is a countdown rather than one bool per frame in flight.
- Step 4: in transparency.json, edit a transparent object's albedo and watch its cast shadow tint follow. The surface must not begin shading itself; self-shading means the shadow-pass copy was not written and the retained shadowIndexOf graft is wrong.
- Step 4: load textured.json, start the animation, then edit a material. Both must keep working - a frozen animation means the dirty flag replaced applySceneAnimation's return value instead of being OR-ed with it.
- Step 4: drag a slider continuously while resizing the window so the swapchain goes out of date mid-edit. The final slider value must be what is rendered once resizing stops.
- Step 5: open materials.json, which reports 'see-through blur: off', and confirm Frost is greyed on its transparent objects with a tooltip naming the reason, and greyed on every opaque one. Run frosted.json with --no-refraction and confirm Frost is still live because shadow softening still reads it; run it with --no-shadow-softening and confirm the same for refraction; run with both off and confirm it is greyed.
- Step 5: run the whole sequence under --validation and require a clean log. Then pick an object, load a different scene from the combo, and pick again: no crash, no stale Selection window, no out-of-range index.

## Open questions

- Whether editing a material on one placement of a model should affect the other placements of the same file. This design says no - each placement gets its own SceneMaterial - which is the intuitive behaviour but means models.json's four monuments can drift apart where a user might expect them to move together. The same question has a sharper form for scene-file library materials: default.json's 170 scattered boxes all draw from concrete, paint, steel and rubber, so with names now shown in the tree, editing 'concrete' on one box visibly does not move the other boxes named concrete. Forking per object is a deliberate choice; whether the panel should say so in a line of text is not settled.
- Whether to add an optional 'name' key to scene-file objects. Material names are now carried, but object names are still derived from the model path stem or the primitive name, so default.json shows 170 objects all called box, disambiguated only by index. A name key would read better but means touching checkKnownKeys at scene_file.cpp:164-166 and editing the shipped scenes to benefit.
- Whether the omitted selection outline is worth its cost after all. If it is wanted, the shape is settled: build it conditionally against refractRenderPass_ subpass 0 when useRefraction_, exactly as transparentPipeline_ does, apply a depth bias, and probe fillModeNonSolid with a note: to stderr and a silent skip, per the house pattern at renderer.cpp:412-461.
- Whether the ground plane should be pickable. It is the largest target in every scene and will absorb a fair number of clicks aimed past an object at the horizon. Excluding it is one line in pickScene but is a special case with no principled boundary.
