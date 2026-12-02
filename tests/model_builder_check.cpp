// CPU checks for meshes built in code (src/vsd/model_builder.cpp) and for
// moving placed objects (vsd::setObjectTransform): the builder refuses what the
// renderer could not draw, placements of one model share one upload, and a move
// reaches every copy of an instance - the shadow pass's twin of a transparent
// part included, which is what keeps glass from shadowing itself. Prints a FAIL
// line per failed check and returns non-zero if any did.
#include "vsd/model_builder.hpp"
#include "vsd/scene.hpp"

#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <array>
#include <cstdio>
#include <stdexcept>
#include <string>

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++failures;
    }
}

template <typename F>
bool throws(F&& f) {
    try {
        f();
    } catch (const std::invalid_argument&) {
        return true;
    }
    return false;
}

bool sameMatrix(const glm::mat4& a, const glm::mat4& b) {
    for (int c = 0; c < 4; ++c) {
        for (int r = 0; r < 4; ++r) {
            if (std::abs(a[c][r] - b[c][r]) > 1e-6f) return false;
        }
    }
    return true;
}

// One triangle, normals filled by computeNormals.
void triangle(std::vector<vsd::Vertex>& vertices, std::vector<uint32_t>& indices) {
    vertices = {{{0.0f, 0.0f, 0.0f}, {}, {}},
                {{1.0f, 0.0f, 0.0f}, {}, {1.0f, 0.0f, 0.0f, 0.0f}},
                {{0.0f, 0.0f, -1.0f}, {}, {0.0f, 1.0f, 0.0f, 0.0f}}};
    indices  = {0, 1, 2};
    vsd::computeNormals(vertices, indices);
}

std::shared_ptr<const vsd::Model> twoPartModel() {
    vsd::ModelBuilder builder;
    const int32_t image = builder.addImage(2, 2, std::vector<uint8_t>(16, 255), "white");
    vsd::MaterialTextures maps;
    maps.slots[vsd::MaterialTextures::BaseColor].image = image;
    const uint32_t set = builder.addTextureSet(maps);

    std::vector<vsd::Vertex> vertices;
    std::vector<uint32_t>    indices;
    triangle(vertices, indices);

    vsd::Material opaque;
    opaque.color = {0.8f, 0.2f, 0.1f};
    builder.addPart(vertices, indices, opaque, set, "paint");

    vsd::Material glass;
    glass.transparency = 0.6f;
    builder.addPart(vertices, indices, glass, 0, "glass");
    return builder.build();
}

void checkValidation() {
    vsd::ModelBuilder builder;
    check(throws([&] { builder.addImage(2, 2, std::vector<uint8_t>(15)); }),
          "an image of the wrong byte count is refused");
    vsd::MaterialTextures maps;
    maps.slots[vsd::MaterialTextures::Normal].image = 3;
    check(throws([&] { builder.addTextureSet(maps); }),
          "a texture set naming an image not added is refused");
    check(throws([&] { builder.addPart({{}}, {0, 0, 1}, vsd::Material{}); }),
          "an index past the vertices is refused");
    check(throws([&] { builder.addPart({{}, {}, {}}, {0, 1}, vsd::Material{}); }),
          "indices that are not a triangle list are refused");
    check(throws([&] { builder.addPart({{}, {}, {}}, {0, 1, 2}, vsd::Material{}, 5); }),
          "a texture set not added is refused");

    std::vector<vsd::Vertex> vertices;
    std::vector<uint32_t>    indices;
    triangle(vertices, indices);
    check(std::abs(vertices[0].normal.y - 1.0f) < 1e-6f,
          "computeNormals points a counter-clockwise XZ triangle up");
    indices = {0, 1, 3};
    check(throws([&] { vsd::computeNormals(vertices, indices); }),
          "computeNormals refuses an index past the vertices");
    check(std::abs(vertices[0].normal.y - 1.0f) < 1e-6f,
          "a refused computeNormals leaves the normals alone");
}

