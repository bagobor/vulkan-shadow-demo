#include "scene.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>

namespace vsd {
namespace {

constexpr float kPi = 3.14159265358979323846f;

struct Mesh {
    std::vector<Vertex>   vertices;
    std::vector<uint32_t> indices;
};

void addQuad(Mesh& mesh, const glm::vec3& normal, const glm::vec3 corners[4]) {
    const uint32_t base = static_cast<uint32_t>(mesh.vertices.size());
    for (int i = 0; i < 4; ++i) mesh.vertices.push_back({corners[i], normal});
    mesh.indices.insert(mesh.indices.end(),
                        {base + 0, base + 1, base + 2, base + 2, base + 3, base + 0});
}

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
            mesh.vertices.push_back({normal * 0.5f, normal});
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
        mesh.vertices.push_back({{normal.x * h, -h, normal.z * h}, normal});
        mesh.vertices.push_back({{normal.x * h, h, normal.z * h}, normal});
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
        mesh.vertices.push_back({{0.0f, y, 0.0f}, normal});
        for (uint32_t segment = 0; segment <= segments; ++segment) {
            const float theta =
                2.0f * kPi * static_cast<float>(segment) / static_cast<float>(segments);
            mesh.vertices.push_back({{std::cos(theta) * h, y, std::sin(theta) * h}, normal});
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

InstanceData toInstance(const SceneObject& object) {
    InstanceData instance{};
    instance.model = object.model;
    instance.color = glm::vec4(object.material.color,
                               1.0f - std::clamp(object.material.transparency, 0.0f, 1.0f));
    instance.surface = glm::vec4(std::clamp(object.material.metallic, 0.0f, 1.0f),
                                 std::clamp(object.material.roughness, 0.02f, 1.0f), 0.0f,
                                 object.grid ? 1.0f : 0.0f);
    instance.blur = object.material.isBlurred()
                        ? std::clamp(object.material.blur, 0.0f, 1.0f)
                        : 0.0f;
    return instance;
}

}  // namespace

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

SceneData buildScene(std::string name, const std::vector<SceneObject>& objects) {
    SceneData scene;
    scene.name = std::move(name);

    // One vertex/index buffer holding every primitive back to back.
    for (uint32_t i = 0; i < kPrimitiveCount; ++i) {
        const Mesh mesh = makePrimitive(static_cast<Primitive>(i));
        PrimitiveRange& range = scene.ranges[i];
        range.vertexOffset = static_cast<int32_t>(scene.vertices.size());
        range.firstIndex   = static_cast<uint32_t>(scene.indices.size());
        range.indexCount   = static_cast<uint32_t>(mesh.indices.size());
        scene.vertices.insert(scene.vertices.end(), mesh.vertices.begin(), mesh.vertices.end());
        scene.indices.insert(scene.indices.end(), mesh.indices.begin(), mesh.indices.end());
    }

    // The tonemap pass's triangle, in clip space directly: (-1,-1), (3,-1) and
    // (-1,3) cover the viewport with one triangle and no diagonal seam. The
    // normal is unused but the vertex layout has one, so it gets a sane value.
    scene.fullscreenFirstVertex = static_cast<uint32_t>(scene.vertices.size());
    scene.vertices.push_back({{-1.0f, -1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}});
    scene.vertices.push_back({{3.0f, -1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}});
    scene.vertices.push_back({{-1.0f, 3.0f, 0.0f}, {0.0f, 0.0f, 1.0f}});

    // Opaque instances are grouped by primitive so each group is one draw;
    // transparent ones are held back to be depth-sorted every frame.
    std::map<uint32_t, std::vector<InstanceData>> opaqueByPrimitive;
    for (const SceneObject& object : objects) {
        if (object.material.isTransparent()) {
            TransparentInstance instance;
            instance.data      = toInstance(object);
            instance.primitive = object.primitive;
            instance.center    = glm::vec3(object.model[3]);
            scene.transparentInstances.push_back(instance);
        } else {
            opaqueByPrimitive[static_cast<uint32_t>(object.primitive)].push_back(
                toInstance(object));
        }
    }

    // Group the transparent instances by primitive too, for the shadow pass.
    std::map<uint32_t, std::vector<InstanceData>> transparentByPrimitive;
    for (const TransparentInstance& instance : scene.transparentInstances) {
        transparentByPrimitive[static_cast<uint32_t>(instance.primitive)].push_back(
            instance.data);
    }
    for (const auto& [primitiveIndex, instances] : transparentByPrimitive) {
        DrawBatch batch;
        batch.primitive     = static_cast<Primitive>(primitiveIndex);
        batch.firstInstance = static_cast<uint32_t>(scene.transparentShadowInstances.size());
        batch.instanceCount = static_cast<uint32_t>(instances.size());
        scene.transparentShadowBatches.push_back(batch);
        scene.transparentShadowInstances.insert(scene.transparentShadowInstances.end(),
                                                instances.begin(), instances.end());
    }

    for (const auto& [primitiveIndex, instances] : opaqueByPrimitive) {
        DrawBatch batch;
        batch.primitive     = static_cast<Primitive>(primitiveIndex);
        batch.firstInstance = static_cast<uint32_t>(scene.opaqueInstances.size());
        batch.instanceCount = static_cast<uint32_t>(instances.size());
        scene.opaqueBatches.push_back(batch);
        scene.opaqueInstances.insert(scene.opaqueInstances.end(), instances.begin(),
                                     instances.end());
    }

    return scene;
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
