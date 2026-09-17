#pragma once

#include "gltf_animation.hpp"
#include "scene.hpp"

#include <string>
#include <vector>

namespace vsd {

// ------------------------------------------------------------------- geometry

// One drawable piece of a glTF file.
//
// Static geometry is merged by material with the node transforms baked in, so a
// file with fifty static parts sharing three materials is three draws. Geometry
// on an animated node cannot be merged or baked: its transform has to stay a
// live quantity, so it is kept in node-local space and grouped per (node,
// material) instead. Splitting only what moves keeps the batching that matters.
struct GltfPart {
    std::vector<Vertex>   vertices;
    std::vector<uint32_t> indices;
    Material              material;
    // Index into GltfModel::textureSets. Entry 0 is the untextured default, so
    // a part whose material has no maps needs no special case anywhere.
    uint32_t              textureSet = 0;
    // -1 when the vertices are already in world space; otherwise the node whose
    // evaluated transform must be applied every frame.
    int32_t               node = -1;
    // The glTF material this part came from: its own name, and its index in the
    // file's material array with -1 for glTF's default material, which a
    // primitive naming no material at all uses. Carried for the picker's panel,
    // which groups a model's parts back into materials - the watch has fourteen
    // parts but twelve materials, because an animated node splits a material
    // across two parts and the index is what puts them back together.
    std::string           materialName;
    int32_t               materialIndex = -1;
};

struct GltfModel {
    std::vector<GltfPart> parts;
    GltfHierarchy         hierarchy;

    // Decoded once per file, however many parts share an image. Indices inside
    // textureSets are local to this model; buildScene offsets them as it merges
    // the file into the scene's own arrays.
    std::vector<TextureImage>       images;
    std::vector<TextureSamplerDesc> samplers;
    std::vector<MaterialTextures>   textureSets;
};

// Loads a glTF 2.0 file (.gltf or .glb). cgltf rejects glTF 1.0 outright, which
// is the behaviour wanted: a 1.0 file is a different format, not a variant.
//
// Only triangle primitives are read; anything else is skipped with a note.
// The metallic-roughness texture set is read in full - base colour, metallic
// roughness, normal, occlusion and emissive - along with KHR_texture_transform
// and whichever TEXCOORD set each slot names.
// Normals are generated flat when a primitive has none, and indices are
// generated when a primitive is non-indexed. Skinning and morph targets are not
// read, and a file that uses them says so on stderr rather than quietly
// rendering its bind pose.
//
// `withTextures` false reads the file's geometry and factors and nothing else:
// every part comes back naming set 0, no image is decoded and no sampler is
// made. A scene file that gives a model its own material asks for exactly that,
// and the maps it would have replaced are worth neither the decode nor the
// device memory - the two sample models cost 176 MB of it.
//
// Throws std::runtime_error naming the file and the reason on failure.
GltfModel loadGltfFile(const std::string& path, bool withTextures = true);

}  // namespace vsd
