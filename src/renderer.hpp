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
    glm::vec4 lightPos[kMaxLights];    // xyz = position, w = shadow far plane
    glm::vec4 lightColor[kMaxLights];  // rgb = colour,   w = intensity
    glm::vec4 ambient;     // rgb = colour,   w = intensity
    glm::vec4 fog;         // rgb = sky,      w = density
    glm::vec4 params;      // const bias, normal bias, pcf radius scale, transmittance on
    glm::vec4 frost;       // scatter radius scale, frosting ramp gain, unused, unused
    glm::vec4 screen;      // 1/extent.xy, backdrop top mip level, backdrop valid
    glm::vec4 tonemap;     // exposure, colour mode, unused, unused
    glm::vec4 lights;      // live light count, shadow-casting count, unused, unused
};

// Must match ShadowUniforms in shaders/demo.slang. Six mat4s exceed the
// 128-byte push constant size Vulkan guarantees, so they go in a UBO.
// The shader's float4 arrays are written out with a literal size, because a
// Slang module cannot include this header. If kMaxLights changes,
// shaders/demo.slang has to change with it.
static_assert(kMaxLights == 8, "shaders/demo.slang sizes its light arrays for eight");

struct ShadowUniforms {
    // Six faces per light, laid out light-major, so view index / 6 is the light
    // and view index % 6 is the face.
    glm::mat4 faceViewProj[kMaxLights * 6];
    // xyz = that light's position, w = the shadow far plane. Here rather than in
    // the push block because the fragment stage needs whichever light the view
    // belongs to, and only the vertex stage knows the view index.
    glm::vec4 lightPos[kMaxLights];
};

// Must match MaterialUniforms in shaders/demo.slang: the texture-side half of
// a glTF material, one block per texture set.
//
// The PBR factors - base colour, metallic, roughness - are deliberately NOT
// here. They already travel as per-instance vertex attributes, which is what
// lets a hundred differently coloured boxes share one draw; moving them into
// this block would make every distinct colour its own descriptor set. What is
// here is only what the maps themselves need, and a material with no maps
// needs none of it.
struct MaterialUniforms {
    // KHR_texture_transform, per slot: xy = scale, zw = offset.
    glm::vec4 uvTransform[MaterialTextures::SlotCount];
    // x = which TEXCOORD set the slot reads, y = 1 when it has a map.
    glm::vec4 uvControl[MaterialTextures::SlotCount];
    glm::vec4 emissive;  // rgb = emissive factor
    glm::vec4 scales;    // x = normal scale, y = occlusion strength
};

// Must match ShadowPushConstants in shaders/demo.slang.
struct ShadowPushConstants {
    // Which of the shadow-casting lights' six views this draw is for. Multiview reads the
    // same number from SV_ViewID instead and ignores this.
    uint32_t viewIndex;
};

struct LightState {
    glm::vec3 position{0.0f};
    glm::vec3 color{1.0f};
    float     intensity = 1.0f;
};

// Must match DofUniforms in shaders/demo.slang (std140). Every member is a
// vec4, so the layout is the declaration order with no padding.
struct DofUniforms {
    glm::vec4 lens;     // K, focus distance, radius cap (full px), debug view
    glm::vec4 depth;    // proj[3][2], proj[2][2], MSAA sample count, tile size
    glm::vec4 halfRes;  // half extent, 1 / half extent
    glm::vec4 fullRes;  // full extent, 1 / full extent
    glm::vec4 tiles;    // tile extent, unused, unused
    // The gather's ring tables, all four back to back; see buildBokehTaps.
    glm::vec4 taps[kDofTapCount];
};
static_assert(sizeof(DofUniforms) == 2704, "DofUniforms must match the std140 block");

