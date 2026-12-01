#include "web/web_renderer.hpp"

#include <imgui.h>
#include <backends/imgui_impl_wgpu.h>

#include <emscripten/emscripten.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iostream>
#include <regex>
#include <sstream>
#include <stdexcept>

namespace vsd {
namespace {

// The same cube face order and up vectors as the Vulkan renderer. The face
// matrices are not Y-flipped here either: demo.slang's toTargetClip() flips
// every clip position under VSD_WEB, which puts each texel exactly where it
// lands in Vulkan, so the cube is sampled with the same directions.
struct CubeFace {
    glm::vec3 direction;
    glm::vec3 up;
};
constexpr CubeFace kCubeFaces[6] = {
    {{1.0f, 0.0f, 0.0f}, {0.0f, -1.0f, 0.0f}},
    {{-1.0f, 0.0f, 0.0f}, {0.0f, -1.0f, 0.0f}},
    {{0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}},
    {{0.0f, -1.0f, 0.0f}, {0.0f, 0.0f, -1.0f}},
    {{0.0f, 0.0f, 1.0f}, {0.0f, -1.0f, 0.0f}},
    {{0.0f, 0.0f, -1.0f}, {0.0f, -1.0f, 0.0f}},
};

// Kept equal to the constants in src/renderer.cpp.
constexpr glm::vec3 kSkyColor{0.055f, 0.065f, 0.085f};
constexpr float     kFogDensity      = 0.0016f;
constexpr float     kFrostRampGain   = 4.0f;
constexpr float     kLightMarkerSize = 0.9f;

constexpr const char* kShaderDirectory = "/shaders";

// A fullscreen triangle that copies one texture into a render target of any
// size, bilinearly. At exactly half the source size that is a 2x2 box filter,
// which is what each mip step wants.
constexpr const char* kBlitWgsl = R"(
@group(0) @binding(0) var src : texture_2d<f32>;
@group(0) @binding(1) var srcSampler : sampler;

struct Varyings {
    @builtin(position) position : vec4<f32>,
    @location(0) uv : vec2<f32>,
};

@vertex fn blitVertex(@builtin(vertex_index) index : u32) -> Varyings {
    let p = vec2<f32>(select(-1.0, 3.0, index == 1u), select(-1.0, 3.0, index == 2u));
    var out : Varyings;
    out.position = vec4<f32>(p, 0.0, 1.0);
    out.uv       = vec2<f32>(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);
    return out;
}

@fragment fn blitFragment(in : Varyings) -> @location(0) vec4<f32> {
    return textureSampleLevel(src, srcSampler, in.uv, 0.0);
}
)";

std::string readFile(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("cannot open " + path);
    std::ostringstream contents;
    contents << file.rdbuf();
    return contents.str();
}

std::string stripSuffix(const std::string& name) {
    static const std::regex suffix(R"(_\d+$)");
    return std::regex_replace(name, suffix, "");
}

uint32_t mipLevelsFor(uint32_t width, uint32_t height) {
    return static_cast<uint32_t>(std::floor(std::log2(std::max(width, height)))) + 1u;
}

wgpu::VertexFormat toVertexFormat(VkFormat format) {
    switch (format) {
        case VK_FORMAT_R32_SFLOAT:          return wgpu::VertexFormat::Float32;
        case VK_FORMAT_R32G32_SFLOAT:       return wgpu::VertexFormat::Float32x2;
        case VK_FORMAT_R32G32B32_SFLOAT:    return wgpu::VertexFormat::Float32x3;
        case VK_FORMAT_R32G32B32A32_SFLOAT: return wgpu::VertexFormat::Float32x4;
        default: throw std::runtime_error("vertex format with no WebGPU equivalent");
    }
}

wgpu::AddressMode toAddressMode(VkSamplerAddressMode mode) {
    switch (mode) {
        case VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT: return wgpu::AddressMode::MirrorRepeat;
        case VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE:
        case VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER: return wgpu::AddressMode::ClampToEdge;
        default:                                      return wgpu::AddressMode::Repeat;
    }
}

wgpu::Buffer makeBuffer(const wgpu::Device& device, uint64_t size, wgpu::BufferUsage usage,
                        const char* label) {
    wgpu::BufferDescriptor desc{};
    desc.label = label;
    desc.size  = std::max<uint64_t>(4, (size + 3) & ~uint64_t{3});
    desc.usage = usage | wgpu::BufferUsage::CopyDst;
    return device.CreateBuffer(&desc);
}

wgpu::Texture makeTexture(const wgpu::Device& device, VkExtent2D extent,
                          wgpu::TextureFormat format, wgpu::TextureUsage usage,
                          const char* label, uint32_t layers = 1, uint32_t mips = 1,
                          uint32_t samples = 1) {
    wgpu::TextureDescriptor desc{};
    desc.label         = label;
    desc.size          = {std::max(1u, extent.width), std::max(1u, extent.height), layers};
    desc.format        = format;
    desc.usage         = usage;
    desc.mipLevelCount = mips;
    desc.sampleCount   = samples;
    return device.CreateTexture(&desc);
}

wgpu::TextureView makeView(const wgpu::Texture& texture, wgpu::TextureViewDimension dimension,
                           uint32_t baseMip = 0, uint32_t mipCount = 1, uint32_t baseLayer = 0,
                           uint32_t layerCount = 1,
                           wgpu::TextureAspect aspect = wgpu::TextureAspect::All) {
    wgpu::TextureViewDescriptor desc{};
    desc.dimension       = dimension;
    desc.baseMipLevel    = baseMip;
    desc.mipLevelCount   = mipCount;
    desc.baseArrayLayer  = baseLayer;
    desc.arrayLayerCount = layerCount;
    desc.aspect          = aspect;
    return texture.CreateView(&desc);
}

wgpu::RenderPassColorAttachment colorAttachment(const wgpu::TextureView& view,
                                                wgpu::LoadOp load = wgpu::LoadOp::Clear,
                                                wgpu::Color clear = {0.0, 0.0, 0.0, 0.0}) {
    wgpu::RenderPassColorAttachment attachment{};
    attachment.view       = view;
    attachment.loadOp     = load;
    attachment.storeOp    = wgpu::StoreOp::Store;
    attachment.clearValue = clear;
    return attachment;
}

}  // namespace

// ------------------------------------------------------------------ shaders

