// CPU checks for the shadow self-transmittance invariant, across a frame.
//
// A transparent surface is drawn twice: the scene pass blends it out of
// SceneData::transparentInstances, and the transmittance pass casts it into the
// shadow cube out of SceneData::transparentShadowInstances. The two arrays are
// parallel by construction - buildScene pushes transparentIndices[k] and
// transparentShadowIndices[k] in one loop iteration - and every edit path
// writes both. What can still pull them apart is the order a frame reads them
// back in, because the scene between two reads is not the same scene: anything
// animated has moved.
//
// What breaks when they disagree is the self-transmittance divide, and for a
// geometric reason rather than a numeric one. The value divided out is the
// surface's own transmittance, which animation never touches - it writes `model`
// and nothing else, so colour and alpha match on both sides. The divide is exact
// because the texel a receiver samples is the one its own caster wrote: the
// lookup direction is built from the matrix the scene pass drew with, and the
// texel was accumulated from the matrix the transmittance pass cast with. A frame
// apart, those address different texels and the surface divides out a
// contribution that is not in what it read.
//
// Not the depth compare beside it. The transmittance pipeline masks R off and its
// caster returns 0.0 there, so a transparent surface never writes a distance and
// cannot be its own occluder in that channel.
//
// publishFrameInstances() is that read order with no device attached - in the
// demo the destinations are mapped buffers, here they are plain vectors - so
// this checks the real function the renderer calls rather than a copy of it.
// What it cannot check is that the renderer keeps calling it for everything: a
// future per-frame write added outside it would be invisible here.
//
// Two vehicles, because no shipped asset is both animated and transparent:
//
//   - a hand-built scene, so the invariant is covered on every machine and with
//     a LINEAR track, which moves on every sample. This one carries the
//     coverage.
//   - the real watch under a scene-file material, which turns all of its parts
//     to glass including the animated ones. This one is optional-by-download
//     and its job is to prove buildScene really wires a real glTF's animated
//     parts into both arrays, so the hand-built scene cannot drift into testing
//     a shape the loader no longer produces.
//
// The sampling is deliberate. The watch's hand is one LINEAR rotation sampler -
// not a STEP track, though it behaves like one - whose 121 keys over a 60 s clip
// bake the tick in: each second is a hold of about 0.958 s and then a ramp of
// about 1/24 s. Between two sub-second samples the pose usually does not change
// at all, so a skewed publish agrees with itself; measured, it looks clean on
// about nineteen frames in twenty. Whole seconds are what land on the ramp.
// Every animated twin is then checked against its own previous pose on every
// frame after the first, and the sweep fails if any one of them never moved -
// a vacuous pass is a failure here, not a pass.
//
// Runs every check, prints a FAIL line for each one that fails, and returns
// non-zero if any did.
#include "vsd/gltf_loader.hpp"
#include "vsd/scene.hpp"

#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <string>
#include <vector>

#include <glm/gtc/matrix_transform.hpp>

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

