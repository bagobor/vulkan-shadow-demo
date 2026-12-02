#include "gltf_loader.hpp"

#include "texture_loader.hpp"

#define CGLTF_IMPLEMENTATION
#include <cgltf.h>

#include <glm/gtc/matrix_inverse.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>

namespace vsd {
namespace {

[[noreturn]] void fail(const std::string& path, const std::string& reason) {
    throw std::runtime_error("glTF " + path + ": " + reason);
}

const char* resultToString(cgltf_result result) {
    switch (result) {
        case cgltf_result_success:         return "success";
        case cgltf_result_data_too_short:  return "file is truncated";
        case cgltf_result_unknown_format:  return "not a glTF 2.0 file";
        case cgltf_result_invalid_json:    return "malformed JSON";
        case cgltf_result_invalid_gltf:    return "invalid glTF";
        case cgltf_result_out_of_memory:   return "out of memory";
        case cgltf_result_legacy_gltf:     return "glTF 1.0 is not supported, only 2.0";
        case cgltf_result_file_not_found:  return "file not found (or a buffer it references)";
        case cgltf_result_io_error:        return "I/O error";
        default:                           return "unknown error";
    }
}

// glTF's own material model is metallic-roughness, which this renderer already
// speaks. This reads the constant half - the factors that apply with or without
// a map. The maps themselves are a per-material texture set, built below.
Material materialFrom(const cgltf_material* source) {
    Material material;
    // glTF's default material is not this renderer's: a primitive naming no
    // material at all is white, fully metallic and fully rough. The same values
    // apply to a material that omits pbrMetallicRoughness - which is how a
    // purely emissive material is usually written - so both start here rather
    // than from Material's own defaults, a mid-grey dielectric at roughness
    // 0.5, which would be a different surface entirely.
    material.color     = glm::vec3(1.0f);
    material.metallic  = 1.0f;
    material.roughness = 1.0f;
    if (source == nullptr) return material;

    // Read whether or not the block is present: cgltf fills its defaults for
    // every material it parses, and those defaults are exactly what the spec
    // asks for when it is absent.
    const cgltf_pbr_metallic_roughness& pbr = source->pbr_metallic_roughness;
    material.color = glm::vec3(pbr.base_color_factor[0], pbr.base_color_factor[1],
                               pbr.base_color_factor[2]);
    material.metallic  = pbr.metallic_factor;
    material.roughness = pbr.roughness_factor;
    // glTF alpha is opacity; this renderer's knob is its complement. BLEND is
    // the only mode that maps - MASK is a cutout, which needs a discard this
    // renderer has no path for, so it is treated as opaque.
    if (source->alpha_mode == cgltf_alpha_mode_blend) {
        material.transparency = 1.0f - pbr.base_color_factor[3];
    }
    // KHR_materials_transmission is how a modern glTF says "this is glass" -
    // physically transmitted light rather than alpha coverage. This renderer
    // distinguishes the two no more than a blend does, but ignoring the
    // extension would render a transmissive material solid, which is the one
    // reading that is certainly wrong. Roughness carries over as frosting,
    // because in glTF the same number that blurs the reflection blurs what is
    // seen through.
    if (source->has_transmission) {
        material.transparency =
            std::max(material.transparency, source->transmission.transmission_factor);
        if (material.transparency > 0.001f) material.blur = material.roughness;
    }
    return material;
}

VkSamplerAddressMode wrapFrom(cgltf_wrap_mode mode) {
    switch (mode) {
        case cgltf_wrap_mode_clamp_to_edge:   return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case cgltf_wrap_mode_mirrored_repeat: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        default:                              return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

// The directory a glTF file's relative image URIs are resolved against.
std::string directoryOf(const std::string& path) {
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? std::string(".") : path.substr(0, slash);
}

GltfPath pathFrom(cgltf_animation_path_type type, bool& supported) {
    supported = true;
    switch (type) {
        case cgltf_animation_path_type_translation: return GltfPath::Translation;
        case cgltf_animation_path_type_rotation:    return GltfPath::Rotation;
        case cgltf_animation_path_type_scale:       return GltfPath::Scale;
        default:
            // Morph target weights are the other standard path, and this
            // renderer has no morph geometry to weight.
            supported = false;
            return GltfPath::Translation;
    }
}

}  // namespace

GltfModel loadGltfFile(const std::string& path, bool withTextures) {
    cgltf_options options{};
    cgltf_data*   data = nullptr;

    cgltf_result result = cgltf_parse_file(&options, path.c_str(), &data);
    if (result != cgltf_result_success) fail(path, resultToString(result));

    struct Guard {
        cgltf_data* data;
        ~Guard() { cgltf_free(data); }
    } guard{data};

    result = cgltf_load_buffers(&options, data, path.c_str());
    if (result != cgltf_result_success) {
        fail(path, std::string("could not load buffers: ") + resultToString(result));
    }
    result = cgltf_validate(data);
    if (result != cgltf_result_success) {
        fail(path, std::string("failed validation: ") + resultToString(result));
    }

    GltfModel model;
    auto      nodeIndex = [&](const cgltf_node* node) {
        return static_cast<uint32_t>(node - data->nodes);
    };

    // ------------------------------------------------------------- hierarchy
    model.hierarchy.nodes.resize(data->nodes_count);
    for (cgltf_size n = 0; n < data->nodes_count; ++n) {
        const cgltf_node& source = data->nodes[n];
        GltfNode&         node   = model.hierarchy.nodes[n];
        node.parent = source.parent ? static_cast<int32_t>(nodeIndex(source.parent)) : -1;

        if (source.has_matrix) {
            // A node may give a matrix instead of TRS. Animation targets TRS, and
            // the spec forbids animating a matrix node, so decomposing is safe:
            // nothing will overwrite the pieces.
            glm::mat4 matrix;
            std::memcpy(&matrix[0][0], source.matrix, sizeof(source.matrix));
            node.translation = glm::vec3(matrix[3]);
            glm::vec3 columns[3] = {glm::vec3(matrix[0]), glm::vec3(matrix[1]),
                                    glm::vec3(matrix[2])};
            node.scale = glm::vec3(glm::length(columns[0]), glm::length(columns[1]),
                                   glm::length(columns[2]));
            for (int i = 0; i < 3; ++i) {
                if (node.scale[i] > 1e-8f) columns[i] /= node.scale[i];
            }
            node.rotation = glm::quat_cast(glm::mat3(columns[0], columns[1], columns[2]));
        } else {
            node.translation = glm::vec3(source.translation[0], source.translation[1],
                                         source.translation[2]);
            // cgltf stores a quaternion xyzw; glm's constructor takes wxyz.
            node.rotation = glm::quat(source.rotation[3], source.rotation[0],
                                      source.rotation[1], source.rotation[2]);
            node.scale = glm::vec3(source.scale[0], source.scale[1], source.scale[2]);
        }
    }

    // ------------------------------------------------------------- animations
    for (cgltf_size a = 0; a < data->animations_count; ++a) {
        const cgltf_animation& source = data->animations[a];
        GltfAnimation          animation;
        animation.name = source.name ? source.name : "";

        animation.samplers.reserve(source.samplers_count);
        for (cgltf_size s = 0; s < source.samplers_count; ++s) {
            const cgltf_animation_sampler& from = source.samplers[s];
            GltfSampler                    sampler;
            switch (from.interpolation) {
                case cgltf_interpolation_type_step:
                    sampler.interpolation = GltfInterpolation::Step;
                    break;
                case cgltf_interpolation_type_cubic_spline:
                    sampler.interpolation = GltfInterpolation::CubicSpline;
                    break;
                default:
                    sampler.interpolation = GltfInterpolation::Linear;
                    break;
            }

            sampler.times.resize(from.input->count);
            for (cgltf_size k = 0; k < from.input->count; ++k) {
                cgltf_accessor_read_float(from.input, k, &sampler.times[k], 1);
            }
            // cgltf_validate compares key counts but never the keys. The spec
            // requires them strictly increasing, and the evaluator binary
            // searches them: a NaN compares false both ways and walks the search
            // off the end of the array, a step backwards sends it to the wrong
            // span. Equal neighbours are let through - exporters write them and
            // the search handles them - so this refuses only what breaks it.
            for (size_t k = 0; k < sampler.times.size(); ++k) {
                if (!std::isfinite(sampler.times[k]) ||
                    (k > 0 && sampler.times[k] < sampler.times[k - 1])) {
                    fail(path, "animation " + std::to_string(a) + " sampler " +
                                   std::to_string(s) + ": keyframe times must be finite and " +
                                   "non-decreasing, key " + std::to_string(k) + " is not");
                }
            }
            sampler.values.resize(from.output->count);
            const cgltf_size components =
                from.output->type == cgltf_type_vec4 ? 4 : 3;
            for (cgltf_size k = 0; k < from.output->count; ++k) {
                cgltf_float value[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                cgltf_accessor_read_float(from.output, k, value, components);
                sampler.values[k] = glm::vec4(value[0], value[1], value[2], value[3]);
            }
            if (!sampler.times.empty()) {
                animation.duration = std::max(animation.duration, sampler.times.back());
            }
            animation.samplers.push_back(std::move(sampler));
        }

        uint32_t unsupportedChannels = 0;
        for (cgltf_size c = 0; c < source.channels_count; ++c) {
            const cgltf_animation_channel& from = source.channels[c];
            if (from.target_node == nullptr) continue;

            bool           supported = false;
            const GltfPath channelPath = pathFrom(from.target_path, supported);
            if (!supported) {
                ++unsupportedChannels;
                continue;
            }

            GltfChannel channel;
            channel.node    = nodeIndex(from.target_node);
            channel.path    = channelPath;
            channel.sampler = static_cast<uint32_t>(from.sampler - source.samplers);
            animation.channels.push_back(channel);
            model.hierarchy.nodes[channel.node].animated = true;
        }
        if (unsupportedChannels > 0) {
            std::cerr << "note: " << path << ": ignored " << unsupportedChannels
                      << " animation channel(s) targeting morph weights\n";
        }

        if (!animation.channels.empty()) {
            model.hierarchy.duration = std::max(model.hierarchy.duration, animation.duration);
            model.hierarchy.animations.push_back(std::move(animation));
        }
    }

    // A child moves when its parent does. data->nodes is not guaranteed to be
    // in parent-before-child order, so propagate until nothing changes rather
    // than in one pass.
    for (bool changed = true; changed;) {
        changed = false;
        for (GltfNode& node : model.hierarchy.nodes) {
            if (node.parent >= 0 && model.hierarchy.nodes[node.parent].animated && !node.animated) {
                node.animated = true;
                changed       = true;
            }
        }
    }

    if (data->skins_count > 0) {
        std::cerr << "note: " << path << ": " << data->skins_count
                  << " skin(s) ignored - vertex skinning is not implemented, so skinned "
                     "geometry renders in its bind pose\n";
    }

    // -------------------------------------------------------------- textures
    // Entry 0 of each array is the default: the untextured material set, and
    // glTF's own default sampler. A part whose material has no maps therefore
    // needs no special case downstream - it names set 0 like everything else.
    model.textureSets.emplace_back();
    model.samplers.emplace_back();

    const std::string directory = directoryOf(path);

    std::map<const cgltf_image*, int32_t>     imageIndex;
    std::map<TextureSamplerDesc, uint32_t>    samplerIndex{{TextureSamplerDesc{}, 0u}};
    std::map<const cgltf_material*, uint32_t> textureSetIndex;
    uint32_t droppedTexcoords = 0;
    uint32_t droppedRotations = 0;
    uint32_t compressedImages = 0;

    // Decoded once per image, however many materials or slots point at it.
    // Returns -1 for an image that cannot be read, which is not fatal: a model
    // that renders with its factors and no maps is far more useful than one
    // that refuses to load because a single map is missing.
    auto imageFor = [&](const cgltf_image* image) -> int32_t {
        if (image == nullptr) return -1;
        const auto found = imageIndex.find(image);
        if (found != imageIndex.end()) return found->second;

        const std::string name =
            image->name  ? image->name
            : image->uri ? decodeUriPath(image->uri)
                         : ("image " + std::to_string(image - data->images));

        int32_t index = -1;
        try {
            if (image->buffer_view != nullptr) {
                // The GLB case: the bytes are already in the loaded buffer.
                const uint8_t* bytes = cgltf_buffer_view_data(image->buffer_view);
                if (bytes == nullptr) {
                    throw std::runtime_error("texture " + name +
                                             ": buffer view holds no data");
                }
                model.images.push_back(
                    decodeTextureImage(bytes, image->buffer_view->size, name));
            } else if (image->uri != nullptr) {
                std::vector<uint8_t> inlineBytes;
                if (decodeDataUri(image->uri, inlineBytes)) {
                    model.images.push_back(
                        decodeTextureImage(inlineBytes.data(), inlineBytes.size(), name));
                } else {
                    const std::vector<uint8_t> fileBytes =
                        readBinaryFile(directory + "/" + decodeUriPath(image->uri));
                    model.images.push_back(
                        decodeTextureImage(fileBytes.data(), fileBytes.size(), name));
                }
            } else {
                throw std::runtime_error("texture " + name +
                                         ": has neither a URI nor a buffer view");
            }
            index = static_cast<int32_t>(model.images.size() - 1);
        } catch (const std::exception& error) {
            std::cerr << "note: " << path << ": " << error.what()
                      << "; that slot falls back to its material factor, emissive to black\n";
        }

        imageIndex.emplace(image, index);
        return index;
    };

    // One VkSampler per distinct addressing mode, not per texture: the watch
    // model's 8 images share 2 sampler states between them.
    auto samplerFor = [&](const cgltf_sampler* sampler) {
        TextureSamplerDesc desc;
        if (sampler != nullptr) {
            desc.wrapU = wrapFrom(sampler->wrap_s);
            desc.wrapV = wrapFrom(sampler->wrap_t);
            // Minification stays trilinear whatever the file asks for; see
            // TextureSamplerDesc. Magnification is the choice that shows.
            desc.nearest = sampler->mag_filter == cgltf_filter_type_nearest;
        }
        const auto [slot, inserted] =
            samplerIndex.emplace(desc, static_cast<uint32_t>(model.samplers.size()));
        if (inserted) model.samplers.push_back(desc);
        return slot->second;
    };

    auto slotFrom = [&](const cgltf_texture_view& view) {
        TextureSlot slot;
        if (view.texture == nullptr) return slot;
        if (view.texture->image == nullptr) {
            // KHR_texture_basisu and EXT_texture_webp keep the payload in their
            // own image, in a codec stb_image does not read. Counted rather
            // than decoded, so the note below says what was lost.
            if (view.texture->has_basisu || view.texture->has_webp) ++compressedImages;
            return slot;
        }

        slot.image = imageFor(view.texture->image);
        if (!slot.present()) return slot;

        slot.sampler = samplerFor(view.texture->sampler);
        // Only two sets are carried in the vertex; a slot naming a third reads
        // the second rather than sampling the corner of the map.
        if (view.texcoord > 1) ++droppedTexcoords;
        slot.uvSet = view.texcoord > 0 ? 1u : 0u;

        if (view.has_transform) {
            slot.scale  = glm::vec2(view.transform.scale[0], view.transform.scale[1]);
            slot.offset = glm::vec2(view.transform.offset[0], view.transform.offset[1]);
            if (view.transform.has_texcoord) {
                if (view.transform.texcoord > 1) ++droppedTexcoords;
                slot.uvSet = view.transform.texcoord > 0 ? 1u : 0u;
            }
            if (std::fabs(view.transform.rotation) > 1e-6f) ++droppedRotations;
        }
        return slot;
    };

    // A material with neither a map nor an emissive factor resolves to set 0,
    // so it costs no descriptor set and splits no draw batch.
    auto textureSetFor = [&](const cgltf_material* source) -> uint32_t {
        // Set 0 for everything when the caller has said it will not sample any
        // of this. Refused here rather than after the fact, because this is the
        // only point before an image has been decoded: slotFrom below is what
        // reaches for the pixels.
        if (source == nullptr || !withTextures) return 0;
        const auto found = textureSetIndex.find(source);
        if (found != textureSetIndex.end()) return found->second;

        MaterialTextures textures;
        if (source->has_pbr_metallic_roughness) {
            textures.slots[MaterialTextures::BaseColor] =
                slotFrom(source->pbr_metallic_roughness.base_color_texture);
            textures.slots[MaterialTextures::MetallicRoughness] =
                slotFrom(source->pbr_metallic_roughness.metallic_roughness_texture);
        }
        textures.slots[MaterialTextures::Normal]    = slotFrom(source->normal_texture);
        textures.slots[MaterialTextures::Occlusion] = slotFrom(source->occlusion_texture);
        textures.slots[MaterialTextures::Emissive]  = slotFrom(source->emissive_texture);

        // cgltf only defaults a texture view's scale when the view is present,
        // so these are read where they mean something and left alone elsewhere.
        if (textures.slots[MaterialTextures::Normal].present()) {
            textures.normalScale = source->normal_texture.scale;
        }
        if (textures.slots[MaterialTextures::Occlusion].present()) {
            textures.occlusionStrength = source->occlusion_texture.scale;
        }

        textures.emissive = glm::vec3(source->emissive_factor[0], source->emissive_factor[1],
                                      source->emissive_factor[2]);
        if (source->has_emissive_strength) {
            textures.emissive *= source->emissive_strength.emissive_strength;
        }
        // An emissive map that could not be read takes its factor down with it.
        // Every other slot falls back to its factor because a factor is a fair
        // stand-in for a map, but emission is opt-in: a file writing
        // emissiveFactor [1,1,1] is relying on the map to say *where* it glows,
        // and falling back turns a helmet with a lit visor into a solid white
        // lamp. glTF's own value for no emission is black, so that is the
        // fallback - reached by a missing file, an undecodable one, or the
        // KHR_texture_basisu and EXT_texture_webp payloads counted above.
        if (source->emissive_texture.texture != nullptr &&
            !textures.slots[MaterialTextures::Emissive].present()) {
            textures.emissive = glm::vec3(0.0f);
        }

        uint32_t index = 0;
        if (textures.any() || glm::dot(textures.emissive, textures.emissive) > 0.0f) {
            model.textureSets.push_back(textures);
            index = static_cast<uint32_t>(model.textureSets.size() - 1);
        }
        textureSetIndex.emplace(source, index);
        return index;
    };

    // ------------------------------------------------------------- variants
    // KHR_materials_variants: the file's named alternatives, and per primitive
    // which material each one swaps in. An unnamed variant is not possible -
    // cgltf_validate rejects a file whose variant has no name - so the names
    // below are always something the UI can print.
    for (cgltf_size v = 0; v < data->variants_count; ++v) {
        model.variants.emplace_back(data->variants[v].name);
    }

    // What one primitive is made of, per variant, in the layout GltfPart wants:
    // entry 0 is the primitive's own material and 1 + v is variant v, repeating
    // entry 0 wherever the primitive maps nothing. Materials are compared by
    // pointer, so this doubles as the merge key below - two primitives share a
    // part only if they agree in *every* variant, not just in the one showing.
    auto assignmentOf = [&](const cgltf_primitive& primitive) {
        std::vector<const cgltf_material*> assignment(1 + data->variants_count,
                                                      primitive.material);
        for (cgltf_size m = 0; m < primitive.mappings_count; ++m) {
            // cgltf_validate has already refused a mapping naming a variant the
            // file does not declare, so this index is in range.
            assignment[1 + primitive.mappings[m].variant] = primitive.mappings[m].material;
        }
        return assignment;
    };

    auto partMaterialFrom = [&](const cgltf_material* source) {
        GltfPartMaterial entry;
        entry.material   = materialFrom(source);
        entry.textureSet = textureSetFor(source);
        if (source != nullptr) {
            entry.index = static_cast<int32_t>(source - data->materials);
            entry.name  = source->name != nullptr
                              ? source->name
                              : "material " + std::to_string(entry.index);
        } else {
            // glTF's default material. It has no entry to be named after, and
            // every primitive without a material shares it.
            entry.name = "default";
        }
        return entry;
    };

    // ---------------------------------------------------------------- meshes
    // Static geometry merges by material; animated geometry cannot, so it keys
    // on the node as well. "By material" means by the whole per-variant
    // assignment: merging two primitives that agree today and disagree under
    // "Khronos Red" would make that variant unrepresentable.
    std::map<std::pair<int32_t, std::vector<const cgltf_material*>>, size_t> byKey;
    uint32_t skipped     = 0;
    uint32_t morphMeshes = 0;

    for (cgltf_size n = 0; n < data->nodes_count; ++n) {
        const cgltf_node* source = &data->nodes[n];
        if (source->mesh == nullptr) continue;

        const bool animated = model.hierarchy.nodes[n].animated;

        // Only static geometry gets its transform folded in; an animated node's
        // transform has to survive to be evaluated per frame.
        glm::mat4 bake{1.0f};
        glm::mat3 bakeNormal{1.0f};
        if (!animated) {
            cgltf_float matrix[16];
            cgltf_node_transform_world(source, matrix);
            std::memcpy(&bake[0][0], matrix, sizeof(matrix));
            // Non-uniform scale means normals need the inverse transpose.
            bakeNormal = glm::inverseTranspose(glm::mat3(bake));
        }

        for (cgltf_size p = 0; p < source->mesh->primitives_count; ++p) {
            const cgltf_primitive& primitive = source->mesh->primitives[p];
            if (primitive.type != cgltf_primitive_type_triangles) {
                ++skipped;
                continue;
            }
            if (primitive.targets_count > 0) ++morphMeshes;

            const cgltf_accessor* positions = nullptr;
            const cgltf_accessor* normals   = nullptr;
            // glTF numbers its texture coordinate sets, and a material names the
            // one each of its textures reads. Two are kept: no asset in practice
            // uses more, and the pair fits one vertex attribute.
            const cgltf_accessor* texcoords[2] = {nullptr, nullptr};
            for (cgltf_size at = 0; at < primitive.attributes_count; ++at) {
                const cgltf_attribute& attribute = primitive.attributes[at];
                if (attribute.type == cgltf_attribute_type_position) positions = attribute.data;
                if (attribute.type == cgltf_attribute_type_normal) normals = attribute.data;
                if (attribute.type == cgltf_attribute_type_texcoord && attribute.index >= 0 &&
                    attribute.index < 2) {
                    texcoords[attribute.index] = attribute.data;
                }
            }
            // A primitive with only TEXCOORD_0 still answers a material that
            // asks for set 1, rather than sampling the corner of every texture.
            if (texcoords[1] == nullptr) texcoords[1] = texcoords[0];
            if (positions == nullptr) {
                ++skipped;
                continue;
            }

            std::pair<int32_t, std::vector<const cgltf_material*>> key{
                animated ? static_cast<int32_t>(n) : -1, assignmentOf(primitive)};
            auto [slot, inserted] = byKey.emplace(key, model.parts.size());
            if (inserted) {
                GltfPart part;
                part.node = key.first;
                part.materials.reserve(key.second.size());
                for (const cgltf_material* source : key.second) {
                    part.materials.push_back(partMaterialFrom(source));
                }
                model.parts.push_back(std::move(part));
            }
            GltfPart& part = model.parts[slot->second];

            const uint32_t base      = static_cast<uint32_t>(part.vertices.size());
            const size_t   indexBase = part.indices.size();
            for (cgltf_size v = 0; v < positions->count; ++v) {
                Vertex      vertex{};
                cgltf_float value[3] = {0.0f, 0.0f, 0.0f};
                cgltf_accessor_read_float(positions, v, value, 3);
                const glm::vec3 position(value[0], value[1], value[2]);
                vertex.position = animated ? position : glm::vec3(bake * glm::vec4(position, 1.0f));

                if (normals != nullptr) {
                    cgltf_accessor_read_float(normals, v, value, 3);
                    const glm::vec3 normal(value[0], value[1], value[2]);
                    vertex.normal = animated ? normal : bakeNormal * normal;
                }

                for (int set = 0; set < 2; ++set) {
                    if (texcoords[set] == nullptr) continue;
                    cgltf_float uv[2] = {0.0f, 0.0f};
                    // A texcoord accessor may be shorter than the position one
                    // in a malformed file; cgltf returns false rather than
                    // reading past it, and the vertex keeps its zeroed default.
                    if (cgltf_accessor_read_float(texcoords[set], v, uv, 2)) {
                        vertex.uv[set * 2 + 0] = uv[0];
                        vertex.uv[set * 2 + 1] = uv[1];
                    }
                }
                part.vertices.push_back(vertex);
            }

            if (primitive.indices != nullptr) {
                for (cgltf_size i = 0; i < primitive.indices->count; ++i) {
                    part.indices.push_back(
                        base + static_cast<uint32_t>(
                                   cgltf_accessor_read_index(primitive.indices, i)));
                }
            } else {
                // Non-indexed: the vertices are already in triangle order.
                for (cgltf_size i = 0; i < positions->count; ++i) {
                    part.indices.push_back(base + static_cast<uint32_t>(i));
                }
            }

            if (normals == nullptr) {
                // Flat normals from the faces just added. A glTF file is allowed
                // to omit them, and the spec says to shade such a primitive
                // flat, which is exactly this.
                for (size_t i = indexBase; i + 2 < part.indices.size(); i += 3) {
                    Vertex&         a = part.vertices[part.indices[i + 0]];
                    Vertex&         b = part.vertices[part.indices[i + 1]];
                    Vertex&         c = part.vertices[part.indices[i + 2]];
                    const glm::vec3 face =
                        glm::cross(b.position - a.position, c.position - a.position);
                    a.normal += face;
                    b.normal += face;
                    c.normal += face;
                }
            }
        }
    }

    if (skipped > 0) {
        std::cerr << "note: " << path << ": skipped " << skipped
                  << " primitive(s) that were not triangles with positions\n";
    }
    if (morphMeshes > 0) {
        std::cerr << "note: " << path << ": " << morphMeshes
                  << " primitive(s) have morph targets, which are not applied\n";
    }
    if (compressedImages > 0) {
        std::cerr << "note: " << path << ": " << compressedImages
                  << " texture(s) are only available as Basis Universal or WebP, "
                     "which this build cannot decode\n";
    }
    if (droppedTexcoords > 0) {
        std::cerr << "note: " << path << ": " << droppedTexcoords
                  << " texture slot(s) ask for a third texture coordinate set; the "
                     "second is used instead\n";
    }
    if (droppedRotations > 0) {
        std::cerr << "note: " << path << ": " << droppedRotations
                  << " KHR_texture_transform(s) rotate their coordinates, which is not "
                     "applied\n";
    }
    if (model.parts.empty()) fail(path, "contains no triangle geometry");

    // Normalise whatever the accumulation left: generated flat normals arrive
    // unnormalised, and a file's own normals need not be unit length either.
    for (GltfPart& part : model.parts) {
        for (Vertex& vertex : part.vertices) {
            const float length = glm::length(vertex.normal);
            vertex.normal = length > 1e-6f ? vertex.normal / length : glm::vec3(0.0f, 1.0f, 0.0f);
        }
    }
    return model;
}

}  // namespace vsd
