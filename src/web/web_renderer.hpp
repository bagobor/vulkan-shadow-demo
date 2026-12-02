#pragma once

// The browser build's Renderer: the same class name and public interface as
// src/renderer.hpp, drawing the same frame through WebGPU. App compiles
// against either one unchanged. Only compiled by web/CMakeLists.txt.
//
// What carries over unchanged: the shaders (demo.slang, compiled to WGSL per
// entry point), the uniform blocks in frame_types.hpp, the scene and its
// instance arrays, and the pass order - shadow cube, scene, refraction, depth
// of field, tonemap. What does not exist here: multiview (one pass per cube
// face instead), the depth prepass, GPU timestamps, HDR output and frames in
// flight (the browser paces the queue).
//
// The WGSL comes out of slangc with Vulkan-style binding numbers, where a
// texture and its sampler may share a number; WebGPU needs every binding in a
// group to be distinct, and has no push constants. loadModule() renumbers on
// load (see web_renderer.cpp), and the bind groups are then built by resource
// name from what each pipeline's shaders actually declare.

#include "vsd/camera.hpp"
#include "vsd/config.hpp"
#include "vsd/frame_types.hpp"
#include "vsd/scene.hpp"
#include "web/web_gpu.hpp"

#include <array>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace vsd {

class Renderer {
public:
    using ExtentProvider = std::function<VkExtent2D()>;

    Renderer(const Device& device, Swapchain& swapchain, const Config& config, SceneData scene,
             ExtentProvider extentProvider);
    ~Renderer();

    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    void drawFrame(const FrameContext& frameContext);
    void notifyResize() { framebufferResized_ = true; }

    // Downloads the next rendered frame as a PNG named after `path`.
    void requestScreenshot(std::string path) { screenshotPath_ = std::move(path); }

    bool usesMultiview() const { return false; }
    bool usesDepthPrepass() const { return false; }
    bool usesTransmittance() const { return useTransmittance_; }
    bool usesShadowSoftening() const { return useScatter_; }
    bool usesRefraction() const { return useRefraction_; }
    bool usesUi() const { return uiBackendReady_; }
    bool usesDof() const { return dofAvailable_; }
    const std::string& dofUnavailableReason() const { return dofUnavailableReason_; }
    VkExtent2D backdropExtent() const { return backdropExtent_; }

    struct GpuTimings {
        double   shadowMs   = 0.0;
        double   sceneMs    = 0.0;
        double   dofMs      = 0.0;
        uint64_t samples    = 0;
        uint64_t dofSamples = 0;
        bool available() const { return samples > 0; }
    };
    // Browsers only expose timestamp queries behind a flag; always empty.
    GpuTimings gpuTimings() const { return {}; }

    std::vector<std::string> shaderTechniques() const;

    const SceneData& scene() const { return scene_; }
    void editMaterial(uint32_t materialIndex, const Material& value);
    void selectVariant(uint32_t variantSet, uint32_t variant);
    void markInstancesDirty() { instancesDirty_ = true; }
    float animationDuration() const { return scene_.animationDuration; }
    uint32_t drawnInstanceCount() const { return scene_.instanceCount() + 1; }
    uint32_t triangleCount() const;
    VkSampleCountFlagBits sampleCount() const {
        return static_cast<VkSampleCountFlagBits>(msaaSamples_);
    }

    struct TextureStats {
        uint32_t     images   = 0;
        uint32_t     uploads  = 0;
        uint32_t     sets     = 0;
        uint32_t     samplers = 0;
        VkDeviceSize bytes    = 0;
    };
    const TextureStats& textureStats() const { return textureStats_; }

    // One resource a shader declares, after renumbering. `key` is the WGSL
    // name without Slang's numeric suffix: "ubo", "shadowCube_texture", ...
    struct ShaderBinding {
        std::string key;
        uint32_t    group   = 0;
        uint32_t    binding = 0;
        bool        used    = false;
    };

private:
    enum PipelineId : uint32_t {
        kShadow,
        kShadowXmit,
        kScene,
        kTransparent,
        kRefract,
        kTonemap,
        kTonemapDof,
        kDofPrefilter,
        kDofTileRows,
        kDofTileMax,
        kDofGather,
        kDofFill,
        kPipelineCount
    };

