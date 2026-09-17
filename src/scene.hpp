#pragma once

#include "gltf_animation.hpp"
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

// Geometry is addressed by mesh id, not by the Primitive enum: the built-ins
// occupy ids 0..kPrimitiveCount-1 and anything loaded from a glTF file is
// appended after them. Everything downstream - batching, sorting, drawing -
// only ever sees an id, so a model is not a special case.
using MeshId = uint32_t;
constexpr MeshId meshIdFor(Primitive primitive) {
    return static_cast<MeshId>(primitive);
}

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

// -------------------------------------------------------------------- textures

// One decoded image, RGBA8 and tightly packed. Four channels whatever the file
// had: three-channel formats are optional in Vulkan, and a single-channel one
// would need its own descriptor plumbing to save memory this demo has to spare.
// The renderer drops the pixels once they are on the GPU.
struct TextureImage {
    uint32_t             width  = 0;
    uint32_t             height = 0;
    std::vector<uint8_t> pixels;  // width * height * 4
    std::string          name;    // diagnostics only
};

// As much of glTF's sampler state as this renderer varies. Minification is
// always trilinear over a full mip chain - a 2048-square map on a
// hundred-pixel object aliases into noise otherwise, and no asset asks for
// anything else.
struct TextureSamplerDesc {
    VkSamplerAddressMode wrapU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    VkSamplerAddressMode wrapV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    // glTF's NEAREST magnification, which pixel-art textures do ask for.
    bool                 nearest = false;

    bool operator<(const TextureSamplerDesc& other) const {
        if (wrapU != other.wrapU) return wrapU < other.wrapU;
        if (wrapV != other.wrapV) return wrapV < other.wrapV;
        return nearest < other.nearest;
    }
};

// One texture slot of a material: which image, addressed how, read with which
// of the vertex's two texture coordinate sets.
struct TextureSlot {
    int32_t   image   = -1;  // index into SceneData::images; -1 = no texture
    uint32_t  sampler = 0;   // index into SceneData::samplers
    uint32_t  uvSet   = 0;   // 0 = TEXCOORD_0, 1 = TEXCOORD_1
    // KHR_texture_transform, in the form the shader applies: uv * scale +
    // offset. Rotation is the one part of the extension not carried; no sample
    // asset uses it, and a rotated map would need a second attribute here to
    // say so rather than a silently different result.
    glm::vec2 scale{1.0f, 1.0f};
    glm::vec2 offset{0.0f, 0.0f};

    bool present() const { return image >= 0; }
};

// The five maps of a glTF metallic-roughness material. The slot order is also
// the descriptor order in set 1 and the array order in the material uniform
// block, so the three cannot drift apart.
struct MaterialTextures {
    enum Slot : uint32_t {
        BaseColor = 0,
        MetallicRoughness,
        Normal,
        Occlusion,
        Emissive,
        SlotCount
    };

    std::array<TextureSlot, SlotCount> slots{};
    // KHR scaling factors that only mean anything alongside their map.
    float     normalScale       = 1.0f;
    float     occlusionStrength = 1.0f;
    // Emissive is a factor times a map, and glTF defaults the factor to black -
    // so an untextured set emits nothing without needing a flag to say so.
    glm::vec3 emissive{0.0f};

    bool any() const {
        for (const TextureSlot& slot : slots) {
            if (slot.present()) return true;
        }
        return false;
    }
};

// --------------------------------------------------------------------- objects

struct SceneObject {
    // One of the built-in primitives, unless modelPath names a glTF 2.0 file -
    // in which case that file's geometry is used instead.
    Primitive   primitive = Primitive::Box;
    std::string modelPath;
    glm::mat4   model{1.0f};
    Material    material;
    // True when the scene file gave a material explicitly. A model without one
    // keeps the materials its glTF file declares; with one, the scene file wins
    // for every part of the model.
    bool        materialGiven = false;
    // The scene file's material library key, empty for an inline material
    // object. Carried only so the picker's panel has something to call it -
    // nothing in the draw path reads it.
    std::string materialName;
    // Draws a faint reference grid on upward-facing surfaces; a presentation
    // detail of the ground plane rather than a material property.
    bool grid = false;
};

