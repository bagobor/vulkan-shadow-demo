#pragma once

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace vsd {

// The node hierarchy and animation tracks of a glTF file, with no geometry.
// Kept apart from the loader so SceneData can hold one without depending on
// mesh types, and so the evaluator can be read on its own.

enum class GltfPath : uint32_t { Translation, Rotation, Scale };
enum class GltfInterpolation : uint32_t { Linear, Step, CubicSpline };

struct GltfSampler {
    std::vector<float>     times;
    // xyz for translation and scale; a quaternion for rotation. CUBICSPLINE
    // stores three values per keyframe (in-tangent, value, out-tangent), so
    // `values` is three times as long as `times` for that interpolation.
    std::vector<glm::vec4> values;
    GltfInterpolation      interpolation = GltfInterpolation::Linear;
};

struct GltfChannel {
    uint32_t node    = 0;
    GltfPath path    = GltfPath::Translation;
    uint32_t sampler = 0;
};

struct GltfAnimation {
    std::string              name;
    std::vector<GltfSampler> samplers;
    std::vector<GltfChannel> channels;
    float                    duration = 0.0f;
};

struct GltfNode {
    int32_t   parent = -1;
    glm::vec3 translation{0.0f};
    glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    glm::vec3 scale{1.0f};
    // True when an animation channel targets this node, or targets any ancestor
    // of it - a child moves when its parent does.
    bool      animated = false;
};

struct GltfHierarchy {
    std::vector<GltfNode>      nodes;
    std::vector<GltfAnimation> animations;
    // The longest animation, so a caller can loop without asking each one.
    float                      duration = 0.0f;

    bool animated() const { return !animations.empty() && duration > 0.0f; }
};

// World matrix per node with every animation applied at `time` seconds, looped
// over each animation's own duration. Nodes the animations never touch still
// get their rest transform, so the result can be indexed by any node id.
std::vector<glm::mat4> evaluateGltfNodes(const GltfHierarchy& hierarchy, float time);

}  // namespace vsd
