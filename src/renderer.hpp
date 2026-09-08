#pragma once

#include "camera.hpp"
#include "config.hpp"
#include "device.hpp"
#include "scene.hpp"
#include "shader_catalog.hpp"
#include "swapchain.hpp"

#include <array>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace vsd {

// Must match the SceneUBO block in scene.vert / scene.frag (std140).
struct SceneUniforms {
    glm::mat4 view;
    glm::mat4 proj;
    glm::vec4 cameraPos;
    // One entry per light. std140 gives a vec4 array a 16-byte stride, which is
    // what a float4 array gets in the shader, so these line up without padding.
    glm::vec4 lightPos[kLightCount];    // xyz = position, w = shadow far plane
    glm::vec4 lightColor[kLightCount];  // rgb = colour,   w = intensity
    glm::vec4 ambient;     // rgb = colour,   w = intensity
    glm::vec4 fog;         // rgb = sky,      w = density
    glm::vec4 params;      // const bias, normal bias, pcf radius scale, transmittance on
    glm::vec4 frost;       // scatter radius scale, frosting ramp gain, unused, unused
    glm::vec4 screen;      // 1/extent.xy, backdrop top mip level, backdrop valid
    glm::vec4 tonemap;     // exposure, colour mode, unused, unused
};

// Must match ShadowUniforms in shaders/demo.slang. Six mat4s exceed the
// 128-byte push constant size Vulkan guarantees, so they go in a UBO.
// The scene shader's light loop and its float4 arrays are written out with a
// literal count, because a Slang module cannot include this header. If the
// count here changes, shaders/demo.slang has to change with it.
static_assert(kLightCount == 3, "shaders/demo.slang hard-codes three lights");

struct ShadowUniforms {
    // Six faces per light, laid out light-major, so view index / 6 is the light
    // and view index % 6 is the face.
    glm::mat4 faceViewProj[kLightCount * 6];
    // xyz = that light's position, w = the shadow far plane. Here rather than in
    // the push block because the fragment stage needs whichever light the view
    // belongs to, and only the vertex stage knows the view index.
    glm::vec4 lightPos[kLightCount];
};

// Must match ShadowPushConstants in shaders/demo.slang.
struct ShadowPushConstants {
    // Which of the kLightCount * 6 views this draw is for. Multiview reads the
    // same number from SV_ViewID instead and ignores this.
    uint32_t viewIndex;
};

struct LightState {
    glm::vec3 position{0.0f};
    glm::vec3 color{1.0f};
    float     intensity = 1.0f;
};

// Everything that changes per frame and is decided outside the renderer.
struct FrameContext {
    glm::mat4 view{1.0f};
    glm::mat4 proj{1.0f};
    glm::vec3 cameraPos{0.0f};
    std::array<LightState, kLightCount> lights{};
};

class Renderer {
public:
    // Called when the swapchain needs rebuilding; blocks while minimised.
    using ExtentProvider = std::function<VkExtent2D()>;

    Renderer(const Device& device, Swapchain& swapchain, const Config& config, SceneData scene,
             ExtentProvider extentProvider);
    ~Renderer();

    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    void drawFrame(const FrameContext& frameContext);
    void notifyResize() { framebufferResized_ = true; }

    // Captures the next rendered frame to a 24-bit BMP.
    void requestScreenshot(std::string path) { screenshotPath_ = std::move(path); }

    // True when all six cube faces are rendered in one pass via VK_KHR_multiview.
    bool usesMultiview() const { return useMultiview_; }
    // True when a depth-only subpass runs before shading.
    bool usesDepthPrepass() const { return useDepthPrepass_; }
    // True when transparent objects contribute partial shadows.
    bool usesTransmittance() const { return useTransmittance_; }
    // True when frosted transparent objects also soften the shadow they cast.
    bool usesShadowSoftening() const { return useScatter_; }
    // True when frosted transparent objects blur the view through them.
    bool usesRefraction() const { return useRefraction_; }
    VkExtent2D backdropExtent() const { return backdropExtent_; }

