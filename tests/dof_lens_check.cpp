// CPU checks for src/dof_lens.hpp: the lens model against the camera the
// renderer actually uses, and the tap tables' normalisation. Runs every check,
// prints a FAIL line for each one that fails, and returns non-zero if any did;
// run through ctest or directly.
#include "vsd/camera.hpp"
#include "vsd/dof_lens.hpp"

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

void near(double actual, double expected, double tolerance, const std::string& what) {
    check(std::abs(actual - expected) <= tolerance,
          what + ": got " + std::to_string(actual) + ", expected " + std::to_string(expected) +
              " +- " + std::to_string(tolerance));
}

vsd::DofSettings lensSettings(float sensorMm, float fNumber, float focusM) {
    vsd::DofSettings s;
    s.sensorHeightMm = sensorMm;
    s.fNumber        = fNumber;
    s.focusDistance  = focusM;
    return s;
}

void checkLens() {
    const vsd::Camera camera;
    const glm::mat4   proj = camera.projection(1.6f);  // a 2560x1600 framebuffer

    const auto fullFrame = vsd::evaluateLens(lensSettings(24.0f, 2.8f, 61.03f), proj, 1600.0f, 1.6f);
    near(fullFrame.focalM * 1e3, 23.05, 0.01, "full-frame focal length (mm)");
    near(fullFrame.cocScalePx, 0.1037, 0.0005, "full-frame K at f/2.8");
    near(fullFrame.zNear, 0.1, 1e-4, "zNear from the matrix");
    // proj[2][2] + 1 is 1.25e-4, so the float matrix itself only pins the far
    // plane to about 0.1%; the shader linearises depth with the same numbers.
    near(fullFrame.zFar, 800.0, 1.0, "zFar from the matrix");

    const auto miniature =
        vsd::evaluateLens(lensSettings(1200.0f, 2.8f, 61.03f), proj, 1600.0f, 1.6f);
    near(miniature.cocScalePx, 5.282, 0.005, "Miniature K at f/2.8");
    near(miniature.hyperfocalM, 315.0, 0.5, "Miniature hyperfocal at 1600 rows");
    near(miniature.nearSharpM, 51.3, 0.1, "Miniature near sharp limit at 1600 rows");
    near(miniature.farSharpM, 75.4, 0.1, "Miniature far sharp limit at 1600 rows");
    near(vsd::signedCocPx(miniature, 800.0f), 4.88, 0.01, "Miniature sky radius");
    near(vsd::signedCocPx(miniature, 27.30f), -6.53, 0.01, "Miniature ground radius");
    near(fullFrame.hyperfocalM, 6.31, 0.01, "full-frame hyperfocal at 1600 rows");
    near(fullFrame.nearSharpM, 5.70, 0.01, "full-frame near sharp limit at 1600 rows");
    check(std::isinf(fullFrame.farSharpM), "full-frame far sharp limit is infinite");

    // The project's default window: 3200x1800, 16:9.
    const glm::mat4 wide     = camera.projection(16.0f / 9.0f);
    const auto      miniWide =
        vsd::evaluateLens(lensSettings(1200.0f, 2.8f, 61.03f), wide, 1800.0f, 16.0f / 9.0f);
    near(miniWide.cocScalePx, 5.943, 0.005, "Miniature K at 1800 rows");
    near(miniWide.hyperfocalM, 291.9, 0.2, "Miniature hyperfocal at 1800 rows");
    near(miniWide.nearSharpM, 50.6, 0.1, "Miniature near sharp limit at 1800 rows");
    near(miniWide.farSharpM, 76.9, 0.1, "Miniature far sharp limit at 1800 rows");
    const auto fullWide =
        vsd::evaluateLens(lensSettings(24.0f, 2.8f, 61.03f), wide, 1800.0f, 16.0f / 9.0f);
    near(fullWide.hyperfocalM, 5.84, 0.01, "full-frame hyperfocal at 1800 rows");
    near(fullWide.nearSharpM, 5.31, 0.01, "full-frame near sharp limit at 1800 rows");

    // The camera negates proj[1][1] for Vulkan; the lens must not care.
    glm::mat4 unflipped = proj;
    unflipped[1][1]     = -unflipped[1][1];
    const auto same =
        vsd::evaluateLens(lensSettings(1200.0f, 2.8f, 61.03f), unflipped, 1600.0f, 1.6f);
    near(same.cocScalePx, miniature.cocScalePx, 1e-6, "K with proj[1][1] negated");

    // Focus clamps: 1:1 magnification, then the near plane.
    near(vsd::evaluateLens(lensSettings(1200.0f, 2.8f, 0.5f), proj, 1600.0f, 1.6f).focusM,
         2.305, 0.001, "Miniature focus clamped to 2f");
    near(vsd::evaluateLens(lensSettings(0.05f, 2.8f, 0.01f), proj, 1600.0f, 1.6f).focusM, 0.1,
         1e-4, "tiny-sensor focus clamped to zNear");

    // Depth linearisation inverts the camera's own projection.
    for (float z : {0.1f, 1.0f, 27.3f, 61.03f, 400.0f, 800.0f}) {
        const glm::vec4 clip = proj * glm::vec4(0.0f, 0.0f, -z, 1.0f);
        const float     d    = clip.z / clip.w;
        const float     back = vsd::viewDepthFromDevice(proj, d);
        check(std::abs(back - z) <= 1e-3f * z,
              "viewDepthFromDevice round trip at z = " + std::to_string(z) + " gave " +
                  std::to_string(back));
    }

    // Planar distance: along the view axis, not along the ray.
    const glm::mat4 view = camera.view();
    const glm::mat4 invView = glm::inverse(view);
    const glm::vec3 eye{invView[3]};
    const glm::vec3 fwd = -glm::normalize(glm::vec3(invView[2]));
    const glm::vec3 up  = glm::normalize(glm::vec3(invView[1]));
    near(vsd::planarDepth(view, eye + fwd * 10.0f), 10.0, 1e-3, "planar depth on axis");
    const float theta = glm::radians(20.0f);
    const glm::vec3 offAxis = eye + (fwd * std::cos(theta) + up * std::sin(theta)) * 10.0f;
    near(vsd::planarDepth(view, offAxis), 10.0 * std::cos(theta), 1e-3, "planar depth off axis");

    // The skip rule's bound.
    vsd::DofSettings defaults;
    near(vsd::maxPossibleCocPx(vsd::evaluateLens(defaults, proj, 1600.0f, 1.6f)), 24.0, 1e-4,
         "max radius at defaults");
    defaults.maxBlurPx = 0.0f;
    near(vsd::maxPossibleCocPx(vsd::evaluateLens(defaults, proj, 1600.0f, 1.6f)), 0.0, 0.0,
         "max radius with a zero cap");
    near(vsd::maxPossibleCocPx(
             vsd::evaluateLens(lensSettings(24.0f, 22.0f, 61.03f), proj, 1600.0f, 1.6f)),
         8.04, 0.05, "max radius, full frame at f/22");
    near(vsd::maxPossibleCocPx(
             vsd::evaluateLens(lensSettings(1.0f, 22.0f, 61.03f), proj, 1600.0f, 1.6f)),
         0.33, 0.01, "max radius, 1 mm sensor at f/22");
}

