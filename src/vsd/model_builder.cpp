#include "model_builder.hpp"

#include <stdexcept>
#include <utility>

namespace vsd {

ModelBuilder::ModelBuilder() {
    // Entry 0 of both is the default buildScene() expects of every model and
    // folds into the scene's own.
    model_.textureSets.emplace_back();
    model_.samplers.emplace_back();
}

int32_t ModelBuilder::addImage(TextureImage image) {
    if (image.width == 0 || image.height == 0 ||
        image.pixels.size() != static_cast<size_t>(image.width) * image.height * 4) {
        throw std::invalid_argument("ModelBuilder::addImage: \"" + image.name +
                                    "\" is not width * height * 4 bytes of RGBA8");
    }
    model_.images.push_back(std::move(image));
    return static_cast<int32_t>(model_.images.size() - 1);
}

int32_t ModelBuilder::addImage(uint32_t width, uint32_t height, std::vector<uint8_t> rgba,
                               std::string name) {
    TextureImage image;
    image.width  = width;
    image.height = height;
    image.pixels = std::move(rgba);
    image.name   = std::move(name);
    return addImage(std::move(image));
}

uint32_t ModelBuilder::addSampler(const TextureSamplerDesc& sampler) {
    model_.samplers.push_back(sampler);
    return static_cast<uint32_t>(model_.samplers.size() - 1);
}

uint32_t ModelBuilder::addTextureSet(const MaterialTextures& textures) {
    for (const TextureSlot& slot : textures.slots) {
        if (!slot.present()) continue;
        if (static_cast<size_t>(slot.image) >= model_.images.size() ||
            slot.sampler >= model_.samplers.size() || slot.uvSet > 1) {
            throw std::invalid_argument(
                "ModelBuilder::addTextureSet: a slot names an image or sampler not added "
                "to this builder, or a uvSet other than 0 or 1");
        }
    }
    model_.textureSets.push_back(textures);
    return static_cast<uint32_t>(model_.textureSets.size() - 1);
}

void ModelBuilder::addPart(std::vector<Vertex> vertices, std::vector<uint32_t> indices,
                           const Material& material, uint32_t textureSet,
                           std::string materialName) {
    if (textureSet >= model_.textureSets.size()) {
        throw std::invalid_argument("ModelBuilder::addPart: texture set not added");
    }
    if (indices.size() % 3 != 0) {
        throw std::invalid_argument("ModelBuilder::addPart: indices are not a triangle list");
    }
    for (const uint32_t index : indices) {
        if (index >= vertices.size()) {
            throw std::invalid_argument("ModelBuilder::addPart: index past the vertices");
        }
    }

    GltfPart part;
    part.vertices = std::move(vertices);
    part.indices  = std::move(indices);
    GltfPartMaterial wear;
    wear.material   = material;
    wear.textureSet = textureSet;
    wear.name       = materialName.empty() ? "part " + std::to_string(nextMaterial_)
                                           : std::move(materialName);
    // Distinct per part: buildScene groups a model's parts into materials by
    // this index, and two parts sharing -1 would be listed as one material.
    wear.index = nextMaterial_++;
    part.materials.push_back(std::move(wear));
    model_.parts.push_back(std::move(part));
}

std::shared_ptr<const Model> ModelBuilder::build() {
    auto built = std::make_shared<const Model>(std::move(model_));
    model_        = Model{};
    nextMaterial_ = 0;
    model_.textureSets.emplace_back();
    model_.samplers.emplace_back();
    return built;
}

void computeNormals(std::vector<Vertex>& vertices, const std::vector<uint32_t>& indices) {
    for (const uint32_t index : indices) {
        if (index >= vertices.size()) {
            throw std::invalid_argument("computeNormals: index past the vertices");
        }
    }
    for (Vertex& vertex : vertices) vertex.normal = glm::vec3(0.0f);
    for (size_t i = 0; i + 2 < indices.size(); i += 3) {
        Vertex& a = vertices[indices[i]];
        Vertex& b = vertices[indices[i + 1]];
        Vertex& c = vertices[indices[i + 2]];
        // Unnormalised: its length is twice the triangle's area.
        const glm::vec3 face = glm::cross(b.position - a.position, c.position - a.position);
        a.normal += face;
        b.normal += face;
        c.normal += face;
    }
    for (Vertex& vertex : vertices) {
        const float length = glm::length(vertex.normal);
        vertex.normal = length > 0.0f ? vertex.normal / length : glm::vec3(0.0f, 1.0f, 0.0f);
    }
}

}  // namespace vsd