// A scene with one animated glass pane and one still one, built by hand so the
// invariant can be checked without an asset. The still pane is placed nearer the
// camera than the animated one so the back-to-front sort reverses the two: the
// scene-pass slot of an instance is then not its index, which is exactly the
// indirection a publish can get wrong.
vsd::SceneData animatedGlassScene() {
    vsd::SceneData scene;

    vsd::GltfHierarchy hierarchy;
    hierarchy.nodes.resize(1);
    hierarchy.nodes[0].animated = true;

    // Linear, so every sample in the sweep moves the pane. A STEP track would
    // let a skewed publish agree with itself between ticks.
    vsd::GltfSampler sampler;
    sampler.times         = {0.0f, 1.0f, 2.0f};
    sampler.values        = {{0.0f, 0.0f, 0.0f, 0.0f},
                             {0.0f, 9.0f, 0.0f, 0.0f},
                             {0.0f, 0.0f, 0.0f, 0.0f}};
    sampler.interpolation = vsd::GltfInterpolation::Linear;

    vsd::GltfAnimation animation;
    animation.samplers = {sampler};
    animation.channels = {vsd::GltfChannel{0, vsd::GltfPath::Translation, 0}};
    animation.duration = 2.0f;

    hierarchy.animations = {animation};
    hierarchy.duration   = 2.0f;
    scene.hierarchies    = {hierarchy};

    // Every field written, none left default: glm does not zero its types
    // unless asked to, and an InstanceData copied into both arrays with an
    // indeterminate member would compare unequal for a reason that has nothing
    // to do with the invariant.
    auto pane = [](const glm::vec3& at, const glm::vec4& color) {
        vsd::TransparentInstance instance;
        instance.data.model   = glm::translate(glm::mat4(1.0f), at);
        instance.data.color   = color;
        instance.data.surface = glm::vec4(0.0f, 0.3f, 0.0f, 0.0f);
        instance.data.blur    = 0.0f;
        instance.center       = at;
        instance.mesh         = 0;
        instance.textureSet   = 0;
        return instance;
    };

    // Index 0 is the still pane, index 1 the animated one.
    const vsd::TransparentInstance still =
        pane(glm::vec3(0.0f, 0.0f, 6.0f), glm::vec4(0.8f, 0.9f, 1.0f, 0.25f));
    const vsd::TransparentInstance moving =
        pane(glm::vec3(0.0f, 0.0f, -40.0f), glm::vec4(0.9f, 0.7f, 0.4f, 0.4f));

    scene.transparentInstances       = {still, moving};
    scene.transparentShadowInstances = {still.data, moving.data};

    vsd::AnimatedInstance animated;
    animated.hierarchy = 0;
    animated.node      = 0;
    animated.objectTransform =
        glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 0.0f, -40.0f));
    animated.transparentIndex       = 1;
    animated.transparentShadowIndex = 1;
    scene.animatedInstances         = {animated};

    // One opaque instance, so `targets.opaque` is a real pointer on this
    // vehicle. With the array empty the publish skips that branch outright and
    // every check in this file is about the transparent path only - the opaque
    // copy could be deleted and nothing here would go red.
    vsd::InstanceData plinth;
    plinth.model          = glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, -4.0f, 0.0f));
    plinth.color          = glm::vec4(0.35f, 0.36f, 0.40f, 1.0f);
    plinth.surface        = glm::vec4(0.0f, 0.75f, 0.0f, 0.0f);
    plinth.blur           = 0.0f;
    scene.opaqueInstances = {plinth};

    vsd::SceneMaterial stone;
    stone.name          = "stone";
    stone.transparent   = false;
    stone.opaqueIndices = {0};

    vsd::SceneMaterial glass;
    glass.name                     = "glass";
    glass.transparent              = true;
    glass.transparentIndices       = {0, 1};
    glass.transparentShadowIndices = {0, 1};
    scene.materials                = {stone, glass};

    return scene;
}