void checkTaps(int blades, float rotationDeg, float roundness) {
    const std::string label = "blades " + std::to_string(blades) + ", roundness " +
                              std::to_string(roundness) + ": ";
    const auto taps = vsd::buildBokehTaps(blades, glm::radians(rotationDeg), roundness);
    for (int rings = 1; rings <= vsd::kDofMaxRings; ++rings) {
        const uint32_t first = vsd::kDofTableStart[static_cast<size_t>(rings)];
        check(first + static_cast<uint32_t>(vsd::dofTapCount(rings)) <= vsd::kDofTapCount,
              label + "table fits");
        check(taps[first] == glm::vec4(0.0f, 0.0f, 0.0f, 1.0f), label + "centre tap");
        uint32_t i = first + 1;
        for (int k = 1; k <= rings; ++k) {
            double sum = 0.0;
            for (int j = 0; j < 8 * k; ++j, ++i) {
                sum += taps[i].w;
                check(glm::length(glm::vec2(taps[i])) <= 1.0f + 1e-5f,
                      label + "tap inside the unit disc");
                check(std::abs(taps[i].z - static_cast<float>(k) / (rings + 0.5f)) < 1e-6f,
                      label + "ring radius");
            }
            near(sum, 8.0 * k, 1e-4,
                 label + "ring " + std::to_string(k) + " of " + std::to_string(rings) + " weight");
        }
        if (rings < vsd::kDofMaxRings)
            check(i == vsd::kDofTableStart[static_cast<size_t>(rings) + 1],
                  label + "tables are contiguous");
        else
            check(i == vsd::kDofTapCount, label + "tables fill the array");
    }

    // The near gather's weights sum to exactly one inside a uniform near region,
    // whatever the region's radius against the tile's.
    for (float radius : {1.0f, 3.0f, 6.5f, 10.0f, 24.0f}) {
        const int      rings = vsd::dofRingCount(radius);
        const uint32_t first = vsd::kDofTableStart[static_cast<size_t>(rings)];
        for (float cs = 0.75f; cs <= radius + 1e-4f; cs += 0.05f) {
            double sum = 0.0;
            for (int t = 0; t < vsd::dofTapCount(rings); ++t) {
                const glm::vec4& tap = taps[first + static_cast<uint32_t>(t)];
                sum += vsd::dofSpread(tap.z * radius, cs) * tap.w /
                       vsd::tapsWithin(radius, rings, cs);
            }
            near(sum, 1.0, 1e-4,
                 label + "near weights at R " + std::to_string(radius) + ", cs " +
                     std::to_string(cs));
        }
    }
}

void checkOrientation() {
    // Five blades, no rotation: a vertex straight up, a flat edge straight down.
    // Ring 1 of the 1-ring table has 8 taps at 45 degree steps from +x.
    const auto  taps = vsd::buildBokehTaps(5, 0.0f, 0.0f);
    const float rho  = 1.0f / 1.5f;
    const glm::vec4 up   = taps[1 + 2];  // theta = 90
    const glm::vec4 down = taps[1 + 6];  // theta = 270
    near(up.x, 0.0, 1e-5, "vertex tap x");
    near(up.y, rho, 1e-5, "vertex tap is stored at +rho (f = 1)");
    near(glm::length(glm::vec2(down)) / rho, std::cos(glm::radians(36.0f)), 1e-5,
         "edge tap has f = cos 36");
    near(down.y, -rho * std::cos(glm::radians(36.0f)), 1e-5, "edge tap is stored at -y");
}

}  // namespace

int main() {
    checkLens();
    checkTaps(0, 0.0f, 0.0f);
    for (int blades : {5, 6, 9})
        for (float roundness : {0.0f, 0.5f}) checkTaps(blades, 17.0f, roundness);
    checkOrientation();
    if (failures == 0) std::printf("dof_lens_check: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
