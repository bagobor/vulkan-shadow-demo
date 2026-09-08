#pragma once

#include "vk_common.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace vsd {

// ------------------------------------------------------------------ primitives

// Built-in primitive meshes, addressed by name from a scene file. All are unit
// sized and centred on the origin so an object's transform does the placing;
// "plane" is the exception, a unit quad lying in XZ with its face at y = 0.
enum class Primitive : uint32_t { Plane = 0, Box, Sphere, Cylinder };
constexpr uint32_t kPrimitiveCount = 4;

const char* primitiveName(Primitive primitive);
// Returns false for an unrecognised name.
bool        primitiveFromName(const std::string& name, Primitive& out);

// ------------------------------------------------------------------- materials

// A physically-based material, as written in a scene file.
struct Material {
    glm::vec3 color{0.8f, 0.8f, 0.8f};  // base colour / albedo, linear
    float     metallic     = 0.0f;      // 0 = dielectric, 1 = metal
    float     roughness    = 0.5f;      // 0 = mirror, 1 = fully diffuse
    float     transparency = 0.0f;      // 0 = opaque, 1 = invisible
    // Frosting: how much the view *through* the surface is scattered. 0 = clear
    // glass, 1 = fully diffused. Distinct from `roughness`, which scatters what
    // reflects *off* the surface - a pane can be a sharp mirror and a frosted
    // window at once, and real etched glass usually is.
    float     blur         = 0.0f;

    bool isTransparent() const { return transparency > 0.001f; }
    // Frosting only means anything on a surface you can see through.
    bool isBlurred() const { return isTransparent() && blur > 0.001f; }
};

// --------------------------------------------------------------------- objects

struct SceneObject {
    Primitive primitive = Primitive::Box;
    glm::mat4 model{1.0f};
    Material  material;
    // Draws a faint reference grid on upward-facing surfaces; a presentation
    // detail of the ground plane rather than a material property.
    bool grid = false;
};

// ------------------------------------------------------------------ GPU layout

struct Vertex {
    glm::vec3 position;
    glm::vec3 normal;
};

// Per-instance vertex attributes. Kept in sync with demo.slang's InstanceInput.
struct InstanceData {
    glm::mat4 model;
    glm::vec4 color;    // rgb = albedo, a = alpha (1 - transparency)
    glm::vec4 surface;  // x = metallic, y = roughness, z = emissive, w = grid
    // Its own scalar attribute rather than a fifth component of `surface`:
    // only the refraction technique reads it, and a scalar vertex format says
    // so at the binding rather than in a comment.
    float     blur = 0.0f;
};

// Where one primitive's geometry lives inside the shared vertex/index buffers.
struct PrimitiveRange {
    uint32_t firstIndex   = 0;
    uint32_t indexCount   = 0;
    int32_t  vertexOffset = 0;
};

// A run of instances of one primitive, drawn with a single instanced draw.
struct DrawBatch {
    Primitive primitive     = Primitive::Box;
    uint32_t  firstInstance = 0;
    uint32_t  instanceCount = 0;
};

// A transparent instance keeps its centre so the renderer can sort it
// back-to-front against the camera every frame.
struct TransparentInstance {
    InstanceData data;
    glm::vec3    center{0.0f};
    Primitive    primitive = Primitive::Box;
};

struct SceneData {
    std::string name;

    // Every primitive's geometry concatenated into one pair of buffers.
    std::vector<Vertex>                          vertices;
    std::vector<uint32_t>                        indices;
    std::array<PrimitiveRange, kPrimitiveCount>  ranges{};

    // Opaque instances, grouped by primitive so each batch is one draw.
    std::vector<InstanceData> opaqueInstances;
    std::vector<DrawBatch>    opaqueBatches;

    // Transparent instances are re-ordered per frame, so they are kept apart.
    std::vector<TransparentInstance> transparentInstances;

    // The same instances grouped by primitive, for the shadow pass. Casters
    // accumulate through a multiplicative blend, which commutes - so unlike the
    // scene pass the shadow pass needs no camera ordering and can batch.
    std::vector<InstanceData> transparentShadowInstances;
    std::vector<DrawBatch>    transparentShadowBatches;

    // Three vertices at the end of the shared vertex buffer forming a triangle
    // that covers clip space. The tonemap pass draws them instead of deriving
    // positions from a vertex index: HLSL's SV_VertexID is base-relative, so
    // Slang lowers it to a subtraction that needs the shaderDrawParameters
    // device feature, and three vertices cost less than a feature dependency.
    uint32_t fullscreenFirstVertex = 0;

    uint32_t objectCount() const {
        return static_cast<uint32_t>(opaqueInstances.size() + transparentInstances.size());
    }
    uint32_t triangleCountFor(Primitive primitive) const {
        return ranges[static_cast<uint32_t>(primitive)].indexCount / 3;
    }
};

// Builds the shared primitive meshes and packs `objects` into instance arrays.
SceneData buildScene(std::string name, const std::vector<SceneObject>& objects);

// Vertex input plumbing.
std::array<VkVertexInputBindingDescription, 2> vertexBindingDescriptions();

// Only the bindings that `attributes` actually reference. A pipeline that
// declares a binding it never reads still needs a buffer bound there at draw
// time, which is a rule easy to break and hard to notice - so the binding list
// is derived from the attribute list rather than written out beside it.
std::vector<VkVertexInputBindingDescription> vertexBindingsFor(
    const std::vector<VkVertexInputAttributeDescription>& attributes);

// Every attribute this vertex/instance layout defines, one entry per location:
// which buffer binding it comes from, its format, and its byte offset. This is
// the single statement of where the data lives - it is not a list of what any
// one pass reads. Each pipeline takes the subset its own vertex entry point
// declares, via ShaderCatalog::vertexAttributesFor, so a pass that needs no
// normals simply does not name location 1 and a shader that starts reading a
// new location needs no matching edit here beyond declaring it once.
std::vector<VkVertexInputAttributeDescription> allVertexAttributeDescriptions();

}  // namespace vsd
