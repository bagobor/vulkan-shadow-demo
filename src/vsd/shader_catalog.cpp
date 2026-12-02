#include "shader_catalog.hpp"

#include <algorithm>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <vector>

namespace vsd {
namespace {

constexpr uint32_t kSpirvMagic         = 0x07230203u;
constexpr uint32_t kSpirvMagicReversed = 0x03022307u;
constexpr size_t   kSpirvHeaderWords   = 5;

// The opcodes this loader understands. Anything else is skipped by word count,
// so an unfamiliar instruction costs nothing.
enum SpirvOp : uint16_t {
    kOpEntryPoint          = 15,
    kOpTypeInt             = 21,
    kOpTypeVector          = 23,
    kOpTypeMatrix          = 24,
    kOpTypeImage           = 25,
    kOpTypeSampler         = 26,
    kOpTypeSampledImage    = 27,
    kOpTypeArray           = 28,
    kOpTypeRuntimeArray    = 29,
    kOpTypeStruct          = 30,
    kOpTypePointer         = 32,
    kOpConstant            = 43,
    kOpFunction            = 54,
    kOpFunctionEnd         = 56,
    kOpFunctionCall        = 57,
    kOpVariable            = 59,
    kOpImageTexelPointer   = 60,
    kOpLoad                = 61,
    kOpStore               = 62,
    kOpAccessChain         = 65,
    kOpInBoundsAccessChain = 66,
    kOpPtrAccessChain      = 67,
    kOpDecorate            = 71,
    kOpCopyObject          = 83,
};

enum SpirvStorageClass : uint32_t {
    kStorageUniformConstant = 0,
    kStorageInput           = 1,
    kStorageUniform         = 2,
    kStoragePushConstant    = 9,
    kStorageStorageBuffer   = 12,
};

enum SpirvDecoration : uint32_t {
    kDecorationBlock         = 2,
    kDecorationBufferBlock   = 3,
    kDecorationLocation      = 30,
    kDecorationBinding       = 33,
    kDecorationDescriptorSet = 34,
};

// SPIR-V execution models we can encounter in a graphics/compute module.
enum class ExecutionModel : uint32_t {
    Vertex                 = 0,
    TessellationControl    = 1,
    TessellationEvaluation = 2,
    Geometry               = 3,
    Fragment               = 4,
    GLCompute              = 5,
};

struct StageName {
    const char*           name;
    VkShaderStageFlagBits stage;
};

constexpr StageName kStageNames[] = {
    {"vertex", VK_SHADER_STAGE_VERTEX_BIT},
    {"fragment", VK_SHADER_STAGE_FRAGMENT_BIT},
    {"geometry", VK_SHADER_STAGE_GEOMETRY_BIT},
    {"tessellation control", VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT},
    {"tessellation evaluation", VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT},
    {"compute", VK_SHADER_STAGE_COMPUTE_BIT},
};

// "<dir>/demo.spv" -> "<dir>/demo.techniques"
std::string manifestPathFor(const std::string& spirvPath) {
    const size_t dot = spirvPath.rfind('.');
    const std::string stem =
        (dot == std::string::npos) ? spirvPath : spirvPath.substr(0, dot);
    return stem + ".techniques";
}

// Manifest lines are "<entryPoint> <technique> [<technique>...]"; blank lines
// and '#' comments are ignored.
std::map<std::string, std::vector<std::string>> readManifest(const std::string& path) {
    std::ifstream file(path);
    if (!file) {
        throw std::runtime_error(
            "failed to open " + path +
            " - it is generated from the shader's [[technique(...)]] annotations; "
            "build the 'vsd_shaders' target");
    }

    std::map<std::string, std::vector<std::string>> membership;
    std::string line;
    while (std::getline(file, line)) {
        std::istringstream stream(line);
        std::string        entryPoint;
        if (!(stream >> entryPoint) || entryPoint.empty() || entryPoint[0] == '#') continue;

        std::vector<std::string> techniques;
        std::string              technique;
        while (stream >> technique) techniques.push_back(technique);
        if (techniques.empty()) {
            throw std::runtime_error(path + ": entry point '" + entryPoint +
                                     "' is listed with no technique");
        }
        membership[entryPoint] = std::move(techniques);
    }
    return membership;
}

VkShaderStageFlagBits stageFromExecutionModel(uint32_t model) {
    switch (static_cast<ExecutionModel>(model)) {
        case ExecutionModel::Vertex: return VK_SHADER_STAGE_VERTEX_BIT;
        case ExecutionModel::TessellationControl:
            return VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT;
        case ExecutionModel::TessellationEvaluation:
            return VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
        case ExecutionModel::Geometry: return VK_SHADER_STAGE_GEOMETRY_BIT;
        case ExecutionModel::Fragment: return VK_SHADER_STAGE_FRAGMENT_BIT;
        case ExecutionModel::GLCompute: return VK_SHADER_STAGE_COMPUTE_BIT;
        default: return static_cast<VkShaderStageFlagBits>(0);
    }
}

std::vector<uint32_t> readSpirv(const std::string& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) throw std::runtime_error("failed to open " + path);

