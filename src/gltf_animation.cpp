#include "gltf_animation.hpp"

#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace vsd {

namespace {

// Where `time` falls in a sampler's keyframes, and how far between them.
struct Span {
    size_t first  = 0;
    size_t second = 0;
    float  factor = 0.0f;
};

// Only the first `keys` times are searched: that is how many keyframes the
// sampler has values for, and nothing past it may be read.
Span findSpan(const std::vector<float>& times, size_t keys, float time) {
    Span span;
    if (keys < 2) return span;
    if (time <= times.front()) return span;
    if (time >= times[keys - 1]) {
        span.first = span.second = keys - 1;
        return span;
    }
    // upper_bound rather than a scan: a 60-second second-hand track is 121
    // keyframes, and something longer would be worse.
    const auto end  = times.begin() + static_cast<std::ptrdiff_t>(keys);
    const auto next = std::upper_bound(times.begin(), end, time);
    // The loader refuses non-finite and decreasing times, but hand-built
    // samplers reach here too. A NaN key compares false both ways, which can
    // walk the search off either end; hold the end it reached instead.
    if (next == times.begin()) return span;
    if (next == end) {
        span.first = span.second = keys - 1;
        return span;
    }
    span.second      = static_cast<size_t>(next - times.begin());
    span.first       = span.second - 1;
    const float span0 = times[span.first];
    const float span1 = times[span.second];
    span.factor       = span1 > span0 ? (time - span0) / (span1 - span0) : 0.0f;
    return span;
}

glm::vec4 sampleAt(const GltfSampler& sampler, float time, bool rotation) {
    if (sampler.values.empty()) return glm::vec4(0.0f);

    // As many keyframes as there are both times and values for. A loaded file
    // has the two in step - cgltf_validate compares the counts - but a sampler
    // built by hand need not, and every index below is bounded by this rather
    // than by either array alone.
    const bool   cubic = sampler.interpolation == GltfInterpolation::CubicSpline;
    const size_t keys  = std::min(sampler.times.size(), sampler.values.size() / (cubic ? 3 : 1));
    if (keys < 2) {
        // Nothing to interpolate. A cubic key's value is its middle entry.
        return sampler.values[cubic && sampler.values.size() > 1 ? 1 : 0];
    }

    const Span span = findSpan(sampler.times, keys, time);

    if (sampler.interpolation == GltfInterpolation::Step) {
        return sampler.values[span.first];
    }
    if (cubic) {
        // Three values per keyframe: in-tangent, value, out-tangent. With
        // span.second < keys, b + 2 < 3 * keys <= values.size().
        const size_t a = span.first * 3;
        const size_t b = span.second * 3;
        const float dt = sampler.times[span.second] - sampler.times[span.first];
        const float t  = span.factor;
        const float t2 = t * t;
        const float t3 = t2 * t;
        const glm::vec4 p0 = sampler.values[a + 1];
        const glm::vec4 m0 = sampler.values[a + 2] * dt;
        const glm::vec4 p1 = sampler.values[b + 1];
        const glm::vec4 m1 = sampler.values[b + 0] * dt;
        const glm::vec4 value = (2.0f * t3 - 3.0f * t2 + 1.0f) * p0 +
                                (t3 - 2.0f * t2 + t) * m0 +
                                (-2.0f * t3 + 3.0f * t2) * p1 + (t3 - t2) * m1;
        if (!rotation) return value;
        const glm::quat q = glm::normalize(glm::quat(value.w, value.x, value.y, value.z));
        return glm::vec4(q.x, q.y, q.z, q.w);
    }

    const glm::vec4 from = sampler.values[span.first];
    const glm::vec4 to   = sampler.values[span.second];
    if (!rotation) return glm::mix(from, to, span.factor);

    // Rotations are quaternions: slerp, not lerp, or the hand slows in the
    // middle of every keyframe interval.
    const glm::quat a(from.w, from.x, from.y, from.z);
    const glm::quat b(to.w, to.x, to.y, to.z);
    const glm::quat q = glm::normalize(glm::slerp(a, b, span.factor));
    return glm::vec4(q.x, q.y, q.z, q.w);
}

}  // namespace

std::vector<glm::mat4> evaluateGltfNodes(const GltfHierarchy& hierarchy, float time) {
    std::vector<glm::vec3> translation(hierarchy.nodes.size());
    std::vector<glm::quat> rotation(hierarchy.nodes.size());
    std::vector<glm::vec3> scale(hierarchy.nodes.size());
    for (size_t n = 0; n < hierarchy.nodes.size(); ++n) {
        translation[n] = hierarchy.nodes[n].translation;
        rotation[n]    = hierarchy.nodes[n].rotation;
        scale[n]       = hierarchy.nodes[n].scale;
    }

    for (const GltfAnimation& animation : hierarchy.animations) {
        const float looped =
            animation.duration > 0.0f ? std::fmod(time, animation.duration) : 0.0f;
        for (const GltfChannel& channel : animation.channels) {
            if (channel.sampler >= animation.samplers.size()) continue;
            const GltfSampler& sampler = animation.samplers[channel.sampler];
            const glm::vec4    value =
                sampleAt(sampler, looped, channel.path == GltfPath::Rotation);
            switch (channel.path) {
                case GltfPath::Translation:
                    translation[channel.node] = glm::vec3(value);
                    break;
                case GltfPath::Rotation:
                    rotation[channel.node] = glm::quat(value.w, value.x, value.y, value.z);
                    break;
                case GltfPath::Scale:
                    scale[channel.node] = glm::vec3(value);
                    break;
            }
        }
    }

    std::vector<glm::mat4> local(hierarchy.nodes.size());
    for (size_t n = 0; n < hierarchy.nodes.size(); ++n) {
        local[n] = glm::translate(glm::mat4(1.0f), translation[n]) *
                   glm::mat4_cast(rotation[n]) * glm::scale(glm::mat4(1.0f), scale[n]);
    }

    // Parents may appear after their children in the file, so resolve by
    // walking up rather than assuming an order.
    std::vector<glm::mat4> world(hierarchy.nodes.size());
    std::vector<bool>      done(hierarchy.nodes.size(), false);
    std::vector<uint32_t>  chain;
    for (size_t n = 0; n < hierarchy.nodes.size(); ++n) {
        if (done[n]) continue;
        chain.clear();
        int32_t walk = static_cast<int32_t>(n);
        while (walk >= 0 && !done[walk]) {
            chain.push_back(static_cast<uint32_t>(walk));
            walk = hierarchy.nodes[walk].parent;
        }
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
            const int32_t parent = hierarchy.nodes[*it].parent;
            world[*it]  = parent >= 0 ? world[parent] * local[*it] : local[*it];
            done[*it]   = true;
        }
    }
    return world;
}

}  // namespace vsd
