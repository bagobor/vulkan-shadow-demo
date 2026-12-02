#include "culling.hpp"

#include <glm/geometric.hpp>

#include <algorithm>
#include <cmath>

namespace vsd {

namespace {

glm::vec4 row(const glm::mat4& m, int r) { return {m[0][r], m[1][r], m[2][r], m[3][r]}; }

glm::vec4 normalisedPlane(const glm::vec4& plane) {
    const float length = glm::length(glm::vec3(plane));
    return length > 0.0f ? plane / length : plane;
}

}  // namespace

Frustum frustumFromViewProj(const glm::mat4& viewProj) {
    // Gribb and Hartmann: a clip-space bound -w <= x is the plane row3 + row0,
    // and so on. With depth in 0..1 the far bound z <= w is row3 - row2.
    const glm::vec4 x = row(viewProj, 0), y = row(viewProj, 1), z = row(viewProj, 2),
                    w = row(viewProj, 3);
    Frustum frustum;
    frustum.planes = {normalisedPlane(w + x), normalisedPlane(w - x), normalisedPlane(w + y),
                      normalisedPlane(w - y), normalisedPlane(w - z)};
    return frustum;
}

bool intersects(const Frustum& frustum, const Sphere& sphere) {
    for (const glm::vec4& plane : frustum.planes) {
        if (glm::dot(glm::vec3(plane), sphere.center) + plane.w < -sphere.radius) return false;
    }
    return true;
}

Sphere boundingSphere(const MeshBounds& bounds, const glm::mat4& model) {
    const glm::vec3 centre = (bounds.min + bounds.max) * 0.5f;
    const float     radius = glm::length(bounds.max - bounds.min) * 0.5f;
    // How far the matrix can stretch a unit vector. With orthogonal columns
    // (rotation and scale, the usual case) that is the longest column; a shear
    // can stretch a diagonal further, and the Frobenius norm bounds any matrix.
    const glm::vec3 a = model[0], b = model[1], c = model[2];
    const float     aa = glm::dot(a, a), bb = glm::dot(b, b), cc = glm::dot(c, c);
    const float     longest = std::max({aa, bb, cc});
    const float     slack   = 1e-5f * longest;
    const bool      orthogonal = std::abs(glm::dot(a, b)) <= slack &&
                            std::abs(glm::dot(a, c)) <= slack && std::abs(glm::dot(b, c)) <= slack;
    const float stretch = std::sqrt(orthogonal ? longest : aa + bb + cc);
    return {glm::vec3(model * glm::vec4(centre, 1.0f)), radius * stretch};
}

bool intersectsCube(const glm::vec3& centre, float extent, const Sphere& sphere) {
    // Squared distance from the sphere's centre to the box.
    const glm::vec3 offset = glm::max(glm::abs(sphere.center - centre) - glm::vec3(extent),
                                      glm::vec3(0.0f));
    return glm::dot(offset, offset) <= sphere.radius * sphere.radius;
}

uint32_t appendVisibleRuns(const std::vector<DrawBatch>& batches,
                           const std::vector<uint8_t>& visible, std::vector<DrawBatch>& out) {
    uint32_t drawn = 0;
    for (const DrawBatch& batch : batches) {
        const uint32_t end = batch.firstInstance + batch.instanceCount;
        uint32_t       i   = batch.firstInstance;
        while (i < end) {
            while (i < end && !visible[i]) ++i;
            const uint32_t first = i;
            while (i < end && visible[i]) ++i;
            if (i > first) {
                DrawBatch run  = batch;
                run.firstInstance = first;
                run.instanceCount = i - first;
                out.push_back(run);
                drawn += run.instanceCount;
            }
        }
    }
    return drawn;
}

}  // namespace vsd