    // Average GPU milliseconds per pass, measured with timestamp queries.
    //
    // Only whole render passes are timed. A timestamp written between subpasses
    // cannot split a tile-based render pass: the tile work is flushed at the end
    // of the pass, so on such drivers both timestamps land at the same point and
    // the split would read as "prepass = everything, shading = 0". Comparing the
    // scene pass with and without --no-depth-prepass is the meaningful test.
    struct GpuTimings {
        double   shadowMs = 0.0;
        double   sceneMs  = 0.0;
        uint64_t samples  = 0;
        bool available() const { return samples > 0; }
    };
    GpuTimings gpuTimings() const;

    // Technique names discovered in the shader module, for reporting.
    std::vector<std::string> shaderTechniques() const { return shaders_->techniqueNames(); }

    const SceneData& scene() const { return scene_; }
    // Every object plus the light marker.
    uint32_t drawnInstanceCount() const { return scene_.objectCount() + 1; }
    uint32_t triangleCount() const;
    VkSampleCountFlagBits sampleCount() const { return msaaSamples_; }

private:
    static constexpr uint32_t kFramesInFlight = 2;
    static constexpr uint32_t kCubeFaceCount  = 6;
    // Every light's six faces in one cube array, so the scene pass reaches them
    // all through a single descriptor and (with multiview) one render pass.
    static constexpr uint32_t kShadowViewCount = kLightCount * kCubeFaceCount;
    // Enough levels for the widest scatter worth allowing; past this the kernel
    // covers most of a cube face and the shadow has stopped meaning anything.
    static constexpr uint32_t kMaxShadowMipLevels = 8;

    // One shadow cubemap per frame in flight: frame N+1 would otherwise
    // overwrite the map frame N is still sampling.
    struct ShadowCube {
        Image       color;              // R32_SFLOAT, 6 array layers, CUBE_COMPATIBLE
        Image       depth;              // 6 layers under multiview, 1 otherwise
        // How frosted the widest caster in front of each texel is. Only
        // allocated when the scene has a frosted transparent material.
        Image       scatter;
        VkImageView scatterCubeView   = VK_NULL_HANDLE;
        VkImageView scatterArrayView  = VK_NULL_HANDLE;
        std::array<VkImageView, kShadowViewCount> scatterFaceViews{};
        VkImageView cubeView = VK_NULL_HANDLE;   // for sampling in the scene pass
        // Multiview renders every face at once through one layered framebuffer;
        // the fallback path renders each face through its own.
        VkImageView   colorArrayView      = VK_NULL_HANDLE;
        VkFramebuffer layeredFramebuffer  = VK_NULL_HANDLE;
        std::array<VkImageView, kShadowViewCount>   faceViews{};
        std::array<VkFramebuffer, kShadowViewCount> framebuffers{};
    };

    struct FrameResources {
        VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
        VkSemaphore     imageAvailable = VK_NULL_HANDLE;
        VkFence         inFlight       = VK_NULL_HANDLE;
        Buffer          uniforms;      // persistently mapped
        Buffer          lightMarker;    // one InstanceData per light, mapped
        Buffer          shadowUniforms; // six face matrices, persistently mapped
        // Transparent instances, rewritten each frame in back-to-front order.
        Buffer          transparentInstances;
        VkDescriptorSet descriptorSet       = VK_NULL_HANDLE;
        VkDescriptorSet shadowDescriptorSet = VK_NULL_HANDLE;
        ShadowCube      shadow;
        VkQueryPool     timestampPool    = VK_NULL_HANDLE;
        bool            timestampsQueued = false;
    };

    // Techniques sharing one descriptor set layout; see createDescriptors().
    static const std::vector<std::string>& sceneSetTechniques();
    static const std::vector<std::string>& shadowSetTechniques();

    void pickFormats();
    void createRenderPasses();
    void createShadowResources();
    void createDescriptors();
    void createPipelines();
    void createSceneBuffers();
    void createFrameResources();
    void createSwapchainDependents();
    void destroySwapchainDependents();
    void recreateSwapchain();

