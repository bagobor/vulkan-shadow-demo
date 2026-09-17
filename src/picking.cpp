#include "picking.hpp"

#include <cmath>
#include <limits>

namespace vsd {
namespace {

// Half a millimetre of world at the scale these scenes work in, added to every
// box before the slab test. It exists for one primitive: makePlane() puts all
// four corners at y = 0, so the ground plane - the largest click target in every
// shipped scene - has a box with no thickness, and an exact slab test returns
// tmin == tmax on it and rejects the hit. Inflating at test time rather than
// storing fattened bounds keeps SceneData::meshBounds true.
constexpr float kBoundsEpsilon = 1e-4f;

// Below this the ray lies in the triangle's plane. Absolute rather than
// relative because `det` scales with the object-space ray length, which the
// caller keeps in world units on purpose; the smallest value any shipped scene
// produces is around 1e-5, so this only ever rejects genuinely degenerate
// triangles.
constexpr float kParallelEpsilon = 1e-12f;

// The branchless slab test in its NaN-tolerant form. An axis-parallel ray makes
// one pair of slab distances +-inf, and a ray whose origin sits exactly in a
// zero-thickness slab makes them NaN; min() and max() are ordered so that in
// both cases the axis drops out instead of poisoning the result. `limit` is the
// best distance found so far, so a box behind a closer hit is rejected without
// touching a triangle.
bool intersectBounds(const glm::vec3& origin, const glm::vec3& direction,
                     const MeshBounds& bounds, float limit) {
    const glm::vec3 lo = bounds.min - kBoundsEpsilon;
    const glm::vec3 hi = bounds.max + kBoundsEpsilon;

    float tmin = 0.0f;
    float tmax = limit;
    for (int axis = 0; axis < 3; ++axis) {
        const float inverse = 1.0f / direction[axis];
        const float t1      = (lo[axis] - origin[axis]) * inverse;
        const float t2      = (hi[axis] - origin[axis]) * inverse;
        tmin = glm::min(glm::max(t1, tmin), glm::max(t2, tmin));
        tmax = glm::max(glm::min(t1, tmax), glm::min(t2, tmax));
    }
    return tmin <= tmax;
}

// Moller-Trumbore, double-sided. Single-sided would be wrong here: glTF meshes
// are routinely open, and a scene file is free to give an object a negative
// scale, which flips every winding it owns.
bool intersectTriangle(const glm::vec3& origin, const glm::vec3& direction,
                       const glm::vec3& a, const glm::vec3& b, const glm::vec3& c,
                       float& distance) {
    const glm::vec3 ab    = b - a;
    const glm::vec3 ac    = c - a;
    const glm::vec3 pivot = glm::cross(direction, ac);
    const float     det   = glm::dot(ab, pivot);
    if (std::fabs(det) < kParallelEpsilon) return false;

    const float     inverse = 1.0f / det;
    const glm::vec3 toA     = origin - a;
    const float     u       = glm::dot(toA, pivot) * inverse;
    if (u < 0.0f || u > 1.0f) return false;

    const glm::vec3 across = glm::cross(toA, ab);
    const float     v      = glm::dot(direction, across) * inverse;
    if (v < 0.0f || u + v > 1.0f) return false;

    const float t = glm::dot(ac, across) * inverse;
    if (t <= 0.0f) return false;
    distance = t;
    return true;
}

}  // namespace

PickRay cameraRay(const glm::mat4& view, const glm::mat4& projection, glm::vec2 ndc) {
    // GLM_FORCE_DEPTH_ZERO_TO_ONE is set project-wide, so the depth range is
    // [0, 1] and these two points are the near and far plane rather than the
    // OpenGL convention's -1 and 1.
    const glm::mat4 inverseViewProjection = glm::inverse(projection * view);

    const glm::vec4 near = inverseViewProjection * glm::vec4(ndc.x, ndc.y, 0.0f, 1.0f);
    const glm::vec4 far  = inverseViewProjection * glm::vec4(ndc.x, ndc.y, 1.0f, 1.0f);

    PickRay ray;
    ray.origin    = glm::vec3(near) / near.w;
    ray.direction = glm::normalize(glm::vec3(far) / far.w - ray.origin);
    return ray;
}

PickHit pickScene(const SceneData& scene, const PickRay& ray) {
    PickHit hit;
    float   nearest = std::numeric_limits<float>::max();

    for (const PickableInstance& pickable : scene.pickables) {
        if (pickable.mesh >= scene.meshBounds.size()) continue;

        // The live matrix, never a copy taken at build time: applySceneAnimation
        // rewrites an animated part every frame, and the watch's seconds hand
        // has to be clickable where it is drawn.
        const glm::mat4 inverseModel = glm::inverse(instanceModel(scene, pickable));
        const glm::vec3 origin       = glm::vec3(inverseModel * glm::vec4(ray.origin, 1.0f));
        // Not renormalised - see PickRay. `t` stays in world units, so hits on
        // objects at wildly different scales can be compared directly.
        const glm::vec3 direction    = glm::mat3(inverseModel) * ray.direction;

        if (!intersectBounds(origin, direction, scene.meshBounds[pickable.mesh], nearest)) {
            continue;
        }

        const PrimitiveRange& range = scene.meshes[pickable.mesh];
        for (uint32_t i = 0; i + 2 < range.indexCount; i += 3) {
            // vertexOffset is applied on the CPU here for the same reason
            // recordOpaque hands it to vkCmdDrawIndexed: the index buffer is
            // mesh-relative, and dropping it silently walks another mesh's
            // triangles.
            const auto base = static_cast<size_t>(range.vertexOffset);
            const glm::vec3& a =
                scene.vertices[base + scene.indices[range.firstIndex + i]].position;
            const glm::vec3& b =
                scene.vertices[base + scene.indices[range.firstIndex + i + 1]].position;
            const glm::vec3& c =
                scene.vertices[base + scene.indices[range.firstIndex + i + 2]].position;

            float distance = 0.0f;
            if (!intersectTriangle(origin, direction, a, b, c, distance)) continue;
            if (distance >= nearest) continue;

            nearest      = distance;
            hit.object   = static_cast<int32_t>(pickable.object);
            hit.material = static_cast<int32_t>(pickable.material);
            hit.distance = distance;
        }
    }

    return hit;
}

}  // namespace vsd