// slangc's WGSL keeps the Vulkan binding numbers, and those let a texture and
// its sampler share one: `Sampler2D x` is a combined image sampler there, so
// the texture sits at b and the sampler, which slangc places at b + 1, can
// overlap the next texture's b. WebGPU needs distinct numbers per group, so
// every binding is doubled and a combined sampler goes in the odd slot right
// after its texture: texture b -> 2b, its sampler (at b + 1) -> 2b + 1. A
// plain sampler or a buffer has no partner and just doubles.
//
// Two more rewrites. The push constant comes out as a bare `var<uniform>` with
// no binding at all; it is given one (200) and fed from a uniform buffer, one
// block per shadow view. And slangc numbers the columns of the nested
// InstanceTransform struct in the vertex input wrongly (col1 lands on location
// 1, the normal's); the Vulkan layout has them at 2-5, so they are put back.
const Renderer::ShaderModule& Renderer::loadModule(const std::string& entry) {
    if (auto found = modules_.find(entry); found != modules_.end()) return found->second;

    std::string  source = readFile(std::string(kShaderDirectory) + "/" + entry + ".wgsl");
    ShaderModule result;

    static const std::regex declaration(
        R"(@binding\((\d+)\) @group\((\d+)\) var(<uniform>)? (\w+) : ([^;]+);)");
    std::string rewritten;
    std::vector<std::string> names;
    {
        auto last = source.cbegin();
        for (std::sregex_iterator it(source.begin(), source.end(), declaration), end;
             it != end; ++it) {
            const std::smatch& match = *it;
            const uint32_t original = static_cast<uint32_t>(std::stoul(match[1].str()));
            const uint32_t group    = static_cast<uint32_t>(std::stoul(match[2].str()));
            const std::string name  = match[4].str();
            const bool combinedSampler = name.find("_sampler_") != std::string::npos;
            const uint32_t binding = combinedSampler ? 2 * original - 1 : 2 * original;

            rewritten.append(last, match[0].first);
            rewritten += "@binding(" + std::to_string(binding) + ") @group(" +
                         std::to_string(group) + ") var" + match[3].str() + " " + name +
                         " : " + match[5].str() + ";";
            last = match[0].second;
            result.bindings.push_back({stripSuffix(name), group, binding, false});
            names.push_back(name);
        }
        rewritten.append(last, source.cend());
    }

    static const std::regex pushConstant(R"((^|\n)var<uniform> (\w+) : ([^;]+);)");
    std::smatch push;
    if (std::regex_search(rewritten, push, pushConstant)) {
        const std::string name = push[2].str();
        rewritten = std::regex_replace(rewritten, pushConstant,
                                       "$1@binding(200) @group(0) var<uniform> $2 : $3;");
        result.bindings.push_back({stripSuffix(name), 0, 200, false});
        names.push_back(name);
    }

    // The vertex input struct: fix the matrix columns, then read its locations.
    static const std::regex inputStruct(R"(struct vertexInput_0\s*\{[^}]*\})");
    std::smatch inputs;
    if (std::regex_search(rewritten, inputs, inputStruct)) {
        static const std::regex column(R"(@location\(\d+\) col(\d)_(\d+) :)");
        std::string block = inputs[0].str();
        std::string fixed;
        auto last = block.cbegin();
        for (std::sregex_iterator it(block.begin(), block.end(), column), end; it != end;
             ++it) {
            const std::smatch& match = *it;
            fixed.append(last, match[0].first);
            fixed += "@location(" + std::to_string(2 + std::stoi(match[1].str())) + ") col" +
                     match[1].str() + "_" + match[2].str() + " :";
            last = match[0].second;
        }
        fixed.append(last, block.cend());
        rewritten.replace(static_cast<size_t>(inputs.position(0)),
                          static_cast<size_t>(inputs.length(0)), fixed);

        static const std::regex location(R"(@location\((\d+)\))");
        for (std::sregex_iterator it(fixed.begin(), fixed.end(), location), end; it != end;
             ++it) {
            result.inputLocations.push_back(
                static_cast<uint32_t>(std::stoul((*it)[1].str())));
        }
    }

    // A declaration the entry point never touches is not in the auto layout,
    // and naming it in a bind group is an error. Used = named anywhere else.
    for (size_t i = 0; i < names.size(); ++i) {
        const std::regex word("\\b" + names[i] + "\\b");
        const auto uses = std::distance(
            std::sregex_iterator(rewritten.begin(), rewritten.end(), word),
            std::sregex_iterator());
        result.bindings[i].used = uses > 1;
    }

    // The shading samples textures inside per-light loops and branches that
    // WGSL's uniformity analysis cannot prove uniform, though they are (the
    // light count is a uniform). SPIR-V asks nothing of the kind.
    rewritten.insert(0, "diagnostic(off, derivative_uniformity);\n");

    wgpu::ShaderSourceWGSL wgsl{};
    wgsl.code = rewritten.c_str();
    wgpu::ShaderModuleDescriptor desc{};
    desc.nextInChain = &wgsl;
    desc.label       = entry.c_str();
    result.module    = device_.handle().CreateShaderModule(&desc);

    return modules_.emplace(entry, std::move(result)).first->second;
}

Renderer::Pipeline Renderer::makePipeline(const PipelineDesc& desc) {
    const ShaderModule& vertex   = loadModule(desc.vertex);
    const ShaderModule& fragment = loadModule(desc.fragment);

    // Vertex buffers: slot 0 per vertex, slot 1 per instance, exactly as the
    // Vulkan bindings - and the same attribute table, filtered to the
    // locations this entry point declares.
    std::array<std::vector<wgpu::VertexAttribute>, 2> attributes;
    for (const VkVertexInputAttributeDescription& attribute : allVertexAttributeDescriptions()) {
        if (std::find(vertex.inputLocations.begin(), vertex.inputLocations.end(),
                      attribute.location) == vertex.inputLocations.end()) {
            continue;
        }
        wgpu::VertexAttribute out{};
        out.format         = toVertexFormat(attribute.format);
        out.offset         = attribute.offset;
        out.shaderLocation = attribute.location;
        attributes[attribute.binding].push_back(out);
    }
    std::array<wgpu::VertexBufferLayout, 2> buffers{};
    buffers[0].stepMode       = wgpu::VertexStepMode::Vertex;
    buffers[0].arrayStride    = sizeof(Vertex);
    buffers[0].attributeCount = attributes[0].size();
    buffers[0].attributes     = attributes[0].data();
    buffers[1].stepMode       = wgpu::VertexStepMode::Instance;
    buffers[1].arrayStride    = sizeof(InstanceData);
    buffers[1].attributeCount = attributes[1].size();
    buffers[1].attributes     = attributes[1].data();
    const size_t bufferCount = !attributes[1].empty() ? 2 : (!attributes[0].empty() ? 1 : 0);

    std::vector<wgpu::ColorTargetState> targets(desc.targets.size());
    for (size_t i = 0; i < desc.targets.size(); ++i) {
        targets[i].format    = desc.targets[i].format;
        targets[i].writeMask = desc.targets[i].writeMask;
        targets[i].blend     = desc.targets[i].blend ? &desc.targets[i].blendState : nullptr;
    }

    wgpu::FragmentState fragmentState{};
    fragmentState.module      = fragment.module;
    fragmentState.entryPoint  = desc.fragment.c_str();
    fragmentState.targetCount = targets.size();
    fragmentState.targets     = targets.data();

    wgpu::DepthStencilState depth{};
    depth.format            = kDepthFormat;
    depth.depthWriteEnabled = desc.depthWrite;
    depth.depthCompare      = desc.depthCompare;

    wgpu::RenderPipelineDescriptor pipeline{};
    pipeline.label              = desc.label;
    pipeline.vertex.module      = vertex.module;
    pipeline.vertex.entryPoint  = desc.vertex.c_str();
    pipeline.vertex.bufferCount = bufferCount;
    pipeline.vertex.buffers     = buffers.data();
    pipeline.primitive.topology  = wgpu::PrimitiveTopology::TriangleList;
    pipeline.primitive.cullMode  = desc.cull;
    pipeline.primitive.frontFace = desc.frontFace;
    pipeline.depthStencil       = desc.depth ? &depth : nullptr;
    pipeline.multisample.count  = desc.samples;
    pipeline.fragment           = &fragmentState;

    Pipeline result;
    result.handle = device_.handle().CreateRenderPipeline(&pipeline);
    // Both stages' declarations, once per slot; used if either stage uses it.
    for (const ShaderModule* module : {&vertex, &fragment}) {
        for (const ShaderBinding& binding : module->bindings) {
            auto same = std::find_if(result.bindings.begin(), result.bindings.end(),
                                     [&](const ShaderBinding& other) {
                                         return other.group == binding.group &&
                                                other.binding == binding.binding;
                                     });
            if (same == result.bindings.end()) {
                result.bindings.push_back(binding);
            } else {
                same->used = same->used || binding.used;
            }
        }
    }
    return result;
}

wgpu::BindGroup Renderer::makeBindGroup(const Pipeline& pipeline, uint32_t group,
                                        const ResourceLookup& lookup, const char* label) {
    std::vector<wgpu::BindGroupEntry> entries;
    for (const ShaderBinding& binding : pipeline.bindings) {
        if (binding.group != group || !binding.used) continue;
        const Resource resource = lookup(binding.key);
        if (!resource.buffer && !resource.view && !resource.sampler) {
            std::cerr << "web renderer: nothing to bind for '" << binding.key << "' in "
                      << label << "\n";
            continue;
        }
        wgpu::BindGroupEntry entry{};
        entry.binding     = binding.binding;
        entry.buffer      = resource.buffer;
        entry.offset      = resource.offset;
        entry.size        = resource.size;
        entry.textureView = resource.view;
        entry.sampler     = resource.sampler;
        entries.push_back(entry);
    }
    if (entries.empty()) return nullptr;

    wgpu::BindGroupDescriptor desc{};
    desc.label      = label;
    desc.layout     = pipeline.handle.GetBindGroupLayout(group);
    desc.entryCount = entries.size();
    desc.entries    = entries.data();
    return device_.handle().CreateBindGroup(&desc);
}

wgpu::RenderPipeline Renderer::blitPipeline(wgpu::TextureFormat format) {
    if (auto found = blitPipelines_.find(format); found != blitPipelines_.end()) {
        return found->second;
    }
    const wgpu::Device& device = device_.handle();

    static wgpu::ShaderModule module;
    if (!module) {
        wgpu::ShaderSourceWGSL wgsl{};
        wgsl.code = kBlitWgsl;
        wgpu::ShaderModuleDescriptor desc{};
        desc.nextInChain = &wgsl;
        desc.label       = "blit";
        module           = device.CreateShaderModule(&desc);
    }
    if (!blitLayout_) {
        std::array<wgpu::BindGroupLayoutEntry, 2> entries{};
        entries[0].binding               = 0;
        entries[0].visibility            = wgpu::ShaderStage::Fragment;
        entries[0].texture.sampleType    = wgpu::TextureSampleType::Float;
        entries[0].texture.viewDimension = wgpu::TextureViewDimension::e2D;
        entries[1].binding               = 1;
        entries[1].visibility            = wgpu::ShaderStage::Fragment;
        entries[1].sampler.type          = wgpu::SamplerBindingType::Filtering;
        wgpu::BindGroupLayoutDescriptor desc{};
        desc.label      = "blit";
        desc.entryCount = entries.size();
        desc.entries    = entries.data();
        blitLayout_     = device.CreateBindGroupLayout(&desc);
    }

    wgpu::PipelineLayoutDescriptor layoutDesc{};
    layoutDesc.bindGroupLayoutCount = 1;
    layoutDesc.bindGroupLayouts     = &blitLayout_;
    const wgpu::PipelineLayout layout = device.CreatePipelineLayout(&layoutDesc);

    wgpu::ColorTargetState target{};
    target.format = format;
    wgpu::FragmentState fragment{};
    fragment.module      = module;
    fragment.entryPoint  = "blitFragment";
    fragment.targetCount = 1;
    fragment.targets     = &target;

    wgpu::RenderPipelineDescriptor desc{};
    desc.label             = "blit";
    desc.layout            = layout;
    desc.vertex.module     = module;
    desc.vertex.entryPoint = "blitVertex";
    desc.fragment          = &fragment;
    wgpu::RenderPipeline pipeline = device.CreateRenderPipeline(&desc);
    blitPipelines_.emplace(format, pipeline);
    return pipeline;
}