// ------------------------------------------------------------------ GPU layout

struct Vertex {
    glm::vec3 position;
    glm::vec3 normal;
    // Both of glTF's texture coordinate sets in one attribute. A material picks
    // per texture slot which half it reads, because glTF lets it: the watch
    // model's band uses TEXCOORD_0 for its normal map and TEXCOORD_1 for its
    // baked occlusion. One float4 rather than two float2s keeps that to a
    // single vertex attribute and a single varying.
    glm::vec4 uv{0.0f, 0.0f, 0.0f, 0.0f};  // xy = TEXCOORD_0, zw = TEXCOORD_1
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
//
// The texture set is part of what a batch IS, not a note attached to it: the
// maps arrive through a descriptor set bound per draw, and Vulkan 1.1 without
// descriptor indexing requires a descriptor index to be dynamically uniform -
// which a per-instance one inside an instanced draw is not. So instances that
// differ in their textures cannot share a draw, and the batching key says so.
struct DrawBatch {
    MeshId    mesh          = 0;
    uint32_t  textureSet    = 0;  // index into SceneData::textureSets
    uint32_t  firstInstance = 0;
    uint32_t  instanceCount = 0;
};

// A transparent instance keeps its centre so the renderer can sort it
// back-to-front against the camera every frame.
struct TransparentInstance {
    InstanceData data;
    glm::vec3    center{0.0f};
    MeshId       mesh       = 0;
    uint32_t     textureSet = 0;
};

// An instance whose model matrix is driven by a glTF node rather than fixed at
// load. Only instances on animated nodes get one, so a scene of still models
// costs nothing per frame.
struct AnimatedInstance {
    uint32_t  hierarchy = 0;       // index into SceneData::hierarchies
    uint32_t  node      = 0;
    glm::mat4 objectTransform{1.0f};  // the scene file's placement of the model
    // Where the evaluated matrix has to be written; -1 where it does not appear.
    // An instance is opaque or transparent, and a transparent one also has a
    // copy in the shadow pass's own primitive-grouped array.
    int32_t   opaqueIndex             = -1;
    int32_t   transparentIndex        = -1;
    int32_t   transparentShadowIndex  = -1;
};

// ---------------------------------------------------------------- picking

// An object-space bounding box per mesh, so the picker can reject most of a
// scene without touching a triangle. Accumulated while the geometry is
// appended, which is the only moment it is grouped by mesh anyway.
//
// Some of these are flat: the plane primitive is a quad at y = 0, so its box
// has no thickness at all. The picker inflates by an epsilon before testing
// rather than fattening them here, because the bounds themselves are true.
struct MeshBounds {
    glm::vec3 min{0.0f};
    glm::vec3 max{0.0f};
};

// One material as the UI sees it: a name to show, the values to edit, and
// every place those values have to be written back to.
//
// The three index lists are the point of this struct. Flattening scatters one
// authored material across up to three arrays - the opaque batch array, the
// camera-sorted transparent array, and the primitive-grouped copy of that
// array the shadow pass reads - and buildScene() is the last moment anything
// knows they belong together.
struct SceneMaterial {
    // The scene file's library key, or the glTF material's own name. Empty
    // only for an inline material object, which has no name to give.
    std::string name;
    uint32_t    textureSet = 0;  // index into SceneData::textureSets
    Material    material;        // authoritative after an edit
    // True when this material's transparency put its instances in the
    // transparent array. Latched at build: crossing the 0.001 threshold at
    // runtime would change array membership, batch keys and whether a
    // transmittance pass exists at all, so the UI disables that slider.
    bool        transparent = false;

    std::vector<uint32_t> opaqueIndices;
    // Parallel: transparentIndices[k] and transparentShadowIndices[k] are the
    // same surface seen by the scene pass and by the shadow pass. They must
    // always receive identical bytes - the caster writes
    // surfaceTransmittance(color.rgb, color.a) and the receiver divides its
    // own selfTransmittance back out, so any disagreement shows up as a
    // surface shadowing itself.
    std::vector<uint32_t> transparentIndices;
    std::vector<uint32_t> transparentShadowIndices;
};

// One authored SceneObject, kept so a click can name what it hit. buildScene()
// groups instances by mesh and texture set and loses this; the picker needs it
// back and nothing else does.
struct SceneObjectInfo {
    std::string name;  // model file stem, or the primitive's name