void checkSharingAndMoving() {
    const auto model = twoPartModel();

    std::vector<vsd::SceneObject> objects(3);
    objects[0].primitive = vsd::Primitive::Plane;
    objects[1].mesh      = model;
    objects[1].name      = "first";
    objects[2].mesh      = model;
    objects[2].model     = glm::translate(glm::mat4(1.0f), {5.0f, 0.0f, 0.0f});

    vsd::SceneData scene = vsd::buildScene("built", objects);

    check(scene.meshes.size() == vsd::kPrimitiveCount + 2,
          "two placements of one model upload its two parts once");
    check(scene.images.size() == 1, "the model's image is uploaded once");
    check(scene.textureSets.size() == 2, "the model adds one texture set to the default");
    check(scene.objects.size() == 3 && scene.objects[1].name == "first" &&
              scene.objects[2].name == "mesh",
          "objects keep their names, with \"mesh\" as the fallback");
    check(scene.objects[1].materials.size() == 2,
          "a model's two parts are listed as two materials");
    check(scene.opaqueInstances.size() == 3 && scene.transparentInstances.size() == 2 &&
              scene.transparentShadowInstances.size() == 2,
          "the glass part goes to the transparent arrays");
    check(scene.transparentShadowIndexOf.size() == scene.transparentInstances.size(),
          "every transparent instance knows its shadow twin");

    const glm::mat4 moved = glm::translate(glm::mat4(1.0f), {0.0f, 3.0f, -2.0f});
    check(vsd::setObjectTransform(scene, 1, moved), "moving a placed object succeeds");
    check(!vsd::setObjectTransform(scene, 7, moved), "moving an object out of range fails");

    int opaqueMoved = 0, transparentMoved = 0;
    for (const vsd::PickableInstance& pickable : scene.pickables) {
        const glm::mat4& now = vsd::instanceModel(scene, pickable);
        if (pickable.object == 1) {
            check(sameMatrix(now, moved), "every instance of the moved object moved");
        } else {
            check(!sameMatrix(now, moved), "instances of other objects stayed put");
        }
        if (pickable.object != 1) continue;
        if (pickable.opaqueIndex >= 0) ++opaqueMoved;
        if (pickable.transparentIndex >= 0) {
            ++transparentMoved;
            const auto index = static_cast<size_t>(pickable.transparentIndex);
            const int32_t twin = scene.transparentShadowIndexOf[index];
            check(twin >= 0 && sameMatrix(scene.transparentShadowInstances[
                                              static_cast<size_t>(twin)].model,
                                          moved),
                  "the shadow pass's twin of a moved transparent part moved with it");
            check(scene.transparentInstances[index].center == glm::vec3(moved[3]),
                  "a moved transparent part sorts from its new centre");
        }
    }
    check(opaqueMoved == 1 && transparentMoved == 1, "the moved object has both its parts");
}

}  // namespace

// The scene optimises every mesh it appends (meshoptimizer): duplicates are
// merged and unused vertices dropped, and the triangles come back reordered
// but each one whole, with its winding.
void checkMeshOptimisation() {
    // A 6x6 grid of quads, every triangle with its own three vertices, plus
    // one vertex nothing uses.
    constexpr int            kQuads = 6;
    std::vector<vsd::Vertex> vertices;
    std::vector<uint32_t>    indices;
    auto corner = [](int x, int z) {
        return vsd::Vertex{{static_cast<float>(x), 0.0f, static_cast<float>(-z)},
                           {0.0f, 1.0f, 0.0f},
                           {static_cast<float>(x) / kQuads, static_cast<float>(z) / kQuads,
                            0.0f, 0.0f}};
    };
    for (int z = 0; z < kQuads; ++z) {
        for (int x = 0; x < kQuads; ++x) {
            for (const auto [cx, cz] : {std::pair{x, z}, {x + 1, z}, {x + 1, z + 1},
                                        {x, z}, {x + 1, z + 1}, {x, z + 1}}) {
                indices.push_back(static_cast<uint32_t>(vertices.size()));
                vertices.push_back(corner(cx, cz));
            }
        }
    }
    vertices.push_back(corner(100, 100));

    vsd::ModelBuilder builder;
    builder.addPart(vertices, indices, vsd::Material{}, 0, "grid");
    std::vector<vsd::SceneObject> objects(1);
    objects[0].mesh = builder.build();
    const vsd::SceneData scene = vsd::buildScene("grid", objects);

    const vsd::PrimitiveRange& range = scene.meshes.back();
    const size_t stored = scene.vertices.size() - static_cast<size_t>(range.vertexOffset);
    check(stored == (kQuads + 1) * (kQuads + 1),
          "shared corners are merged and the unused vertex is dropped");
    check(range.indexCount == indices.size(), "no triangle is added or lost");

    // Every triangle as its three positions, rotated to start at the smallest,
    // so a reordered triangle compares equal and a flipped one does not.
    using Triangle = std::array<std::array<float, 3>, 3>;
    auto canonical = [](Triangle t) {
        const auto first = std::min_element(t.begin(), t.end()) - t.begin();
        std::rotate(t.begin(), t.begin() + first, t.end());
        return t;
    };
    auto position = [](const vsd::Vertex& v) {
        return std::array<float, 3>{v.position.x, v.position.y, v.position.z};
    };
    std::vector<Triangle> before, after;
    for (size_t i = 0; i < indices.size(); i += 3) {
        before.push_back(canonical({position(vertices[indices[i]]),
                                    position(vertices[indices[i + 1]]),
                                    position(vertices[indices[i + 2]])}));
    }
    for (uint32_t i = 0; i < range.indexCount; i += 3) {
        auto at = [&](uint32_t k) {
            return scene.vertices[static_cast<size_t>(range.vertexOffset) +
                                  scene.indices[range.firstIndex + i + k]];
        };
        after.push_back(canonical({position(at(0)), position(at(1)), position(at(2))}));
    }
    std::sort(before.begin(), before.end());
    std::sort(after.begin(), after.end());
    check(before == after, "the same triangles with the same winding");
}

int main() {
    checkValidation();
    checkSharingAndMoving();
    checkMeshOptimisation();
    if (failures == 0) std::printf("model_builder_check: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