// Everything that changes per frame and is decided outside the renderer.
struct FrameContext {
    glm::mat4 view{1.0f};
    glm::mat4 proj{1.0f};
    glm::vec3 cameraPos{0.0f};
    // Only the first Config::lightCount entries are live.
    std::array<LightState, kMaxLights> lights{};
    // Ambient and exposure are live: the UI owns them, so they arrive per frame
    // rather than sitting in the renderer's copy of the config.
    glm::vec3 ambientColor{0.42f, 0.52f, 0.72f};
    float     ambientIntensity = 0.26f;
    float     exposure         = 1.0f;
    // Seconds on the glTF animation clock; looped per animation by the
    // evaluator, so it may grow without bound.
    float     animationTime    = 0.0f;
    // Depth of field. Owned by App like exposure, and ignored unless the
    // renderer built depth of field (usesDof()).
    DofSettings dof{};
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
    // True when the ImGui panel will be drawn over the tonemapped image.
    bool usesUi() const { return uiBackendReady_; }
    // True when depth of field was built, so FrameContext::dof takes effect.
    // It is decided once, at construction: a run that did not ask for it (a
    // screenshot without --dof) or a device that cannot do it builds nothing,
    // and the reason says which.
    bool usesDof() const { return dofAvailable_; }
    const std::string& dofUnavailableReason() const { return dofUnavailableReason_; }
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
        // The half-resolution depth-of-field passes, averaged over every
        // sampled frame (so the three still add up to a mean frame), and how
        // many of those frames actually ran them.
        double   dofMs    = 0.0;
        uint64_t samples  = 0;
        uint64_t dofSamples = 0;
        bool available() const { return samples > 0; }
    };
    GpuTimings gpuTimings() const;

    // Technique names discovered in the shader module, for reporting.
    std::vector<std::string> shaderTechniques() const { return shaders_->techniqueNames(); }

    const SceneData& scene() const { return scene_; }

    // Replaces one material's editable values and re-stamps every instance that
    // uses it. The only mutation path the UI has, and single on purpose: it is
    // what guarantees a transparent surface's shadow-pass copy is rewritten in
    // the same breath as its scene-pass copy, which is the whole reason glass
    // does not shadow itself. Transparency is ignored - it decided the layout.
    void editMaterial(uint32_t materialIndex, const Material& value);

    // Puts one KHR_materials_variants set on one of its variants. Reaches the
    // same instance bytes editMaterial does, and additionally re-points the
    // descriptor set its opaque batches bind - a variant swaps maps, not just
    // values. Nothing is rebuilt: the batches are walked at record time every
    // frame, so the next frame draws the new materials.
    void selectVariant(uint32_t variantSet, uint32_t variant);

    // Marks the two otherwise-static instance buffers for re-upload on every
    // frame in flight. A flag per frame rather than a countdown: drawFrame()
    // returns early on an out-of-date swapchain before updateUniforms() and
    // without advancing currentFrame_, so a counter can be spent twice on one
    // frame index and silently drop an edit made while the window is resized.
    void markInstancesDirty();
    // Seconds of glTF animation in this scene; 0 when nothing is animated.
    float animationDuration() const { return scene_.animationDuration; }
    // Every object plus the light marker.
    uint32_t drawnInstanceCount() const { return scene_.instanceCount() + 1; }
    uint32_t triangleCount() const;
    VkSampleCountFlagBits sampleCount() const { return msaaSamples_; }

    // What the texture upload actually did, for the startup banner. `uploads`
    // exceeds `images` when a file uses one image both as base colour and as a
    // non-colour map: sRGB is a property of the format rather than of the
    // sampling, so such an image genuinely needs a copy in each space.
    struct TextureStats {
        uint32_t     images   = 0;  // decoded from the files
        uint32_t     uploads  = 0;  // GPU textures made from them
        uint32_t     sets     = 0;  // material descriptor sets, the default included
        uint32_t     samplers = 0;
        VkDeviceSize bytes    = 0;  // device memory, mip chains included
    };
    const TextureStats& textureStats() const { return textureStats_; }