    const std::streamsize size = file.tellg();
    if (size <= 0 || size % 4 != 0) {
        throw std::runtime_error(path + " is not a valid SPIR-V module (size " +
                                 std::to_string(size) + " is not a multiple of 4)");
    }
    file.seekg(0);

    std::vector<uint32_t> words(static_cast<size_t>(size) / 4);
    file.read(reinterpret_cast<char*>(words.data()), size);
    return words;
}

// Decodes a SPIR-V literal string: NUL-terminated UTF-8 packed four bytes per
// word, little-endian within each word.
std::string decodeLiteralString(const std::vector<uint32_t>& words, size_t begin, size_t end) {
    std::string text;
    for (size_t word = begin; word < end; ++word) {
        const uint32_t value = words[word];
        for (int byte = 0; byte < 4; ++byte) {
            const char c = static_cast<char>((value >> (8 * byte)) & 0xffu);
            if (c == '\0') return text;
            text.push_back(c);
        }
    }
    return text;  // unterminated; caller validates the name anyway
}

// Everything one sweep of the module collects. Kept as plain tables so the
// interpretation below reads as SPIR-V semantics rather than parser state.
struct ModuleTables {
    struct Variable {
        uint32_t pointerType = 0;
        uint32_t storageClass = 0;
    };
    struct Type {
        uint16_t              opcode = 0;
        std::vector<uint32_t> operands;
    };
    struct Function {
        std::vector<uint32_t> referencedIds;  // globals this body names directly
        std::vector<uint32_t> calls;
    };