Renderer::BlitStep Renderer::makeBlitStep(const wgpu::TextureView& source,
                                          const wgpu::TextureView& target,
                                          wgpu::TextureFormat format) {
    BlitStep step;
    step.pipeline = blitPipeline(format);
    step.target   = target;
    std::array<wgpu::BindGroupEntry, 2> entries{};
    entries[0].binding     = 0;
    entries[0].textureView = source;
    entries[1].binding     = 1;
    entries[1].sampler     = backdropSampler_;
    wgpu::BindGroupDescriptor desc{};
    desc.label      = "blit source";
    desc.layout     = blitLayout_;
    desc.entryCount = entries.size();
    desc.entries    = entries.data();
    step.source     = device_.handle().CreateBindGroup(&desc);
    return step;
}

void Renderer::runBlit(const wgpu::CommandEncoder& encoder, const BlitStep& step) {
    const wgpu::RenderPassColorAttachment attachment =
        colorAttachment(step.target, wgpu::LoadOp::Clear);
    wgpu::RenderPassDescriptor desc{};
    desc.colorAttachmentCount = 1;
    desc.colorAttachments     = &attachment;
    const wgpu::RenderPassEncoder pass = encoder.BeginRenderPass(&desc);
    pass.SetPipeline(step.pipeline);
    pass.SetBindGroup(0, step.source);
    pass.Draw(3);
    pass.End();
}

// ------------------------------------------------------------- construction

Renderer::Renderer(const Device& device, Swapchain& swapchain, const Config& config,
                   SceneData scene, ExtentProvider extentProvider)
    : device_(device),
      swapchain_(swapchain),
      config_(config),
      extentProvider_(std::move(extentProvider)),
      scene_(std::move(scene)) {
    shadowViewCount_ = std::max(config_.shadowLightCount, 1u) * kCubeFaceCount;
    if (config_.multiview) {
        // Not a note worth printing: there is no multiview in WebGPU at all.
        config_.multiview = false;
    }
    pickFormats();
    // The samplers come first: the blit steps built below bind one.
    wgpu::SamplerDescriptor linear{};
    linear.label        = "linear clamp";
    linear.magFilter    = wgpu::FilterMode::Linear;
    linear.minFilter    = wgpu::FilterMode::Linear;
    linear.mipmapFilter = wgpu::MipmapFilterMode::Linear;
    backdropSampler_    = device_.handle().CreateSampler(&linear);

    wgpu::SamplerDescriptor shadow = linear;
    shadow.label        = "shadow cube";
    shadow.lodMaxClamp  = static_cast<float>(shadowMipLevels_);
    shadowSampler_      = device_.handle().CreateSampler(&shadow);

    wgpu::SamplerDescriptor nearest{};
    nearest.label = "hdr nearest";
    hdrSampler_   = device_.handle().CreateSampler(&nearest);

    createSceneBuffers();
    createShadowResources();
    createMaterialResources();
    createPipelines();
    createShadowBindGroups();
    createSizeDependents();
    initUiBackend();
}

Renderer::~Renderer() {
    if (uiBackendReady_) ImGui_ImplWGPU_Shutdown();
}

void Renderer::pickFormats() {
    // WebGPU has 1x and 4x and nothing else.
    msaaSamples_ = config_.msaaSamples >= 4 ? 4u : 1u;
    if (msaaSamples_ != config_.msaaSamples) {
        std::cerr << "note: " << config_.msaaSamples << "x MSAA unavailable in WebGPU, using "
                  << msaaSamples_ << "x\n";
    }

    useTransmittance_ = config_.transparentShadows && !scene_.transparentInstances.empty();

    const float minFrostRadius = 2.0f * config_.pcfTexelRadius;
    if (config_.shadowSoftening && config_.frostTexelRadius <= 0.0f) {
        config_.shadowSoftening = false;
    } else if (config_.frostTexelRadius < minFrostRadius) {
        config_.frostTexelRadius = minFrostRadius;
    }
    useScatter_    = useTransmittance_ && config_.shadowSoftening && scene_.hasFrostedSurface();
    useRefraction_ = config_.refraction && scene_.hasFrostedSurface();

    shadowMipLevels_ =
        useScatter_ ? std::min(kMaxShadowMipLevels,
                               mipLevelsFor(config_.shadowSize, config_.shadowSize))
                    : 1u;

    // The shadow lookup filters the cube linearly. RGBA16F and R16F always
    // filter; R32F only with the float32-filterable feature, which most
    // desktop browsers have.
    if (useTransmittance_) {
        shadowColorFormat_ = wgpu::TextureFormat::RGBA16Float;
    } else if (device_.float32Filterable()) {
        shadowColorFormat_ = wgpu::TextureFormat::R32Float;
    } else {
        shadowColorFormat_ = wgpu::TextureFormat::R16Float;
        std::cerr << "note: float32-filterable unavailable, shadow distances in half float\n";
    }

    const bool dofWanted =
        !config_.noDof && (config_.ui || config_.dof.enabled || config_.dofStandby);
    dofAvailable_ = dofWanted;
    if (!dofWanted) {
        dofUnavailableReason_ = config_.noDof ? "disabled by --no-dof" : "not requested";
    }
}

void Renderer::createSceneBuffers() {
    const wgpu::Device& device = device_.handle();
    const wgpu::Queue&  queue  = device_.queue();

    vertexBuffer_ = makeBuffer(device, sizeof(Vertex) * scene_.vertices.size(),
                               wgpu::BufferUsage::Vertex, "vertices");
    queue.WriteBuffer(vertexBuffer_, 0, scene_.vertices.data(),
                      sizeof(Vertex) * scene_.vertices.size());
    indexBuffer_ = makeBuffer(device, sizeof(uint32_t) * scene_.indices.size(),
                              wgpu::BufferUsage::Index, "indices");
    queue.WriteBuffer(indexBuffer_, 0, scene_.indices.data(),
                      sizeof(uint32_t) * scene_.indices.size());

    // Filled by the first updateUniforms(): instancesDirty_ starts set.
    opaqueInstanceBuffer_ =
        makeBuffer(device, sizeof(InstanceData) * scene_.opaqueInstances.size(),
                   wgpu::BufferUsage::Vertex, "opaque instances");
    transparentShadowInstanceBuffer_ =
        makeBuffer(device, sizeof(InstanceData) * scene_.transparentShadowInstances.size(),
                   wgpu::BufferUsage::Vertex, "transparent shadow instances");
    transparentInstanceBuffer_ =
        makeBuffer(device, sizeof(InstanceData) * scene_.transparentInstances.size(),
                   wgpu::BufferUsage::Vertex, "transparent instances");
    transparentScratch_.resize(scene_.transparentInstances.size());
    transparentOrder_.resize(scene_.transparentInstances.size());
    lightMarkerBuffer_ = makeBuffer(device, sizeof(InstanceData) * kMaxLights,
                                    wgpu::BufferUsage::Vertex, "light markers");

    uniformBuffer_ =
        makeBuffer(device, sizeof(SceneUniforms), wgpu::BufferUsage::Uniform, "scene uniforms");
    shadowUniformBuffer_ = makeBuffer(device, sizeof(ShadowUniforms),
                                      wgpu::BufferUsage::Uniform, "shadow uniforms");
    dofUniformBuffer_ =
        makeBuffer(device, sizeof(DofUniforms), wgpu::BufferUsage::Uniform, "dof uniforms");

    // The push constant, one view index per 256-byte slot, written once.
    pushBuffer_ = makeBuffer(device, kPushStride * kMaxShadowViews, wgpu::BufferUsage::Uniform,
                             "shadow view index");
    std::vector<uint8_t> push(kPushStride * kMaxShadowViews, 0);
    for (uint32_t view = 0; view < kMaxShadowViews; ++view) {
        ShadowPushConstants constants{view};
        std::memcpy(push.data() + kPushStride * view, &constants, sizeof(constants));
    }
    queue.WriteBuffer(pushBuffer_, 0, push.data(), push.size());
}

