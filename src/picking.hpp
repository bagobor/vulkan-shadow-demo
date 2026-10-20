#pragma once

#include "scene.hpp"

#include <glm/glm.hpp>

#include <cstdint>

namespace vsd {

// A world-space ray. The direction is unit length here and is deliberately NOT
// renormalised after being transformed into an instance's object space:
// glm::mat3(inverse(model)) * direction keeps `t` in world units, which is what
// makes a hit on a box at scale 1 comparable with a hit on a ground plane at
// scale 220. Moller-Trumbore needs no unit direction, so there is nothing to
// gain by renormalising and a wrong answer to lose.
struct PickRay {
    glm::vec3 origin{0.0f};
    glm::vec3 direction{0.0f, 0.0f, -1.0f};
};

struct PickHit {
    int32_t object   = -1;  // index into SceneData::objects, -1 for a miss
    // Index into SceneData::materials, so the panel can open the node the ray
    // actually hit rather than whichever one happens to be first.
    int32_t material = -1;
    float   distance = 0.0f;

    explicit operator bool() const { return object >= 0; }
};

// `ndc` is the cursor in [-1, 1] with y pointing DOWN, which is both what GLFW
// and ImGui report and what Vulkan clip space uses once camera.cpp has applied
// its proj[1][1] flip - so there is no y inversion here, and none is missing.
//
// Taking normalised coordinates rather than pixels is what keeps the picker
// indifferent to the 2x ratio between window points and framebuffer pixels on a
// Retina display: the cursor and the window it is measured against are both in
// points, so the ratio cancels before it ever arrives here.
PickRay cameraRay(const glm::mat4& view, const glm::mat4& projection, glm::vec2 ndc);

// The nearest triangle the ray meets, over the same vertex and index data the
// GPU draws - geometry is never freed after upload, so this is the authoritative
// copy rather than a shadow of one that could have gone stale. Model matrices
// are read back through SceneData::pickables every call, so an animated part is
// hit-tested where it is now rather than where it was built.
PickHit pickScene(const SceneData& scene, const PickRay& ray);

}  // namespace vsd