    std::map<uint32_t, Variable>                              variables;
    std::map<uint32_t, Type>                                  types;
    std::map<uint32_t, uint32_t>                              constants;  // id -> literal
    std::map<uint32_t, std::map<uint32_t, uint32_t>>          decorations;
    std::map<uint32_t, Function>                              functions;
};

struct RawEntryPoint {
    uint32_t              executionModel = 0;
    std::string           name;
    uint32_t              function = 0;
    std::vector<uint32_t> interfaceIds;
};

// The operand positions at which an instruction can name a variable directly.
// Restricting the scan to these (rather than treating every word as an id)
// keeps a literal that happens to equal a variable's <id> from inventing a
// descriptor binding out of nothing.
std::pair<size_t, size_t> pointerOperandRange(uint16_t opcode, uint16_t wordCount) {
    switch (opcode) {
        case kOpLoad:
        case kOpAccessChain:
        case kOpInBoundsAccessChain:
        case kOpPtrAccessChain:
        case kOpCopyObject:
        case kOpImageTexelPointer: return {3, 4};
        case kOpStore:             return {1, 2};
        case kOpFunctionCall:      return {4, wordCount};  // arguments
        default:                   return {0, 0};
    }
}

ModuleTables sweepModule(const std::vector<uint32_t>& words, const std::string& path,
                         std::vector<RawEntryPoint>& entryPoints) {
    if (words.size() < kSpirvHeaderWords) {
        throw std::runtime_error(path + " is too small to be a SPIR-V module");
    }
    if (words[0] == kSpirvMagicReversed) {
        throw std::runtime_error(path + " is byte-swapped SPIR-V, which is not supported");
    }
    if (words[0] != kSpirvMagic) {
        throw std::runtime_error(path + " is not a SPIR-V module (bad magic number)");
    }

    ModuleTables tables;
    uint32_t     currentFunction = 0;

    size_t index = kSpirvHeaderWords;
    while (index < words.size()) {
        const uint32_t instruction = words[index];
        const uint16_t wordCount   = static_cast<uint16_t>(instruction >> 16);
        const uint16_t opcode      = static_cast<uint16_t>(instruction & 0xffffu);

        if (wordCount == 0 || index + wordCount > words.size()) {
            throw std::runtime_error(path + " contains a malformed SPIR-V instruction");
        }
        auto word = [&](size_t offset) { return words[index + offset]; };

        switch (opcode) {
            case kOpEntryPoint:
                if (wordCount >= 4) {
                    RawEntryPoint entry;
                    entry.executionModel = word(1);
                    entry.function       = word(2);
                    entry.name = decodeLiteralString(words, index + 3, index + wordCount);
                    // The interface ids follow the NUL-terminated name.
                    size_t after = index + 3;
                    while (after < index + wordCount) {
                        const uint32_t packed = words[after++];
                        if (((packed >> 0) & 0xffu) == 0 || ((packed >> 8) & 0xffu) == 0 ||
                            ((packed >> 16) & 0xffu) == 0 || ((packed >> 24) & 0xffu) == 0) {
                            break;
                        }
                    }
                    for (size_t k = after; k < index + wordCount; ++k) {
                        entry.interfaceIds.push_back(words[k]);
                    }
                    entryPoints.push_back(std::move(entry));
                }
                break;
            case kOpDecorate:
                if (wordCount >= 3) {
                    tables.decorations[word(1)][word(2)] = wordCount >= 4 ? word(3) : 1u;
                }
                break;
            case kOpVariable:
                if (wordCount >= 4) tables.variables[word(2)] = {word(1), word(3)};
                break;
            case kOpConstant:
                if (wordCount >= 4) tables.constants[word(2)] = word(3);
                break;
            case kOpFunction:
                if (wordCount >= 5) {
                    currentFunction = word(2);
                    tables.functions[currentFunction];
                }
                break;
            case kOpFunctionEnd: currentFunction = 0; break;
            default:
                if (opcode >= kOpTypeInt && opcode <= kOpTypePointer) {
                    ModuleTables::Type type;
                    type.opcode = opcode;
                    for (size_t k = 2; k < wordCount; ++k) type.operands.push_back(word(k));
                    tables.types[word(1)] = std::move(type);
                }
                break;
        }

        if (currentFunction != 0) {
            if (opcode == kOpFunctionCall && wordCount >= 4) {
                tables.functions[currentFunction].calls.push_back(word(3));
            }
            const auto [first, last] = pointerOperandRange(opcode, wordCount);
            for (size_t k = first; k < last && k < wordCount; ++k) {
                tables.functions[currentFunction].referencedIds.push_back(word(k));
            }
        }
        index += wordCount;
    }
    return tables;
}

// How many consecutive interface locations a type of this shape occupies. A
// float4x4 vertex input takes four, and missing that would silently drop three
// attributes and fail pipeline creation with a far less obvious message.
uint32_t locationSpan(const ModuleTables& tables, uint32_t typeId, int depth = 0) {
    if (depth > 8) return 1;  // pathological nesting; the caller validates anyway
    const auto found = tables.types.find(typeId);
    if (found == tables.types.end()) return 1;
    const ModuleTables::Type& type = found->second;

    switch (type.opcode) {
        case kOpTypeMatrix:
            return type.operands.size() >= 2
                       ? type.operands[1] * locationSpan(tables, type.operands[0], depth + 1)
                       : 1;
        case kOpTypeArray: {
            if (type.operands.size() < 2) return 1;
            const auto length = tables.constants.find(type.operands[1]);
            const uint32_t count = length == tables.constants.end() ? 1u : length->second;
            return count * locationSpan(tables, type.operands[0], depth + 1);
        }
        case kOpTypeStruct: {
            uint32_t total = 0;
            for (uint32_t member : type.operands) {
                total += locationSpan(tables, member, depth + 1);
            }
            return total == 0 ? 1 : total;
        }
        default: return 1;
    }
}

VkDescriptorType descriptorTypeFor(const ModuleTables& tables, uint32_t pointerTypeId,
                                   uint32_t storageClass, const std::string& path,
                                   const std::string& entryPointName, uint32_t& countOut) {
    countOut = 1;
    const auto pointer = tables.types.find(pointerTypeId);
    if (pointer == tables.types.end() || pointer->second.opcode != kOpTypePointer ||
        pointer->second.operands.size() < 2) {
        throw std::runtime_error(path + ": entry point '" + entryPointName +
                                 "' uses a resource whose pointer type could not be read");
    }

    uint32_t typeId = pointer->second.operands[1];
    for (int unwrap = 0; unwrap < 4; ++unwrap) {
        const auto found = tables.types.find(typeId);
        if (found == tables.types.end()) break;
        if (found->second.opcode != kOpTypeArray || found->second.operands.size() < 2) break;
        const auto length = tables.constants.find(found->second.operands[1]);
        countOut *= (length == tables.constants.end() ? 1u : length->second);
        typeId = found->second.operands[0];
    }

    const auto found = tables.types.find(typeId);
    const uint16_t opcode = found == tables.types.end() ? 0 : found->second.opcode;

    if (opcode == kOpTypeSampledImage) return VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    if (opcode == kOpTypeSampler)      return VK_DESCRIPTOR_TYPE_SAMPLER;
    if (opcode == kOpTypeImage)        return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    if (opcode == kOpTypeStruct) {
        const auto decorated = tables.decorations.find(typeId);
        const bool bufferBlock =
            decorated != tables.decorations.end() &&
            decorated->second.count(kDecorationBufferBlock) != 0;
        if (storageClass == kStorageStorageBuffer || bufferBlock) {
            return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        }
        return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    }

    throw std::runtime_error(path + ": entry point '" + entryPointName +
                             "' uses a resource of a kind this loader does not map to a "
                             "descriptor type");
}

// Every global an entry point can name, following OpFunctionCall out from its
// own body. SPIR-V 1.3 does not attribute descriptors to entry points, so this
// walk is what makes "which bindings does this technique need" answerable.
std::set<uint32_t> reachableIds(const ModuleTables& tables, uint32_t functionId) {
    std::set<uint32_t>    visited;
    std::set<uint32_t>    referenced;
    std::vector<uint32_t> pending{functionId};

    while (!pending.empty()) {
        const uint32_t function = pending.back();
        pending.pop_back();
        if (!visited.insert(function).second) continue;

        const auto found = tables.functions.find(function);
        if (found == tables.functions.end()) continue;
        referenced.insert(found->second.referencedIds.begin(),
                          found->second.referencedIds.end());
        pending.insert(pending.end(), found->second.calls.begin(), found->second.calls.end());
    }
    return referenced;
}

}  // namespace

