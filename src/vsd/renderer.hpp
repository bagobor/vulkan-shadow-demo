#pragma once

#include "camera.hpp"
#include "config.hpp"
#include "culling.hpp"
#include "device.hpp"
#include "frame_types.hpp"
#include "scene.hpp"
#include "shader_catalog.hpp"
#include "swapchain.hpp"

#include <array>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace vsd {

// What a Renderer without a swapchain draws into. Every image handed to
// render() or recordFrame() has this format and extent.
struct RenderTarget {
    // A format usable as a colour attachment that suits colorMode: the
    // tonemap writes what colorMode asks for, so Srgb needs an _SRGB format
    // (the hardware encodes the gamma), ExtendedLinear a float one and Hdr10
    // a 10-bit UNORM one. The constructor refuses any other pairing.
    VkFormat      format = VK_FORMAT_R8G8B8A8_SRGB;
    VkExtent2D    extent{0, 0};
    // The layout the image is left in. Its layout before the frame does not
    // matter: the whole image is overwritten, so earlier contents are dropped.
    VkImageLayout finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    ColorMode     colorMode   = ColorMode::Srgb;
};

// One image to draw into, made by the caller with COLOR_ATTACHMENT usage (plus
// whatever its next user needs), and a 2D view of it.
struct TargetImage {
    VkImage     image = VK_NULL_HANDLE;
    VkImageView view  = VK_NULL_HANDLE;
};

// Draws a SceneData in one of three ways, chosen by the constructor:
//
//   - Swapchain: drawFrame() acquires, renders and presents.
//   - Image:     render() records and submits a frame into a VkImage you own.
//   - Embedded:  recordFrame() records the frame into a command buffer you
//                own and submit, on a Device adopted from your engine.
//
// The last two are the same constructor; a renderer may use both calls.
class Renderer {
public:
    // Called when the swapchain needs rebuilding; blocks while minimised.
    using ExtentProvider = std::function<VkExtent2D()>;

    // Each frame of render() and recordFrame() uses one of this many sets of
    // per-frame buffers, in turn. See recordFrame() for what that asks of you.
    static constexpr uint32_t kFramesInFlight = 2;

    Renderer(const Device& device, Swapchain& swapchain, const Config& config, SceneData scene,
             ExtentProvider extentProvider);
    // No swapchain: frames go into images you pass in. Throws
    // std::invalid_argument for an empty extent, a final layout of UNDEFINED
    // or PREINITIALIZED, a format the device cannot render to, or a format
    // that does not suit the colour mode (see RenderTarget::format).
    Renderer(const Device& device, const Config& config, SceneData scene,
             const RenderTarget& target);
    // Waits for the whole device to go idle (vkDeviceWaitIdle) first; on an
    // adopted device see ExternalDevice for what that asks of the engine.
    ~Renderer();

    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    // Swapchain mode only; throws std::logic_error otherwise.
    void drawFrame(const FrameContext& frameContext);
    void notifyResize() { framebufferResized_ = true; }

    // Image mode: records one frame into `target` and submits it to the
    // device's graphics queue. Returns without waiting; finish() waits. The
    // image ends in RenderTarget::finalLayout, with its writes made available
    // to whatever is submitted after it on that queue. Throws
    // std::logic_error on a swapchain renderer.
    void render(const FrameContext& frameContext, const TargetImage& target);
    // Embedded mode: records one frame into `cmd`, which must be recording and
    // outside a render pass, and submitted by you to a queue of the device's
    // graphics family. Nothing is submitted here. The image ends in
    // RenderTarget::finalLayout, its writes available to every later command
    // (a subpass dependency to VK_SUBPASS_EXTERNAL with ALL_COMMANDS).
    //
    // The renderer keeps kFramesInFlight sets of per-frame buffers and cannot
    // see your fences, so: before each render() or recordFrame(), the command
    // buffer recorded kFramesInFlight calls earlier must have finished on the
    // GPU. An engine that waits on its frame N-2 fence before recording frame
    // N already does this. Throws std::logic_error on a swapchain renderer.
    void recordFrame(VkCommandBuffer cmd, const FrameContext& frameContext,
                     const TargetImage& target);
    // Waits for every frame render() submitted. Not for recordFrame(): those
    // were submitted by you.
    void finish();
    // Image and embedded modes: rebuilds the size-dependent images for a new
    // extent. Waits for the device to go idle, so call it between frames,
    // with no command buffer recorded by recordFrame() still unsubmitted, and
    // on an adopted device with no other thread using any of its queues.
    void setTargetExtent(VkExtent2D extent);
    // The swapchain's extent, or the render target's.
    VkExtent2D extent() const;
    bool hasSwapchain() const { return swapchain_ != nullptr; }