void Renderer::createShadowResources() {
    const wgpu::Device& device = device_.handle();
    const VkExtent2D    size{config_.shadowSize, config_.shadowSize};
    const wgpu::TextureUsage usage =
        wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding;

    shadowColor_ = makeTexture(device, size, shadowColorFormat_, usage, "shadow cube",
                               shadowViewCount_, shadowMipLevels_);
    shadowDepth_ = makeTexture(device, size, kDepthFormat, wgpu::TextureUsage::RenderAttachment,
                               "shadow depth");
    shadowDepthView_ = makeView(shadowDepth_, wgpu::TextureViewDimension::e2D);
    shadowCubeView_  = makeView(shadowColor_, wgpu::TextureViewDimension::CubeArray, 0,
                                shadowMipLevels_, 0, shadowViewCount_);

    if (useScatter_) {
        shadowScatter_ = makeTexture(device, size, shadowScatterFormat_, usage,
                                     "shadow scatter", shadowViewCount_, shadowMipLevels_);
        scatterCubeView_ = makeView(shadowScatter_, wgpu::TextureViewDimension::CubeArray, 0,
                                    shadowMipLevels_, 0, shadowViewCount_);
    } else {
        // The scene shader declares the scatter cube whether or not it reads
        // it, so something has to be bound: one black texel per face.
        shadowScatter_ = makeTexture(device, {1, 1}, wgpu::TextureFormat::R8Unorm,
                                     wgpu::TextureUsage::TextureBinding |
                                         wgpu::TextureUsage::CopyDst,
                                     "no scatter", kCubeFaceCount);
        scatterCubeView_ = makeView(shadowScatter_, wgpu::TextureViewDimension::CubeArray, 0, 1,
                                    0, kCubeFaceCount);
    }

    shadowFaceViews_.clear();
    scatterFaceViews_.clear();
    shadowMipSteps_.clear();
    for (uint32_t view = 0; view < shadowViewCount_; ++view) {
        shadowFaceViews_.push_back(
            makeView(shadowColor_, wgpu::TextureViewDimension::e2D, 0, 1, view, 1));
        if (useScatter_) {
            scatterFaceViews_.push_back(
                makeView(shadowScatter_, wgpu::TextureViewDimension::e2D, 0, 1, view, 1));
        }
    }
    // Every level from the one above it, per face, both images.
    for (uint32_t level = 1; level < shadowMipLevels_; ++level) {
        for (uint32_t view = 0; view < shadowViewCount_; ++view) {
            for (const auto& [texture, format] :
                 {std::pair{shadowColor_, shadowColorFormat_},
                  std::pair{shadowScatter_, shadowScatterFormat_}}) {
                shadowMipSteps_.push_back(makeBlitStep(
                    makeView(texture, wgpu::TextureViewDimension::e2D, level - 1, 1, view, 1),
                    makeView(texture, wgpu::TextureViewDimension::e2D, level, 1, view, 1),
                    format));
            }
        }
    }
}

void Renderer::createMaterialResources() {
    const wgpu::Device& device = device_.handle();
    const wgpu::Queue&  queue  = device_.queue();

    const auto isSrgbSlot = [](uint32_t slot) {
        return slot == MaterialTextures::BaseColor || slot == MaterialTextures::Emissive;
    };
    std::map<std::pair<int32_t, bool>, uint32_t> textureIndex;
    for (const MaterialTextures& textures : scene_.textureSets) {
        for (uint32_t slot = 0; slot < MaterialTextures::SlotCount; ++slot) {
            const TextureSlot& source = textures.slots[slot];
            if (!source.present()) continue;
            textureIndex.emplace(std::pair{source.image, isSrgbSlot(slot)},
                                 static_cast<uint32_t>(textureIndex.size()));
        }
    }

    const wgpu::CommandEncoder encoder = device.CreateCommandEncoder();
    // The blit steps hold their own references; nothing else needs them.
    std::vector<BlitStep> mipSteps;

    const auto upload = [&](const void* pixels, VkExtent2D extent, wgpu::TextureFormat format,
                            wgpu::Texture& texture) {
        const uint32_t levels = mipLevelsFor(extent.width, extent.height);
        texture = makeTexture(device, extent, format,
                              wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst |
                                  wgpu::TextureUsage::RenderAttachment,
                              "material texture", 1, levels);
        wgpu::TexelCopyTextureInfo destination{};
        destination.texture = texture;
        wgpu::TexelCopyBufferLayout layout{};
        layout.bytesPerRow  = extent.width * 4;
        layout.rowsPerImage = extent.height;
        const wgpu::Extent3D copySize{extent.width, extent.height, 1};
        queue.WriteTexture(&destination, pixels,
                           static_cast<size_t>(extent.width) * extent.height * 4, &layout,
                           &copySize);
        for (uint32_t level = 1; level < levels; ++level) {
            mipSteps.push_back(makeBlitStep(
                makeView(texture, wgpu::TextureViewDimension::e2D, level - 1, 1),
                makeView(texture, wgpu::TextureViewDimension::e2D, level, 1), format));
            runBlit(encoder, mipSteps.back());
        }
        textureStats_.bytes +=
            static_cast<VkDeviceSize>(extent.width) * extent.height * 4 * 4 / 3;
        return makeView(texture, wgpu::TextureViewDimension::e2D, 0, levels);
    };

    textures_.resize(textureIndex.size());
    textureViews_.resize(textureIndex.size());
    for (const auto& [key, index] : textureIndex) {
        const TextureImage& source = scene_.images[static_cast<size_t>(key.first)];
        textureViews_[index] = upload(source.pixels.data(), {source.width, source.height},
                                      key.second ? wgpu::TextureFormat::RGBA8UnormSrgb
                                                 : wgpu::TextureFormat::RGBA8Unorm,
                                      textures_[index]);
    }
    const std::array<uint8_t, 4> white{255, 255, 255, 255};
    const std::array<uint8_t, 4> flatNormal{128, 128, 255, 255};
    defaultWhite_  = upload(white.data(), {1, 1}, wgpu::TextureFormat::RGBA8Unorm,
                            defaultWhiteTexture_);
    defaultNormal_ = upload(flatNormal.data(), {1, 1}, wgpu::TextureFormat::RGBA8Unorm,
                            defaultNormalTexture_);

    const wgpu::CommandBuffer commands = encoder.Finish();
    queue.Submit(1, &commands);

    for (TextureImage& source : scene_.images) {
        source.pixels.clear();
        source.pixels.shrink_to_fit();
    }

    for (const TextureSamplerDesc& desc : scene_.samplers) {
        wgpu::SamplerDescriptor info{};
        info.label        = "material";
        info.addressModeU = toAddressMode(desc.wrapU);
        info.addressModeV = toAddressMode(desc.wrapV);
        info.addressModeW = wgpu::AddressMode::Repeat;
        info.magFilter    = desc.nearest ? wgpu::FilterMode::Nearest : wgpu::FilterMode::Linear;
        info.minFilter    = wgpu::FilterMode::Linear;
        info.mipmapFilter = wgpu::MipmapFilterMode::Linear;
        // WebGPU only allows anisotropy when every filter is linear.
        info.maxAnisotropy = desc.nearest ? 1 : 16;
        textureSamplers_.push_back(device.CreateSampler(&info));
    }

    textureStats_.images   = static_cast<uint32_t>(scene_.images.size());
    textureStats_.uploads  = static_cast<uint32_t>(textureIndex.size());
    textureStats_.sets     = static_cast<uint32_t>(scene_.textureSets.size());
    textureStats_.samplers = static_cast<uint32_t>(textureSamplers_.size());

    std::vector<uint8_t> blocks(kPushStride * scene_.textureSets.size(), 0);
    setViews_.resize(scene_.textureSets.size());
    for (size_t set = 0; set < scene_.textureSets.size(); ++set) {
        const MaterialTextures& textures = scene_.textureSets[set];
        MaterialUniforms uniforms{};
        for (uint32_t slot = 0; slot < MaterialTextures::SlotCount; ++slot) {
            const TextureSlot& source = textures.slots[slot];
            uniforms.uvTransform[slot] = {source.scale.x, source.scale.y, source.offset.x,
                                          source.offset.y};
            uniforms.uvControl[slot]   = {static_cast<float>(source.uvSet),
                                          source.present() ? 1.0f : 0.0f, 0.0f, 0.0f};
            setViews_[set][slot] =
                source.present()
                    ? textureViews_[textureIndex.at({source.image, isSrgbSlot(slot)})]
                    : (slot == MaterialTextures::Normal ? defaultNormal_ : defaultWhite_);
        }
        uniforms.emissive = glm::vec4(textures.emissive, 0.0f);
        uniforms.scales   = {textures.normalScale, textures.occlusionStrength, 0.0f, 0.0f};
        std::memcpy(blocks.data() + kPushStride * set, &uniforms, sizeof(uniforms));
    }
    materialUniformBuffer_ =
        makeBuffer(device, blocks.size(), wgpu::BufferUsage::Uniform, "material uniforms");
    queue.WriteBuffer(materialUniformBuffer_, 0, blocks.data(), blocks.size());

    // The samplers may be empty for a scene with no glTF textures at all.
    if (textureSamplers_.empty()) {
        wgpu::SamplerDescriptor info{};
        info.addressModeU = info.addressModeV = wgpu::AddressMode::Repeat;
        info.magFilter = info.minFilter = wgpu::FilterMode::Linear;
        info.mipmapFilter = wgpu::MipmapFilterMode::Linear;
        textureSamplers_.push_back(device.CreateSampler(&info));
    }
}