    void updateUniforms(FrameResources& frame, const FrameContext& frameContext);
    void recordShadowPass(VkCommandBuffer cmd, FrameResources& frame,
                          const FrameContext& frameContext);
    void recordScenePass(VkCommandBuffer cmd, FrameResources& frame, uint32_t imageIndex,
                         const FrameContext& frameContext);
    // One instanced draw per primitive, over all opaque objects.
    void recordOpaque(VkCommandBuffer cmd);
    void recordLightMarker(VkCommandBuffer cmd, FrameResources& frame);
    // One draw per object, in the back-to-front order computed this frame.
    void recordTransparent(VkCommandBuffer cmd, FrameResources& frame);
    // Transparent casters, accumulating into the shadow cube's GBA channels.
    void recordShadowTransmittance(VkCommandBuffer cmd);
    // Builds the mip chains the softened lookup samples. Only when frosting is
    // active; a sharp shadow never reads above level 0.
    void generateShadowMips(VkCommandBuffer cmd, FrameResources& frame);
    // Downscales the resolved opaque scene into the backdrop and mips it.
    void updateBackdrop(VkCommandBuffer cmd);
    // Fullscreen triangle: linear HDR in, display-encoded colour out.
    void recordTonemap(VkCommandBuffer cmd, FrameResources& frame, uint32_t imageIndex);
    void recordScreenshotCopy(VkCommandBuffer cmd, uint32_t imageIndex);
    void writeScreenshotFile();

    std::unique_ptr<ShaderCatalog> shaders_;

    const Device&  device_;
    Swapchain&     swapchain_;
    Config         config_;
    ExtentProvider extentProvider_;

    bool useMultiview_    = false;
    bool useDepthPrepass_ = false;
    // True when the shadow cube carries transmittance channels, i.e. the scene
    // has transparent objects and --no-transparent-shadows was not passed.
    bool useTransmittance_ = false;
    // True when the shadow pass also carries a scatter channel, i.e. some
    // transparent material is frosted and --no-shadow-softening was not passed.
    bool useScatter_ = false;
    // True when the scene has a frosted material and the opaque pass is split
    // off so transparent surfaces can sample what is behind them.
    bool useRefraction_ = false;
    VkSampleCountFlagBits msaaSamples_ = VK_SAMPLE_COUNT_1_BIT;
    VkFormat depthFormat_       = VK_FORMAT_UNDEFINED;
    VkFormat hdrFormat_         = VK_FORMAT_UNDEFINED;
    uint32_t shadowMipLevels_     = 1;
    VkFormat shadowColorFormat_   = VK_FORMAT_R32_SFLOAT;
    VkFormat shadowScatterFormat_ = VK_FORMAT_UNDEFINED;

    VkRenderPass sceneRenderPass_   = VK_NULL_HANDLE;
    // The second half of the scene pass: transparent surfaces, drawn once the
    // opaque colour is available as a texture. Only when refraction is on.
    VkRenderPass refractRenderPass_ = VK_NULL_HANDLE;
    VkRenderPass shadowRenderPass_  = VK_NULL_HANDLE;
    // Turns the finished linear HDR image into whatever the swapchain wants.
    // The only pass that touches a swapchain image.
    VkRenderPass tonemapRenderPass_ = VK_NULL_HANDLE;

    // The scene is composited here, in linear floating point, and tonemapped
    // once afterwards. colorTarget_ is the multisampled attachment; hdrResolve_
    // is what everything downstream - backdrop, tonemap - actually samples, and
    // is the colour attachment itself when MSAA is off.
    Image colorTarget_;  // only used when MSAA is on
    Image hdrResolve_;
    Image depthTarget_;
    // The scene passes no longer reference a swapchain image, so one framebuffer
    // each is enough; only the tonemap pass needs one per image.
    VkFramebuffer              sceneFramebuffer_   = VK_NULL_HANDLE;
    VkFramebuffer              refractFramebuffer_ = VK_NULL_HANDLE;
    std::vector<VkFramebuffer> tonemapFramebuffers_;

