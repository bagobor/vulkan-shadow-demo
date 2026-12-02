// CPU checks for animation sampling on untrusted keyframes: the loader has to
// refuse times the evaluator's binary search cannot survive, and the evaluator
// has to stay inside its arrays whatever it is handed. Runs every check, prints
// a FAIL line for each one that fails, and returns non-zero if any did; run
// through ctest or directly. Needs no download - the files it loads are written
// here, with the buffer inline as a data URI.
#include "vsd/gltf_animation.hpp"
#include "vsd/gltf_loader.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++failures;
    }
}

// The world translation of node 0 after evaluating a one-node hierarchy.
glm::vec3 translationAt(const vsd::GltfSampler& sampler, float duration, float time) {
    vsd::GltfHierarchy hierarchy;
    hierarchy.nodes.resize(1);
    vsd::GltfAnimation animation;
    animation.samplers = {sampler};
    animation.channels = {vsd::GltfChannel{0, vsd::GltfPath::Translation, 0}};
    animation.duration = duration;
    hierarchy.animations = {animation};
    hierarchy.duration   = duration;
    return glm::vec3(vsd::evaluateGltfNodes(hierarchy, time)[0][3]);
}

// The evaluator is fed hand-built samplers as well as loaded ones, so it cannot
// lean on the loader's checks: every read has to be bounded by what the arrays
// actually hold. Each case below indexed past the end of `times`, `values` or
// both before the evaluator clamped its key count, and AddressSanitizer reports
// all three as heap overflows against the unclamped code.
void checkEvaluatorBounds() {
    const float nan = std::numeric_limits<float>::quiet_NaN();

    // A NaN last key. Every comparison against it is false, so the binary
    // search walks off the end instead of stopping at it; the duration comes
    // from elsewhere (another sampler, in a real file), so the clock is finite.
    vsd::GltfSampler nanTail;
    nanTail.times  = {0.0f, 1.0f, nan};
    nanTail.values = {glm::vec4(1, 0, 0, 0), glm::vec4(2, 0, 0, 0), glm::vec4(3, 0, 0, 0)};
    check(translationAt(nanTail, 2.0f, 1.5f) == glm::vec3(3, 0, 0),
          "a NaN last key holds the last value rather than reading past it");

    // Fewer values than times. Only as many keys as both arrays cover exist.
    vsd::GltfSampler shortValues;
    shortValues.times  = {0.0f, 1.0f, 2.0f, 3.0f};
    shortValues.values = {glm::vec4(1, 0, 0, 0), glm::vec4(2, 0, 0, 0)};
    check(translationAt(shortValues, 3.0f, 2.5f) == glm::vec3(2, 0, 0),
          "a sampler with fewer values than times holds its last covered key");

    // CUBICSPLINE stores three values per key; two values are not one key, so
    // there is nothing to interpolate and the sampler holds what it has. Past
    // the last key, where the unclamped code read the value of key 1 at [4].
    vsd::GltfSampler shortCubic;
    shortCubic.interpolation = vsd::GltfInterpolation::CubicSpline;
    shortCubic.times         = {0.0f, 1.0f};
    shortCubic.values        = {glm::vec4(5, 0, 0, 0), glm::vec4(6, 0, 0, 0)};
    check(translationAt(shortCubic, 2.0f, 1.5f) == glm::vec3(6, 0, 0),
          "a cubic sampler too short for one key stays inside its values");

    // And the well-formed case still interpolates, so none of the above is
    // passing because sampling stopped working altogether.
    vsd::GltfSampler linear;
    linear.times  = {0.0f, 2.0f};
    linear.values = {glm::vec4(0, 0, 0, 0), glm::vec4(4, 0, 0, 0)};
    check(translationAt(linear, 3.0f, 1.0f) == glm::vec3(2, 0, 0),
          "a well-formed linear sampler interpolates halfway");
}

