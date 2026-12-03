#pragma once

// The browser build's Renderer: the same class name and public interface as
// src/renderer.hpp, drawing the same frame through WebGPU. App compiles
// against either one unchanged. Only compiled by web/CMakeLists.txt.
//
// What carries over unchanged: the shaders (vsd.slang, cooked by sfxc into a
// WGSL package), the uniform blocks in frame_types.hpp, the scene and its
// instance arrays, and the pass order - shadow cube, scene, refraction, depth
// of field, tonemap. What does not exist here: multiview (one pass per cube
// face instead), the depth prepass, GPU timestamps, HDR output and frames in
// flight (the browser paces the queue).
//
// Pipelines and bind groups come from that package through sfx::wgpu, as the
// Vulkan renderer's come through sfx::vk: blend, depth, culling and vertex
// inputs from the effect's passes, bind group layouts from each pass's WGSL
// bindings, and every bind group filled by binding name ("frame.ubo",
// "material.baseColorMap", "pc"). WebGPU has no push constants; the push
// block is a uniform buffer read with a dynamic offset, one block per view.

#include "vsd/camera.hpp"
#include "vsd/config.hpp"
#include "vsd/frame_types.hpp"
#include "vsd/scene.hpp"
#include "web/web_gpu.hpp"

#include "sfx/wgpu.h"

#include <array>
#include <functional>
#include <span>
#include <map>
#include <memory>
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

    // A pipeline and the package pass it was built from; the pass gives
    // the bind group layouts.
    struct Pipeline {
        const sfx::PassRec*  pass = nullptr;
        wgpu::RenderPipeline handle;
        explicit operator bool() const { return static_cast<bool>(handle); }
    };

    // A fullscreen copy of one texture view into another, at the target's
    // size: mip chains and the backdrop downscale.
    struct BlitStep {
        wgpu::TextureView    target;
        wgpu::BindGroup      source;
        wgpu::RenderPipeline pipeline;
    };

    Pipeline makePipeline(const char* technique, std::vector<wgpu::TextureFormat> colors,
                          bool depth, uint32_t samples = 1,
                          const sfx::StateOverride* override = nullptr);
    wgpu::BindGroup makeBindGroup(PipelineId pipeline, uint32_t group,
                                  std::span<const sfx::wgpu::Resource> resources,
                                  const char* label);
    // Every group of a shadow pipeline for one view: the empty frame and
    // material groups, the shadow uniforms, and the push block's offset.
    void bindShadowGroups(const wgpu::RenderPassEncoder& pass, PipelineId pipeline,
                          uint32_t view) const;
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

    std::vector<sfx::wgpu::Resource> frameResources() const;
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

    std::unique_ptr<sfx::wgpu::Effect> effect_;
    std::vector<sfx::wgpu::VertexAttribute> vertexAttributes_;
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
    // Per shadow pipeline (kShadow, kShadowXmit): its bind groups by index.
    std::array<std::vector<wgpu::BindGroup>, 2> shadowGroups_;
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