const char* ShaderCatalog::stageName(VkShaderStageFlagBits stage) {
    for (const StageName& candidate : kStageNames) {
        if (candidate.stage == stage) return candidate.name;
    }
    return "<unknown stage>";
}

ShaderCatalog::ShaderCatalog(const Device& device, const std::string& spirvPath)
    : device_(device), path_(spirvPath) {
    const std::vector<uint32_t> words = readSpirv(spirvPath);

    const std::string manifestPath = manifestPathFor(spirvPath);
    const std::map<std::string, std::vector<std::string>> membership =
        readManifest(manifestPath);

    std::vector<RawEntryPoint> rawEntryPoints;
    const ModuleTables tables = sweepModule(words, spirvPath, rawEntryPoints);

    // The module is authoritative about which entry points exist and what stage
    // each one is; the manifest only says which techniques they belong to.
    for (const RawEntryPoint& entry : rawEntryPoints) {
        const VkShaderStageFlagBits stage = stageFromExecutionModel(entry.executionModel);
        if (stage == 0) {
            throw std::runtime_error("entry point '" + entry.name + "' in " + spirvPath +
                                     " uses an execution model this loader does not handle");
        }

        const auto listed = membership.find(entry.name);
        if (listed == membership.end()) {
            throw std::runtime_error(
                "entry point '" + entry.name + "' in " + spirvPath +
                " has no [[technique(...)]] annotation (see " + manifestPath + ")");
        }

        EntryPointInfo info;
        info.stage = stage;

        // Vertex attributes: the Input half of the entry point's interface. A
        // type wider than one location (a float4x4, say) claims the whole run,
        // so ask the type rather than assuming one location per variable.
        if (stage == VK_SHADER_STAGE_VERTEX_BIT) {
            for (uint32_t id : entry.interfaceIds) {
                const auto variable = tables.variables.find(id);
                if (variable == tables.variables.end()) continue;
                if (variable->second.storageClass != kStorageInput) continue;

                const auto decorated = tables.decorations.find(id);
                if (decorated == tables.decorations.end()) continue;
                const auto location = decorated->second.find(kDecorationLocation);
                if (location == decorated->second.end()) continue;

                uint32_t pointee = 0;
                const auto pointer = tables.types.find(variable->second.pointerType);
                if (pointer != tables.types.end() && pointer->second.operands.size() >= 2) {
                    pointee = pointer->second.operands[1];
                }
                const uint32_t span = locationSpan(tables, pointee);
                for (uint32_t step = 0; step < span; ++step) {
                    info.inputLocations.push_back(location->second + step);
                }
            }
            std::sort(info.inputLocations.begin(), info.inputLocations.end());
            info.inputLocations.erase(
                std::unique(info.inputLocations.begin(), info.inputLocations.end()),
                info.inputLocations.end());
        }

        // Descriptors: everything the call graph out of this entry point names.
        for (uint32_t id : reachableIds(tables, entry.function)) {
            const auto variable = tables.variables.find(id);
            if (variable == tables.variables.end()) continue;
            const uint32_t storage = variable->second.storageClass;

            if (storage == kStoragePushConstant) {
                info.pushConstants = true;
                continue;
            }
            if (storage != kStorageUniformConstant && storage != kStorageUniform &&
                storage != kStorageStorageBuffer) {
                continue;
            }

            const auto decorated = tables.decorations.find(id);
            if (decorated == tables.decorations.end()) continue;
            const auto binding = decorated->second.find(kDecorationBinding);
            if (binding == decorated->second.end()) continue;
            const auto set = decorated->second.find(kDecorationDescriptorSet);

            ReflectedBinding reflected;
            reflected.set     = set == decorated->second.end() ? 0u : set->second;
            reflected.binding = binding->second;
            reflected.type    = descriptorTypeFor(tables, variable->second.pointerType,
                                                  storage, spirvPath, entry.name,
                                                  reflected.count);
            if (reflected.set >= kDescriptorSetCount) {
                throw std::runtime_error(spirvPath + ": entry point '" + entry.name +
                                         "' uses descriptor set " +
                                         std::to_string(reflected.set) +
                                         ", but this renderer binds only sets 0.." +
                                         std::to_string(kDescriptorSetCount - 1));
            }
            info.bindings.push_back(reflected);
        }
        std::sort(info.bindings.begin(), info.bindings.end(),
                  [](const ReflectedBinding& a, const ReflectedBinding& b) {
                      if (a.set != b.set) return a.set < b.set;
                      return a.binding < b.binding;
                  });
        entryPoints_[entry.name] = std::move(info);

        // One entry point, registered under each technique that claims it.
        for (const std::string& technique : listed->second) {
            StageMap& stages = techniques_[technique];
            const auto [position, inserted] = stages.emplace(stage, entry.name);
            if (!inserted) {
                throw std::runtime_error("technique '" + technique + "' in " + spirvPath +
                                         " has two " + stageName(stage) +
                                         " entry points: '" + position->second + "' and '" +
                                         entry.name + "'");
            }
        }
    }

    if (techniques_.empty()) {
        throw std::runtime_error(spirvPath + " declares no entry points");
    }

    VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    info.codeSize = words.size() * sizeof(uint32_t);
    info.pCode    = words.data();
    VK_CHECK(vkCreateShaderModule(device_.handle(), &info, nullptr, &module_));
}

