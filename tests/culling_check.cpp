// CPU checks of the frustum culling in src/vsd/culling.cpp. Culling has to be
// conservative to be invisible: a sphere that reaches any point a view can see
// must never be reported outside it. Prints a FAIL line per failed check and
// returns non-zero if any did; run through ctest or directly.
#include "vsd/culling.hpp"
#include "vsd/vk_common.hpp"

#include <glm/gtc/matrix_transform.hpp>

#include <cmath>
#include <cstdio>
#include <random>
#include <string>

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++failures;
    }
}

// The same clip volume the GPU uses: -w <= x, y <= w and 0 <= z <= w.
bool insideClip(const glm::mat4& viewProj, const glm::vec3& point) {
    const glm::vec4 c = viewProj * glm::vec4(point, 1.0f);
    return c.w > 0.0f && std::abs(c.x) <= c.w && std::abs(c.y) <= c.w && c.z >= 0.0f &&
           c.z <= c.w;
}

glm::mat4 cameraViewProj() {
    glm::mat4 proj = glm::perspective(glm::radians(50.0f), 16.0f / 9.0f, 0.1f, 200.0f);
    proj[1][1] *= -1.0f;  // Vulkan's Y flip, which only swaps two planes
    return proj * glm::lookAt(glm::vec3(4.0f, 3.0f, 10.0f), glm::vec3(0.0f),
                              glm::vec3(0.0f, 1.0f, 0.0f));
}

void checkObviousCases() {
    const glm::mat4     viewProj = cameraViewProj();
    const vsd::Frustum  frustum  = vsd::frustumFromViewProj(viewProj);
    check(vsd::intersects(frustum, {glm::vec3(0.0f), 1.0f}), "the target is visible");
    check(!vsd::intersects(frustum, {glm::vec3(8.0f, 6.0f, 20.0f), 1.0f}),
          "a sphere behind the camera is culled");
    check(!vsd::intersects(frustum, {glm::vec3(-400.0f, -300.0f, -1000.0f), 5.0f}),
          "a sphere past the far plane is culled");
    check(!vsd::intersects(frustum, {glm::vec3(60.0f, 0.0f, 0.0f), 1.0f}),
          "a sphere well off to the side is culled");
    check(vsd::intersects(frustum, {glm::vec3(60.0f, 0.0f, 0.0f), 60.0f}),
          "a sphere reaching into view is kept");
}

// Random spheres, each probed with points inside it: if any probe lands in the
// clip volume, the sphere must have been kept.
void checkConservative(const glm::mat4& viewProj, const char* name) {
    const vsd::Frustum frustum = vsd::frustumFromViewProj(viewProj);
    std::mt19937       rng(1234);
    std::uniform_real_distribution<float> position(-60.0f, 60.0f), radius(0.05f, 8.0f),
        unit(-1.0f, 1.0f);
    int kept = 0, culled = 0;
    for (int i = 0; i < 4000; ++i) {
        const vsd::Sphere sphere{{position(rng), position(rng), position(rng)}, radius(rng)};
        const bool        visible = vsd::intersects(frustum, sphere);
        visible ? ++kept : ++culled;
        if (visible) continue;
        for (int probe = 0; probe < 64; ++probe) {
            glm::vec3 offset{unit(rng), unit(rng), unit(rng)};
            if (glm::length(offset) > 1.0f) continue;
            if (insideClip(viewProj, sphere.center + offset * sphere.radius)) {
                check(false, std::string(name) + ": a culled sphere reaches into view");
                return;
            }
        }
    }
    check(kept > 100 && culled > 100, std::string(name) + ": the samples cover both outcomes");
}

void checkBoundingSphere() {
    const vsd::MeshBounds bounds{{-1.0f, -0.5f, -2.0f}, {3.0f, 0.5f, 1.0f}};
    glm::mat4 sheared(1.0f);
    sheared[1][0] = 1.5f;  // x += 1.5 y
    const glm::mat4 models[] = {
        glm::mat4(1.0f),
        glm::translate(glm::mat4(1.0f), glm::vec3(5.0f, -2.0f, 7.0f)) *
            glm::rotate(glm::mat4(1.0f), 0.7f, glm::normalize(glm::vec3(1.0f, 2.0f, 3.0f))) *
            glm::scale(glm::mat4(1.0f), glm::vec3(0.5f, 4.0f, 2.0f)),
        glm::translate(glm::mat4(1.0f), glm::vec3(1.0f, 2.0f, 3.0f)) * sheared,
    };
    for (const glm::mat4& model : models) {
        const vsd::Sphere sphere = vsd::boundingSphere(bounds, model);
        for (int corner = 0; corner < 8; ++corner) {
            const glm::vec3 local{(corner & 1) ? bounds.max.x : bounds.min.x,
                                  (corner & 2) ? bounds.max.y : bounds.min.y,
                                  (corner & 4) ? bounds.max.z : bounds.min.z};
            const glm::vec3 world = glm::vec3(model * glm::vec4(local, 1.0f));
            check(glm::distance(world, sphere.center) <= sphere.radius * 1.0001f,
                  "every corner of the moved box is inside its sphere");
        }
    }
}

void checkCube() {
    const glm::vec3 light{10.0f, 5.0f, 0.0f};
    check(vsd::intersectsCube(light, 20.0f, {{29.0f, 24.0f, 19.0f}, 0.1f}),
          "a sphere near a cube corner is inside the light's reach");
    check(!vsd::intersectsCube(light, 20.0f, {{31.0f, 5.0f, 0.0f}, 0.5f}),
          "a sphere past a face is outside it");
    check(vsd::intersectsCube(light, 20.0f, {{31.0f, 5.0f, 0.0f}, 1.5f}),
          "a sphere crossing a face is inside it");

    // Every shadow face frustum lies inside the cube, so the cube test never
    // drops what a face would draw.
    const float     far = 60.0f;
    const glm::mat4 projection = glm::perspective(glm::radians(90.0f), 1.0f, 0.5f, far);
    const glm::mat4 face = projection * glm::lookAt(light, light + glm::vec3(1, 0, 0),
                                                    glm::vec3(0, -1, 0));
    checkConservative(face, "shadow face");
}

void checkRuns() {
    std::vector<vsd::DrawBatch> batches(2);
    batches[0].mesh = 3; batches[0].textureSet = 1;
    batches[0].firstInstance = 0; batches[0].instanceCount = 5;
    batches[1].mesh = 4; batches[1].textureSet = 2;
    batches[1].firstInstance = 5; batches[1].instanceCount = 3;
    //                                0  1  2  3  4 | 5  6  7
    const std::vector<uint8_t> visible{1, 1, 0, 1, 0,  0, 0, 1};
    std::vector<vsd::DrawBatch> runs;
    const uint32_t drawn = vsd::appendVisibleRuns(batches, visible, runs);
    check(drawn == 4, "the runs cover every visible instance");
    check(runs.size() == 3, "one draw per run of visible instances");
    if (runs.size() == 3) {
        check(runs[0].firstInstance == 0 && runs[0].instanceCount == 2 && runs[0].mesh == 3 &&
                  runs[0].textureSet == 1,
              "the first run keeps its batch's key");
        check(runs[1].firstInstance == 3 && runs[1].instanceCount == 1, "the second run");
        check(runs[2].firstInstance == 7 && runs[2].instanceCount == 1 && runs[2].mesh == 4,
              "a run of the second batch");
    }
}

}  // namespace

int main() {
    checkObviousCases();
    checkConservative(cameraViewProj(), "camera");
    checkBoundingSphere();
    checkCube();
    checkRuns();
    if (failures == 0) std::printf("culling: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
