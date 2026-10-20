#pragma once

// Thin-lens depth of field, shared by App (focus, readouts), Renderer (uniforms)
// and tests/dof_lens_check.cpp. Header-only and Vulkan-free apart from the glm
// configuration, which vk_common.hpp must set before any glm include.
#include "vk_common.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>

namespace vsd {

// A near-field disc is gathered by the tiles around it, so one tile of
// dilation (in half-res pixels) must cover the largest radius (full-res).
inline constexpr uint32_t kDofTileSize    = 24;     // half px
inline constexpr float    kDofMaxRadiusPx = 48.0f;  // full px
inline constexpr float    kDofRingSpacing = 6.0f;   // half px between tap rings
inline constexpr int      kDofMaxRings    = 4;
inline constexpr uint32_t kDofTapCount    = 164;    // 9 + 25 + 49 + 81
// Where the n-ring table starts in the tap array; index 0 is unused.
inline constexpr std::array<uint32_t, 5> kDofTableStart{0, 0, 9, 34, 83};
static_assert(2 * kDofTileSize >= kDofMaxRadiusPx);
// The default orbit's distance to its target (see camera.hpp), so manual focus
// starts where the camera is looking. Not read from Camera: its constants are private.
inline constexpr float kDofDefaultFocusM = 61.03f;

struct DofSettings {
    bool  enabled          = false;
    bool  autofocus        = true;
    float fNumber          = 2.8f;
    float focusDistance    = kDofDefaultFocusM;  // metres, along the view axis
    // The field of view is fixed, so the sensor size is what sets the focal
    // length, and with it how much anything blurs. A full-frame camera is
    // almost pinhole-sharp at this scene's 60 m working distance; a 1200 mm
    // "sensor" treats the scene as a 1:50 miniature, which is the look people
    // expect when they turn depth of field on.
    float sensorHeightMm   = 1200.0f;
    float maxBlurPx        = 24.0f;  // full-res radius cap, at most kDofMaxRadiusPx
    int   blades           = 0;      // 0 = circular, else 3..9
    float bladeRotationDeg = 0.0f;   // 0 = a vertex at 12 o'clock, positive = counter-clockwise
    float roundness        = 0.0f;   // 0 = straight blades, 1 = circle
    int   debugView        = 0;      // 0 final, 1 CoC, 2 near field, 3 behind, 4 tiles, 5 focus plane
};

struct LensModel {
    float focalM      = 0.0f;  // focal length that gives the camera's field of view on this sensor
    float focusM      = 0.0f;  // focus distance, clamped to where the thin lens stays finite
    float cocScalePx  = 0.0f;  // K: r(z) = K * (z - s) / z, in framebuffer pixels
    float maxRadiusPx = 0.0f;  // radius cap, full-res pixels
    float zNear       = 0.0f;
    float zFar        = 0.0f;
    // Readout only: sharpness judged by the usual circle of confusion of the
    // sensor diagonal / 1500. Infinity where the far limit is unbounded.
    float hyperfocalM = 0.0f;
    float nearSharpM  = 0.0f;
    float farSharpM   = 0.0f;
};

// Planar distance of a view-space depth-buffer value. With a [0,1] depth range
// and a right-handed perspective, d = -P22 + P32 / z, so z = P32 / (d + P22).
inline float viewDepthFromDevice(const glm::mat4& proj, float d) {
    return proj[3][2] / (d + proj[2][2]);
}

// Distance along the view axis, which is what the depth buffer measures.
inline float planarDepth(const glm::mat4& view, const glm::vec3& p) {
    return -(view * glm::vec4(p, 1.0f)).z;
}

// The camera's lens for a sensor of the given height, projected onto a
// framebuffer `heightPx` rows tall.
//   blur disc diameter on the sensor = (f/N) * f/(s - f) * |z - s| / z
//   radius in pixels                 = that / 2 * H / h
// f is not an input: at a fixed field of view it is 0.5 * h * |proj[1][1]|.
inline LensModel evaluateLens(const DofSettings& settings, const glm::mat4& proj,
                              float heightPx, float aspect) {
    LensModel lens;
    const float p     = std::abs(proj[1][1]);  // the camera flips its sign for Vulkan
    const float h     = settings.sensorHeightMm * 1e-3f;
    const float n     = std::max(settings.fNumber, 0.1f);
    lens.zNear        = proj[3][2] / proj[2][2];
    lens.zFar         = proj[3][2] / (proj[2][2] + 1.0f);
    lens.focalM       = 0.5f * h * p;
    // Below 2f (1:1 magnification) the thin lens runs off towards s = f, where
    // the blur diverges; nothing nearer than the near plane is visible anyway.
    lens.focusM       = std::max({settings.focusDistance, 2.0f * lens.focalM, lens.zNear});
    const float f     = lens.focalM;
    const float s     = lens.focusM;
    lens.cocScalePx   = f * f / (2.0f * n * (s - f)) * (heightPx / h);
    lens.maxRadiusPx  = std::clamp(settings.maxBlurPx, 0.0f, kDofMaxRadiusPx);

    const float diagonal = h * std::sqrt(1.0f + aspect * aspect);
    const float coc      = diagonal / 1500.0f;
    lens.hyperfocalM     = f * f / (n * coc) + f;
    const float hf       = lens.hyperfocalM;
    lens.nearSharpM      = s * (hf - f) / (hf + s - 2.0f * f);
    lens.farSharpM       = s >= hf ? std::numeric_limits<float>::infinity()
                                   : s * (hf - f) / (hf - s);
    return lens;
}

// Signed blur radius in full-res pixels; negative in front of the focus plane.
inline float signedCocPx(const LensModel& lens, float viewDepthM) {
    const float r = lens.cocScalePx * (viewDepthM - lens.focusM) / viewDepthM;
    return std::clamp(r, -lens.maxRadiusPx, lens.maxRadiusPx);
}

// The largest radius anything between the clip planes can have. r(z) is
// monotonic in z, so the two ends bound it.
inline float maxPossibleCocPx(const LensModel& lens) {
    return std::max(std::abs(signedCocPx(lens, lens.zNear)),
                    std::abs(signedCocPx(lens, lens.zFar)));
}

inline int dofRingCount(float radiusHalfPx) {
    return std::clamp(static_cast<int>(std::ceil(radiusHalfPx / kDofRingSpacing)), 1,
                      kDofMaxRings);
}

inline int dofTapCount(int rings) { return 1 + 4 * rings * (rings + 1); }

// A one-pixel soft edge: 1 well inside the disc, 0 beyond it.
inline float dofSpread(float dist, float reach) {
    return std::clamp(reach - dist + 1.0f, 0.0f, 1.0f);
}

// How many taps of an n-ring table a disc of radius `coc` covers, with the
// same soft edge the gather uses. Ring k sits at k*R/(n+0.5) and its weights
// sum to 8k, so dividing a sample's weight by this shares its energy exactly
// among the taps it reaches. Mirrors dofTapsWithin() in shaders/demo.slang.
inline float tapsWithin(float radius, int rings, float coc) {
    float n = 1.0f;  // the centre tap: spread(0, coc) = 1 for coc >= 0
    for (int k = 1; k <= rings; ++k)
        n += static_cast<float>(8 * k) *
             dofSpread(static_cast<float>(k) * radius / (static_cast<float>(rings) + 0.5f), coc);
    return n;
}

// The gather's tap tables, all four concatenated. Each entry is
// (x, y, ring radius, area weight), with the offset in units of the gather
// radius, already in uv orientation.
//
// The aperture shape is laid out in y-up lens space, angle counter-clockwise
// from +x as seen on screen. A gather at p receives a sample at p + o exactly
// when p lies inside that sample's shape, i.e. when -o does, so the offset is
// negated; uv's y points down, which negates y once more. Hence
// (-rho*f*cos, +rho*f*sin).
//
// Every tap stands for the same area of its table (pi*R^2 / count). A polygon
// shrinks each tap's radius by f, so its area weight is f^2, normalised per
// ring so that ring k's weights still sum to 8k.
inline std::array<glm::vec4, kDofTapCount> buildBokehTaps(int blades, float rotationRad,
                                                          float roundness) {
    constexpr float kPi = std::numbers::pi_v<float>;
    std::array<glm::vec4, kDofTapCount> taps{};
    const bool  polygon = blades >= 3;
    const float wedge   = polygon ? 2.0f * kPi / static_cast<float>(blades) : 0.0f;
    const float apothem = polygon ? std::cos(kPi / static_cast<float>(blades)) : 1.0f;
    const float phase   = 0.5f * kPi + rotationRad;  // puts a vertex at 12 o'clock
    const float round   = std::clamp(roundness, 0.0f, 1.0f);

    auto shape = [&](float theta) {
        if (!polygon) return 1.0f;
        float a = std::fmod(theta - phase, wedge);
        if (a < 0.0f) a += wedge;
        const float f = apothem / std::cos(a - 0.5f * wedge);
        return f + (1.0f - f) * round;
    };

    for (int rings = 1; rings <= kDofMaxRings; ++rings) {
        uint32_t out = kDofTableStart[static_cast<size_t>(rings)];
        taps[out++]  = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
        for (int k = 1; k <= rings; ++k) {
            const int   count  = 8 * k;
            const float rho    = static_cast<float>(k) / (static_cast<float>(rings) + 0.5f);
            const float offset = (k % 2 == 0) ? 0.5f : 0.0f;  // stagger even rings
            std::array<float, 8 * kDofMaxRings> f{};
            float meanSq = 0.0f;
            for (int j = 0; j < count; ++j) {
                const float theta = 2.0f * kPi * (static_cast<float>(j) + offset) /
                                    static_cast<float>(count);
                f[static_cast<size_t>(j)] = shape(theta);
                meanSq += f[static_cast<size_t>(j)] * f[static_cast<size_t>(j)];
            }
            meanSq /= static_cast<float>(count);
            for (int j = 0; j < count; ++j) {
                const float theta = 2.0f * kPi * (static_cast<float>(j) + offset) /
                                    static_cast<float>(count);
                const float fj = f[static_cast<size_t>(j)];
                taps[out++] = glm::vec4(-rho * fj * std::cos(theta), rho * fj * std::sin(theta),
                                        rho, fj * fj / meanSq);
            }
        }
    }
    return taps;
}

}  // namespace vsd