void Renderer::createPipelines() {
    const wgpu::TextureFormat canvas = swapchain_.viewFormat();

    // toTargetClip() puts every vertex at the framebuffer position Vulkan
    // gives it, so each front face is the one renderer.cpp names.
    PipelineDesc shadow;
    shadow.label    = "shadow";
    shadow.vertex   = "shadowVertexMain";
    shadow.fragment = "shadowFragmentMain";
    shadow.targets  = {{shadowColorFormat_, wgpu::ColorWriteMask::Red}};
    if (useScatter_) shadow.targets.push_back({shadowScatterFormat_, wgpu::ColorWriteMask::None});
    shadow.depth      = true;
    shadow.depthWrite = true;
    pipelines_[kShadow] = makePipeline(shadow);

    if (useTransmittance_) {
        PipelineDesc xmit;
        xmit.label    = "shadow transmittance";
        xmit.vertex   = useScatter_ ? "shadowXmitFrostVertexMain" : "shadowXmitVertexMain";
        xmit.fragment = useScatter_ ? "shadowXmitFrostFragmentMain" : "shadowXmitFragmentMain";
        ColorTarget tint{shadowColorFormat_,
                         wgpu::ColorWriteMask::Green | wgpu::ColorWriteMask::Blue |
                             wgpu::ColorWriteMask::Alpha,
                         true};
        tint.blendState.color = {wgpu::BlendOperation::Add, wgpu::BlendFactor::Zero,
                                 wgpu::BlendFactor::Src};
        tint.blendState.alpha = {wgpu::BlendOperation::Add, wgpu::BlendFactor::Zero,
                                 wgpu::BlendFactor::SrcAlpha};
        xmit.targets = {tint};
        if (useScatter_) {
            ColorTarget scatter{shadowScatterFormat_, wgpu::ColorWriteMask::Red, true};
            scatter.blendState.color = {wgpu::BlendOperation::Max, wgpu::BlendFactor::One,
                                        wgpu::BlendFactor::One};
            scatter.blendState.alpha = scatter.blendState.color;
            xmit.targets.push_back(scatter);
        }
        xmit.depth     = true;
        xmit.cull      = wgpu::CullMode::Back;
        xmit.frontFace = wgpu::FrontFace::CW;
        pipelines_[kShadowXmit] = makePipeline(xmit);
    }

    PipelineDesc scene;
    scene.label      = "scene";
    scene.vertex     = "sceneVertexMain";
    scene.fragment   = "sceneFragmentMain";
    scene.targets    = {{kHdrFormat}};
    scene.depth      = true;
    scene.depthWrite = true;
    scene.samples    = msaaSamples_;
    scene.cull       = wgpu::CullMode::Back;
    scene.frontFace  = wgpu::FrontFace::CCW;
    pipelines_[kScene] = makePipeline(scene);

    PipelineDesc transparent = scene;
    transparent.label        = "transparent";
    transparent.depthWrite   = false;
    transparent.depthCompare = wgpu::CompareFunction::LessEqual;
    transparent.targets[0].blend = true;
    transparent.targets[0].blendState.color = {wgpu::BlendOperation::Add,
                                               wgpu::BlendFactor::SrcAlpha,
                                               wgpu::BlendFactor::OneMinusSrcAlpha};
    transparent.targets[0].blendState.alpha = {wgpu::BlendOperation::Add,
                                               wgpu::BlendFactor::One,
                                               wgpu::BlendFactor::OneMinusSrcAlpha};
    pipelines_[kTransparent] = makePipeline(transparent);

    if (useRefraction_) {
        PipelineDesc refract = transparent;
        refract.label    = "refract";
        refract.vertex   = "sceneRefractVertexMain";
        refract.fragment = "sceneRefractFragmentMain";
        refract.targets[0].blendState.color.srcFactor = wgpu::BlendFactor::One;
        pipelines_[kRefract] = makePipeline(refract);
    }

    const auto fullscreen = [&](const char* label, const char* fragment,
                                std::vector<ColorTarget> targets) {
        PipelineDesc desc;
        desc.label    = label;
        desc.vertex   = "tonemapVertexMain";
        desc.fragment = fragment;
        desc.targets  = std::move(targets);
        return makePipeline(desc);
    };
    pipelines_[kTonemap] = fullscreen("tonemap", "tonemapFragmentMain", {{canvas}});
    if (dofAvailable_) {
        const bool ms = msaaSamples_ > 1;
        pipelines_[kTonemapDof] = fullscreen(
            "tonemap dof", ms ? "tonemapDofMsMain" : "tonemapDofSingleMain", {{canvas}});
        pipelines_[kDofPrefilter] = fullscreen(
            "dof prefilter", ms ? "dofPrefilterMsMain" : "dofPrefilterSingleMain",
            {{kHdrFormat}});
        pipelines_[kDofTileRows] = fullscreen("dof tile rows", "dofTileRowsMain",
                                              {{kDofTileFormat}});
        pipelines_[kDofTileMax] = fullscreen("dof tile max", "dofTileMaxMain",
                                             {{kDofTileFormat}});
        pipelines_[kDofGather] = fullscreen("dof gather", "dofGatherMain",
                                            {{kHdrFormat}, {kHdrFormat}});
        pipelines_[kDofFill] = fullscreen("dof fill", "dofFillMain",
                                          {{kHdrFormat}, {kHdrFormat}});
    }
}

void Renderer::createShadowBindGroups() {
    shadowGroups_.clear();
    xmitGroups_.clear();
    for (uint32_t view = 0; view < shadowViewCount_; ++view) {
        const ResourceLookup lookup = [&](const std::string& key) {
            Resource resource;
            if (key == "pc") {
                resource.buffer = pushBuffer_;
                resource.offset = kPushStride * view;
                resource.size   = sizeof(ShadowPushConstants) < 16 ? 16 : sizeof(ShadowPushConstants);
            } else if (key == "shadowUbo") {
                resource.buffer = shadowUniformBuffer_;
            }
            return resource;
        };
        shadowGroups_.push_back(makeBindGroup(pipelines_[kShadow], 0, lookup, "shadow"));
        if (pipelines_[kShadowXmit]) {
            xmitGroups_.push_back(
                makeBindGroup(pipelines_[kShadowXmit], 0, lookup, "shadow transmittance"));
        }
    }
}

Renderer::Resource Renderer::sceneResource(const std::string& key) const {
    Resource r;
    if (key == "ubo") r.buffer = uniformBuffer_;
    else if (key == "dofUbo") r.buffer = dofUniformBuffer_;
    else if (key == "shadowCube_texture") r.view = shadowCubeView_;
    else if (key == "shadowCube_sampler") r.sampler = shadowSampler_;
    else if (key == "shadowScatter_texture") r.view = scatterCubeView_;
    else if (key == "shadowScatter_sampler") r.sampler = shadowSampler_;
    else if (key == "backdrop_texture") r.view = backdropView_;
    else if (key == "backdrop_sampler") r.sampler = backdropSampler_;
    else if (key == "hdrScene_texture") r.view = hdrResolveView_;
    else if (key == "hdrScene_sampler") r.sampler = hdrSampler_;
    else if (key == "sceneDepthMs" || key == "sceneDepth") r.view = depthSampleView_;
    else if (key == "dofPrefilter") r.view = dofPrefilter_;
    else if (key == "dofTileRows") r.view = dofTileRows_;
    else if (key == "dofTileMax") r.view = dofTileMax_;
    else if (key == "dofNearGather") r.view = dofNearGather_;
    else if (key == "dofFarGather") r.view = dofFarGather_;
    else if (key == "dofNearLayer") r.view = dofNearLayer_;
    else if (key == "dofFarLayer") r.view = dofFarLayer_;
    else if (key == "dofLinear") r.sampler = backdropSampler_;
    return r;
}

