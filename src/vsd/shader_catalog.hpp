#pragma once

#include "device.hpp"

#include <map>
#include <string>
#include <vector>

namespace vsd {

// Groups the entry points of one SPIR-V module into named "techniques" by
// reflecting the module's OpEntryPoint instructions.
//
// Membership is declared in the shader itself:
//
//     [shader("vertex")]
//     [[technique("scene", "depth")]]
//     SceneVaryings sceneVertexMain(SceneVertexInput input) { ... }
//
// One entry point may belong to several techniques. That matters beyond saving
// duplication: a depth prepass must compute exactly the depth the shading pass
// will, and the only way to guarantee that is for both to run the same entry
// point rather than two functions that merely look alike.
//
// Slang has no user-defined attribute mechanism that survives into SPIR-V or
// its reflection JSON, so the annotations are extracted at build time into a
// "<module>.techniques" manifest (cmake/ExtractTechniques.cmake) that sits
// beside the .spv. This class reads that manifest for membership, and takes
// which entry points exist and what stage each one is from the module itself -
// so the manifest can never disagree with the compiled code about stages, and
// an entry point with no annotation is rejected at load.
//
// The same sweep also reflects each entry point's *interface*: the vertex input
// locations it consumes and the descriptor bindings it can reach. That is what
// lets a pipeline be built from a technique name alone, instead of from a
// hand-written attribute list and descriptor layout kept in step with the
// shader by hand - the failure mode being a pipeline that is silently missing
// an attribute or a binding the shader does use.
//
// One limit worth knowing: at SPIR-V 1.3 (Vulkan 1.1) OpEntryPoint lists only
// Input and Output variables, so descriptors are not attributed to an entry
// point by the module itself. They are found instead by walking the call graph
// out from the entry point's function, which is why kOpFunctionCall is tracked.
class ShaderCatalog {
public:
    // How many descriptor sets the renderer binds. Set 0 is per frame - the
    // camera, the shadow map, whatever image the pass reads - and set 1 is per
    // material, holding its texture maps and the constants that go with them.
    // A shader reaching for a third set would compile and then quietly sample
    // nothing, so reflection rejects it instead.
    static constexpr uint32_t kDescriptorSetCount = 2;

    // A descriptor an entry point actually reaches.
    struct ReflectedBinding {
        uint32_t         set     = 0;
        uint32_t         binding = 0;
        VkDescriptorType type    = VK_DESCRIPTOR_TYPE_MAX_ENUM;
        uint32_t         count   = 1;
    };

    ShaderCatalog(const Device& device, const std::string& spirvPath);
    ~ShaderCatalog();

    ShaderCatalog(const ShaderCatalog&) = delete;
    ShaderCatalog& operator=(const ShaderCatalog&) = delete;

    VkShaderModule module() const { return module_; }

    // `requiredStages` guards against a PARTIAL technique. An entry point shared
    // by several techniques registers all of their names, so a technique whose
    // other stages are absent from this module still appears to exist - pass the
    // stages you are about to ask for rather than trusting the name alone.
    bool hasTechnique(const std::string& technique,
                      VkShaderStageFlags requiredStages = 0) const;
    std::vector<std::string> techniqueNames() const;

    // Builds the pipeline stage array for one technique. Throws if the
    // technique is unknown or is missing any of `requiredStages`.
    //
    // The returned pName pointers reference strings owned by this catalog, so
    // it must outlive the VkPipelineShaderStageCreateInfo values.
    std::vector<VkPipelineShaderStageCreateInfo> stagesFor(
        const std::string& technique, VkShaderStageFlags requiredStages) const;

    // The subset of `declared` that this technique's vertex stage actually reads,
    // in location order. `declared` is the renderer's one statement of where
    // each location lives - which buffer binding, what format, at what offset -
    // and the shader picks from it. Throws if the shader reads a location the
    // table does not declare, which is the mistake a second hand-written
    // attribute list exists to make.
    std::vector<VkVertexInputAttributeDescription> vertexAttributesFor(
        const std::string& technique,
        const std::vector<VkVertexInputAttributeDescription>& declared) const;

    // Every binding in descriptor set `set` reachable from any stage of any
    // named technique, with the stage flags unioned. Pass every technique that
    // will share one pipeline layout. A set no technique touches comes back
    // empty, which is a legal - and empty - descriptor set layout.
    std::vector<VkDescriptorSetLayoutBinding> descriptorBindingsFor(
        const std::vector<std::string>& techniques, uint32_t set = 0) const;

    // Which stages of those techniques read push constants; 0 if none do.
    VkShaderStageFlags pushConstantStagesFor(
        const std::vector<std::string>& techniques) const;

    static const char* stageName(VkShaderStageFlagBits stage);

private:
    // What the module says about one entry point's interface.
    struct EntryPointInfo {
        VkShaderStageFlagBits         stage = VK_SHADER_STAGE_VERTEX_BIT;
        std::vector<uint32_t>         inputLocations;  // vertex stage only
        std::vector<ReflectedBinding> bindings;
        bool                          pushConstants = false;
    };

    // The entry points of `techniques`, deduplicated - one entry point shared by
    // two techniques must not contribute its bindings twice.
    std::vector<const EntryPointInfo*> infoFor(
        const std::vector<std::string>& techniques) const;

    // std::map gives stable references for pName, and orders stages by the
    // VkShaderStageFlagBits values, which conveniently matches pipeline order.
    using StageMap = std::map<VkShaderStageFlagBits, std::string>;

    const Device&                 device_;
    std::string                   path_;
    VkShaderModule                module_ = VK_NULL_HANDLE;
    std::map<std::string, StageMap> techniques_;
    std::map<std::string, EntryPointInfo> entryPoints_;
};

}  // namespace vsd