// Publishes `times` one after another and checks the invariant on every one.
// `eye` sits in front of the still pane, which is what makes the sort reverse
// the two.
void checkPublish(vsd::SceneData& scene, const std::vector<float>& times,
                  const std::string& what) {
    // The vehicle has to have a subject, or everything below passes by saying
    // nothing.
    size_t twins = 0;
    for (const vsd::AnimatedInstance& animated : scene.animatedInstances) {
        if (animated.transparentIndex >= 0 && animated.transparentShadowIndex >= 0) ++twins;
    }
    check(twins > 0, what + ": the vehicle has an animated transparent instance");
    if (twins == 0) return;

    std::vector<vsd::InstanceData> drawn(scene.transparentInstances.size());
    std::vector<vsd::InstanceData> cast(scene.transparentShadowInstances.size());
    std::vector<vsd::InstanceData> opaque(scene.opaqueInstances.size());

    vsd::FrameInstanceTargets targets;
    targets.transparent       = drawn.empty() ? nullptr : drawn.data();
    targets.opaque            = opaque.empty() ? nullptr : opaque.data();
    targets.transparentShadow = cast.empty() ? nullptr : cast.data();

    std::vector<uint32_t> order;
    const glm::vec3       eye(0.0f, 0.0f, 30.0f);

    bool sawSlotSwap = false;

    // One remembered pose per animated twin, not one shared across all of them.
    // A single `previous` compares one instance against whichever instance was
    // visited before it, so on a vehicle with two animated twins standing at
    // different places it is satisfied by them differing from each other - and
    // certifies a publish that never advanced the clock at all as having moved.
    // That is the exact vacuity this guard exists to prevent, so it has to be
    // per instance and it has to be checked for every one of them.
    std::vector<glm::mat4> previous(scene.animatedInstances.size(), glm::mat4(0.0f));
    std::vector<bool>      moved(scene.animatedInstances.size(), false);

    for (size_t frame = 0; frame < times.size(); ++frame) {
        vsd::publishFrameInstances(scene, times[frame], eye, order, targets,
                                   /*uploadStatic=*/frame == 0);

        // Which scene-pass slot each transparent instance was published into.
        std::vector<uint32_t> slotOf(order.size(), UINT32_MAX);
        for (uint32_t slot = 0; slot < order.size(); ++slot) slotOf[order[slot]] = slot;
        bool permutation = order.size() == scene.transparentInstances.size();
        for (const uint32_t slot : slotOf) {
            if (slot == UINT32_MAX) permutation = false;
        }
        check(permutation, what + ": the draw order is a permutation of the instances");
        if (!permutation) return;

        for (uint32_t index = 0; index < slotOf.size(); ++index) {
            if (slotOf[index] != index) sawSlotSwap = true;
        }

        // The pairing the renderer draws through, and the pairing every edit
        // path writes through. Byte equality, deliberately, not a tolerance: a
        // one-frame skew on a slow track is small, and an epsilon loose enough
        // to be comfortable would wave it straight through.
        for (const vsd::SceneMaterial& material : scene.materials) {
            for (size_t k = 0; k < material.transparentIndices.size(); ++k) {
                const uint32_t slot   = slotOf[material.transparentIndices[k]];
                const uint32_t shadow = material.transparentShadowIndices[k];
                check(std::memcmp(&drawn[slot], &cast[shadow], sizeof(vsd::InstanceData)) == 0,
                      what + ": a transparent surface and its shadow twin were "
                             "published from one frame");
            }
        }

        // The opaque half of the same call. It rides on `moved || uploadStatic`,
        // and both are true somewhere in this sweep - frame 0 uploads static,
        // every frame after it moves - so the copy is owed on every one of them.
        if (!opaque.empty()) {
            check(std::memcmp(opaque.data(), scene.opaqueInstances.data(),
                              sizeof(vsd::InstanceData) * opaque.size()) == 0,
                  what + ": the opaque instances were published too");
        }

        for (size_t a = 0; a < scene.animatedInstances.size(); ++a) {
            const vsd::AnimatedInstance& animated = scene.animatedInstances[a];
            if (animated.transparentIndex < 0 || animated.transparentShadowIndex < 0) continue;
            const uint32_t slot   = slotOf[static_cast<size_t>(animated.transparentIndex)];
            const uint32_t shadow = static_cast<uint32_t>(animated.transparentShadowIndex);
            check(std::memcmp(&drawn[slot], &cast[shadow], sizeof(vsd::InstanceData)) == 0,
                  what + ": an animated twin pair was published from one frame");

            // And the published matrix is this frame's, not the one the scene
            // was built with - a publish that copied nothing would otherwise
            // satisfy everything above. Against this instance's own last pose,
            // so no twin is ever covered by a neighbour's position.
            if (frame > 0 && drawn[slot].model != previous[a]) moved[a] = true;
            previous[a] = drawn[slot].model;
        }
    }

    // Every animated twin has to have moved, not merely one of them somewhere
    // in the sweep: a vehicle whose second twin is pinned would otherwise ride
    // in on the first, which is how this check was wrong before.
    for (size_t a = 0; a < scene.animatedInstances.size(); ++a) {
        const vsd::AnimatedInstance& animated = scene.animatedInstances[a];
        if (animated.transparentIndex < 0 || animated.transparentShadowIndex < 0) continue;
        check(moved[a], what + ": animated twin " + std::to_string(a) +
                            " moved between frames of the sweep");
    }
    check(sawSlotSwap, what + ": the sort put an instance in a slot that is not its index");
}

// The sort key has to be a distance to the camera, and nothing above would
// notice if it stopped being one: `sawSlotSwap` says only that the order is not
// the identity, which a sort on the raw centre satisfies just as well.
// Publishing the same scene from two opposite sides is what pins the comparator
// to the eye it was handed.
//
// The assertion is the comparator's own postcondition - every slot at least as
// far from that eye as the slot behind it - and it is a non-strict compare, so
// the ties this key is full of (every part of one placed model shares a centre)
// cost nothing. A publish that sorted by |centre| alone passes from one side
// and fails from the other.
void checkSortFollowsCamera(vsd::SceneData& scene, float time, const glm::vec3& eye,
                            const std::string& what) {
    if (scene.transparentInstances.size() < 2) return;

    // The opposite eye, reflected through the centroid of the centres rather
    // than through the origin, so this works on a vehicle placed anywhere.
    glm::vec3 centroid(0.0f);
    for (const vsd::TransparentInstance& instance : scene.transparentInstances) {
        centroid += instance.center;
    }
    centroid /= static_cast<float>(scene.transparentInstances.size());
    const glm::vec3 opposite = centroid + centroid - eye;

    std::vector<vsd::InstanceData> drawn(scene.transparentInstances.size());
    vsd::FrameInstanceTargets      targets;
    targets.transparent = drawn.data();

    auto publishFrom = [&](const glm::vec3& from, std::vector<uint32_t>& order) {
        vsd::publishFrameInstances(scene, time, from, order, targets,
                                   /*uploadStatic=*/true);
        bool descending = true;
        for (size_t slot = 1; slot < order.size(); ++slot) {
            const glm::vec3 nearer  = scene.transparentInstances[order[slot]].center - from;
            const glm::vec3 farther = scene.transparentInstances[order[slot - 1]].center - from;
            if (glm::dot(farther, farther) < glm::dot(nearer, nearer)) descending = false;
        }
        return descending;
    };

    std::vector<uint32_t> front;
    std::vector<uint32_t> back;
    const bool frontDescending = publishFrom(eye, front);
    const bool backDescending  = publishFrom(opposite, back);

    check(frontDescending,
          what + ": the draw order runs back to front for the eye it was given");
    check(backDescending, what + ": and still does from the opposite eye");

    // The same thing said the way the bug would read: two eyes on opposite
    // sides of the same instances cannot both want the same order.
    check(front != back, what + ": moving the eye to the far side changed the draw order");
}