    // Captures the next frame drawFrame() presents to a 24-bit BMP. Image and
    // embedded modes ignore it, with a note on stderr: the image is yours to
    // copy, see examples/offscreen.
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
    // Records extra draws into the final pass, over the tonemapped image and
    // before present (or before the frame ends, without a swapchain): a UI,
    // debug text, anything single-sampled. The demo hangs
    // its ImGui panel here. Pipelines it binds must be built against
    // overlayRenderPass(), subpass 0, VK_SAMPLE_COUNT_1_BIT.
    using OverlayRecorder = std::function<void(VkCommandBuffer)>;
    void setOverlay(OverlayRecorder overlay) { overlay_ = std::move(overlay); }
    // Fixed for the renderer's lifetime: swapchain recreation and
    // setTargetExtent() keep the format, so the pass (and any overlay pipeline
    // compiled for it) stays valid.
    VkRenderPass overlayRenderPass() const { return tonemapRenderPass_; }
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
    // Needs per-frame instance buffers, like setObjectTransform, and throws
    // std::logic_error without them.
    void editMaterial(uint32_t materialIndex, const Material& value);

    // Puts one KHR_materials_variants set on one of its variants. Reaches the
    // same instance bytes editMaterial does, and additionally re-points the
    // descriptor set its opaque batches bind - a variant swaps maps, not just
    // values. Nothing is rebuilt: the batches are walked at record time every
    // frame, so the next frame draws the new materials. Throws
    // std::logic_error without per-frame instance buffers.
    void selectVariant(uint32_t variantSet, uint32_t variant);

    // Moves one placed object - every instance it contributed, the shadow
    // pass's copies of its transparent parts, and the base an animated part's
    // node motion is applied on. `object` indexes SceneData::objects, which is
    // the order the SceneObjects were handed to buildScene(). Needs
    // Config::dynamicObjects (or a scene the renderer already double-buffers),
    // and throws std::logic_error without it.
    void setObjectTransform(uint32_t object, const glm::mat4& model);

    // Marks the two otherwise-static instance buffers for re-upload on every
    // frame in flight. A flag per frame rather than a countdown: drawFrame()
    // returns early on an out-of-date swapchain before updateUniforms() and
    // without advancing currentFrame_, so a counter can be spent twice on one
    // frame index and silently drop an edit made while the window is resized.
    void markInstancesDirty();
    // Throws std::logic_error naming `call` when instances have no per-frame
    // copies (no animation, no UI, Config::dynamicObjects off).
    void requireLiveInstances(const char* call) const;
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

