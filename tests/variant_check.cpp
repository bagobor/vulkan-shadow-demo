// CPU checks for KHR_materials_variants: what buildScene() lays out for a file
// that declares variants, and what applySceneVariant() is allowed to change
// when one is selected.
//
// The switch is a per-frame operation rather than a rebuild, and that rests on
// invariants nothing else enforces: the instance arrays keep their shape, the
// batch keys keep theirs, and every variant's texture set already exists. Break
// one and the demo does not crash - it draws the wrong maps, or draws glass
// with depth writes, which is exactly the kind of wrong that survives a glance.
// So they are checked here rather than trusted.
//
// The model half needs the ChronographWatch sample, which is an optional
// download; without it those checks are skipped by name rather than silently
// passing. Runs every check, prints a FAIL line for each one that fails, and
// returns non-zero if any did.
#include "vsd/gltf_loader.hpp"
#include "vsd/scene.hpp"

#include <cstdio>
#include <exception>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

namespace {

int failures = 0;

// What CMakeLists.txt wires SKIP_RETURN_CODE to. A run that could not reach the
// optional model reports itself as skipped rather than passed, so a clean clone
// does not read as full coverage in ctest output.
constexpr int kSkipExitCode = 77;

void check(bool ok, const std::string& what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++failures;
    }
}

// A scene built by hand, so the switch logic can be checked without an asset.
// Two slots on one object: an opaque one that changes its texture set between
// variants, and one that is clear glass in variant 0 and frosted in variant 1.
vsd::SceneData twoSlotScene() {
    vsd::SceneData scene;
    scene.textureSets.resize(3);  // 0 untextured, 1 and 2 the variants' own

    vsd::SceneObjectInfo object;
    object.name       = "widget";
    object.materials  = {0, 1};
    object.variantSet = 0;
    scene.objects.push_back(object);

    vsd::Material opaqueA;
    opaqueA.color     = {1.0f, 0.0f, 0.0f};
    opaqueA.roughness = 0.4f;
    vsd::Material opaqueB;
    opaqueB.color     = {0.0f, 1.0f, 0.0f};
    opaqueB.roughness = 0.9f;

    vsd::Material clear;
    clear.transparency = 0.8f;
    vsd::Material frosted;
    frosted.transparency = 0.8f;
    frosted.blur         = 0.6f;

    // Slot 0: opaque in both variants, so its instance is in the opaque array
    // and its maps arrive through the batch.
    vsd::SceneMaterial first;
    first.name          = "shell";
    first.textureSet    = 1;
    first.material      = opaqueA;
    first.transparent   = false;
    first.opaqueIndices = {0};
    scene.materials.push_back(first);

    // Slot 1: transparent in both, so it is in the transparent array and its
    // shadow-pass copy, and carries its own texture set per instance.
    vsd::SceneMaterial second;
    second.name                     = "glass";
    second.textureSet               = 0;
    second.material                 = clear;
    second.transparent              = true;
    second.transparentIndices       = {0};
    second.transparentShadowIndices = {0};
    scene.materials.push_back(second);

    scene.opaqueInstances.resize(1);
    vsd::applyMaterialToInstance(opaqueA, scene.opaqueInstances[0]);
    scene.opaqueInstances[0].surface.w = 1.0f;  // the grid flag, not the material's

    scene.transparentInstances.resize(1);
    scene.transparentInstances[0].textureSet = 0;
    vsd::applyMaterialToInstance(clear, scene.transparentInstances[0].data);
    scene.transparentShadowInstances.resize(1);
    vsd::applyMaterialToInstance(clear, scene.transparentShadowInstances[0]);

    vsd::DrawBatch batch;
    batch.mesh          = 0;
    batch.textureSet    = 1;
    batch.instanceCount = 1;
    scene.opaqueBatches.push_back(batch);

    vsd::SceneVariantSet variants;
    variants.object = 0;
    variants.names  = {"other"};
    variants.active = 0;

    vsd::SceneVariantSlot shell;
    shell.material      = 0;
    shell.opaqueBatches = {0};
    shell.options       = {{"shell", 1, opaqueA}, {"shell alt", 2, opaqueB}};
    variants.slots.push_back(shell);

    vsd::SceneVariantSlot glass;
    glass.material = 1;
    glass.options  = {{"glass", 0, clear}, {"glass frosted", 2, frosted}};
    variants.slots.push_back(glass);

    scene.variantSets.push_back(variants);
    return scene;
}

