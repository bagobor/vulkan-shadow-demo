#include "scene_file.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <sstream>

namespace vsd {
namespace {

using nlohmann::json;

[[noreturn]] void fail(const std::string& where, const std::string& what) {
    throw std::runtime_error("scene file: " + where + ": " + what);
}

const json& require(const json& parent, const char* key, const std::string& where) {
    const auto found = parent.find(key);
    if (found == parent.end()) fail(where, std::string("missing \"") + key + "\"");
    return *found;
}

float readFloat(const json& value, const std::string& where) {
    if (!value.is_number()) fail(where, "expected a number");
    return value.get<float>();
}

glm::vec3 readVec3(const json& value, const std::string& where) {
    if (!value.is_array() || value.size() != 3) fail(where, "expected an array of 3 numbers");
    return {readFloat(value[0], where), readFloat(value[1], where), readFloat(value[2], where)};
}

glm::vec3 optionalVec3(const json& parent, const char* key, const glm::vec3& fallback,
                       const std::string& where) {
    const auto found = parent.find(key);
    if (found == parent.end()) return fallback;
    return readVec3(*found, where + "." + key);
}

float optionalFloat(const json& parent, const char* key, float fallback,
                    const std::string& where) {
    const auto found = parent.find(key);
    if (found == parent.end()) return fallback;
    return readFloat(*found, where + "." + key);
}

bool optionalBool(const json& parent, const char* key, bool fallback,
                  const std::string& where) {
    const auto found = parent.find(key);
    if (found == parent.end()) return fallback;
    if (!found->is_boolean()) fail(where + "." + key, "expected true or false");
    return found->get<bool>();
}

// JSON has no comments, so an entry whose key is "//" is ignored everywhere,
// as is a bare string element inside an array.
void checkKnownKeys(const json& value, const std::vector<std::string>& allowed,
                    const std::string& where) {
    for (const auto& [key, unused] : value.items()) {
        if (key == "//") continue;
        if (std::find(allowed.begin(), allowed.end(), key) != allowed.end()) continue;
        std::ostringstream message;
        message << "unknown field \"" << key << "\" (allowed:";
        for (const std::string& name : allowed) message << " " << name;
        message << ")";
        fail(where, message.str());
    }
}

Material readMaterial(const json& value, const std::string& where) {
    if (!value.is_object()) fail(where, "expected an object");
    checkKnownKeys(value, {"color", "metallic", "roughness", "transparency", "blur"}, where);
    Material material;
    material.color        = optionalVec3(value, "color", material.color, where);
    material.metallic     = optionalFloat(value, "metallic", material.metallic, where);
    material.roughness    = optionalFloat(value, "roughness", material.roughness, where);
    material.transparency = optionalFloat(value, "transparency", material.transparency, where);
    material.blur         = optionalFloat(value, "blur", material.blur, where);
    return material;
}

Primitive readPrimitive(const json& parent, const std::string& where) {
    const json& value = require(parent, "primitive", where);
    if (!value.is_string()) fail(where + ".primitive", "expected a string");
    Primitive primitive{};
    if (!primitiveFromName(value.get<std::string>(), primitive)) {
        fail(where + ".primitive", "unknown primitive '" + value.get<std::string>() +
                                       "' (plane, box, sphere, cylinder)");
    }
    return primitive;
}

// Looks up a named material, or reads an inline material object. `name` comes
// back as the library key it resolved, empty for an inline object or for the
// default - carried only so the picker's panel can label it, since the value
// itself says nothing about what a scene file chose to call it.
Material resolveMaterial(const json& parent, const std::map<std::string, Material>& library,
                         const std::string& where, std::string& materialName) {
    materialName.clear();
    const auto found = parent.find("material");
    if (found == parent.end()) return Material{};
    if (found->is_object()) return readMaterial(*found, where + ".material");
    if (!found->is_string()) fail(where + ".material", "expected a name or an inline object");

    const std::string name = found->get<std::string>();
    const auto        entry = library.find(name);
    if (entry == library.end()) {
        std::ostringstream message;
        message << "unknown material '" << name << "' (defined:";
        for (const auto& [key, unused] : library) message << " " << key;
        message << ")";
        fail(where + ".material", message.str());
    }
    materialName = name;
    return entry->second;
}

glm::mat4 composeTransform(const glm::vec3& position, const glm::vec3& rotationDegrees,
                           const glm::vec3& scale) {
    glm::mat4 model = glm::translate(glm::mat4(1.0f), position);
    model = glm::rotate(model, glm::radians(rotationDegrees.y), {0.0f, 1.0f, 0.0f});
    model = glm::rotate(model, glm::radians(rotationDegrees.x), {1.0f, 0.0f, 0.0f});
    model = glm::rotate(model, glm::radians(rotationDegrees.z), {0.0f, 0.0f, 1.0f});
    return glm::scale(model, scale);
}

glm::vec3 hsvToRgb(float h, float s, float v) {
    const float sector = h * 6.0f;
    const int   index  = static_cast<int>(std::floor(sector)) % 6;
    const float f      = sector - std::floor(sector);
    const float p      = v * (1.0f - s);
    const float q      = v * (1.0f - s * f);
    const float t      = v * (1.0f - s * (1.0f - f));
    switch (index) {
        case 0: return {v, t, p};
        case 1: return {q, v, p};
        case 2: return {p, v, t};
        case 3: return {p, q, v};
        case 4: return {t, p, v};
        default: return {v, p, q};
    }
}

// A model path is written relative to the scene file that names it, which is
// what anyone editing the pair would expect; absolute paths and paths relative
// to the working directory still work.
std::string resolveModelPath(const std::string& given, const std::string& sceneFilePath,
                             const std::string& where) {
    std::error_code error;
    const std::filesystem::path beside =
        std::filesystem::path(sceneFilePath).parent_path() / given;
    if (std::filesystem::is_regular_file(beside, error)) return beside.string();
    if (std::filesystem::is_regular_file(given, error)) return given;
    fail(where + ".model", "no such file '" + given + "' (looked beside " + sceneFilePath +
                               ", then relative to the working directory)");
}

void readObject(const json& value, const std::map<std::string, Material>& materials,
                const std::string& sceneFilePath, std::vector<SceneObject>& out,
                const std::string& where) {
    if (!value.is_object()) fail(where, "expected an object");

    checkKnownKeys(value,
                   {"primitive", "model", "material", "variant", "position", "rotation", "scale",
                    "grid"},
                   where);

    SceneObject object;
    const auto  modelNode = value.find("model");
    if (modelNode != value.end()) {
        if (value.contains("primitive")) {
            fail(where, "give either 'primitive' or 'model', not both");
        }
        if (!modelNode->is_string()) fail(where + ".model", "expected a path to a glTF 2.0 file");
        object.modelPath = resolveModelPath(modelNode->get<std::string>(), sceneFilePath, where);
    } else {
        object.primitive = readPrimitive(value, where);
    }
    object.materialGiven = value.contains("material");
    object.material      = resolveMaterial(value, materials, where, object.materialName);
    // A KHR_materials_variants name from the model. Only models have variants,
    // and a material written here replaces every one of them, so saying both is
    // a contradiction rather than a precedence question. Whether the model
    // declares the name is the loader's to answer - this file has not opened it.
    const auto variantNode = value.find("variant");
    if (variantNode != value.end()) {
        if (!variantNode->is_string()) fail(where + ".variant", "expected a variant name");
        if (object.modelPath.empty()) fail(where + ".variant", "only a model has variants");
        if (object.materialGiven) {
            fail(where + ".variant", "'material' replaces the model's materials, so it "
                                     "cannot be combined with 'variant'");
        }
        object.variant = variantNode->get<std::string>();
    }
    object.grid      = optionalBool(value, "grid", false, where);
    object.model     = composeTransform(optionalVec3(value, "position", glm::vec3(0.0f), where),
                                        optionalVec3(value, "rotation", glm::vec3(0.0f), where),
                                        optionalVec3(value, "scale", glm::vec3(1.0f), where));
    out.push_back(object);
}

// Expands a procedural placement block: the demo's field of random boxes would
// be tedious and unreadable as thousands of literal object entries.
void readScatter(const json& value, const std::map<std::string, Material>& materials,
                 uint32_t countOverride, uint32_t seedOverride,
                 std::vector<SceneObject>& out, const std::string& where) {
    if (!value.is_object()) fail(where, "expected an object");

    checkKnownKeys(value,
                   {"primitive", "material", "materials", "count", "seed", "area", "scale",
                    "randomYaw", "randomHue", "sitOnGround"},
                   where);

    const Primitive primitive = readPrimitive(value, where);
    uint32_t        count     = static_cast<uint32_t>(optionalFloat(value, "count", 0.0f, where));
    uint32_t        seed      = static_cast<uint32_t>(optionalFloat(value, "seed", 1337.0f, where));
    if (countOverride > 0) count = countOverride;
    if (seedOverride > 0) seed = seedOverride;
    if (count == 0) return;

    const float area      = optionalFloat(value, "area", 90.0f, where);
    const bool  randomYaw = optionalBool(value, "randomYaw", true, where);
    const bool  randomHue = optionalBool(value, "randomHue", false, where);
    const bool  sitOnGround = optionalBool(value, "sitOnGround", true, where);

    const auto scaleNode = value.find("scale");
    glm::vec3  scaleMin{1.0f};
    glm::vec3  scaleMax{1.0f};
    if (scaleNode != value.end()) {
        if (!scaleNode->is_object()) fail(where + ".scale", "expected { \"min\": [], \"max\": [] }");
        scaleMin = readVec3(require(*scaleNode, "min", where + ".scale"), where + ".scale.min");
        scaleMax = readVec3(require(*scaleNode, "max", where + ".scale"), where + ".scale.max");
    }

    // One or more material names to pick from at random. The names travel
    // alongside so a scattered box can say it is made of concrete rather than
    // being one of 170 objects the panel has nothing to call.
    std::vector<Material>    palette;
    std::vector<std::string> paletteNames;
    const auto               paletteNode = value.find("materials");
    if (paletteNode != value.end()) {
        if (!paletteNode->is_array() || paletteNode->empty()) {
            fail(where + ".materials", "expected a non-empty array of material names");
        }
        for (const json& entry : *paletteNode) {
            json wrapper = json::object();
            wrapper["material"] = entry;
            paletteNames.emplace_back();
            palette.push_back(
                resolveMaterial(wrapper, materials, where + ".materials", paletteNames.back()));
        }
    } else {
        paletteNames.emplace_back();
        palette.push_back(resolveMaterial(value, materials, where, paletteNames.back()));
    }

    std::mt19937                          rng(seed);
    std::uniform_real_distribution<float> positionDist(-area, area);
    std::uniform_real_distribution<float> unitDist(0.0f, 1.0f);
    std::uniform_real_distribution<float> yawDist(0.0f, 360.0f);
    std::uniform_int_distribution<size_t> paletteDist(0, palette.size() - 1);

    for (uint32_t i = 0; i < count; ++i) {
        // Draw every random value unconditionally so the sequence - and hence
        // the scene - stays identical regardless of which options are enabled.
        const float sx  = scaleMin.x + (scaleMax.x - scaleMin.x) * unitDist(rng);
        const float sy  = scaleMin.y + (scaleMax.y - scaleMin.y) * unitDist(rng);
        const float sz  = scaleMin.z + (scaleMax.z - scaleMin.z) * unitDist(rng);
        const float x   = positionDist(rng);
        const float z   = positionDist(rng);
        const float yaw = yawDist(rng);
        const float hue = unitDist(rng);
        const float saturation = 0.25f + 0.40f * unitDist(rng);
        const float value_     = 0.55f + 0.35f * unitDist(rng);
        const size_t materialIndex = paletteDist(rng);

        SceneObject object;
        object.primitive    = primitive;
        object.material     = palette[materialIndex];
        object.materialName = paletteNames[materialIndex];
        if (randomHue) object.material.color = hsvToRgb(hue, saturation, value_);
        object.model = composeTransform({x, sitOnGround ? sy * 0.5f : 0.0f, z},
                                        {0.0f, randomYaw ? yaw : 0.0f, 0.0f}, {sx, sy, sz});
        out.push_back(object);
    }
}

}  // namespace

std::vector<std::string> availableSceneNames() {
    std::vector<std::string> directories;
    if (const char* fromEnv = std::getenv("VSD_ASSET_DIR")) {
        directories.emplace_back(std::string(fromEnv) + "/scenes");
    }
    directories.emplace_back("assets/scenes");
#ifdef ASSET_SOURCE_DIR
    directories.emplace_back(std::string(ASSET_SOURCE_DIR) + "/scenes");
#endif

    std::vector<std::string> names;
    for (const std::string& directory : directories) {
        std::error_code error;
        if (!std::filesystem::is_directory(directory, error)) continue;
        for (const auto& entry : std::filesystem::directory_iterator(directory, error)) {
            if (!entry.is_regular_file(error)) continue;
            if (entry.path().extension() != ".json") continue;
            names.push_back(entry.path().stem().string());
        }
        // First directory that has any scenes wins, matching the search order
        // resolveScenePath uses.
        if (!names.empty()) break;
    }
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
}

std::string resolveScenePath(const std::string& nameOrPath) {
    auto exists = [](const std::string& path) {
        std::ifstream file(path);
        return file.good();
    };

    std::vector<std::string> candidates{nameOrPath};
    if (nameOrPath.size() < 5 || nameOrPath.substr(nameOrPath.size() - 5) != ".json") {
        candidates.push_back(nameOrPath + ".json");
    }
    const size_t directCandidates = candidates.size();
    for (size_t i = 0; i < directCandidates; ++i) {
        candidates.push_back("assets/scenes/" + candidates[i]);
#ifdef ASSET_SOURCE_DIR
        candidates.push_back(std::string(ASSET_SOURCE_DIR) + "/scenes/" + candidates[i]);
#endif
    }
    if (const char* fromEnv = std::getenv("VSD_ASSET_DIR")) {
        for (size_t i = 0; i < directCandidates; ++i) {
            candidates.push_back(std::string(fromEnv) + "/scenes/" + candidates[i]);
        }
    }

    for (const std::string& candidate : candidates) {
        if (exists(candidate)) return candidate;
    }
    throw std::runtime_error("could not find scene '" + nameOrPath +
                             "'; pass a path, or set VSD_ASSET_DIR to the assets directory");
}

SceneDescription loadSceneFile(const std::string& path, uint32_t scatterCountOverride,
                               uint32_t scatterSeedOverride) {
    std::ifstream file(path);
    if (!file) throw std::runtime_error("failed to open scene file " + path);

    json document;
    try {
        file >> document;
    } catch (const json::parse_error& error) {
        throw std::runtime_error("scene file " + path + ": " + error.what());
    }
    if (!document.is_object()) fail(path, "top level must be an object");
    checkKnownKeys(document, {"name", "materials", "objects", "scatter"}, path);

    SceneDescription description;
    description.name = document.value("name", path);

    std::map<std::string, Material> materials;
    const auto                      materialsNode = document.find("materials");
    if (materialsNode != document.end()) {
        if (!materialsNode->is_object()) fail("materials", "expected an object of name -> material");
        for (const auto& [name, value] : materialsNode->items()) {
            materials[name] = readMaterial(value, "materials." + name);
        }
    }

    const auto objectsNode = document.find("objects");
    if (objectsNode != document.end()) {
        if (!objectsNode->is_array()) fail("objects", "expected an array");
        for (size_t i = 0; i < objectsNode->size(); ++i) {
            if ((*objectsNode)[i].is_string()) continue;  // a comment
            readObject((*objectsNode)[i], materials, path, description.objects,
                       "objects[" + std::to_string(i) + "]");
        }
    }

    const auto scatterNode = document.find("scatter");
    if (scatterNode != document.end()) {
        if (!scatterNode->is_array()) fail("scatter", "expected an array");
        for (size_t i = 0; i < scatterNode->size(); ++i) {
            if ((*scatterNode)[i].is_string()) continue;  // a comment
            readScatter((*scatterNode)[i], materials, scatterCountOverride, scatterSeedOverride,
                        description.objects, "scatter[" + std::to_string(i) + "]");
        }
    }

    if (description.objects.empty()) {
        fail(path, "defines no objects (need \"objects\" and/or \"scatter\")");
    }
    return description;
}

}  // namespace vsd