private:
    static constexpr uint32_t kFramesInFlight = 2;
    static constexpr uint32_t kCubeFaceCount  = 6;
    // Every shadow-casting light's six faces in one cube array, so the scene
    // pass reaches them all through a single descriptor and (with multiview)
    // one render pass. The live count is shadowViewCount_.
    static constexpr uint32_t kMaxShadowViews = kMaxLights * kCubeFaceCount;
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
        std::array<VkImageView, kMaxShadowViews> scatterFaceViews{};
        VkImageView cubeView = VK_NULL_HANDLE;   // for sampling in the scene pass
        // Multiview renders every face at once through one layered framebuffer;
        // the fallback path renders each face through its own.
        VkImageView   colorArrayView      = VK_NULL_HANDLE;
        VkFramebuffer layeredFramebuffer  = VK_NULL_HANDLE;
        std::array<VkImageView, kMaxShadowViews>   faceViews{};
        std::array<VkFramebuffer, kMaxShadowViews> framebuffers{};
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
        // Only allocated when the scene has animation. The static buffers are
        // uploaded once and shared; an animated scene needs a copy per frame in
        // flight, because the matrices change while an earlier frame is still
        // reading them.
        Buffer          animatedOpaqueInstances;
        Buffer          animatedShadowInstances;
        // Starts true: the two buffers above are allocated and mapped but never
        // written, so every frame in flight has to upload once before its first
        // submission or the shadow pass, the depth prepass and the scene pass
        // all fetch undefined memory. Cleared after the upload, set again by an
        // edit.
        bool            instancesDirty = true;
        VkDescriptorSet descriptorSet       = VK_NULL_HANDLE;
        VkDescriptorSet shadowDescriptorSet = VK_NULL_HANDLE;
        ShadowCube      shadow;
        VkQueryPool     timestampPool    = VK_NULL_HANDLE;
        bool            timestampsQueued = false;
        // Whether the queued timestamps bracket depth-of-field passes.
        bool            timestampsDof    = false;
        // DofUniforms, persistently mapped. Only when depth of field was built.
        Buffer          dofUniforms;
    };

    // The half-resolution images depth of field renders through, in pass
    // order, and the framebuffers that write them. One copy, shared by both
    // frames in flight, like hdrResolve_.
    struct DofTargets {
        VkExtent2D half{};   // (full + 1) / 2
        VkExtent2D tiles{};  // ceil(half / kDofTileSize)
        Image prefilter;     // colour and signed CoC
        Image tileRows;      // max near CoC per tile column, per half-res row
        Image tileMax;       // ... dilated over a 3x3 tile window
        Image nearGather, farGather;
        Image nearLayer, farLayer;
        VkFramebuffer prefilterFb = VK_NULL_HANDLE;
        VkFramebuffer tileRowsFb  = VK_NULL_HANDLE;
        VkFramebuffer tileMaxFb   = VK_NULL_HANDLE;
        VkFramebuffer gatherFb    = VK_NULL_HANDLE;
        VkFramebuffer fillFb      = VK_NULL_HANDLE;
        std::array<Image*, 7> all() {
            return {&prefilter, &tileRows, &tileMax, &nearGather, &farGather,
                    &nearLayer, &farLayer};
        }
    };

    // Which bokeh table the uniform block currently holds, so it is rebuilt
    // only when the shape changes.
    struct TapKey {
        int   blades     = -1;
        float rotation   = 0.0f;
        float roundness  = 0.0f;
        static TapKey from(const DofSettings& dof) {
            return {dof.blades, dof.bladeRotationDeg, dof.roundness};
        }
        bool operator==(const TapKey&) const = default;
    };

    // Techniques sharing one descriptor set layout; see createDescriptors().
    // With depth of field the list grows by the seven DoF techniques, and the
    // multisampled flag picks the depth-reading variants that match
    // depthTarget_.
    static std::vector<std::string> sceneSetTechniques(bool withDof, bool multisampled);
    static const std::vector<std::string>& shadowSetTechniques();

    void pickFormats();
    // R16_SFLOAT, else R32_SFLOAT, as a sampled colour attachment. False when
    // neither works; the choice lands in dofTileFormat_.
    bool pickDofTileFormat();
    void createRenderPasses();
    void createShadowResources();
    void createDescriptors();
    // Uploads every image the scene references, builds its samplers, and fills
    // one set-1 descriptor set per texture set. Called once; nothing here
    // depends on the swapchain.
    void createMaterialResources();
    void createPipelines();
    void createSceneBuffers();
    void createFrameResources();
    void createSwapchainDependents();
    void destroySwapchainDependents();
    // Depth of field's half-resolution images and framebuffers. Created inside
    // createSwapchainDependents(), before the descriptor writes that name them.
    void createDofTargets();
    void destroyDofTargets();
    void recreateSwapchain();

    void updateUniforms(FrameResources& frame, const FrameContext& frameContext);
    // Decides frameDofActive_ for this frame and, when it is set, fills the
    // frame's DofUniforms.
    void updateDofUniforms(FrameResources& frame, const FrameContext& frameContext);
    void recordShadowPass(VkCommandBuffer cmd, FrameResources& frame,
                          const FrameContext& frameContext);
    void recordScenePass(VkCommandBuffer cmd, FrameResources& frame, uint32_t imageIndex,
                         const FrameContext& frameContext);
    // One instanced draw per primitive, over all opaque objects. `textured`
    // binds each batch's material set as it goes; the shadow pass passes false,
    // because it shades nothing and its pipeline layout has no set 1 - and
    // binding one there with the scene layout would be worse than wasteful.
    // The two layouts define set 0 differently, so a bind made with one
    // invalidates the other's set 0, and the very next shadow draw would have
    // nothing valid bound at binding 0.
    void recordOpaque(VkCommandBuffer cmd, bool textured);
    // Which instance buffer the recording functions should bind this frame.
    // recordOpaque and recordShadowTransmittance are called from several places
    // and do not carry the frame, so the choice is set once per frame instead
    // of threaded through every call.
    VkBuffer animatedOpaque_ = VK_NULL_HANDLE;
    VkBuffer animatedShadow_ = VK_NULL_HANDLE;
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
    // Fullscreen triangle: linear HDR in, display-encoded colour out. The
    // pipeline is tonemapPipeline_, or tonemapDofPipeline_ when depth of field
    // runs this frame and the composite has to happen here too.
    void recordTonemap(VkCommandBuffer cmd, FrameResources& frame, uint32_t imageIndex,
                       VkPipeline pipeline);
    // One fullscreen triangle into `framebuffer`, with the scene layout's set 0.
    void recordFullscreen(VkCommandBuffer cmd, FrameResources& frame, VkRenderPass pass,
                          VkFramebuffer framebuffer, VkExtent2D extent, VkPipeline pipeline);
    // The five half-resolution passes, between the scene and the tonemap.
    void recordDof(VkCommandBuffer cmd, FrameResources& frame);
    // Dear ImGui's Vulkan backend. It draws into the tonemap pass, after the
    // curve, so the UI is not itself tonemapped - and it lives and dies with the
    // renderer, because that is what owns the render pass it is compiled for.
    void initUiBackend();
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
    // Layers in the shadow cube array: six per shadow-casting light, and one
    // cube's worth even with none, so the scene pass always has an image to
    // bind (it is cleared and never sampled).
    uint32_t shadowViewCount_     = 6;
    VkFormat shadowColorFormat_   = VK_FORMAT_R32_SFLOAT;
    VkFormat shadowScatterFormat_ = VK_FORMAT_UNDEFINED;

    VkRenderPass sceneRenderPass_   = VK_NULL_HANDLE;
    // The second half of the scene pass: transparent surfaces, drawn once the
    // opaque colour is available as a texture. Only when refraction is on.
    VkRenderPass refractRenderPass_ = VK_NULL_HANDLE;
    // Twins of the two above that keep the depth buffer, for frames that run
    // depth of field. Identical otherwise - same attachments, same subpasses,
    // same dependencies - so they are compatible with the same framebuffers
    // and pipelines. Only when depth of field was built; the refract twin only
    // when refraction is on too.
    VkRenderPass sceneDofRenderPass_   = VK_NULL_HANDLE;
    VkRenderPass refractDofRenderPass_ = VK_NULL_HANDLE;
    VkRenderPass shadowRenderPass_  = VK_NULL_HANDLE;
    // Turns the finished linear HDR image into whatever the swapchain wants.
    // The only pass that touches a swapchain image.
    VkRenderPass tonemapRenderPass_ = VK_NULL_HANDLE;
    // Depth of field's single-sample passes: one HDR target, one tile target,
    // and the gather/fill pair that writes near and far together.
    VkRenderPass dofColorPass_ = VK_NULL_HANDLE;
    VkRenderPass dofTilePass_  = VK_NULL_HANDLE;
    VkRenderPass dofMrtPass_   = VK_NULL_HANDLE;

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
    // Set 1: one material's maps and the constants that go with them.
    VkDescriptorSetLayout materialSetLayout_         = VK_NULL_HANDLE;
    VkDescriptorPool      descriptorPool_            = VK_NULL_HANDLE;

    // ---------------------------------------------------------------- textures
    // One GPU image per (scene image, colour space) pair actually asked for.
    // Base colour and emissive are sRGB-encoded and everything else is raw
    // numbers, so an image read both ways genuinely needs two - and the pairs
    // are collected from the materials rather than assumed, so the usual case
    // of one use per image costs one image.
    std::vector<Image>           textures_;
    std::vector<VkSampler>       textureSamplers_;
    // Stand-ins for absent slots, so every descriptor is filled with something
    // samplable even though the shader branches around them: white for the
    // multiplied maps, a flat +Z for the normal map.
    Image                        defaultWhiteTexture_;
    Image                        defaultNormalTexture_;
    // One MaterialUniforms per texture set, in one buffer at aligned offsets.
    Buffer                       materialUniformBuffer_;
    TextureStats                 textureStats_;
    // Indexed by SceneData::textureSets; entry 0 is the untextured default.
    std::vector<VkDescriptorSet> materialSets_;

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
    VkPipeline       dofPrefilterPipeline_ = VK_NULL_HANDLE;
    VkPipeline       dofTileRowsPipeline_  = VK_NULL_HANDLE;
    VkPipeline       dofTileMaxPipeline_   = VK_NULL_HANDLE;
    VkPipeline       dofGatherPipeline_    = VK_NULL_HANDLE;
    VkPipeline       dofFillPipeline_      = VK_NULL_HANDLE;
    VkPipeline       tonemapDofPipeline_   = VK_NULL_HANDLE;
    bool             uiBackendReady_       = false;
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

    // ----------------------------------------------------------- depth of field
    // Decided once in pickFormats(), and cleared again only if a DoF pipeline
    // fails to build. Everything below exists only when it is true.
    bool        dofAvailable_ = false;
    std::string dofUnavailableReason_;
    VkFormat    dofTileFormat_ = VK_FORMAT_UNDEFINED;
    DofTargets  dof_;
    // Whether this frame records the DoF passes; set by updateDofUniforms().
    bool        frameDofActive_ = false;
    // CPU copy of the block, so the tap table is only rebuilt on a change.
    DofUniforms dofUniforms_{};
    TapKey      tapKey_;

    std::array<FrameResources, kFramesInFlight> frames_{};
    std::vector<VkSemaphore> renderFinished_;  // one per swapchain image
    std::vector<VkFence>     imagesInFlight_;

    // Three timestamps bound two intervals: the shadow pass and the scene pass.
    static constexpr uint32_t kTimestampCount = 3;
    // With depth of field built, two more split the tail of the frame into the
    // DoF passes and the tonemap: shadow | scene | DoF | tonemap.
    static constexpr uint32_t kDofTimestampCount = 5;
    uint32_t timestampCount() const {
        return dofAvailable_ ? kDofTimestampCount : kTimestampCount;
    }
    bool     timestampsEnabled_   = false;
    double   accumulatedShadowNs_ = 0.0;
    double   accumulatedSceneNs_  = 0.0;
    double   accumulatedDofNs_    = 0.0;
    uint64_t timestampSamples_    = 0;
    uint64_t dofSamples_          = 0;

    void collectTimestamps(FrameResources& frame);

    uint32_t currentFrame_      = 0;
    bool     framebufferResized_ = false;

    std::string screenshotPath_;
    Buffer      screenshotBuffer_;
    VkExtent2D  screenshotExtent_{0, 0};
};

}  // namespace vsd
