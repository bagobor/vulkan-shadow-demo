#include "scene.hpp"

#include "gltf_loader.hpp"

#include <meshoptimizer.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <iterator>
#include <map>
#include <numeric>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>

namespace vsd {
namespace {

constexpr float kPi = 3.14159265358979323846f;

struct Mesh {
    std::vector<Vertex>   vertices;
    std::vector<uint32_t> indices;
};

// The four corners in winding order carry the unit square in the same order, so
// a texture lands on a quad the right way up whichever face it is.
constexpr glm::vec2 kQuadUv[4] = {{0.0f, 1.0f}, {1.0f, 1.0f}, {1.0f, 0.0f}, {0.0f, 0.0f}};

void addQuad(Mesh& mesh, const glm::vec3& normal, const glm::vec3 corners[4]) {
    const uint32_t base = static_cast<uint32_t>(mesh.vertices.size());
    for (int i = 0; i < 4; ++i) {
        // The built-ins have one texture coordinate set, so TEXCOORD_1 mirrors
        // it: a material that asks for the second set on a primitive gets the
        // first rather than a degenerate zero.
        mesh.vertices.push_back(
            {corners[i], normal, {kQuadUv[i].x, kQuadUv[i].y, kQuadUv[i].x, kQuadUv[i].y}});
    }
    mesh.indices.insert(mesh.indices.end(),
                        {base + 0, base + 1, base + 2, base + 2, base + 3, base + 0});
}

// TEXCOORD_0 and TEXCOORD_1 set alike, for the built-in primitives.
constexpr glm::vec4 bothUv(float u, float v) { return {u, v, u, v}; }

// A unit quad in XZ with its face at y = 0, wound counter-clockwise seen from
// above. Scaling this is how a scene file makes a large ground plane.
Mesh makePlane() {
    Mesh mesh;
    constexpr float h = 0.5f;
    const glm::vec3 corners[4] = {{-h, 0.0f, h}, {h, 0.0f, h}, {h, 0.0f, -h}, {-h, 0.0f, -h}};
    addQuad(mesh, {0.0f, 1.0f, 0.0f}, corners);
    return mesh;
}

// A unit cube: 24 vertices rather than 8, so each face gets a flat normal.
// Every face is wound counter-clockwise as seen from outside.
Mesh makeBox() {
    Mesh mesh;
    constexpr float h = 0.5f;
    const glm::vec3 faces[6][4] = {
        {{h, -h, h}, {h, -h, -h}, {h, h, -h}, {h, h, h}},        // +X
        {{-h, -h, -h}, {-h, -h, h}, {-h, h, h}, {-h, h, -h}},    // -X
        {{-h, h, h}, {h, h, h}, {h, h, -h}, {-h, h, -h}},        // +Y
        {{-h, -h, -h}, {h, -h, -h}, {h, -h, h}, {-h, -h, h}},    // -Y
        {{-h, -h, h}, {h, -h, h}, {h, h, h}, {-h, h, h}},        // +Z
        {{h, -h, -h}, {-h, -h, -h}, {-h, h, -h}, {h, h, -h}},    // -Z
    };
    const glm::vec3 normals[6] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0},
                                  {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    for (int face = 0; face < 6; ++face) addQuad(mesh, normals[face], faces[face]);
    return mesh;
}

// A unit-diameter UV sphere with smooth normals.
Mesh makeSphere(uint32_t rings = 24, uint32_t segments = 48) {
    Mesh mesh;
    for (uint32_t ring = 0; ring <= rings; ++ring) {
        const float phi = kPi * static_cast<float>(ring) / static_cast<float>(rings);
        for (uint32_t segment = 0; segment <= segments; ++segment) {
            const float theta =
                2.0f * kPi * static_cast<float>(segment) / static_cast<float>(segments);
            const glm::vec3 normal{std::sin(phi) * std::cos(theta), std::cos(phi),
                                   std::sin(phi) * std::sin(theta)};
            // Equirectangular: longitude across, latitude down. The seam falls
            // on the duplicated segment == segments column, which is why the
            // ring loop runs to segments inclusive.
            const float u = static_cast<float>(segment) / static_cast<float>(segments);
            const float v = static_cast<float>(ring) / static_cast<float>(rings);
            mesh.vertices.push_back({normal * 0.5f, normal, bothUv(u, v)});
        }
    }
    const uint32_t stride = segments + 1;
    for (uint32_t ring = 0; ring < rings; ++ring) {
        for (uint32_t segment = 0; segment < segments; ++segment) {
            const uint32_t a = ring * stride + segment;      // this ring
            const uint32_t b = a + stride;                   // the ring below
            // Wound counter-clockwise seen from outside: {a, b, a+1} would put
            // the geometric normal on the inside and the sphere would be culled
            // inside out.
            mesh.indices.insert(mesh.indices.end(), {a, a + 1, b, a + 1, b + 1, b});
        }
    }
    return mesh;
}

// A unit-diameter, unit-height cylinder with flat caps and smooth side normals.
Mesh makeCylinder(uint32_t segments = 48) {
    Mesh mesh;
    constexpr float h = 0.5f;

    // Side wall.
    for (uint32_t segment = 0; segment <= segments; ++segment) {
        const float theta =
            2.0f * kPi * static_cast<float>(segment) / static_cast<float>(segments);
        const glm::vec3 normal{std::cos(theta), 0.0f, std::sin(theta)};
        const float     u = static_cast<float>(segment) / static_cast<float>(segments);
        mesh.vertices.push_back({{normal.x * h, -h, normal.z * h}, normal, bothUv(u, 1.0f)});
        mesh.vertices.push_back({{normal.x * h, h, normal.z * h}, normal, bothUv(u, 0.0f)});
    }
    for (uint32_t segment = 0; segment < segments; ++segment) {
        const uint32_t a = segment * 2;
        mesh.indices.insert(mesh.indices.end(), {a, a + 1, a + 2, a + 2, a + 1, a + 3});
    }

    // Caps, each a triangle fan around a centre vertex.
    for (int cap = 0; cap < 2; ++cap) {
        const float     y      = cap == 0 ? h : -h;
        const glm::vec3 normal = cap == 0 ? glm::vec3{0, 1, 0} : glm::vec3{0, -1, 0};
        const uint32_t  center = static_cast<uint32_t>(mesh.vertices.size());
        // A cap is the unit square's inscribed disc, so a texture reads as a
        // disc on the end of the cylinder rather than as a stretched strip.
        mesh.vertices.push_back({{0.0f, y, 0.0f}, normal, bothUv(0.5f, 0.5f)});
        for (uint32_t segment = 0; segment <= segments; ++segment) {
            const float theta =
                2.0f * kPi * static_cast<float>(segment) / static_cast<float>(segments);
            const float c = std::cos(theta);
            const float sn = std::sin(theta);
            mesh.vertices.push_back({{c * h, y, sn * h},
                                     normal,
                                     bothUv(0.5f + c * 0.5f, 0.5f + sn * 0.5f)});
        }
        for (uint32_t segment = 0; segment < segments; ++segment) {
            const uint32_t a = center + 1 + segment;
            if (cap == 0) {
                mesh.indices.insert(mesh.indices.end(), {center, a + 1, a});
            } else {
                mesh.indices.insert(mesh.indices.end(), {center, a, a + 1});
            }
        }
    }
    return mesh;
}

Mesh makePrimitive(Primitive primitive) {
    switch (primitive) {
        case Primitive::Plane: return makePlane();
        case Primitive::Box: return makeBox();
        case Primitive::Sphere: return makeSphere();
        case Primitive::Cylinder: return makeCylinder();
    }
    return makeBox();
}

}  // namespace

void applyMaterialToInstance(const Material& material, InstanceData& instance) {
    instance.color = glm::vec4(material.color,
                               1.0f - std::clamp(material.transparency, 0.0f, 1.0f));
    // Component-wise, never a whole-vector assignment: .z is the unlit-marker
    // flag and .w is the grid flag, and neither belongs to the material.
    instance.surface.x = std::clamp(material.metallic, 0.0f, 1.0f);
    instance.surface.y = std::clamp(material.roughness, 0.02f, 1.0f);
    instance.blur      = material.isBlurred() ? std::clamp(material.blur, 0.0f, 1.0f) : 0.0f;
}

InstanceData toInstance(const SceneObject& object) {
    InstanceData instance{};
    instance.model     = object.model;
    instance.surface.z = 0.0f;                        // not the light marker
    instance.surface.w = object.grid ? 1.0f : 0.0f;
    applyMaterialToInstance(object.material, instance);
    return instance;
}

const glm::mat4& instanceModel(const SceneData& scene, const PickableInstance& pickable) {
    return pickable.opaqueIndex >= 0
               ? scene.opaqueInstances[static_cast<size_t>(pickable.opaqueIndex)].model
               : scene.transparentInstances[static_cast<size_t>(pickable.transparentIndex)]
                     .data.model;
}

const char* primitiveName(Primitive primitive) {
    switch (primitive) {
        case Primitive::Plane: return "plane";
        case Primitive::Box: return "box";
        case Primitive::Sphere: return "sphere";
        case Primitive::Cylinder: return "cylinder";
    }
    return "box";
}

bool primitiveFromName(const std::string& name, Primitive& out) {
    for (uint32_t i = 0; i < kPrimitiveCount; ++i) {
        const auto candidate = static_cast<Primitive>(i);
        if (name == primitiveName(candidate)) {
            out = candidate;
            return true;
        }
    }
    return false;
}

bool applySceneAnimation(SceneData& scene, float time) {
    if (scene.animatedInstances.empty()) return false;

    // One evaluation per hierarchy, not per instance: four placements of the
    // same model share the node matrices and differ only in where they sit.
    std::vector<std::vector<glm::mat4>> world(scene.hierarchies.size());
    for (size_t h = 0; h < scene.hierarchies.size(); ++h) {
        world[h] = evaluateGltfNodes(scene.hierarchies[h], time);
    }

    for (const AnimatedInstance& animated : scene.animatedInstances) {
        const std::vector<glm::mat4>& nodes = world[animated.hierarchy];
        if (animated.node >= nodes.size()) continue;
        const glm::mat4 model = animated.objectTransform * nodes[animated.node];

        if (animated.opaqueIndex >= 0) {
            scene.opaqueInstances[static_cast<size_t>(animated.opaqueIndex)].model = model;
        }
        if (animated.transparentIndex >= 0) {
            scene.transparentInstances[static_cast<size_t>(animated.transparentIndex)]
                .data.model = model;
        }
        if (animated.transparentShadowIndex >= 0) {
            scene.transparentShadowInstances[
                static_cast<size_t>(animated.transparentShadowIndex)].model = model;
        }
    }
    return true;
}

bool publishFrameInstances(SceneData& scene, float time, const glm::vec3& cameraPos,
                           std::vector<uint32_t>& order,
                           const FrameInstanceTargets& targets, bool uploadStatic) {
    // First, and before any of the copies below read a matrix out of the scene.
    // Two of them read the same surfaces twice and have to agree on the pose;
    // the header says what goes wrong when they do not.
    const bool moved = applySceneAnimation(scene, time);

    // Transparent surfaces are blended, so they must be drawn back to front.
    // The key is the placement's centre, which no animation moves, so the order
    // itself would not care where this sits. The instance data copied under it
    // does.
    //
    // Two known limits of that key, both pre-existing and neither this
    // function's to fix. It is `object.model[3]` alone, so every part of one
    // placed model shares it and the comparator is false both ways - the jade
    // monument in models.json is a live tie today, ordered by luck of build
    // order. And it is set once, so an animated transparent part keeps sorting
    // by where it was authored however far it travels. Neither is blocked on
    // missing data - `meshBounds` already holds an AABB per part and
    // `TransparentInstance::mesh` indexes it, so a centre could be computed per
    // instance per frame - they are open because doing it would cost a
    // transform of every transparent part every frame.
    order.resize(scene.transparentInstances.size());
    if (!order.empty()) {
        std::iota(order.begin(), order.end(), 0u);
        std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
            const glm::vec3 da = scene.transparentInstances[a].center - cameraPos;
            const glm::vec3 db = scene.transparentInstances[b].center - cameraPos;
            return glm::dot(da, da) > glm::dot(db, db);  // farthest first
        });
        if (targets.transparent) {
            for (size_t slot = 0; slot < order.size(); ++slot) {
                targets.transparent[slot] = scene.transparentInstances[order[slot]].data;
            }
        }
    }

    // The transparent array above is rewritten every frame regardless, so this
    // only has to re-upload the two that would otherwise be static.
    if (moved || uploadStatic) {
        if (targets.opaque && !scene.opaqueInstances.empty()) {
            std::memcpy(targets.opaque, scene.opaqueInstances.data(),
                        sizeof(InstanceData) * scene.opaqueInstances.size());
        }
        if (targets.transparentShadow && !scene.transparentShadowInstances.empty()) {
            std::memcpy(targets.transparentShadow, scene.transparentShadowInstances.data(),
                        sizeof(InstanceData) * scene.transparentShadowInstances.size());
        }
    }
    return moved;
}