void checkSwitch() {
    vsd::SceneData scene = twoSlotScene();

    check(scene.hasFrostedSurface(),
          "a variant nothing has selected yet still counts as frosted");

    check(!vsd::applySceneVariant(scene, 0, 0), "selecting the active variant is not a change");
    check(!vsd::applySceneVariant(scene, 0, 2), "a variant past the end is refused");
    check(!vsd::applySceneVariant(scene, 1, 0), "a set past the end is refused");

    const size_t opaqueCount      = scene.opaqueInstances.size();
    const size_t transparentCount = scene.transparentInstances.size();
    const size_t batchCount       = scene.opaqueBatches.size();
    const size_t materialCount    = scene.materials.size();

    check(vsd::applySceneVariant(scene, 0, 1), "selecting another variant is a change");
    check(scene.variantSets[0].active == 1, "the set records what is showing");

    // The shape has to be what it was, or every index recorded at build - the
    // picker's, the animation's, the material editor's - points somewhere else.
    check(scene.opaqueInstances.size() == opaqueCount, "the opaque array keeps its size");
    check(scene.transparentInstances.size() == transparentCount,
          "the transparent array keeps its size");
    check(scene.opaqueBatches.size() == batchCount, "no batch is added or removed");
    check(scene.materials.size() == materialCount, "a switch rewrites materials, never adds one");

    // The values, in the material entry and in the instance bytes both.
    check(scene.materials[0].name == "shell alt", "the material entry takes the new name");
    check(scene.materials[0].material.color.g == 1.0f, "the material entry takes the new colour");
    check(scene.opaqueInstances[0].color.g == 1.0f, "the opaque instance takes the new colour");
    check(scene.opaqueInstances[0].surface.y == 0.9f,
          "the opaque instance takes the new roughness");
    check(scene.opaqueInstances[0].surface.w == 1.0f,
          "the grid flag survives a switch - it is not the material's to set");

    // The maps: an opaque instance has none of its own, so its batch is what
    // must move; a transparent one carries its own.
    check(scene.materials[0].textureSet == 2, "the material entry takes the new texture set");
    check(scene.opaqueBatches[0].textureSet == 2, "the opaque batch is re-pointed");
    check(scene.materials[1].textureSet == 2, "the glass entry takes the new texture set");
    check(scene.transparentInstances[0].textureSet == 2,
          "the transparent instance carries its own texture set");

    // Transparency is what decided the arrays, so it is latched, and the two
    // copies of a transparent surface must always receive identical bytes.
    check(scene.materials[1].transparent, "transparency is latched across a switch");
    check(scene.transparentInstances[0].data.blur == scene.transparentShadowInstances[0].blur,
          "the shadow-pass copy of the glass gets the same bytes as the scene pass");
    check(scene.transparentInstances[0].data.blur > 0.0f, "the frosted variant is frosted");

    check(vsd::applySceneVariant(scene, 0, 0), "switching back is a change");
    check(scene.materials[0].name == "shell", "switching back restores the file's own material");
    check(scene.opaqueBatches[0].textureSet == 1, "switching back restores the batch's maps");
    check(scene.transparentInstances[0].data.blur == 0.0f, "switching back clears the frosting");
}