    // Indices into SceneData::materials. A primitive has exactly one. A model
    // has one per glTF material - the watch has fourteen parts but twelve
    // materials, because its animated seconds hand splits Hand Plastic and
    // Hand Metal across two nodes - unless the scene file gave the object a
    // material, which replaces the model's for every part, and then it has one
    // as well.
    std::vector<uint32_t> materials;
};

// One drawable instance, as the picker sees it. Deliberately carries no model
// matrix: an animated instance's transform is rewritten every frame by
// applySceneAnimation(), so the picker reads it back through the indices below
// and cannot test a stale pose. The light-marker cubes are not here and are not
// pickable - they live in a per-frame buffer of the renderer's own, never in
// SceneData.
struct PickableInstance {
    MeshId   mesh     = 0;
    uint32_t object   = 0;  // index into SceneData::objects
    uint32_t material = 0;  // index into SceneData::materials
    // Exactly one is set; the other stays -1.
    int32_t  opaqueIndex      = -1;
    int32_t  transparentIndex = -1;
};

struct SceneData {
    std::string name;

    // Every primitive's geometry concatenated into one pair of buffers.
    std::vector<Vertex>                          vertices;
    std::vector<uint32_t>                        indices;
    // Indexed by MeshId. The first kPrimitiveCount entries are the built-ins.
    std::vector<PrimitiveRange>                  meshes;

    // Every image any material references, the sampler states that address
    // them, and the per-material sets that name both. textureSets[0] is always
    // the untextured default: it is what every built-in primitive and every
    // scene-file material uses, so the common case is one descriptor set and
    // the batching below never splits over it.
    std::vector<TextureImage>       images;
    std::vector<TextureSamplerDesc> samplers;
    std::vector<MaterialTextures>   textureSets;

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

    // Node hierarchies and animation tracks of the glTF files this scene placed,
    // kept so the transforms can be re-evaluated every frame.
    std::vector<GltfHierarchy>    hierarchies;
    std::vector<AnimatedInstance> animatedInstances;
    float                         animationDuration = 0.0f;

    // What the picker needs and the draw path does not. Batching above groups
    // instances by mesh and texture set, which is exactly the wrong grouping
    // for a question like "what did I just click, and what is it made of" -
    // so authorship is recorded here on the way past instead of reconstructed
    // afterwards, which it could not be.
    std::vector<MeshBounds>       meshBounds;  // indexed by MeshId
    std::vector<SceneObjectInfo>  objects;
    std::vector<SceneMaterial>    materials;
    std::vector<PickableInstance> pickables;

    bool hasAnimation() const { return !animatedInstances.empty(); }

    // Instances, not authored objects: one glTF model contributes one per part.
    // `objects` above is the authored count.
    uint32_t instanceCount() const {
        return static_cast<uint32_t>(opaqueInstances.size() + transparentInstances.size());
    }
    uint32_t triangleCountFor(MeshId mesh) const {
        return meshes[mesh].indexCount / 3;
    }
};

// The one place a Material becomes instance bytes. buildScene() reaches it
// through toInstance() while flattening, and an edit reaches it directly, so
// the roughness floor, the transparency-to-alpha inversion and the blur gate
// exist once and cannot drift apart.
//
// Writes color, surface.x, surface.y and blur, and nothing else. surface.z is
// the unlit-marker flag and surface.w is the grid flag, so this sets the
// components it owns rather than assigning the vector - the ground plane in
// every shipped scene sets grid, and assigning would erase it.
void applyMaterialToInstance(const Material& material, InstanceData& instance);

// Placement and presentation, then the material through the funnel above.
InstanceData toInstance(const SceneObject& object);

// The live model matrix of a pickable, whichever array it lives in.
const glm::mat4& instanceModel(const SceneData& scene, const PickableInstance& pickable);

// Rewrites the model matrix of every animated instance for `time` seconds and
// returns true when anything moved. Cheap to call when nothing is animated.
bool applySceneAnimation(SceneData& scene, float time);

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