bool SceneData::hasFrostedSurface() const {
    // What is showing, first: a scene with no variants at all answers here.
    for (const SceneMaterial& material : materials) {
        if (material.material.isBlurred()) return true;
    }
    // Then everything a switch could put on screen. The refraction pass and its
    // frosted-caster shadow pass are built once, so a variant reached later has
    // to have been counted now - otherwise selecting it would need the renderer
    // rebuilt, and the switch stops being a per-frame operation.
    for (const SceneVariantSet& set : variantSets) {
        for (const SceneVariantSlot& slot : set.slots) {
            for (const SceneVariantMaterial& option : slot.options) {
                if (option.material.isBlurred()) return true;
            }
        }
    }
    return false;
}

bool applySceneVariant(SceneData& scene, uint32_t set, uint32_t variant) {
    if (set >= scene.variantSets.size()) return false;
    SceneVariantSet& variants = scene.variantSets[set];
    if (variant >= variants.names.size() + 1 || variant == variants.active) return false;
    variants.active = variant;

    for (const SceneVariantSlot& slot : variants.slots) {
        const SceneVariantMaterial& wear = slot.options[variant];
        SceneMaterial&              entry = scene.materials[slot.material];
        entry.name       = wear.name;
        entry.textureSet = wear.textureSet;
        entry.material   = wear.material;
        // transparent is not touched: it was latched over every variant of this
        // slot at build, and it is what decides which array these instances are
        // in. A switch that changed it would have to move them.

        // The values, everywhere this slot's material was flattened to. Exactly
        // the write-back the material editor does - a variant switch is a bulk
        // edit of the same three lists, which is why it needs no path of its own
        // through the instance buffers.
        for (const uint32_t index : entry.opaqueIndices) {
            applyMaterialToInstance(entry.material, scene.opaqueInstances[index]);
        }
        for (const uint32_t index : entry.transparentIndices) {
            applyMaterialToInstance(entry.material, scene.transparentInstances[index].data);
            scene.transparentInstances[index].textureSet = wear.textureSet;
        }
        for (const uint32_t index : entry.transparentShadowIndices) {
            applyMaterialToInstance(entry.material, scene.transparentShadowInstances[index]);
        }

        // And the maps, which an edit never changes and a variant always can.
        // An opaque instance carries no texture set of its own - its batch does,
        // and the batch is re-recorded from this every frame.
        for (const uint32_t index : slot.opaqueBatches) {
            scene.opaqueBatches[index].textureSet = wear.textureSet;
        }
    }
    return true;
}