    // What frustum culling left for the last frame, in instances. Shadow counts
    // add up every cube face drawn as its own pass; with multiview the faces
    // share one pass, so an instance counts once if any shadow light reaches it.
    // Transparent objects are included; the light marker is not.
    struct CullStats {
        uint32_t cameraDrawn  = 0;
        uint32_t cameraCulled = 0;
        uint32_t shadowDrawn  = 0;
        uint32_t shadowCulled = 0;
    };
    const CullStats& cullStats() const { return cullStats_; }

private:
    // Both public constructors land here; `swapchain` is null without one.
    Renderer(const Device& device, Swapchain* swapchain, const RenderTarget& target,
             const Config& config, SceneData scene, ExtentProvider extentProvider);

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
        // Without a swapchain: the framebuffer around the image this frame
        // drew into. Remade on the frame's next turn, when the GPU is done
        // with it, so a caller may rotate or recreate its images freely.
        VkFramebuffer   targetFramebuffer = VK_NULL_HANDLE;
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
    void recordScenePass(VkCommandBuffer cmd, FrameResources& frame,
                         const FrameContext& frameContext);
    // Everything from the first timestamp to the end of the tonemap pass,
    // shared by all three modes. updateUniforms() must have run for `frame`.
    void recordFrameCommands(VkCommandBuffer cmd, FrameResources& frame,
                             const FrameContext& frameContext, VkFramebuffer tonemapFramebuffer);
    // Waits for the frame's own fence, gathers its timestamps and fills its
    // uniforms; then wraps `target` in a framebuffer. Image and embedded modes.
    VkFramebuffer beginTargetFrame(FrameResources& frame, const FrameContext& frameContext,
                                   const TargetImage& target, const char* call);
    void requireNoSwapchain(const char* call) const;
    VkFormat  targetFormat() const;
    ColorMode targetColorMode() const;
    float     targetAspectRatio() const;
    // One instanced draw per primitive, over all opaque objects. `textured`
    // binds each batch's material set as it goes; the shadow pass passes false,
    // because it shades nothing and its pipeline layout has no set 1 - and
    // binding one there with the scene layout would be worse than wasteful.
    // The two layouts define set 0 differently, so a bind made with one
    // invalidates the other's set 0, and the very next shadow draw would have
    // nothing valid bound at binding 0.
    // `draws` is one of the culled lists below, built from scene_.opaqueBatches.
    void recordOpaque(VkCommandBuffer cmd, bool textured, const std::vector<DrawBatch>& draws);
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
    void recordShadowTransmittance(VkCommandBuffer cmd, const std::vector<DrawBatch>& draws);
    // Frustum culling, once per frame after the instances are published: fills
    // the draw lists the passes record from. With Config::frustumCulling off
    // they hold every instance, in the same batches.
    void cullFrame(const FrameContext& frameContext, const ShadowUniforms& shadow);
    std::vector<DrawBatch>              cameraOpaqueDraws_;
    // One list per shadow pass: every view without multiview, one with it.
    std::vector<std::vector<DrawBatch>> shadowOpaqueDraws_;
    std::vector<std::vector<DrawBatch>> shadowTransmittanceDraws_;
    // Indexed by transparent draw slot, as transparentOrder_ is.
    std::vector<uint8_t>                transparentSlotVisible_;
    std::vector<Sphere>                 opaqueSpheres_;
    std::vector<Sphere>                 shadowCasterSpheres_;
    std::vector<uint8_t>                visibleScratch_;
    CullStats                           cullStats_;
    // Builds the mip chains the softened lookup samples. Only when frosting is
    // active; a sharp shadow never reads above level 0.
    void generateShadowMips(VkCommandBuffer cmd, FrameResources& frame);
    // Downscales the resolved opaque scene into the backdrop and mips it.
    void updateBackdrop(VkCommandBuffer cmd);
    // Fullscreen triangle: linear HDR in, display-encoded colour out. The
    // pipeline is tonemapPipeline_, or tonemapDofPipeline_ when depth of field
    // runs this frame and the composite has to happen here too.
    void recordTonemap(VkCommandBuffer cmd, FrameResources& frame, VkFramebuffer framebuffer,
                       VkPipeline pipeline);
    // One fullscreen triangle into `framebuffer`, with the scene layout's set 0.
    void recordFullscreen(VkCommandBuffer cmd, FrameResources& frame, VkRenderPass pass,
                          VkFramebuffer framebuffer, VkExtent2D extent, VkPipeline pipeline);
    // The five half-resolution passes, between the scene and the tonemap.
    void recordDof(VkCommandBuffer cmd, FrameResources& frame);
    void recordScreenshotCopy(VkCommandBuffer cmd, uint32_t imageIndex);
    void writeScreenshotFile();

    std::unique_ptr<ShaderCatalog> shaders_;

    const Device&  device_;
    // Null for a renderer that draws into caller images.
    Swapchain*     swapchain_ = nullptr;
    // Read only when swapchain_ is null.
    RenderTarget   target_;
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
    // Turns the finished linear HDR image into whatever the swapchain (or the
    // render target) wants. The only pass that touches the output image.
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
    OverlayRecorder  overlay_;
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