const wgpu::BindGroup& Renderer::materialGroup(PipelineId pipeline, uint32_t textureSet) {
    const std::pair<uint32_t, uint32_t> key{pipeline, textureSet};
    if (auto found = materialGroups_.find(key); found != materialGroups_.end()) {
        return found->second;
    }
    static const std::array<std::string, MaterialTextures::SlotCount> slotNames{
        "baseColorMap", "metallicRoughnessMap", "normalMap", "occlusionMap", "emissiveMap"};
    const MaterialTextures& textures = scene_.textureSets[textureSet];
    const ResourceLookup lookup = [&](const std::string& name) {
        Resource resource;
        if (name == "material") {
            resource.buffer = materialUniformBuffer_;
            resource.offset = kPushStride * textureSet;
            resource.size   = sizeof(MaterialUniforms);
            return resource;
        }
        for (uint32_t slot = 0; slot < MaterialTextures::SlotCount; ++slot) {
            if (name == slotNames[slot] + "_texture") resource.view = setViews_[textureSet][slot];
            if (name == slotNames[slot] + "_sampler") {
                resource.sampler = textureSamplers_[std::min<size_t>(
                    textures.slots[slot].sampler, textureSamplers_.size() - 1)];
            }
        }
        return resource;
    };
    return materialGroups_
        .emplace(key, makeBindGroup(pipelines_[pipeline], 1, lookup, "material"))
        .first->second;
}

void Renderer::createSizeDependents() {
    const wgpu::Device& device = device_.handle();
    const VkExtent2D    extent = swapchain_.extent();
    const wgpu::TextureUsage attachSample =
        wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding;

    hdrResolve_     = makeTexture(device, extent, kHdrFormat, attachSample, "hdr resolve");
    hdrResolveView_ = makeView(hdrResolve_, wgpu::TextureViewDimension::e2D);
    if (msaaSamples_ > 1) {
        colorTarget_ = makeTexture(device, extent, kHdrFormat,
                                   wgpu::TextureUsage::RenderAttachment, "hdr msaa", 1, 1,
                                   msaaSamples_);
        colorTargetView_ = makeView(colorTarget_, wgpu::TextureViewDimension::e2D);
    } else {
        colorTarget_     = nullptr;
        colorTargetView_ = nullptr;
    }
    depthTarget_ = makeTexture(device, extent, kDepthFormat,
                               dofAvailable_ ? attachSample : wgpu::TextureUsage::RenderAttachment,
                               "scene depth", 1, 1, msaaSamples_);
    depthView_ = makeView(depthTarget_, wgpu::TextureViewDimension::e2D);
    depthSampleView_ = dofAvailable_ ? makeView(depthTarget_, wgpu::TextureViewDimension::e2D, 0,
                                                1, 0, 1, wgpu::TextureAspect::DepthOnly)
                                     : nullptr;

    backdropExtent_    = {std::max(1u, extent.width / kBackdropScale),
                          std::max(1u, extent.height / kBackdropScale)};
    backdropMipLevels_ = std::min(kMaxBackdropLod + 1,
                                  mipLevelsFor(backdropExtent_.width, backdropExtent_.height));
    backdrop_     = makeTexture(device, backdropExtent_, kHdrFormat, attachSample, "backdrop", 1,
                                backdropMipLevels_);
    backdropView_ = makeView(backdrop_, wgpu::TextureViewDimension::e2D, 0, backdropMipLevels_);
    backdropSteps_.clear();
    if (useRefraction_) {
        backdropSteps_.push_back(makeBlitStep(
            hdrResolveView_, makeView(backdrop_, wgpu::TextureViewDimension::e2D, 0, 1),
            kHdrFormat));
        for (uint32_t level = 1; level < backdropMipLevels_; ++level) {
            backdropSteps_.push_back(makeBlitStep(
                makeView(backdrop_, wgpu::TextureViewDimension::e2D, level - 1, 1),
                makeView(backdrop_, wgpu::TextureViewDimension::e2D, level, 1), kHdrFormat));
        }
    }

    if (dofAvailable_) {
        dofHalf_  = {(extent.width + 1) / 2, (extent.height + 1) / 2};
        dofTiles_ = {(dofHalf_.width + kDofTileSize - 1) / kDofTileSize,
                     (dofHalf_.height + kDofTileSize - 1) / kDofTileSize};
        const auto make = [&](VkExtent2D size, wgpu::TextureFormat format, const char* label) {
            return makeView(makeTexture(device, size, format, attachSample, label),
                            wgpu::TextureViewDimension::e2D);
        };
        dofPrefilter_  = make(dofHalf_, kHdrFormat, "dof prefilter");
        dofTileRows_   = make({dofTiles_.width, dofHalf_.height}, kDofTileFormat, "dof rows");
        dofTileMax_    = make(dofTiles_, kDofTileFormat, "dof tiles");
        dofNearGather_ = make(dofHalf_, kHdrFormat, "dof near gather");
        dofFarGather_  = make(dofHalf_, kHdrFormat, "dof far gather");
        dofNearLayer_  = make(dofHalf_, kHdrFormat, "dof near");
        dofFarLayer_   = make(dofHalf_, kHdrFormat, "dof far");
    }

    const ResourceLookup lookup = [this](const std::string& key) { return sceneResource(key); };
    for (uint32_t id = kScene; id < kPipelineCount; ++id) {
        sceneGroups_[id] = pipelines_[id] ? makeBindGroup(pipelines_[id], 0, lookup, "scene")
                                          : nullptr;
    }
}

void Renderer::recreateSwapchain() {
    swapchain_.recreate(extentProvider_());
    createSizeDependents();
}

void Renderer::initUiBackend() {
    if (!config_.ui) return;
    ImGui_ImplWGPU_InitInfo info{};
    info.Device             = device_.handle().Get();
    info.NumFramesInFlight  = 3;
    info.RenderTargetFormat = static_cast<WGPUTextureFormat>(swapchain_.viewFormat());
    uiBackendReady_ = ImGui_ImplWGPU_Init(&info);
    if (!uiBackendReady_) {
        std::cerr << "note: Dear ImGui's WebGPU backend failed to start, "
                     "continuing without the panel\n";
    }
}

// ------------------------------------------------------------------- queries

std::vector<std::string> Renderer::shaderTechniques() const {
    std::vector<std::string> names;
    for (const auto& [entry, module] : modules_) names.push_back(entry);
    return names;
}

uint32_t Renderer::triangleCount() const {
    uint32_t total = 0;
    for (const DrawBatch& batch : scene_.opaqueBatches) {
        total += scene_.triangleCountFor(batch.mesh) * batch.instanceCount;
    }
    for (const TransparentInstance& instance : scene_.transparentInstances) {
        total += scene_.triangleCountFor(instance.mesh);
    }
    return total + scene_.triangleCountFor(meshIdFor(Primitive::Box));
}

void Renderer::editMaterial(uint32_t materialIndex, const Material& value) {
    if (materialIndex >= scene_.materials.size()) return;
    SceneMaterial& entry = scene_.materials[materialIndex];
    Material updated     = value;
    updated.transparency = entry.material.transparency;
    entry.material       = updated;
    for (const uint32_t index : entry.opaqueIndices) {
        applyMaterialToInstance(entry.material, scene_.opaqueInstances[index]);
    }
    for (const uint32_t index : entry.transparentIndices) {
        applyMaterialToInstance(entry.material, scene_.transparentInstances[index].data);
    }
    for (const uint32_t index : entry.transparentShadowIndices) {
        applyMaterialToInstance(entry.material, scene_.transparentShadowInstances[index]);
    }
    markInstancesDirty();
}

void Renderer::selectVariant(uint32_t variantSet, uint32_t variant) {
    if (!applySceneVariant(scene_, variantSet, variant)) return;
    markInstancesDirty();
}

// ----------------------------------------------------------------- per frame