    // The opaque scene, downscaled and mipped, for frosted surfaces to look
    // through. Always allocated even when refraction is off: it is a few
    // hundred kilobytes, and the alternative is a descriptor that some pipeline
    // declares but nothing ever fills.
    Image      backdrop_;
    VkSampler  backdropSampler_   = VK_NULL_HANDLE;
    // The tonemap pass samples the HDR image 1:1, so nearest is exact and
    // cheaper than asking for a filter the float format may not support.
    VkSampler  hdrSampler_        = VK_NULL_HANDLE;
    VkExtent2D backdropExtent_{0, 0};
    uint32_t   backdropMipLevels_ = 1;
    // How far up the chain a fully frosted surface reaches. Past this the
    // kernel covers most of the screen and stops reading as glass.
    static constexpr uint32_t kMaxBackdropLod = 4;
    // The first step down is exactly one halving, and the mip chain does the
    // rest. Going straight to a quarter in one blit would be a 2x2 bilinear tap
    // over a 4x4 footprint - it drops half the pixels, and the grid lines crawl
    // as the camera moves. An exact halving costs barely more, because the read
    // of the full-resolution source dominates either way.
    static constexpr uint32_t kBackdropScale = 2;

    VkSampler             shadowSampler_             = VK_NULL_HANDLE;
    VkDescriptorSetLayout descriptorSetLayout_       = VK_NULL_HANDLE;
    VkDescriptorSetLayout shadowDescriptorSetLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool      descriptorPool_            = VK_NULL_HANDLE;

    VkPipelineLayout scenePipelineLayout_  = VK_NULL_HANDLE;
    VkPipelineLayout shadowPipelineLayout_ = VK_NULL_HANDLE;
    // Which stages the push block was declared for. Reflected, so it follows
    // the shader rather than a second hard-coded list at the call site - the
    // fragment stage stopped reading it when lights became per-view, and a
    // literal here would have gone stale silently.
    VkShaderStageFlags shadowPushStages_ = 0;
    VkPipeline       scenePipeline_        = VK_NULL_HANDLE;
    VkPipeline       depthPipeline_        = VK_NULL_HANDLE;
    VkPipeline       transparentPipeline_  = VK_NULL_HANDLE;
    VkPipeline       refractPipeline_      = VK_NULL_HANDLE;
    VkPipeline       tonemapPipeline_      = VK_NULL_HANDLE;
    VkPipeline       shadowTransmittancePipeline_ = VK_NULL_HANDLE;
    VkPipeline       shadowPipeline_       = VK_NULL_HANDLE;

    SceneData scene_;
    Buffer    vertexBuffer_;
    Buffer    indexBuffer_;
    Buffer    opaqueInstanceBuffer_;
    // Transparent instances grouped by primitive, uploaded once, for the
    // shadow pass. Static because the shadow pass needs no camera ordering.
    Buffer    transparentShadowInstanceBuffer_;
    // Indices into scene_.transparentInstances, farthest camera-first.
    std::vector<uint32_t> transparentOrder_;

    std::array<FrameResources, kFramesInFlight> frames_{};
    std::vector<VkSemaphore> renderFinished_;  // one per swapchain image
    std::vector<VkFence>     imagesInFlight_;

    // Three timestamps bound two intervals: the shadow pass and the scene pass.
    static constexpr uint32_t kTimestampCount = 3;
    bool     timestampsEnabled_   = false;
    double   accumulatedShadowNs_ = 0.0;
    double   accumulatedSceneNs_  = 0.0;
    uint64_t timestampSamples_    = 0;

    void collectTimestamps(FrameResources& frame);

    uint32_t currentFrame_      = 0;
    bool     framebufferResized_ = false;

    std::string screenshotPath_;
    Buffer      screenshotBuffer_;
    VkExtent2D  screenshotExtent_{0, 0};
};

}  // namespace vsd
