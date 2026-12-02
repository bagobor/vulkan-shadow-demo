// CPU checks for the --camera / --look-at start views in src/camera.cpp: a
// fixed start sits where it was put, faces its target and holds still with no
// input, and reset() returns to it. Prints a FAIL line per failed check and
// returns non-zero if any did; run through ctest or directly.
#include "vsd/camera.hpp"

#include <cmath>
#include <cstdio>
#include <string>

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++failures;
    }
}

// Where `point` lands in normalized device coordinates, and whether it is in
// front of the camera.
glm::vec3 toNdc(const vsd::Camera& camera, const glm::vec3& point, bool& inFront) {
    const glm::vec4 clip = camera.projection(16.0f / 9.0f) * camera.view() * glm::vec4(point, 1.0f);
    inFront = clip.w > 0.0f;
    return glm::vec3(clip) / clip.w;
}

bool centred(const vsd::Camera& camera, const glm::vec3& target) {
    bool            inFront = false;
    const glm::vec3 ndc     = toNdc(camera, target, inFront);
    return inFront && std::abs(ndc.x) < 1e-4f && std::abs(ndc.y) < 1e-4f;
}

bool samePlace(const glm::vec3& a, const glm::vec3& b) { return glm::distance(a, b) < 1e-4f; }

void checkFixedStart() {
    const glm::vec3 from{12.0f, 4.5f, -3.0f};
    const glm::vec3 to{-20.0f, 2.0f, 1.0f};

    vsd::Camera camera;
    camera.aimAt(to);
    camera.startAt(from);
    check(!camera.orbiting(), "a fixed start does not orbit");
    check(samePlace(camera.position(), from), "a fixed start sits where it was put");
    check(centred(camera, to), "a fixed start faces its target");

    // A --frames run feeds empty input every frame: nothing may drift.
    for (int frame = 0; frame < 600; ++frame) camera.update(1.0f / 60.0f, vsd::CameraInput{});
    check(samePlace(camera.position(), from), "a fixed start holds still without input");
    check(centred(camera, to), "a fixed start keeps facing its target without input");

    vsd::CameraInput walk;
    walk.move.z = 1.0f;
    camera.update(0.5f, walk);
    check(!samePlace(camera.position(), from), "input moves a fixed start");
    camera.reset();
    check(samePlace(camera.position(), from) && centred(camera, to),
          "reset() returns to the fixed start");

    // Order does not matter: startAt() then aimAt() faces the new target too.
    vsd::Camera later;
    later.startAt(from);
    later.aimAt(to);
    check(samePlace(later.position(), from) && centred(later, to),
          "aimAt() after startAt() re-aims the fixed start");
}

void checkOrbitTarget() {
    const vsd::Camera plain;
    const glm::vec3   to{5.0f, 10.0f, -4.0f};

    vsd::Camera aimed;
    aimed.aimAt(to);
    check(aimed.orbiting(), "--look-at alone keeps the orbit");
    check(samePlace(aimed.position(), plain.position()), "--look-at alone keeps the orbit's path");
    check(centred(aimed, to), "--look-at alone re-aims the orbit");
    aimed.update(2.0f, vsd::CameraInput{});
    check(centred(aimed, to), "the orbit keeps facing its new target as it moves");
}

void checkStraightDown() {
    // Pitch is clamped short of vertical rather than left to a lookAt() with no
    // valid up vector: the target is then near the centre, not exactly on it,
    // and the view must stay finite.
    vsd::Camera camera;
    camera.aimAt({0.0f, 0.0f, 0.0f});
    camera.startAt({0.0f, 30.0f, 0.0f});
    const glm::mat4 view = camera.view();
    bool            finite = true;
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r) finite = finite && std::isfinite(view[c][r]);
    check(finite, "a camera straight above its target has a finite view");
    bool            inFront = false;
    const glm::vec3 ndc     = toNdc(camera, {0.0f, 0.0f, 0.0f}, inFront);
    check(inFront && std::abs(ndc.x) < 0.05f && std::abs(ndc.y) < 0.05f,
          "a camera straight above its target still sees it near the centre");
}

}  // namespace

int main() {
    checkFixedStart();
    checkOrbitTarget();
    checkStraightDown();
    if (failures == 0) std::printf("camera_check: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
