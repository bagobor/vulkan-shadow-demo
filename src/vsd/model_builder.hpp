#pragma once

// Geometry, materials and textures built in code rather than read from a file.
//
// A model is the same thing loadGltfFile() returns: parts, each with its own
// vertices, indices and material, plus the images, samplers and texture sets
// the materials name. Place it with SceneObject::mesh; every object holding the
// same pointer shares one upload, and a part's texture set decides its draw
// batch exactly as it does for a glTF file.
//
//     vsd::ModelBuilder builder;
//     const int32_t  image = builder.addImage(checker);
//     vsd::MaterialTextures maps;
//     maps.slots[vsd::MaterialTextures::BaseColor].image = image;
//     const uint32_t set = builder.addTextureSet(maps);
//     builder.addPart(vertices, indices, material, set);
//
//     vsd::SceneObject object;
//     object.mesh  = builder.build();
//     object.model = glm::translate(glm::mat4(1.0f), {0.0f, 1.0f, 0.0f});

#include "gltf_loader.hpp"
#include "scene.hpp"

#include <memory>
#include <string>
#include <vector>

namespace vsd {

using Model = GltfModel;

class ModelBuilder {
public:
    ModelBuilder();

    // An RGBA8 image, width * height * 4 bytes. Base colour and emissive slots
    // read it as sRGB, the others as linear numbers. Returns the index a
    // TextureSlot::image names.
    int32_t addImage(TextureImage image);
    int32_t addImage(uint32_t width, uint32_t height, std::vector<uint8_t> rgba,
                     std::string name = {});
    // Sampler 0 is a plain repeating trilinear one and always present.
    uint32_t addSampler(const TextureSamplerDesc& sampler);
    // A material's maps. Set 0 is the untextured default; this returns 1 and up.
    // Every present slot must name an image and sampler added here.
    uint32_t addTextureSet(const MaterialTextures& textures);

    // One drawable piece. Vertices are in the model's own space; the
    // SceneObject's matrix places them. `textureSet` 0 means no maps, and the
    // Material's colour, metallic and roughness multiply whatever maps there
    // are, as in glTF. Indices are a triangle list into `vertices`.
    void addPart(std::vector<Vertex> vertices, std::vector<uint32_t> indices,
                 const Material& material, uint32_t textureSet = 0,
                 std::string materialName = {});

    // Hands the model over and leaves the builder empty.
    std::shared_ptr<const Model> build();

private:
    Model    model_;
    int32_t  nextMaterial_ = 0;
};

// Smooth per-vertex normals from a triangle list, area weighted. Overwrites
// whatever normals the vertices had. Throws std::invalid_argument, and
// changes nothing, when an index is past the vertices.
void computeNormals(std::vector<Vertex>& vertices, const std::vector<uint32_t>& indices);

}  // namespace vsd