    struct Pipeline {
        wgpu::RenderPipeline       handle;
        std::vector<ShaderBinding> bindings;
        explicit operator bool() const { return static_cast<bool>(handle); }
    };

    // What a bind group entry points at; exactly one member is set.
    struct Resource {
        wgpu::Buffer      buffer;
        uint64_t          offset = 0;
        uint64_t          size   = WGPU_WHOLE_SIZE;
        wgpu::TextureView view;
        wgpu::Sampler     sampler;
    };
    using ResourceLookup = std::function<Resource(const std::string& key)>;

    // A fullscreen copy of one texture view into another, at the target's
    // size: mip chains and the backdrop downscale.
    struct BlitStep {
        wgpu::TextureView    target;
        wgpu::BindGroup      source;
        wgpu::RenderPipeline pipeline;
    };

    struct ShaderModule {
        wgpu::ShaderModule         module;
        std::vector<ShaderBinding> bindings;
        std::vector<uint32_t>      inputLocations;  // vertex stage only
    };

    struct ColorTarget {
        wgpu::TextureFormat format    = wgpu::TextureFormat::Undefined;
        wgpu::ColorWriteMask writeMask = wgpu::ColorWriteMask::All;
        bool                 blend     = false;
        wgpu::BlendState     blendState{};
    };

    struct PipelineDesc {
        const char*              label = "";
        std::string              vertex;
        std::string              fragment;
        std::vector<ColorTarget> targets;
        bool                     depth        = false;
        bool                     depthWrite   = false;
        wgpu::CompareFunction    depthCompare = wgpu::CompareFunction::Less;
        uint32_t                 samples      = 1;
        wgpu::CullMode           cull         = wgpu::CullMode::None;
        wgpu::FrontFace          frontFace    = wgpu::FrontFace::CCW;
    };

    const ShaderModule& loadModule(const std::string& entry);
    Pipeline makePipeline(const PipelineDesc& desc);
    wgpu::BindGroup makeBindGroup(const Pipeline& pipeline, uint32_t group,
                                  const ResourceLookup& lookup, const char* label);
    wgpu::RenderPipeline blitPipeline(wgpu::TextureFormat format);
    BlitStep makeBlitStep(const wgpu::TextureView& source, const wgpu::TextureView& target,
                          wgpu::TextureFormat format);
    void runBlit(const wgpu::CommandEncoder& encoder, const BlitStep& step);

    void pickFormats();
    void createShadowResources();
    void createMaterialResources();
    void createSceneBuffers();
    void createPipelines();
    void createShadowBindGroups();
    void createSizeDependents();
    void recreateSwapchain();
    void initUiBackend();

    Resource sceneResource(const std::string& key) const;
    const wgpu::BindGroup& materialGroup(PipelineId pipeline, uint32_t textureSet);

    void updateUniforms(const FrameContext& frameContext);
    void updateDofUniforms(const FrameContext& frameContext);
    void recordShadowPass(const wgpu::CommandEncoder& encoder);
    void recordScenePass(const wgpu::CommandEncoder& encoder);
    void recordOpaque(const wgpu::RenderPassEncoder& pass, PipelineId materials);
    void recordLightMarker(const wgpu::RenderPassEncoder& pass);
    void recordTransparent(const wgpu::RenderPassEncoder& pass);
    void recordFullscreen(const wgpu::CommandEncoder& encoder, PipelineId pipeline,
                          std::initializer_list<wgpu::TextureView> targets,
                          const char* label);
    void recordTonemap(const wgpu::CommandEncoder& encoder, const wgpu::TextureView& canvas);
    void saveScreenshot();

    static constexpr uint32_t kCubeFaceCount      = 6;
    static constexpr uint32_t kMaxShadowViews     = kMaxLights * kCubeFaceCount;
    static constexpr uint32_t kMaxShadowMipLevels = 8;
    static constexpr uint32_t kMaxBackdropLod     = 4;
    static constexpr uint32_t kBackdropScale      = 2;
    // Stand-in for the push constant: one 16-byte block per shadow view, at
    // the uniform offset alignment WebGPU guarantees.
    static constexpr uint64_t kPushStride         = 256;

    const Device&  device_;
    Swapchain&     swapchain_;
    Config         config_;
    ExtentProvider extentProvider_;
    SceneData      scene_;