// The watch is the only shipped file with variants, and it is an optional
// download. Everything below is skipped rather than failed when it is absent.
bool checkWatch(const std::string& path) {
    // Absence is a filesystem question and only a filesystem question. This used
    // to be a try/catch around loadGltfFile, which made a corrupt file, a file of
    // the wrong format, and a genuine regression in the loader all announce
    // themselves as "the optional download is off" and exit 0 - including a break
    // injected into the variant parsing this file exists to test. Past this line
    // every throw is a failure.
    if (!std::filesystem::is_regular_file(path)) {
        std::printf("variant_check: skipping the model checks, no %s\n", path.c_str());
        return false;
    }
    vsd::GltfModel model = vsd::loadGltfFile(path);

    check(model.variants.size() == 4, "the watch declares four variants");
    for (const vsd::GltfPart& part : model.parts) {
        check(part.materials.size() == model.variants.size() + 1,
              "every part names a material for every variant, plus the file's own");
    }

    vsd::SceneObject watch;
    watch.modelPath = path;
    vsd::SceneObject red = watch;
    red.variant          = "Khronos Red";
    vsd::SceneObject typo = watch;
    typo.variant          = "No Such Variant";  // prints a note, renders the default

    vsd::SceneData scene = vsd::buildScene("variants", {watch, red, typo});
    check(scene.variantSets.size() == 3, "one variant set per placement, not per file");
    check(scene.variantSets[0].active == 0, "a placement naming no variant is as authored");
    check(scene.variantSets[1].active == 4, "Khronos Red is the file's fourth variant");
    check(scene.variantSets[2].active == 0, "a name the file does not declare falls back");

    // Every variant's texture set has to exist before the renderer is built:
    // materialSets_ is sized from this once and indexed unchecked.
    for (const vsd::SceneVariantSet& set : scene.variantSets) {
        for (const vsd::SceneVariantSlot& slot : set.slots) {
            for (const vsd::SceneVariantMaterial& option : slot.options) {
                check(option.textureSet < scene.textureSets.size(),
                      "every variant's texture set was built");
            }
        }
    }

    // No batch a switch re-points may be shared between two placements: it
    // binds one descriptor set for every instance in it, and these two can be
    // put on different variants.
    std::set<uint32_t> firstPlacement;
    for (const vsd::SceneVariantSlot& slot : scene.variantSets[0].slots) {
        firstPlacement.insert(slot.opaqueBatches.begin(), slot.opaqueBatches.end());
    }
    // Without this the loop below runs zero assertions under exactly the
    // regression it exists to catch: registration is gated on scope != 0, so a
    // change that stops slots taking a scope empties both sets and the check
    // passes by never executing.
    check(!firstPlacement.empty(), "a re-pointable heading registered its batches");
    for (const vsd::SceneVariantSlot& slot : scene.variantSets[1].slots) {
        for (const uint32_t batch : slot.opaqueBatches) {
            check(firstPlacement.count(batch) == 0,
                  "placements that can switch apart do not share a batch");
        }
    }

    // The converse, which is what keeps the split from costing more than it has
    // to: a heading the file assigns one material in every variant is never
    // re-pointed, so it registers no batch and keeps scope 0 - and then two
    // placements of one model go on sharing that draw. Half the watch's
    // headings are like this, so the batches must come out well under one per
    // instance.
    size_t fixedSlots = 0;
    for (const vsd::SceneVariantSlot& slot : scene.variantSets[0].slots) {
        if (slot.opaqueBatches.empty()) ++fixedSlots;
    }
    check(fixedSlots > 0, "a heading no variant changes registers no batch");
    check(scene.opaqueBatches.size() < scene.opaqueInstances.size(),
          "placements still share the draws no switch can re-point");

    // And the property all of that exists to protect, in every state a dropdown
    // can reach: each opaque instance is drawn by a batch binding the maps its
    // own material wants. Splitting too little is the dangerous direction - it
    // binds another placement's maps the moment anything switches - so this is
    // checked after each switch, not only as built.
    auto auditBatches = [&] {
        std::vector<uint32_t> batchOf(scene.opaqueInstances.size(), UINT32_MAX);
        for (size_t b = 0; b < scene.opaqueBatches.size(); ++b) {
            const vsd::DrawBatch& batch = scene.opaqueBatches[b];
            for (uint32_t k = 0; k < batch.instanceCount; ++k) {
                batchOf[batch.firstInstance + k] = static_cast<uint32_t>(b);
            }
        }
        for (const uint32_t owner : batchOf) {
            check(owner != UINT32_MAX, "every opaque instance is covered by a batch");
        }
        for (const vsd::SceneMaterial& material : scene.materials) {
            for (const uint32_t index : material.opaqueIndices) {
                check(batchOf[index] != UINT32_MAX &&
                          scene.opaqueBatches[batchOf[index]].textureSet == material.textureSet,
                      "every opaque instance is drawn by a batch binding its own maps");
            }
        }
    };
    auditBatches();
    for (uint32_t set = 0; set < scene.variantSets.size(); ++set) {
        for (uint32_t option = 0; option <= 4; ++option) {
            vsd::applySceneVariant(scene, set, option);
            auditBatches();
        }
    }

    // And the instance count cannot depend on which variant is showing, or a
    // switch would have to move instances between arrays.
    const size_t asAuthored = scene.instanceCount();
    for (uint32_t option = 1; option <= 4; ++option) {
        vsd::applySceneVariant(scene, 0, option);
        check(scene.instanceCount() == asAuthored, "the instance count is variant-invariant");
    }

    // The watch's glass is transmissive in every variant, so its slot is
    // latched transparent and stays that way whatever is selected.
    size_t transparentSlots = 0;
    for (const vsd::SceneVariantSlot& slot : scene.variantSets[0].slots) {
        if (scene.materials[slot.material].transparent) ++transparentSlots;
    }
    check(transparentSlots > 0, "the watch's glass is a transparent slot");

    // Finally, that the options differ from one another at all. Everything
    // above is about the shape of these tables and their consistency with
    // themselves, and every line of it still passes if the variant-to-material
    // mapping is thrown away and each option collapses onto the primitive's
    // authored material - the scene then renders four identical watches and the
    // dropdown is a visible no-op, with the suite green. Worse, the neighbouring
    // guards get *easier* in that state: fixedSlots doubles and the batch-sharing
    // loop above goes quiet. These two are the assertions that go red instead.
    size_t switchingSlots    = 0;
    bool   textureSetDiffers = false;
    for (const vsd::SceneVariantSlot& slot : scene.variantSets[0].slots) {
        bool namesDiffer = false;
        for (const vsd::SceneVariantMaterial& option : slot.options) {
            if (option.name != slot.options[0].name) namesDiffer = true;
            if (option.textureSet != slot.options[0].textureSet) textureSetDiffers = true;
        }
        if (namesDiffer) ++switchingSlots;
    }
    check(switchingSlots > 0, "some heading names a different material in some variant");
    check(textureSetDiffers,
          "some heading's variants resolve to different texture sets, so a switch "
          "changes what a draw binds");
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string path =
        argc > 1 ? argv[1] : "assets/models/gltf/ChronographWatch.glb";

    bool ranModel = false;
    try {
        checkSwitch();
        ranModel = checkWatch(path);
    } catch (const std::exception& error) {
        // A throw from here is the loader failing on a file that is present,
        // which is a regression. It used to be indistinguishable from the
        // optional download being off.
        std::fprintf(stderr, "FAIL: threw while loading a model that exists: %s\n",
                     error.what());
        return 1;
    }

    if (failures > 0) return 1;
    if (!ranModel) {
        // Not "passed". Without the model this run never called buildScene at
        // all, so every check of the variant tables and the batch scope was
        // skipped; ctest is told so rather than shown a green tick.
        std::printf("variant_check: hand-built checks passed; model checks did not run\n");
        return kSkipExitCode;
    }
    std::printf("variant_check: all checks passed\n");
    return 0;
}