void Renderer::updateUniforms(const FrameContext& frameContext) {
    const wgpu::Queue& queue = device_.queue();

    SceneUniforms uniforms{};
    uniforms.view      = frameContext.view;
    uniforms.proj      = frameContext.proj;
    uniforms.cameraPos = glm::vec4(frameContext.cameraPos, 1.0f);
    for (uint32_t light = 0; light < config_.lightCount; ++light) {
        const LightState& state = frameContext.lights[light];
        uniforms.lightPos[light]   = glm::vec4(state.position, config_.shadowFar);
        uniforms.lightColor[light] = glm::vec4(state.color, state.intensity);
    }
    uniforms.lights  = glm::vec4(static_cast<float>(config_.lightCount),
                                 static_cast<float>(config_.shadowLightCount), 0.0f, 0.0f);
    uniforms.ambient = glm::vec4(frameContext.ambientColor, frameContext.ambientIntensity);
    uniforms.fog     = glm::vec4(kSkyColor, kFogDensity);
    uniforms.params  = glm::vec4(config_.constBias, config_.normalBias,
                                 config_.pcfTexelRadius * 2.0f /
                                     static_cast<float>(config_.shadowSize),
                                 useTransmittance_ ? 1.0f : 0.0f);
    uniforms.frost   = glm::vec4(useScatter_ ? config_.frostTexelRadius : 0.0f, kFrostRampGain,
                                 0.0f, 0.0f);
    const VkExtent2D extent = swapchain_.extent();
    uniforms.screen  = glm::vec4(1.0f / static_cast<float>(extent.width),
                                 1.0f / static_cast<float>(extent.height),
                                 static_cast<float>(backdropMipLevels_ - 1),
                                 useRefraction_ ? 1.0f : 0.0f);
    // Colour mode 0: the canvas is an sRGB view, like an Srgb swapchain.
    uniforms.tonemap = glm::vec4(frameContext.exposure, 0.0f, 0.0f, 0.0f);
    queue.WriteBuffer(uniformBuffer_, 0, &uniforms, sizeof(uniforms));

    const glm::mat4 faceProjection =
        glm::perspective(glm::radians(90.0f), 1.0f, config_.shadowNear, config_.shadowFar);
    ShadowUniforms shadowUniforms{};
    for (uint32_t light = 0; light < config_.shadowLightCount; ++light) {
        const glm::vec3 position = frameContext.lights[light].position;
        shadowUniforms.lightPos[light] = glm::vec4(position, config_.shadowFar);
        for (uint32_t face = 0; face < kCubeFaceCount; ++face) {
            shadowUniforms.faceViewProj[light * kCubeFaceCount + face] =
                faceProjection * glm::lookAt(position, position + kCubeFaces[face].direction,
                                             kCubeFaces[face].up);
        }
    }
    queue.WriteBuffer(shadowUniformBuffer_, 0, &shadowUniforms, sizeof(shadowUniforms));

    // One frame's worth of everything: animate, sort, and upload what moved.
    FrameInstanceTargets targets;
    targets.transparent = transparentScratch_.empty() ? nullptr : transparentScratch_.data();
    const bool moved = publishFrameInstances(scene_, frameContext.animationTime,
                                             frameContext.cameraPos, transparentOrder_, targets,
                                             instancesDirty_);
    if (!transparentScratch_.empty()) {
        queue.WriteBuffer(transparentInstanceBuffer_, 0, transparentScratch_.data(),
                          sizeof(InstanceData) * transparentScratch_.size());
    }
    if (moved || instancesDirty_) {
        if (!scene_.opaqueInstances.empty()) {
            queue.WriteBuffer(opaqueInstanceBuffer_, 0, scene_.opaqueInstances.data(),
                              sizeof(InstanceData) * scene_.opaqueInstances.size());
        }
        if (!scene_.transparentShadowInstances.empty()) {
            queue.WriteBuffer(transparentShadowInstanceBuffer_, 0,
                              scene_.transparentShadowInstances.data(),
                              sizeof(InstanceData) * scene_.transparentShadowInstances.size());
        }
    }
    instancesDirty_ = false;

    std::array<InstanceData, kMaxLights> markers{};
    for (uint32_t light = 0; light < config_.lightCount; ++light) {
        const LightState& state = frameContext.lights[light];
        markers[light].model   = glm::scale(glm::translate(glm::mat4(1.0f), state.position),
                                            glm::vec3(kLightMarkerSize));
        markers[light].color   = glm::vec4(state.color, 1.0f);
        markers[light].surface = glm::vec4(0.0f, 1.0f, 1.0f, 0.0f);
    }
    queue.WriteBuffer(lightMarkerBuffer_, 0, markers.data(), sizeof(markers));

    updateDofUniforms(frameContext);
}

void Renderer::updateDofUniforms(const FrameContext& frameContext) {
    frameDofActive_ = false;
    if (!dofAvailable_ || !frameContext.dof.enabled) return;

    const DofSettings& settings = frameContext.dof;
    const VkExtent2D   extent   = swapchain_.extent();
    const LensModel    lens = evaluateLens(settings, frameContext.proj,
                                           static_cast<float>(extent.height),
                                           swapchain_.aspectRatio());
    frameDofActive_ = config_.dofForcePasses || maxPossibleCocPx(lens) >= 0.5f;
    if (!frameDofActive_) return;

    DofUniforms& block = dofUniforms_;
    if (tapBlades_ != settings.blades || tapRotation_ != settings.bladeRotationDeg ||
        tapRoundness_ != settings.roundness) {
        tapBlades_    = settings.blades;
        tapRotation_  = settings.bladeRotationDeg;
        tapRoundness_ = settings.roundness;
        const std::array<glm::vec4, kDofTapCount> taps = buildBokehTaps(
            settings.blades, glm::radians(settings.bladeRotationDeg), settings.roundness);
        std::copy(taps.begin(), taps.end(), block.taps);
    }
    block.lens    = {lens.cocScalePx, lens.focusM, lens.maxRadiusPx,
                     static_cast<float>(settings.debugView)};
    block.depth   = {frameContext.proj[3][2], frameContext.proj[2][2],
                     static_cast<float>(msaaSamples_), static_cast<float>(kDofTileSize)};
    block.halfRes = {static_cast<float>(dofHalf_.width), static_cast<float>(dofHalf_.height),
                     1.0f / static_cast<float>(dofHalf_.width),
                     1.0f / static_cast<float>(dofHalf_.height)};
    block.fullRes = {static_cast<float>(extent.width), static_cast<float>(extent.height),
                     1.0f / static_cast<float>(extent.width),
                     1.0f / static_cast<float>(extent.height)};
    block.tiles   = {static_cast<float>(dofTiles_.width), static_cast<float>(dofTiles_.height),
                     0.0f, 0.0f};
    device_.queue().WriteBuffer(dofUniformBuffer_, 0, &block, sizeof(block));
}

void Renderer::recordOpaque(const wgpu::RenderPassEncoder& pass, PipelineId materials) {
    if (scene_.opaqueBatches.empty()) return;
    pass.SetVertexBuffer(0, vertexBuffer_);
    pass.SetVertexBuffer(1, opaqueInstanceBuffer_);
    uint32_t bound = UINT32_MAX;
    for (const DrawBatch& batch : scene_.opaqueBatches) {
        if (materials != kPipelineCount && batch.textureSet != bound) {
            pass.SetBindGroup(1, materialGroup(materials, batch.textureSet));
            bound = batch.textureSet;
        }
        const PrimitiveRange& range = scene_.meshes[batch.mesh];
        pass.DrawIndexed(range.indexCount, batch.instanceCount, range.firstIndex,
                         range.vertexOffset, batch.firstInstance);
    }
}

void Renderer::recordLightMarker(const wgpu::RenderPassEncoder& pass) {
    pass.SetVertexBuffer(0, vertexBuffer_);
    pass.SetVertexBuffer(1, lightMarkerBuffer_);
    pass.SetBindGroup(1, materialGroup(kScene, 0));
    const PrimitiveRange& range = scene_.meshes[meshIdFor(Primitive::Box)];
    pass.DrawIndexed(range.indexCount, config_.lightCount, range.firstIndex, range.vertexOffset,
                     0);
}

void Renderer::recordTransparent(const wgpu::RenderPassEncoder& pass) {
    if (transparentOrder_.empty()) return;
    pass.SetVertexBuffer(0, vertexBuffer_);
    pass.SetVertexBuffer(1, transparentInstanceBuffer_);

    PipelineId bound = kPipelineCount;
    uint32_t   boundSet = UINT32_MAX;
    for (uint32_t slot = 0; slot < transparentOrder_.size(); ++slot) {
        const TransparentInstance& instance =
            scene_.transparentInstances[transparentOrder_[slot]];
        const PipelineId wanted =
            (useRefraction_ && instance.data.blur > 0.0f) ? kRefract : kTransparent;
        if (wanted != bound) {
            pass.SetPipeline(pipelines_[wanted].handle);
            if (sceneGroups_[wanted]) pass.SetBindGroup(0, sceneGroups_[wanted]);
            bound    = wanted;
            boundSet = UINT32_MAX;  // the other pipeline's set 1 is not this one's
        }
        if (instance.textureSet != boundSet) {
            pass.SetBindGroup(1, materialGroup(wanted, instance.textureSet));
            boundSet = instance.textureSet;
        }
        const PrimitiveRange& range = scene_.meshes[instance.mesh];
        pass.DrawIndexed(range.indexCount, 1, range.firstIndex, range.vertexOffset, slot);
    }
}

