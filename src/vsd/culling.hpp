#pragma once

// CPU frustum culling with bounding spheres: which instances a view can see,
// turned into draws over the runs of visible instances in each batch, so the
// instance buffers stay exactly as they were uploaded.
//
// Every test here is conservative. A sphere that touches a frustum counts as
// visible, so culling only ever removes draws that would not have reached a
// single pixel, and a frame looks the same with culling on or off.

#include "scene.hpp"

#include <glm/mat4x4.hpp>
#include <glm/vec3.hpp>
#include <glm/vec4.hpp>

#include <array>
#include <cstdint>
#include <vector>

namespace vsd {

struct Sphere {
    glm::vec3 center{0.0f};
    float     radius = 0.0f;
};

// The planes of a perspective view with a 0..1 depth range (the project sets
// GLM_FORCE_DEPTH_ZERO_TO_ONE): left, right, bottom, top and far, each
// normalised and facing inwards. No near plane: the four side planes meet at
// the eye, so they already reject everything behind it, and a sphere that
// only pokes through the near plane is still worth drawing.
struct Frustum {
    std::array<glm::vec4, 5> planes{};
};

Frustum frustumFromViewProj(const glm::mat4& viewProj);
bool    intersects(const Frustum& frustum, const Sphere& sphere);

// The sphere around a mesh's object-space box, moved by `model`. Its radius
// grows by the largest axis scale, so it stays a bound under any scale or shear.
Sphere boundingSphere(const MeshBounds& bounds, const glm::mat4& model);

// Whether a sphere reaches into the cube of half-size `extent` around
// `centre`: the union of a point light's six 90-degree shadow faces, whose far
// planes sit `extent` away along each axis.
bool intersectsCube(const glm::vec3& centre, float extent, const Sphere& sphere);

// Appends one draw for each run of consecutive visible instances in each
// batch. `visible` is indexed by instance, as the batches' firstInstance is.
// Returns how many instances the draws cover.
uint32_t appendVisibleRuns(const std::vector<DrawBatch>& batches,
                           const std::vector<uint8_t>& visible, std::vector<DrawBatch>& out);

}  // namespace vsd