    std::map<std::string, ShaderModule> modules_;
    std::array<Pipeline, kPipelineCount> pipelines_{};
    std::map<wgpu::TextureFormat, wgpu::RenderPipeline> blitPipelines_;
    wgpu::BindGroupLayout blitLayout_;

    bool useTransmittance_ = false;
    bool useScatter_       = false;
    bool useRefraction_    = false;
    bool uiBackendReady_   = false;
    uint32_t msaaSamples_  = 4;

    static constexpr wgpu::TextureFormat kHdrFormat   = wgpu::TextureFormat::RGBA16Float;
    static constexpr wgpu::TextureFormat kDepthFormat = wgpu::TextureFormat::Depth32Float;
    static constexpr wgpu::TextureFormat kDofTileFormat = wgpu::TextureFormat::R16Float;
    wgpu::TextureFormat shadowColorFormat_   = wgpu::TextureFormat::R32Float;
    wgpu::TextureFormat shadowScatterFormat_ = wgpu::TextureFormat::R8Unorm;
    uint32_t shadowMipLevels_ = 1;
    uint32_t shadowViewCount_ = kCubeFaceCount;

    // ------------------------------------------------------------ shadow cube
    wgpu::Texture                  shadowColor_, shadowScatter_, shadowDepth_;
    wgpu::TextureView              shadowCubeView_, scatterCubeView_, shadowDepthView_;
    std::vector<wgpu::TextureView> shadowFaceViews_, scatterFaceViews_;
    std::vector<BlitStep>          shadowMipSteps_;
    std::vector<wgpu::BindGroup>   shadowGroups_, xmitGroups_;  // one per view
    wgpu::Sampler                  shadowSampler_, backdropSampler_, hdrSampler_;

    // ----------------------------------------------------- size-dependent ones
    wgpu::Texture     colorTarget_, hdrResolve_, depthTarget_, backdrop_;
    wgpu::TextureView colorTargetView_, hdrResolveView_, depthView_, depthSampleView_;
    wgpu::TextureView backdropView_;
    VkExtent2D        backdropExtent_{0, 0};
    uint32_t          backdropMipLevels_ = 1;
    std::vector<BlitStep> backdropSteps_;
    std::array<wgpu::BindGroup, kPipelineCount> sceneGroups_{};

    // ---------------------------------------------------------- depth of field
    bool        dofAvailable_   = false;
    bool        frameDofActive_ = false;
    std::string dofUnavailableReason_;
    VkExtent2D  dofHalf_{}, dofTiles_{};
    wgpu::TextureView dofPrefilter_, dofTileRows_, dofTileMax_, dofNearGather_,
        dofFarGather_, dofNearLayer_, dofFarLayer_;
    DofUniforms dofUniforms_{};
    int         tapBlades_ = -1;
    float       tapRotation_ = 0.0f, tapRoundness_ = 0.0f;

    // ---------------------------------------------------------------- buffers
    wgpu::Buffer uniformBuffer_, shadowUniformBuffer_, pushBuffer_, dofUniformBuffer_;
    wgpu::Buffer vertexBuffer_, indexBuffer_;
    wgpu::Buffer opaqueInstanceBuffer_, transparentShadowInstanceBuffer_;
    wgpu::Buffer transparentInstanceBuffer_, lightMarkerBuffer_;
    std::vector<InstanceData> transparentScratch_;
    std::vector<uint32_t>     transparentOrder_;
    bool instancesDirty_ = true;

    // --------------------------------------------------------------- textures
    std::vector<wgpu::Texture>     textures_;
    std::vector<wgpu::TextureView> textureViews_;
    std::vector<wgpu::Sampler>     textureSamplers_;
    wgpu::TextureView              defaultWhite_, defaultNormal_;
    wgpu::Texture                  defaultWhiteTexture_, defaultNormalTexture_;
    // Indexed [texture set][slot]: the view each slot samples.
    std::vector<std::array<wgpu::TextureView, MaterialTextures::SlotCount>> setViews_;
    wgpu::Buffer                   materialUniformBuffer_;
    std::map<std::pair<uint32_t, uint32_t>, wgpu::BindGroup> materialGroups_;
    TextureStats                   textureStats_;

    bool        framebufferResized_ = false;
    std::string screenshotPath_;
};

}  // namespace vsd
