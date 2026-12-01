#pragma once

// The CPU side of the uniform blocks in shaders/demo.slang, and what the app
// hands the renderer each frame. Shared by the Vulkan renderer and the WebGPU
// one in src/web/, which fill the same blocks for the same shader source.

#include "config.hpp"
#include "dof_lens.hpp"
#include "scene.hpp"

#include <array>
#include <cstdint>

namespace vsd {

// Must match the SceneUBO block in scene.vert / scene.frag (std140).
struct SceneUniforms {
    glm::mat4 view;
    glm::mat4 proj;
    glm::vec4 cameraPos;
    // One entry per light. std140 gives a vec4 array a 16-byte stride, which is
    // what a float4 array gets in the shader, so these line up without padding.
    glm::vec4 lightPos[kMaxLights];    // xyz = position, w = shadow far plane
    glm::vec4 lightColor[kMaxLights];  // rgb = colour,   w = intensity
    glm::vec4 ambient;     // rgb = colour,   w = intensity
    glm::vec4 fog;         // rgb = sky,      w = density
    glm::vec4 params;      // const bias, normal bias, pcf radius scale, transmittance on
    glm::vec4 frost;       // scatter radius scale, frosting ramp gain, unused, unused
    glm::vec4 screen;      // 1/extent.xy, backdrop top mip level, backdrop valid
    glm::vec4 tonemap;     // exposure, colour mode, unused, unused
    glm::vec4 lights;      // live light count, shadow-casting count, unused, unused
};

// Must match ShadowUniforms in shaders/demo.slang. Six mat4s exceed the
// 128-byte push constant size Vulkan guarantees, so they go in a UBO.
// The shader's float4 arrays are written out with a literal size, because a
// Slang module cannot include this header. If kMaxLights changes,
// shaders/demo.slang has to change with it.
static_assert(kMaxLights == 8, "shaders/demo.slang sizes its light arrays for eight");

struct ShadowUniforms {
    // Six faces per light, laid out light-major, so view index / 6 is the light
    // and view index % 6 is the face.
    glm::mat4 faceViewProj[kMaxLights * 6];
    // xyz = that light's position, w = the shadow far plane. Here rather than in
    // the push block because the fragment stage needs whichever light the view
    // belongs to, and only the vertex stage knows the view index.
    glm::vec4 lightPos[kMaxLights];
};

// Must match MaterialUniforms in shaders/demo.slang: the texture-side half of
// a glTF material, one block per texture set.
//
// The PBR factors - base colour, metallic, roughness - are deliberately NOT
// here. They already travel as per-instance vertex attributes, which is what
// lets a hundred differently coloured boxes share one draw; moving them into
// this block would make every distinct colour its own descriptor set. What is
// here is only what the maps themselves need, and a material with no maps
// needs none of it.
struct MaterialUniforms {
    // KHR_texture_transform, per slot: xy = scale, zw = offset.
    glm::vec4 uvTransform[MaterialTextures::SlotCount];
    // x = which TEXCOORD set the slot reads, y = 1 when it has a map.
    glm::vec4 uvControl[MaterialTextures::SlotCount];
    glm::vec4 emissive;  // rgb = emissive factor
    glm::vec4 scales;    // x = normal scale, y = occlusion strength
};

// Must match ShadowPushConstants in shaders/demo.slang.
struct ShadowPushConstants {
    // Which of the shadow-casting lights' six views this draw is for. Multiview reads the
    // same number from SV_ViewID instead and ignores this.
    uint32_t viewIndex;
};

struct LightState {
    glm::vec3 position{0.0f};
    glm::vec3 color{1.0f};
    float     intensity = 1.0f;
};

// Must match DofUniforms in shaders/demo.slang (std140). Every member is a
// vec4, so the layout is the declaration order with no padding.
struct DofUniforms {
    glm::vec4 lens;     // K, focus distance, radius cap (full px), debug view
    glm::vec4 depth;    // proj[3][2], proj[2][2], MSAA sample count, tile size
    glm::vec4 halfRes;  // half extent, 1 / half extent
    glm::vec4 fullRes;  // full extent, 1 / full extent
    glm::vec4 tiles;    // tile extent, unused, unused
    // The gather's ring tables, all four back to back; see buildBokehTaps.
    glm::vec4 taps[kDofTapCount];
};
static_assert(sizeof(DofUniforms) == 2704, "DofUniforms must match the std140 block");

// Everything that changes per frame and is decided outside the renderer.
struct FrameContext {
    glm::mat4 view{1.0f};
    glm::mat4 proj{1.0f};
    glm::vec3 cameraPos{0.0f};
    // Only the first Config::lightCount entries are live.
    std::array<LightState, kMaxLights> lights{};
    // Ambient and exposure are live: the UI owns them, so they arrive per frame
    // rather than sitting in the renderer's copy of the config.
    glm::vec3 ambientColor{0.42f, 0.52f, 0.72f};
    float     ambientIntensity = 0.26f;
    float     exposure         = 1.0f;
    // Seconds on the glTF animation clock; looped per animation by the
    // evaluator, so it may grow without bound.
    float     animationTime    = 0.0f;
    // Depth of field. Owned by App like exposure, and ignored unless the
    // renderer built depth of field (usesDof()).
    DofSettings dof{};
};

}  // namespace vsd