// The real asset, which no scene ships in this shape: a scene-file material
// replaces every part of a model, so giving the watch a transparent one turns
// its animated parts to glass too.
bool checkWatch(const std::string& path) {
    // Absence is a filesystem question and only a filesystem question. This used
    // to be a try/catch around loadGltfFile, which made a corrupt file, a file of
    // the wrong format, and a genuine regression in the loader all announce
    // themselves as "the optional download is off" and exit 0. It was not
    // theoretical: handing this binary a path to README.md printed
    // "skipping the model checks, no README.md" and passed. Past this line every
    // throw is a failure.
    if (!std::filesystem::is_regular_file(path)) {
        std::printf("shadow_twin_check: skipping the model checks, no %s\n", path.c_str());
        return false;
    }

    vsd::SceneObject watch;
    watch.modelPath             = path;
    watch.materialGiven         = true;
    watch.materialName          = "glass";
    watch.material.color        = glm::vec3(0.55f, 0.85f, 0.95f);
    watch.material.roughness    = 0.10f;
    watch.material.transparency = 0.75f;
    watch.model = glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 0.0f, 6.0f)) *
                  glm::scale(glm::mat4(1.0f), glm::vec3(4.5f));

    // Two placements, because the sort key is the placement's own translation:
    // every part of one model shares it, so a single watch gives the sort
    // nothing to order and the draw slots come back in index order. Two of them
    // at different depths is what makes the permutation real.
    vsd::SceneObject far = watch;
    far.model = glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 0.0f, -40.0f)) *
                glm::scale(glm::mat4(1.0f), glm::vec3(4.5f));

    vsd::SceneData scene = vsd::buildScene("shadow twins", {watch, far});

    check(!scene.transparentInstances.empty(),
          "the watch under a transparent material has transparent instances");
    check(scene.transparentShadowInstances.size() == scene.transparentInstances.size(),
          "every transparent instance has a shadow-pass twin");

    // Whole seconds: the keys bake a 1 Hz tick as a ~0.958 s hold and a ~1/24 s
    // ramp, so a finer step lands in the hold and compares a pose against itself.
    checkPublish(scene, {0.0f, 1.0f, 2.0f, 3.0f, 4.0f}, "watch");
    checkSortFollowsCamera(scene, 0.0f, glm::vec3(0.0f, 0.0f, 30.0f), "watch");
    return true;
}

// A scene with nothing transparent in it must publish without touching any of
// the null destinations.
void checkEmpty() {
    vsd::SceneData scene;
    scene.opaqueInstances.resize(1);

    std::vector<uint32_t>     order;
    vsd::FrameInstanceTargets targets;
    const bool moved = vsd::publishFrameInstances(scene, 1.0f, glm::vec3(0.0f), order,
                                                  targets, /*uploadStatic=*/true);
    check(!moved, "a scene with no animation reports nothing moved");
    check(order.empty(), "a scene with no transparent instances gets an empty draw order");
}

}  // namespace

int main(int argc, char** argv) {
    const std::string path =
        argc > 1 ? argv[1] : "assets/models/gltf/ChronographWatch.glb";

    bool ranModel = false;
    try {
        checkEmpty();

        vsd::SceneData handBuilt = animatedGlassScene();
        check(!handBuilt.opaqueInstances.empty(),
              "the hand-built vehicle has an opaque instance, so the opaque copy runs");
        checkPublish(handBuilt, {0.0f, 0.25f, 0.5f, 0.75f, 1.0f, 1.5f}, "hand-built");
        checkSortFollowsCamera(handBuilt, 0.0f, glm::vec3(0.0f, 0.0f, 30.0f), "hand-built");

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
        // Not "passed". The hand-built vehicle carries the invariant on every
        // machine, but buildScene and the real glTF were never reached, so
        // ctest is told this run was a skip rather than a clean sweep.
        std::printf("shadow_twin_check: hand-built checks passed; model checks did not "
                    "run\n");
        return kSkipExitCode;
    }
    std::printf("shadow_twin_check: all checks passed\n");
    return 0;
}