SceneData buildScene(std::string name, const std::vector<SceneObject>& objects) {
    SceneData scene;
    scene.name = std::move(name);

    // Index 0 of both is the default: the untextured material set, and a plain
    // repeating sampler. Everything that has no textures of its own - every
    // built-in primitive, every material a scene file writes out by hand -
    // names set 0, so the ordinary scene ends up with exactly one texture
    // descriptor set and its draw batching is untouched by any of this.
    scene.textureSets.emplace_back();
    scene.samplers.emplace_back();

    // Appends one mesh's geometry to the shared buffers and hands back its id.
    // Also the only moment the geometry is grouped by mesh, so the object-space
    // bounds the picker rejects against are accumulated here rather than
    // recovered later from the concatenated buffers.
    //
    // Each mesh is optimised on the way in, the way meshoptimizer recommends:
    // identical vertices merged (and unreferenced ones dropped), triangles
    // reordered for the post-transform vertex cache, then vertices reordered
    // into the order the triangles first use them, for fetch locality. The
    // triangles and their winding are unchanged, only their order.
    auto appendMesh = [&scene](const std::vector<Vertex>& sourceVertices,
                               const std::vector<uint32_t>& sourceIndices) {
        std::vector<uint32_t> remap(sourceVertices.size());
        const size_t unique = meshopt_generateVertexRemap(
            remap.data(), sourceIndices.data(), sourceIndices.size(), sourceVertices.data(),
            sourceVertices.size(), sizeof(Vertex));
        std::vector<Vertex>   vertices(unique);
        std::vector<uint32_t> indices(sourceIndices.size());
        meshopt_remapIndexBuffer(indices.data(), sourceIndices.data(), sourceIndices.size(),
                                 remap.data());
        meshopt_remapVertexBuffer(vertices.data(), sourceVertices.data(), sourceVertices.size(),
                                  sizeof(Vertex), remap.data());
        meshopt_optimizeVertexCache(indices.data(), indices.data(), indices.size(), unique);
        meshopt_optimizeVertexFetch(vertices.data(), indices.data(), indices.size(),
                                    vertices.data(), unique, sizeof(Vertex));

        PrimitiveRange range;
        range.vertexOffset = static_cast<int32_t>(scene.vertices.size());
        range.firstIndex   = static_cast<uint32_t>(scene.indices.size());
        range.indexCount   = static_cast<uint32_t>(indices.size());

        MeshBounds bounds;
        if (!vertices.empty()) {
            bounds.min = bounds.max = vertices.front().position;
            for (const Vertex& vertex : vertices) {
                bounds.min = glm::min(bounds.min, vertex.position);
                bounds.max = glm::max(bounds.max, vertex.position);
            }
        }
        scene.meshBounds.push_back(bounds);

        scene.vertices.insert(scene.vertices.end(), vertices.begin(), vertices.end());
        scene.indices.insert(scene.indices.end(), indices.begin(), indices.end());
        scene.meshes.push_back(range);
        return static_cast<MeshId>(scene.meshes.size() - 1);
    };

    // The built-ins take ids 0..kPrimitiveCount-1, so meshIdFor() is a cast.
    for (uint32_t i = 0; i < kPrimitiveCount; ++i) {
        const Mesh mesh = makePrimitive(static_cast<Primitive>(i));
        appendMesh(mesh.vertices, mesh.indices);
    }

    // The tonemap pass's triangle, in clip space directly: (-1,-1), (3,-1) and
    // (-1,3) cover the viewport with one triangle and no diagonal seam. The
    // normal is unused but the vertex layout has one, so it gets a sane value.
    scene.fullscreenFirstVertex = static_cast<uint32_t>(scene.vertices.size());
    scene.vertices.push_back({{-1.0f, -1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, bothUv(0.0f, 0.0f)});
    scene.vertices.push_back({{3.0f, -1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, bothUv(2.0f, 0.0f)});
    scene.vertices.push_back({{-1.0f, 3.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, bothUv(0.0f, 2.0f)});

    // A glTF file is loaded once however many objects reference it, and becomes
    // one mesh per part: static parts merged by material, animated ones kept
    // per node so their transforms stay separable.
    struct LoadedModel {
        std::vector<MeshId>   meshes;
        std::vector<int32_t>  nodes;        // -1 for a static, pre-baked part
        int32_t               hierarchy = -1;  // index into scene.hierarchies
        // What each part is made of, per KHR_materials_variants variant, with
        // texture-set indices already shifted into the scene's own arrays.
        // Entry 0 of the inner vector is the file's own assignment; a file
        // declaring no variants gives every part exactly that one entry. The
        // glTF material index inside each entry is what puts parts back under
        // one heading in the picker's list - parts are split per animated node,
        // so two of them can wear the same material.
        std::vector<std::vector<GltfPartMaterial>> materials;
        // The file's variant names, in its own order; empty for a file that
        // declares none.
        std::vector<std::string>                   variants;
    };
    std::map<std::string, LoadedModel> models;

    // Which files anything will sample the maps of. A scene file that gives a
    // model its own material replaces those maps, so a file placed only that
    // way is read without them - see loadGltfFile. Settled before the first
    // load rather than per object, because the same file may be placed both
    // ways and is read once however many objects place it.
    std::set<std::string> texturedModels;
    for (const SceneObject& object : objects) {
        if (!object.modelPath.empty() && !object.materialGiven) {
            texturedModels.insert(object.modelPath);
        }
    }

    // `inMemory` is a mesh built in code; `path` is then only its cache key.
    // Copied rather than consumed, because the caller keeps its model and may
    // build another scene from it.
    auto modelFor = [&](const std::string& path,
                        const GltfModel* inMemory = nullptr) -> const LoadedModel& {
        auto found = models.find(path);
        if (found != models.end()) return found->second;

        GltfModel   loadedModel = inMemory ? *inMemory
                                           : loadGltfFile(path, texturedModels.count(path) != 0);
        if (loadedModel.textureSets.empty() || loadedModel.samplers.empty()) {
            throw std::runtime_error("scene: model \"" + path +
                                     "\" lacks the default texture set and sampler at "
                                     "index 0 (vsd::ModelBuilder adds both)");
        }
        LoadedModel loaded;

        // A model's images, samplers and texture sets are indexed within the
        // file; merging them into the scene's arrays shifts every index by
        // where that file's block starts. Its own entry 0 - the untextured
        // default - is the scene's entry 0 as well, so it is dropped rather
        // than duplicated once per file.
        const auto imageBase   = static_cast<int32_t>(scene.images.size());
        const auto samplerBase = static_cast<uint32_t>(scene.samplers.size()) - 1u;
        const auto setBase     = static_cast<uint32_t>(scene.textureSets.size()) - 1u;

        scene.images.insert(scene.images.end(),
                            std::make_move_iterator(loadedModel.images.begin()),
                            std::make_move_iterator(loadedModel.images.end()));
        scene.samplers.insert(scene.samplers.end(), loadedModel.samplers.begin() + 1,
                              loadedModel.samplers.end());
        for (size_t i = 1; i < loadedModel.textureSets.size(); ++i) {
            MaterialTextures textures = loadedModel.textureSets[i];
            for (TextureSlot& slot : textures.slots) {
                if (!slot.present()) continue;
                slot.image += imageBase;
                // Sampler 0 is shared, so only the file's own samplers shift.
                if (slot.sampler > 0) slot.sampler += samplerBase;
            }
            scene.textureSets.push_back(textures);
        }

        loaded.variants = std::move(loadedModel.variants);
        for (const GltfPart& part : loadedModel.parts) {
            loaded.meshes.push_back(appendMesh(part.vertices, part.indices));
            loaded.nodes.push_back(part.node);
            std::vector<GltfPartMaterial> materials = part.materials;
            for (GltfPartMaterial& entry : materials) {
                // Set 0 is the scene's untextured default as well as the file's,
                // so it is the one index that does not shift.
                if (entry.textureSet != 0) entry.textureSet += setBase;
            }
            loaded.materials.push_back(std::move(materials));
        }
        if (loadedModel.hierarchy.animated()) {
            loaded.hierarchy = static_cast<int32_t>(scene.hierarchies.size());
            scene.animationDuration =
                std::max(scene.animationDuration, loadedModel.hierarchy.duration);
            scene.hierarchies.push_back(std::move(loadedModel.hierarchy));
        }
        return models.emplace(path, std::move(loaded)).first->second;
    };

    // What a single draw can cover: one mesh, one texture set - and, for a
    // model that can switch materials, which placement's switch owns it. The
    // texture set is what the descriptor model forces (see DrawBatch) and in
    // the common case it changes nothing, because everything untextured shares
    // set 0. The scope is what keeps two copies of one model apart when they
    // can be put on different variants: a batch binds one descriptor set for
    // every instance in it, so instances that will not switch together must not
    // share one. It stays 0 for everything a switch cannot re-point - every
    // object in every shipped scene but the watch, and within the watch every
    // part the file assigns one material in all four variants, which is half of
    // them. Those keep batching across placements, as they did before variants
    // existed; only what can actually change pays for the split.
    struct BatchKey {
        MeshId   mesh         = 0;
        uint32_t textureSet   = 0;
        uint32_t variantScope = 0;

        bool operator<(const BatchKey& other) const {
            if (mesh != other.mesh) return mesh < other.mesh;
            if (textureSet != other.textureSet) return textureSet < other.textureSet;
            return variantScope < other.variantScope;
        }
    };

    // Opaque instances are grouped so each group is one draw; transparent ones
    // are held back to be depth-sorted every frame.
    std::map<BatchKey, std::vector<InstanceData>> opaqueByMesh;
    // Animated instances cannot know their final index until the groups are
    // laid out, so record where they landed and fix the indices up afterwards.
    struct PendingAnimated {
        AnimatedInstance instance;
        BatchKey         key;
        uint32_t         slot = 0;  // position within its batch group
        bool             opaque = true;
    };
    std::vector<PendingAnimated> pending;

    // The same trick for the picker: an instance's final index is not known
    // until the groups are laid out, so record where it went and resolve after.
    struct PendingPickable {
        PickableInstance pickable;
        BatchKey         key;
        uint32_t         slot   = 0;  // position within its opaque batch group
        bool             opaque = true;
    };
    std::vector<PendingPickable> pendingPickables;

    // And once more for the variant slots, which need batch indices rather than
    // instance indices: a switch re-points the descriptor set a batch binds.
    struct PendingVariantBatch {
        BatchKey key;
        uint32_t set  = 0;  // index into SceneData::variantSets
        uint32_t slot = 0;  // index into that set's slots
    };
    std::vector<PendingVariantBatch> pendingVariantBatches;

    // Which option a placement starts on: 0 is the file's own assignment, and
    // 1 + v is the file's variant v. A name the file cannot honour is worth
    // saying out loud - it is a typo in a scene file, and silently rendering
    // the default is exactly how one survives. Both ways of being wrong are
    // reported, because a file that declares no variants at all is the easier
    // mistake to make: the scene file cannot see inside it.
    auto activeVariant = [](const SceneObject& object, const std::vector<std::string>& names) {
        if (object.variant.empty()) return 0u;
        for (size_t v = 0; v < names.size(); ++v) {
            if (names[v] == object.variant) return static_cast<uint32_t>(v + 1);
        }
        std::cerr << "scene: model " << object.modelPath
                  << (names.empty() ? " declares no material variants"
                                    : " has no variant of that name")
                  << ", so \"" << object.variant
                  << "\" was ignored and it renders as authored\n";
        return 0u;
    };

    // One SceneMaterial, returned by index. Transparency is latched here and
    // never recomputed: it is what decided which array the instances went into.
    // A variant slot latches the whole slot's answer, which is why this takes
    // the flag rather than reading it off the material it is given - the
    // material showing today may be the opaque one of four.
    auto addMaterial = [&scene](std::string materialName, uint32_t textureSet,
                                const Material& material, bool transparent) {
        SceneMaterial entry;
        entry.name        = std::move(materialName);
        entry.textureSet  = textureSet;
        entry.material    = material;
        entry.transparent = transparent;
        scene.materials.push_back(std::move(entry));
        return static_cast<uint32_t>(scene.materials.size() - 1);
    };

    auto place = [&](MeshId mesh, uint32_t textureSet, const SceneObject& object,
                     const Material& material, int32_t hierarchy, int32_t node,
                     uint32_t objectIndex, uint32_t materialIndex,
                     uint32_t variantScope = 0) {
        const BatchKey key{mesh, textureSet, variantScope};
        SceneObject resolved = object;
        resolved.material    = material;
        InstanceData data    = toInstance(resolved);

        PendingPickable pick;
        pick.pickable.mesh     = mesh;
        pick.pickable.object   = objectIndex;
        pick.pickable.material = materialIndex;
        pick.key               = key;

        // The material entry decides the array, not the material value: for a
        // variant slot the two differ, and an instance that changed arrays on a
        // switch would need every index list in the scene rebuilt around it.
        const bool animated = hierarchy >= 0 && node >= 0;
        if (scene.materials[materialIndex].transparent) {
            TransparentInstance instance;
            instance.data       = data;
            instance.mesh       = mesh;
            instance.textureSet = textureSet;
            instance.center     = glm::vec3(object.model[3]);
            if (animated) {
                PendingAnimated entry;
                entry.instance.hierarchy        = static_cast<uint32_t>(hierarchy);
                entry.instance.node             = static_cast<uint32_t>(node);
                entry.instance.objectTransform  = object.model;
                entry.instance.transparentIndex =
                    static_cast<int32_t>(scene.transparentInstances.size());
                entry.key    = key;
                entry.opaque = false;
                pending.push_back(entry);
            }
            pick.pickable.transparentIndex =
                static_cast<int32_t>(scene.transparentInstances.size());
            pick.opaque = false;
            pendingPickables.push_back(pick);

            scene.transparentInstances.push_back(instance);
        } else {
            if (animated) {
                PendingAnimated entry;
                entry.instance.hierarchy       = static_cast<uint32_t>(hierarchy);
                entry.instance.node            = static_cast<uint32_t>(node);
                entry.instance.objectTransform = object.model;
                entry.key                      = key;
                entry.slot   = static_cast<uint32_t>(opaqueByMesh[key].size());
                entry.opaque = true;
                pending.push_back(entry);
            }
            pick.slot   = static_cast<uint32_t>(opaqueByMesh[key].size());
            pick.opaque = true;
            pendingPickables.push_back(pick);

            opaqueByMesh[key].push_back(data);
        }
    };

    // The stem of a model path, for the picker to call the object something
    // better than its full path: "assets/models/watch.glb" -> "watch".
    auto modelStem = [](const std::string& path) {
        const size_t slash = path.find_last_of("/\\");
        const size_t start = slash == std::string::npos ? 0 : slash + 1;
        const size_t dot   = path.find_last_of('.');
        const size_t end   = (dot == std::string::npos || dot < start) ? path.size() : dot;
        return path.substr(start, end - start);
    };

    for (const SceneObject& object : objects) {
        const auto      objectIndex = static_cast<uint32_t>(scene.objects.size());
        SceneObjectInfo info;

        if (object.modelPath.empty() && !object.mesh) {
            info.name = object.name.empty() ? primitiveName(object.primitive) : object.name;
            const uint32_t material =
                addMaterial(object.materialName.empty() ? "material" : object.materialName, 0,
                            object.material, object.material.isTransparent());
            info.materials.push_back(material);
            scene.objects.push_back(std::move(info));
            place(meshIdFor(object.primitive), 0, object, object.material, -1, -1, objectIndex,
                  material);
            continue;
        }
        // One instance per part the model resolved to. They share a transform,
        // so the model still behaves as a single placed object - an animated
        // part just gets its node's motion on top of that shared placement.
        std::string meshKey;
        if (object.mesh) {
            // Never a real path: a NUL cannot appear in one.
            meshKey = std::string("\0mesh:", 6) +
                      std::to_string(reinterpret_cast<std::uintptr_t>(object.mesh.get()));
        }
        const LoadedModel& loaded = object.mesh ? modelFor(meshKey, object.mesh.get())
                                                : modelFor(object.modelPath);
        info.name = !object.name.empty() ? object.name
                    : object.mesh        ? std::string("mesh")
                                         : modelStem(object.modelPath);

        // A material written in the scene file replaces the model's for every
        // part - which has to include its maps, or a file asking for plain red
        // glass would get the model's albedo painted over it. So the object has
        // exactly one material, not one per part: listing the model's names
        // here would offer several nodes all holding the override's values, and
        // editing them apart would reach a state the scene file cannot express.
        if (object.materialGiven) {
            const uint32_t material =
                addMaterial(object.materialName.empty() ? "material" : object.materialName, 0,
                            object.material, object.material.isTransparent());
            info.materials.push_back(material);
            scene.objects.push_back(std::move(info));
            for (size_t i = 0; i < loaded.meshes.size(); ++i) {
                place(loaded.meshes[i], 0u, object, object.material, loaded.hierarchy,
                      loaded.nodes[i], objectIndex, material);
            }
            continue;
        }

        // Otherwise group by the file's own materials rather than by part.
        // The two differ: an animated node splits a material into its own part,
        // so a watch with fourteen parts has twelve materials, and a list of
        // parts would show the same material twice under one object.
        //
        // The grouping key is a part's whole assignment - which material it
        // wears in every variant - and not just the one showing. Two parts that
        // agree today and disagree under "Khronos Red" have to be two headings,
        // or one entry would stand for two different materials the moment
        // anything switched.
        const bool hasVariants     = !loaded.variants.empty();
        const auto variantSetIndex = static_cast<uint32_t>(scene.variantSets.size());
        // 0 is reserved for everything a switch cannot re-point, so a scope is
        // one more than the set it belongs to. This is the scope this
        // placement's switchable headings take; the rest keep 0.
        const uint32_t variantScope = hasVariants ? variantSetIndex + 1u : 0u;
        // Asked unconditionally: a model with no variants at all still has to
        // answer for a scene file that named one.
        const uint32_t active       = activeVariant(object, loaded.variants);

        SceneVariantSet variantSet;
        variantSet.object = objectIndex;
        variantSet.names  = loaded.variants;
        variantSet.active = active;
        if (hasVariants) info.variantSet = static_cast<int32_t>(variantSetIndex);

        std::map<std::vector<int32_t>, uint32_t> byAssignment;
        // Parallel to the parts: which heading each one ended up under, as an
        // index into this object's own material list - which is also the index
        // of its variant slot, because the two are filled together.
        std::vector<uint32_t> partHeading(loaded.meshes.size(), 0);
        // Parallel to that material list: the batch scope each heading draws
        // under. Only a heading a switch can actually re-point needs one.
        std::vector<uint32_t> headingScope;
        for (size_t i = 0; i < loaded.meshes.size(); ++i) {
            const std::vector<GltfPartMaterial>& options = loaded.materials[i];

            std::vector<int32_t> assignment;
            assignment.reserve(options.size());
            for (const GltfPartMaterial& option : options) assignment.push_back(option.index);

            // Whether any variant actually changes this heading's material. A
            // file naming one material for a part in every variant is the
            // common case - six of the watch's twelve headings - and those can
            // keep scope 0 and go on sharing a draw between placements, because
            // no switch will ever re-point the batch they land in.
            const bool switches =
                hasVariants && std::any_of(assignment.begin(), assignment.end(),
                                           [&](int32_t index) { return index != assignment[0]; });

            auto [slot, inserted] =
                byAssignment.emplace(std::move(assignment),
                                     static_cast<uint32_t>(info.materials.size()));
            if (inserted) {
                const GltfPartMaterial& wear = options[active];
                // Transparent if any variant of this heading is: the arrays an
                // instance lives in are fixed at build, so they have to hold
                // for every variant it can be switched to. An opaque variant
                // then draws through the blend path at alpha 1, which composites
                // the same but neither writes depth nor occludes.
                const bool transparent =
                    std::any_of(options.begin(), options.end(),
                                [](const GltfPartMaterial& option) {
                                    return option.material.isTransparent();
                                });
                const uint32_t material =
                    addMaterial(wear.name, wear.textureSet, wear.material, transparent);
                info.materials.push_back(material);
                headingScope.push_back(switches ? variantScope : 0u);

                if (hasVariants) {
                    SceneVariantSlot entry;
                    entry.material = material;
                    entry.options.reserve(options.size());
                    for (const GltfPartMaterial& option : options) {
                        entry.options.push_back(
                            SceneVariantMaterial{option.name, option.textureSet, option.material});
                    }
                    variantSet.slots.push_back(std::move(entry));
                }
            }
            partHeading[i] = slot->second;
        }
        scene.objects.push_back(std::move(info));

        for (size_t i = 0; i < loaded.meshes.size(); ++i) {
            const GltfPartMaterial& wear = loaded.materials[i][active];
            const uint32_t material = scene.objects[objectIndex].materials[partHeading[i]];
            const uint32_t scope    = headingScope[partHeading[i]];
            place(loaded.meshes[i], wear.textureSet, object, wear.material, loaded.hierarchy,
                  loaded.nodes[i], objectIndex, material, scope);
            // Where this part's instance went, so the switch can re-point the
            // descriptor set that batch binds. Resolved to a batch index once
            // the batches are laid out, like the animated and picker fix-ups.
            // A scope of 0 is a heading no variant changes, so there is nothing
            // to re-point and nothing to register - which is also what makes it
            // safe for that batch to hold another placement's instances.
            if (scope != 0 && !scene.materials[material].transparent) {
                pendingVariantBatches.push_back(
                    PendingVariantBatch{BatchKey{loaded.meshes[i], wear.textureSet, scope},
                                        variantSetIndex, partHeading[i]});
            }
        }
        if (hasVariants) scene.variantSets.push_back(std::move(variantSet));
    }

    // Group the transparent instances the same way for the shadow pass. It
    // never samples a texture, but the key has to match the one the pending
    // fix-up below looks instances up by.
    std::map<BatchKey, std::vector<InstanceData>> transparentByMesh;
    for (const TransparentInstance& instance : scene.transparentInstances) {
        transparentByMesh[{instance.mesh, instance.textureSet}].push_back(instance.data);
    }
    for (const auto& [key, instances] : transparentByMesh) {
        DrawBatch batch;
        batch.mesh          = key.mesh;
        batch.textureSet    = key.textureSet;
        batch.firstInstance = static_cast<uint32_t>(scene.transparentShadowInstances.size());
        batch.instanceCount = static_cast<uint32_t>(instances.size());
        scene.transparentShadowBatches.push_back(batch);
        scene.transparentShadowInstances.insert(scene.transparentShadowInstances.end(),
                                                instances.begin(), instances.end());
    }

    std::map<BatchKey, uint32_t> opaqueFirstInstance;
    std::map<BatchKey, uint32_t> opaqueBatchIndex;
    for (const auto& [key, instances] : opaqueByMesh) {
        DrawBatch batch;
        batch.mesh          = key.mesh;
        batch.textureSet    = key.textureSet;
        batch.firstInstance = static_cast<uint32_t>(scene.opaqueInstances.size());
        batch.instanceCount = static_cast<uint32_t>(instances.size());
        opaqueFirstInstance[key] = batch.firstInstance;
        opaqueBatchIndex[key]    = static_cast<uint32_t>(scene.opaqueBatches.size());
        scene.opaqueBatches.push_back(batch);
        scene.opaqueInstances.insert(scene.opaqueInstances.end(), instances.begin(),
                                     instances.end());
    }

    // Now that the batches exist, tell each variant slot which ones draw it.
    // Several parts of a slot can land in one batch and one part's batch can be
    // named by several parts, so this deduplicates rather than appending.
    for (const PendingVariantBatch& entry : pendingVariantBatches) {
        std::vector<uint32_t>& batches =
            scene.variantSets[entry.set].slots[entry.slot].opaqueBatches;
        const uint32_t index = opaqueBatchIndex[entry.key];
        if (std::find(batches.begin(), batches.end(), index) == batches.end()) {
            batches.push_back(index);
        }
    }

    // Grouping moved everything, so resolve where each animated instance ended
    // up. A transparent one also has a copy in the shadow pass's own array,
    // which was built by grouping transparentInstances the same way.
    std::map<BatchKey, uint32_t> shadowFirstInstance;
    for (const DrawBatch& batch : scene.transparentShadowBatches) {
        shadowFirstInstance[{batch.mesh, batch.textureSet}] = batch.firstInstance;
    }
    std::map<BatchKey, uint32_t> shadowSlot;
    std::vector<int32_t>         shadowIndexOf(scene.transparentInstances.size(), -1);
    for (size_t i = 0; i < scene.transparentInstances.size(); ++i) {
        const BatchKey key{scene.transparentInstances[i].mesh,
                           scene.transparentInstances[i].textureSet};
        shadowIndexOf[i] =
            static_cast<int32_t>(shadowFirstInstance[key] + shadowSlot[key]++);
    }

    for (PendingAnimated& entry : pending) {
        if (entry.opaque) {
            entry.instance.opaqueIndex =
                static_cast<int32_t>(opaqueFirstInstance[entry.key] + entry.slot);
        } else {
            entry.instance.transparentShadowIndex =
                shadowIndexOf[static_cast<size_t>(entry.instance.transparentIndex)];
        }
        scene.animatedInstances.push_back(entry.instance);
    }

    // The same fix-up for the picker, plus the write-back lists the material
    // editor needs. shadowIndexOf above is computed for every transparent
    // instance and was only being read for the animated ones; the rest of it is
    // exactly what pairs a caster with its receiver, so it is used here rather
    // than recomputed. Pushing both halves of that pair in one iteration is
    // what guarantees transparentIndices[k] and transparentShadowIndices[k]
    // always name the same surface - an edit that reached one and not the other
    // would leave the shadow map disagreeing with the shader that divides it
    // back out, and the surface would shade itself.
    scene.pickables.reserve(pendingPickables.size());
    for (PendingPickable& entry : pendingPickables) {
        SceneMaterial& material = scene.materials[entry.pickable.material];
        if (entry.opaque) {
            entry.pickable.opaqueIndex =
                static_cast<int32_t>(opaqueFirstInstance[entry.key] + entry.slot);
            material.opaqueIndices.push_back(
                static_cast<uint32_t>(entry.pickable.opaqueIndex));
        } else {
            const auto transparent = static_cast<size_t>(entry.pickable.transparentIndex);
            material.transparentIndices.push_back(static_cast<uint32_t>(transparent));
            material.transparentShadowIndices.push_back(
                static_cast<uint32_t>(shadowIndexOf[transparent]));
        }
        scene.pickables.push_back(entry.pickable);
    }
    scene.transparentShadowIndexOf = std::move(shadowIndexOf);

    return scene;
}

bool setObjectTransform(SceneData& scene, uint32_t object, const glm::mat4& model) {
    if (object >= scene.objects.size()) return false;

    for (const PickableInstance& pickable : scene.pickables) {
        if (pickable.object != object) continue;
        if (pickable.opaqueIndex >= 0) {
            scene.opaqueInstances[static_cast<size_t>(pickable.opaqueIndex)].model = model;
        }
        if (pickable.transparentIndex >= 0) {
            const auto index = static_cast<size_t>(pickable.transparentIndex);
            TransparentInstance& instance = scene.transparentInstances[index];
            instance.data.model = model;
            instance.center     = glm::vec3(model[3]);
            // The twin gets identical bytes; see publishFrameInstances.
            if (index < scene.transparentShadowIndexOf.size() &&
                scene.transparentShadowIndexOf[index] >= 0) {
                scene.transparentShadowInstances[
                    static_cast<size_t>(scene.transparentShadowIndexOf[index])].model = model;
            }
        }
    }

    // A part on an animated node: the next applySceneAnimation() composes its
    // node motion on top of the new placement and overwrites the matrices
    // written above with the right ones.
    for (AnimatedInstance& animated : scene.animatedInstances) {
        const int32_t index = animated.opaqueIndex >= 0 ? animated.opaqueIndex
                                                        : animated.transparentIndex;
        for (const PickableInstance& pickable : scene.pickables) {
            if (pickable.object != object) continue;
            if ((animated.opaqueIndex >= 0 && pickable.opaqueIndex == index) ||
                (animated.opaqueIndex < 0 && pickable.transparentIndex == index)) {
                animated.objectTransform = model;
                break;
            }
        }
    }
    return true;
}


std::array<VkVertexInputBindingDescription, 2> vertexBindingDescriptions() {
    std::array<VkVertexInputBindingDescription, 2> bindings{};
    bindings[0].binding   = 0;
    bindings[0].stride    = sizeof(Vertex);
    bindings[0].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    bindings[1].binding   = 1;
    bindings[1].stride    = sizeof(InstanceData);
    bindings[1].inputRate = VK_VERTEX_INPUT_RATE_INSTANCE;
    return bindings;
}

namespace {

// A mat4 vertex attribute is four consecutive vec4 locations.
void pushModelMatrixAttributes(std::vector<VkVertexInputAttributeDescription>& out) {
    for (uint32_t column = 0; column < 4; ++column) {
        VkVertexInputAttributeDescription attribute{};
        attribute.location = 2 + column;
        attribute.binding  = 1;
        attribute.format   = VK_FORMAT_R32G32B32A32_SFLOAT;
        attribute.offset   = static_cast<uint32_t>(offsetof(InstanceData, model) +
                                                   column * sizeof(glm::vec4));
        out.push_back(attribute);
    }
}

}  // namespace

std::vector<VkVertexInputBindingDescription> vertexBindingsFor(
    const std::vector<VkVertexInputAttributeDescription>& attributes) {
    const auto all = vertexBindingDescriptions();
    std::vector<VkVertexInputBindingDescription> used;
    for (const VkVertexInputBindingDescription& binding : all) {
        const bool referenced =
            std::any_of(attributes.begin(), attributes.end(),
                        [&](const VkVertexInputAttributeDescription& attribute) {
                            return attribute.binding == binding.binding;
                        });
        if (referenced) used.push_back(binding);
    }
    return used;
}

std::vector<VkVertexInputAttributeDescription> allVertexAttributeDescriptions() {
    std::vector<VkVertexInputAttributeDescription> attributes;
    attributes.push_back({0, 0, VK_FORMAT_R32G32B32_SFLOAT,
                          static_cast<uint32_t>(offsetof(Vertex, position))});
    attributes.push_back({1, 0, VK_FORMAT_R32G32B32_SFLOAT,
                          static_cast<uint32_t>(offsetof(Vertex, normal))});
    // Both texture coordinate sets, in one attribute: xy is TEXCOORD_0 and zw
    // TEXCOORD_1. Only a pass that samples textures declares it.
    attributes.push_back({9, 0, VK_FORMAT_R32G32B32A32_SFLOAT,
                          static_cast<uint32_t>(offsetof(Vertex, uv))});
    // A column-major model matrix arrives as four consecutive float4s.
    pushModelMatrixAttributes(attributes);
    attributes.push_back({6, 1, VK_FORMAT_R32G32B32A32_SFLOAT,
                          static_cast<uint32_t>(offsetof(InstanceData, color))});
    attributes.push_back({7, 1, VK_FORMAT_R32G32B32A32_SFLOAT,
                          static_cast<uint32_t>(offsetof(InstanceData, surface))});
    attributes.push_back({8, 1, VK_FORMAT_R32_SFLOAT,
                          static_cast<uint32_t>(offsetof(InstanceData, blur))});
    return attributes;
}

}  // namespace vsd