void Renderer::recordShadowPass(const wgpu::CommandEncoder& encoder) {
    for (uint32_t view = 0; view < shadowViewCount_; ++view) {
        std::array<wgpu::RenderPassColorAttachment, 2> colors{
            colorAttachment(shadowFaceViews_[view], wgpu::LoadOp::Clear, {1.0, 1.0, 1.0, 1.0}),
            useScatter_ ? colorAttachment(scatterFaceViews_[view])
                        : wgpu::RenderPassColorAttachment{}};
        wgpu::RenderPassDepthStencilAttachment depth{};
        depth.view            = shadowDepthView_;
        depth.depthLoadOp     = wgpu::LoadOp::Clear;
        depth.depthStoreOp    = wgpu::StoreOp::Discard;
        depth.depthClearValue = 1.0f;

        wgpu::RenderPassDescriptor desc{};
        desc.label                  = "shadow face";
        desc.colorAttachmentCount   = useScatter_ ? 2 : 1;
        desc.colorAttachments       = colors.data();
        desc.depthStencilAttachment = &depth;
        const wgpu::RenderPassEncoder pass = encoder.BeginRenderPass(&desc);

        if (config_.shadowLightCount > 0) {
            pass.SetIndexBuffer(indexBuffer_, wgpu::IndexFormat::Uint32);
            pass.SetPipeline(pipelines_[kShadow].handle);
            pass.SetBindGroup(0, shadowGroups_[view]);
            recordOpaque(pass, kPipelineCount);

            if (pipelines_[kShadowXmit] && !scene_.transparentShadowBatches.empty()) {
                pass.SetPipeline(pipelines_[kShadowXmit].handle);
                pass.SetBindGroup(0, xmitGroups_[view]);
                pass.SetVertexBuffer(0, vertexBuffer_);
                pass.SetVertexBuffer(1, transparentShadowInstanceBuffer_);
                for (const DrawBatch& batch : scene_.transparentShadowBatches) {
                    const PrimitiveRange& range = scene_.meshes[batch.mesh];
                    pass.DrawIndexed(range.indexCount, batch.instanceCount, range.firstIndex,
                                     range.vertexOffset, batch.firstInstance);
                }
            }
        }
        pass.End();
    }
    for (const BlitStep& step : shadowMipSteps_) runBlit(encoder, step);
}

void Renderer::recordScenePass(const wgpu::CommandEncoder& encoder) {
    const bool msaa = msaaSamples_ > 1;
    const wgpu::Color sky{kSkyColor.r, kSkyColor.g, kSkyColor.b, 1.0};

    wgpu::RenderPassColorAttachment color =
        colorAttachment(msaa ? colorTargetView_ : hdrResolveView_, wgpu::LoadOp::Clear, sky);
    color.resolveTarget = msaa ? hdrResolveView_ : nullptr;
    // The multisampled colour only has to outlive the pass when the refract
    // half loads it again.
    color.storeOp = (!msaa || useRefraction_) ? wgpu::StoreOp::Store : wgpu::StoreOp::Discard;

    wgpu::RenderPassDepthStencilAttachment depth{};
    depth.view            = depthView_;
    depth.depthLoadOp     = wgpu::LoadOp::Clear;
    depth.depthClearValue = 1.0f;
    depth.depthStoreOp    = (useRefraction_ || frameDofActive_) ? wgpu::StoreOp::Store
                                                                : wgpu::StoreOp::Discard;

    wgpu::RenderPassDescriptor desc{};
    desc.label                  = "scene";
    desc.colorAttachmentCount   = 1;
    desc.colorAttachments       = &color;
    desc.depthStencilAttachment = &depth;
    wgpu::RenderPassEncoder pass = encoder.BeginRenderPass(&desc);
    pass.SetIndexBuffer(indexBuffer_, wgpu::IndexFormat::Uint32);
    pass.SetPipeline(pipelines_[kScene].handle);
    pass.SetBindGroup(0, sceneGroups_[kScene]);
    recordOpaque(pass, kScene);
    recordLightMarker(pass);
    if (!useRefraction_) {
        recordTransparent(pass);
        pass.End();
        return;
    }
    pass.End();

    for (const BlitStep& step : backdropSteps_) runBlit(encoder, step);

    color.loadOp        = wgpu::LoadOp::Load;
    color.storeOp       = msaa ? wgpu::StoreOp::Discard : wgpu::StoreOp::Store;
    depth.depthLoadOp   = wgpu::LoadOp::Load;
    depth.depthStoreOp  = frameDofActive_ ? wgpu::StoreOp::Store : wgpu::StoreOp::Discard;
    desc.label          = "refract";
    pass = encoder.BeginRenderPass(&desc);
    pass.SetIndexBuffer(indexBuffer_, wgpu::IndexFormat::Uint32);
    recordTransparent(pass);
    pass.End();
}

void Renderer::recordFullscreen(const wgpu::CommandEncoder& encoder, PipelineId pipeline,
                                std::initializer_list<wgpu::TextureView> targets,
                                const char* label) {
    std::vector<wgpu::RenderPassColorAttachment> colors;
    for (const wgpu::TextureView& target : targets) colors.push_back(colorAttachment(target));
    wgpu::RenderPassDescriptor desc{};
    desc.label                = label;
    desc.colorAttachmentCount = colors.size();
    desc.colorAttachments     = colors.data();
    const wgpu::RenderPassEncoder pass = encoder.BeginRenderPass(&desc);
    pass.SetPipeline(pipelines_[pipeline].handle);
    if (sceneGroups_[pipeline]) pass.SetBindGroup(0, sceneGroups_[pipeline]);
    pass.SetVertexBuffer(0, vertexBuffer_);
    pass.Draw(3, 1, scene_.fullscreenFirstVertex, 0);
    pass.End();
}

void Renderer::recordTonemap(const wgpu::CommandEncoder& encoder,
                             const wgpu::TextureView& canvas) {
    const PipelineId pipeline = frameDofActive_ ? kTonemapDof : kTonemap;
    const wgpu::RenderPassColorAttachment color =
        colorAttachment(canvas, wgpu::LoadOp::Clear, {0.0, 0.0, 0.0, 1.0});
    wgpu::RenderPassDescriptor desc{};
    desc.label                = "tonemap";
    desc.colorAttachmentCount = 1;
    desc.colorAttachments     = &color;
    const wgpu::RenderPassEncoder pass = encoder.BeginRenderPass(&desc);
    pass.SetPipeline(pipelines_[pipeline].handle);
    if (sceneGroups_[pipeline]) pass.SetBindGroup(0, sceneGroups_[pipeline]);
    pass.SetVertexBuffer(0, vertexBuffer_);
    pass.Draw(3, 1, scene_.fullscreenFirstVertex, 0);
    if (uiBackendReady_) {
        if (ImDrawData* drawData = ImGui::GetDrawData()) {
            ImGui_ImplWGPU_RenderDrawData(drawData, pass.Get());
        }
    }
    pass.End();
}

void Renderer::saveScreenshot() {
    // The canvas still holds this frame until the task returns to the
    // browser, so it can be read back here - as a download, there being no
    // file system to write a BMP into.
    std::string name = screenshotPath_;
    if (const size_t dot = name.find_last_of('.'); dot != std::string::npos) name.resize(dot);
    name = name.substr(name.find_last_of('/') + 1) + ".png";
    EM_ASM(
        {
            const name   = UTF8ToString($0);
            const canvas = document.getElementById('canvas');
            canvas.toBlob(function(blob) {
                const link    = document.createElement('a');
                link.href     = URL.createObjectURL(blob);
                link.download = name;
                link.click();
                setTimeout(function() { URL.revokeObjectURL(link.href); }, 1000);
            }, 'image/png');
        },
        name.c_str());
    std::cout << "screenshot: " << name << "\n";
    screenshotPath_.clear();
}

void Renderer::drawFrame(const FrameContext& frameContext) {
    if (framebufferResized_) {
        framebufferResized_ = false;
        recreateSwapchain();
    }
    const wgpu::TextureView canvas = swapchain_.acquire();
    if (!canvas) return;

    updateUniforms(frameContext);

    const wgpu::CommandEncoder encoder = device_.handle().CreateCommandEncoder();
    recordShadowPass(encoder);
    recordScenePass(encoder);
    if (frameDofActive_) {
        recordFullscreen(encoder, kDofPrefilter, {dofPrefilter_}, "dof prefilter");
        recordFullscreen(encoder, kDofTileRows, {dofTileRows_}, "dof tile rows");
        recordFullscreen(encoder, kDofTileMax, {dofTileMax_}, "dof tile max");
        recordFullscreen(encoder, kDofGather, {dofNearGather_, dofFarGather_}, "dof gather");
        recordFullscreen(encoder, kDofFill, {dofNearLayer_, dofFarLayer_}, "dof fill");
    }
    recordTonemap(encoder, canvas);
    const wgpu::CommandBuffer commands = encoder.Finish();
    device_.queue().Submit(1, &commands);

    if (!screenshotPath_.empty()) saveScreenshot();
}

}  // namespace vsd