std::string base64(const std::vector<uint8_t>& bytes) {
    static const char* alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < bytes.size(); i += 3) {
        const uint32_t a = bytes[i];
        const uint32_t b = i + 1 < bytes.size() ? bytes[i + 1] : 0;
        const uint32_t c = i + 2 < bytes.size() ? bytes[i + 2] : 0;
        const uint32_t n = (a << 16) | (b << 8) | c;
        out += alphabet[(n >> 18) & 63];
        out += alphabet[(n >> 12) & 63];
        out += i + 1 < bytes.size() ? alphabet[(n >> 6) & 63] : '=';
        out += i + 2 < bytes.size() ? alphabet[n & 63] : '=';
    }
    return out;
}

// One triangle, so the loader has geometry to accept, and one node animated by
// a two-key LINEAR translation track with the given times.
std::string writeAnimatedTriangle(const std::string& name, float t0, float t1) {
    std::vector<float> floats = {t0, t1,                                   // input
                                 0, 0, 0, 1, 0, 0,                         // output
                                 0, 0, 0, 1, 0, 0, 0, 1, 0};               // positions
    std::vector<uint8_t> bytes(floats.size() * sizeof(float));
    std::memcpy(bytes.data(), floats.data(), bytes.size());

    const std::string json =
        R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],)"
        R"("nodes":[{"mesh":0}],)"
        R"("meshes":[{"primitives":[{"attributes":{"POSITION":2}}]}],)"
        R"("buffers":[{"byteLength":)" + std::to_string(bytes.size()) +
        R"(,"uri":"data:application/octet-stream;base64,)" + base64(bytes) + R"("}],)"
        R"("bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":8},)"
        R"({"buffer":0,"byteOffset":8,"byteLength":24},)"
        R"({"buffer":0,"byteOffset":32,"byteLength":36}],)"
        R"("accessors":[{"bufferView":0,"componentType":5126,"count":2,"type":"SCALAR"},)"
        R"({"bufferView":1,"componentType":5126,"count":2,"type":"VEC3"},)"
        R"({"bufferView":2,"componentType":5126,"count":3,"type":"VEC3",)"
        R"("min":[0,0,0],"max":[1,1,0]}],)"
        R"("animations":[{"samplers":[{"input":0,"output":1,"interpolation":"LINEAR"}],)"
        R"("channels":[{"sampler":0,"target":{"node":0,"path":"translation"}}]}]})";

    const std::filesystem::path path =
        std::filesystem::temp_directory_path() / ("vsd_animation_check_" + name + ".gltf");
    std::ofstream(path) << json;
    return path.string();
}

// What the evaluator's search needs and cgltf_validate does not check: it
// compares key counts, never the keys. The spec requires the input to be
// strictly increasing, and a NaN or a step backwards breaks the search rather
// than just the pose.
void checkLoaderRejects() {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();

    struct Case {
        const char* name;
        float       t0, t1;
        bool        accepted;
    };
    const Case cases[] = {
        {"increasing", 0.0f, 1.0f, true},
        {"equal", 1.0f, 1.0f, true},  // exporters write these; harmless to the search
        {"nan_last", 0.0f, nan, false},
        {"nan_first", nan, 1.0f, false},
        {"infinite", 0.0f, inf, false},
        {"decreasing", 1.0f, 0.0f, false},
    };

    for (const Case& c : cases) {
        const std::string path = writeAnimatedTriangle(c.name, c.t0, c.t1);
        bool        threw = false;
        std::string message;
        try {
            const vsd::GltfModel model = vsd::loadGltfFile(path, /*withTextures=*/false);
            check(!model.hierarchy.animations.empty(),
                  std::string(c.name) + ": an accepted file keeps its animation");
        } catch (const std::exception& error) {
            threw   = true;
            message = error.what();
        }
        std::filesystem::remove(path);

        if (c.accepted) {
            check(!threw, std::string(c.name) + ": keyframe times are accepted (" + message + ")");
        } else {
            check(threw && message.find("keyframe times") != std::string::npos,
                  std::string(c.name) + ": keyframe times are refused by name, got \"" +
                      message + "\"");
        }
    }
}

}  // namespace

int main() {
    try {
        checkEvaluatorBounds();
        checkLoaderRejects();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL: threw: %s\n", error.what());
        return 1;
    }
    if (failures > 0) return 1;
    std::printf("animation_check: all checks passed\n");
    return 0;
}