ShaderCatalog::~ShaderCatalog() {
    if (module_) vkDestroyShaderModule(device_.handle(), module_, nullptr);
}

bool ShaderCatalog::hasTechnique(const std::string& technique,
                                 VkShaderStageFlags requiredStages) const {
    const auto found = techniques_.find(technique);
    if (found == techniques_.end()) return false;
    for (const auto& [stage, entryPoint] : found->second) {
        requiredStages &= ~static_cast<VkShaderStageFlags>(stage);
    }
    return requiredStages == 0;
}

std::vector<std::string> ShaderCatalog::techniqueNames() const {
    std::vector<std::string> names;
    names.reserve(techniques_.size());
    for (const auto& [name, stages] : techniques_) names.push_back(name);
    return names;
}

std::vector<VkPipelineShaderStageCreateInfo> ShaderCatalog::stagesFor(
    const std::string& technique, VkShaderStageFlags requiredStages) const {
    const auto found = techniques_.find(technique);
    if (found == techniques_.end()) {
        std::ostringstream message;
        message << "no technique '" << technique << "' in " << path_ << " (found:";
        for (const auto& [name, stages] : techniques_) message << " " << name;
        message << ")";
        throw std::runtime_error(message.str());
    }

    std::vector<VkPipelineShaderStageCreateInfo> result;
    for (const auto& [stage, entryPoint] : found->second) {
        VkPipelineShaderStageCreateInfo info{
            VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        info.stage  = stage;
        info.module = module_;
        info.pName  = entryPoint.c_str();  // owned by techniques_
        result.push_back(info);
        requiredStages &= ~static_cast<VkShaderStageFlags>(stage);
    }

    if (requiredStages != 0) {
        std::ostringstream message;
        message << "technique '" << technique << "' in " << path_ << " is missing a";
        for (const StageName& candidate : kStageNames) {
            if (requiredStages & candidate.stage) message << " " << candidate.name;
        }
        message << " entry point";
        throw std::runtime_error(message.str());
    }
    return result;
}

std::vector<const ShaderCatalog::EntryPointInfo*> ShaderCatalog::infoFor(
    const std::vector<std::string>& techniques) const {
    std::vector<const EntryPointInfo*> result;
    std::vector<std::string>           seen;

    for (const std::string& technique : techniques) {
        const auto found = techniques_.find(technique);
        if (found == techniques_.end()) continue;  // an optional technique
        for (const auto& [stage, entryPoint] : found->second) {
            if (std::find(seen.begin(), seen.end(), entryPoint) != seen.end()) continue;
            seen.push_back(entryPoint);
            const auto info = entryPoints_.find(entryPoint);
            if (info != entryPoints_.end()) result.push_back(&info->second);
        }
    }
    return result;
}

std::vector<VkVertexInputAttributeDescription> ShaderCatalog::vertexAttributesFor(
    const std::string& technique,
    const std::vector<VkVertexInputAttributeDescription>& declared) const {
    const auto found = techniques_.find(technique);
    if (found == techniques_.end()) {
        throw std::runtime_error("no technique '" + technique + "' in " + path_);
    }
    const auto vertexStage = found->second.find(VK_SHADER_STAGE_VERTEX_BIT);
    if (vertexStage == found->second.end()) {
        throw std::runtime_error("technique '" + technique + "' in " + path_ +
                                 " has no vertex entry point to take attributes from");
    }
    const auto info = entryPoints_.find(vertexStage->second);
    if (info == entryPoints_.end()) {
        throw std::runtime_error("entry point '" + vertexStage->second + "' in " + path_ +
                                 " was not reflected");
    }

    std::vector<VkVertexInputAttributeDescription> result;
    for (uint32_t location : info->second.inputLocations) {
        const auto match = std::find_if(
            declared.begin(), declared.end(),
            [location](const VkVertexInputAttributeDescription& a) {
                return a.location == location;
            });
        if (match == declared.end()) {
            throw std::runtime_error(
                "entry point '" + vertexStage->second + "' in " + path_ +
                " reads vertex input location " + std::to_string(location) +
                ", which the renderer's attribute table does not declare");
        }
        result.push_back(*match);
    }
    return result;
}

std::vector<VkDescriptorSetLayoutBinding> ShaderCatalog::descriptorBindingsFor(
    const std::vector<std::string>& techniques, uint32_t set) const {
    std::map<uint32_t, VkDescriptorSetLayoutBinding> merged;

    for (const EntryPointInfo* info : infoFor(techniques)) {
        for (const ReflectedBinding& reflected : info->bindings) {
            if (reflected.set != set) continue;
            auto [position, inserted] = merged.emplace(
                reflected.binding,
                VkDescriptorSetLayoutBinding{reflected.binding, reflected.type,
                                             reflected.count, 0, nullptr});
            if (!inserted && (position->second.descriptorType != reflected.type ||
                              position->second.descriptorCount != reflected.count)) {
                throw std::runtime_error(path_ + ": set " + std::to_string(set) +
                                         " binding " + std::to_string(reflected.binding) +
                                         " is declared as two different kinds of descriptor");
            }
            position->second.stageFlags |= static_cast<VkShaderStageFlags>(info->stage);
        }
    }

    std::vector<VkDescriptorSetLayoutBinding> result;
    result.reserve(merged.size());
    for (const auto& [binding, description] : merged) result.push_back(description);
    return result;
}

VkShaderStageFlags ShaderCatalog::pushConstantStagesFor(
    const std::vector<std::string>& techniques) const {
    VkShaderStageFlags stages = 0;
    for (const EntryPointInfo* info : infoFor(techniques)) {
        if (info->pushConstants) stages |= static_cast<VkShaderStageFlags>(info->stage);
    }
    return stages;
}

}  // namespace vsd
