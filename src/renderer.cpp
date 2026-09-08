#include "renderer.hpp"

#include <algorithm>
#include <cmath>
#include <array>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <numeric>
#include <iostream>
#include <map>

namespace vsd {
namespace {

// Cube face order matches the Vulkan cubemap layer order: +X -X +Y -Y +Z -Z.
// The up vectors below are the ones that make a *non* Y-flipped projection land
// each face's texels exactly where the cubemap sampler expects them.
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

// Techniques are looked up by name; each entry point declares its membership
// with [[technique(...)]] in the shader (see src/shader_catalog.hpp). Only
// these names are hardcoded - the stage wiring follows from the annotations.
constexpr const char* kSceneTechnique           = "scene";
constexpr const char* kDepthTechnique           = "depth";
constexpr const char* kRefractTechnique         = "sceneRefract";
constexpr const char* kTonemapTechnique         = "tonemap";
constexpr const char* kShadowTechnique          = "shadow";
constexpr const char* kShadowMultiviewTechnique = "shadowMultiview";
constexpr const char* kShadowXmitTechnique          = "shadowXmit";
constexpr const char* kShadowXmitMultiviewTechnique = "shadowXmitMultiview";
// The same casters, additionally writing the scatter channel.
constexpr const char* kShadowXmitFrostTechnique          = "shadowXmitFrost";
constexpr const char* kShadowXmitFrostMultiviewTechnique = "shadowXmitFrostMultiview";

constexpr VkShaderStageFlags kGraphicsStages =
    VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;

// All six cube faces in one pass.
// One bit per view: kLightCount lights x six faces, rendered together.
constexpr uint32_t kAllFacesViewMask = (1u << (kLightCount * 6)) - 1u;
static_assert(kLightCount * 6 <= 32, "the multiview mask is 32 bits wide");

VkSampleCountFlagBits toSampleCount(uint32_t samples) {
    switch (samples) {
        case 8: return VK_SAMPLE_COUNT_8_BIT;
        case 4: return VK_SAMPLE_COUNT_4_BIT;
        case 2: return VK_SAMPLE_COUNT_2_BIT;
        default: return VK_SAMPLE_COUNT_1_BIT;
    }
}

bool fileExists(const std::string& path) {
    std::ifstream file(path);
    return file.good();
}

// Shaders are compiled into the build tree; the baked-in path is the normal
// case, the others make a copied-around binary still work.
std::string shaderDirectory() {
    std::vector<std::string> candidates;
    if (const char* fromEnv = std::getenv("VSD_SHADER_DIR")) candidates.emplace_back(fromEnv);
#ifdef SHADER_BUILD_DIR
    candidates.emplace_back(SHADER_BUILD_DIR);
#endif
    candidates.emplace_back("shaders");
    candidates.emplace_back("build/shaders");

    for (const std::string& dir : candidates) {
        if (fileExists(dir + "/demo.spv")) return dir;
    }
    throw std::runtime_error(
        "could not locate compiled shaders (demo.spv). Build the 'shaders' target, "
        "or point VSD_SHADER_DIR at the directory holding the .spv files.");
}

// Bytes per texel of the swapchain formats this renderer can select. The
// screenshot path sizes its readback buffer from this rather than assuming
// four: an scRGB HDR swapchain is R16G16B16A16_SFLOAT, and copying it into a
// four-byte-per-texel buffer overruns the allocation by exactly a factor of two.
uint32_t swapchainBytesPerTexel(VkFormat format) {
    switch (format) {
        case VK_FORMAT_R16G16B16A16_SFLOAT: return 8;
        default:                            return 4;
    }
}

// IEEE half to float. Only the screenshot decoder needs it, and only for an
// scRGB capture, so a small conversion beats pulling in a dependency.
float halfToFloat(uint16_t half) {
    const uint32_t sign     = static_cast<uint32_t>(half & 0x8000u) << 16;
    const uint32_t exponent = (half >> 10) & 0x1fu;
    const uint32_t mantissa = half & 0x3ffu;

    uint32_t bits = 0;
    if (exponent == 0) {
        // Zero or subnormal: normalise by hand.
        if (mantissa != 0) {
            uint32_t e = 1;
            uint32_t m = mantissa;
            while ((m & 0x400u) == 0) {
                m <<= 1;
                ++e;
            }
            bits = sign | ((127 - 15 - e + 1) << 23) | ((m & 0x3ffu) << 13);
        } else {
            bits = sign;
        }
    } else if (exponent == 0x1f) {
        bits = sign | 0x7f800000u | (mantissa << 13);  // inf / NaN
    } else {
        bits = sign | ((exponent + (127 - 15)) << 23) | (mantissa << 13);
    }

    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

void transitionImageLayout(VkCommandBuffer cmd, VkImage image, VkImageLayout oldLayout,
                           VkImageLayout newLayout, VkAccessFlags srcAccess,
                           VkAccessFlags dstAccess, VkPipelineStageFlags srcStage,
                           VkPipelineStageFlags dstStage, uint32_t levelCount = 1,
                           uint32_t baseLevel = 0) {
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.oldLayout                   = oldLayout;
    barrier.newLayout                   = newLayout;
    barrier.srcQueueFamilyIndex         = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex         = VK_QUEUE_FAMILY_IGNORED;
    barrier.image                       = image;
    barrier.srcAccessMask               = srcAccess;
    barrier.dstAccessMask               = dstAccess;
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.baseMipLevel = baseLevel;
    barrier.subresourceRange.levelCount = levelCount;
    barrier.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

}  // namespace

Renderer::Renderer(const Device& device, Swapchain& swapchain, const Config& config,
                   SceneData scene, ExtentProvider extentProvider)
    : device_(device),
      swapchain_(swapchain),
      config_(config),
      extentProvider_(std::move(extentProvider)),
      scene_(std::move(scene)) {
    // The multiview variant of the module is only usable where the device
    // supports the feature, since OpCapability MultiView is module-wide.
    const bool deviceHasMultiview = device_.multiviewSupported() &&
                                    device_.maxMultiviewViewCount() >= kShadowViewCount;
    shaders_ = std::make_unique<ShaderCatalog>(
        device_, shaderDirectory() + (deviceHasMultiview ? "/demo.spv" : "/demo_single.spv"));

    // Stage-aware: a module missing the multiview vertex entry point still
    // registers the technique name through the shared fragment stage.
    useMultiview_ = config_.multiview && deviceHasMultiview &&
                    shaders_->hasTechnique(kShadowMultiviewTechnique, kGraphicsStages);
    useDepthPrepass_ =
        config_.depthPrepass && shaders_->hasTechnique(kDepthTechnique, VK_SHADER_STAGE_VERTEX_BIT);
    timestampsEnabled_ = device_.timestampsSupported() && device_.timestampPeriodNs() > 0.0f;
    if (config_.multiview && !useMultiview_) {
        std::cerr << "note: multiview unavailable, falling back to one pass per cube face\n";
    }
    pickFormats();
    createRenderPasses();
    createShadowResources();
    createDescriptors();
    createPipelines();
    createSceneBuffers();
    createFrameResources();
    createSwapchainDependents();
}

Renderer::~Renderer() {
    device_.waitIdle();
    VkDevice dev = device_.handle();

    destroySwapchainDependents();

    for (VkSemaphore semaphore : renderFinished_) vkDestroySemaphore(dev, semaphore, nullptr);
    renderFinished_.clear();

    for (FrameResources& frame : frames_) {
        if (frame.timestampPool) vkDestroyQueryPool(dev, frame.timestampPool, nullptr);
        if (frame.imageAvailable) vkDestroySemaphore(dev, frame.imageAvailable, nullptr);
        if (frame.inFlight) vkDestroyFence(dev, frame.inFlight, nullptr);
        device_.destroyBuffer(frame.uniforms);
        device_.destroyBuffer(frame.lightMarker);
        device_.destroyBuffer(frame.shadowUniforms);
        device_.destroyBuffer(frame.transparentInstances);

        for (VkFramebuffer framebuffer : frame.shadow.framebuffers) {
            if (framebuffer) vkDestroyFramebuffer(dev, framebuffer, nullptr);
        }
        if (frame.shadow.layeredFramebuffer) {
            vkDestroyFramebuffer(dev, frame.shadow.layeredFramebuffer, nullptr);
        }
        for (VkImageView view : frame.shadow.faceViews) {
            if (view) vkDestroyImageView(dev, view, nullptr);
        }
        if (frame.shadow.colorArrayView) {
            vkDestroyImageView(dev, frame.shadow.colorArrayView, nullptr);
        }
        if (frame.shadow.cubeView) vkDestroyImageView(dev, frame.shadow.cubeView, nullptr);
        for (VkImageView view : frame.shadow.scatterFaceViews) {
            if (view) vkDestroyImageView(dev, view, nullptr);
        }
        if (frame.shadow.scatterArrayView) {
            vkDestroyImageView(dev, frame.shadow.scatterArrayView, nullptr);
        }
        if (frame.shadow.scatterCubeView) {
            vkDestroyImageView(dev, frame.shadow.scatterCubeView, nullptr);
        }
        device_.destroyImage(frame.shadow.scatter);
        device_.destroyImage(frame.shadow.color);
        device_.destroyImage(frame.shadow.depth);
    }

    device_.destroyBuffer(screenshotBuffer_);
    device_.destroyBuffer(vertexBuffer_);
    device_.destroyBuffer(indexBuffer_);
    device_.destroyBuffer(opaqueInstanceBuffer_);
    device_.destroyBuffer(transparentShadowInstanceBuffer_);

    if (scenePipeline_) vkDestroyPipeline(dev, scenePipeline_, nullptr);
    if (depthPipeline_) vkDestroyPipeline(dev, depthPipeline_, nullptr);
    if (transparentPipeline_) vkDestroyPipeline(dev, transparentPipeline_, nullptr);
    if (shadowTransmittancePipeline_) {
        vkDestroyPipeline(dev, shadowTransmittancePipeline_, nullptr);
    }
    if (tonemapPipeline_) vkDestroyPipeline(dev, tonemapPipeline_, nullptr);
    if (refractPipeline_) vkDestroyPipeline(dev, refractPipeline_, nullptr);
    if (shadowPipeline_) vkDestroyPipeline(dev, shadowPipeline_, nullptr);
    if (backdropSampler_) vkDestroySampler(dev, backdropSampler_, nullptr);
    if (hdrSampler_) vkDestroySampler(dev, hdrSampler_, nullptr);
    if (scenePipelineLayout_) vkDestroyPipelineLayout(dev, scenePipelineLayout_, nullptr);
    if (shadowPipelineLayout_) vkDestroyPipelineLayout(dev, shadowPipelineLayout_, nullptr);
    if (descriptorPool_) vkDestroyDescriptorPool(dev, descriptorPool_, nullptr);
    if (descriptorSetLayout_) vkDestroyDescriptorSetLayout(dev, descriptorSetLayout_, nullptr);
    if (shadowDescriptorSetLayout_) {
        vkDestroyDescriptorSetLayout(dev, shadowDescriptorSetLayout_, nullptr);
    }
    if (shadowSampler_) vkDestroySampler(dev, shadowSampler_, nullptr);
    if (tonemapRenderPass_) vkDestroyRenderPass(dev, tonemapRenderPass_, nullptr);
    if (refractRenderPass_) vkDestroyRenderPass(dev, refractRenderPass_, nullptr);
    if (sceneRenderPass_) vkDestroyRenderPass(dev, sceneRenderPass_, nullptr);
    if (shadowRenderPass_) vkDestroyRenderPass(dev, shadowRenderPass_, nullptr);
}

void Renderer::pickFormats() {
    const VkSampleCountFlagBits requested = toSampleCount(config_.msaaSamples);
    const VkSampleCountFlagBits supported = device_.maxUsableSampleCount();
    msaaSamples_ = static_cast<VkSampleCountFlagBits>(std::min<uint32_t>(requested, supported));
    if (msaaSamples_ != requested) {
        std::cerr << "note: " << config_.msaaSamples << "x MSAA unsupported, using "
                  << static_cast<uint32_t>(msaaSamples_) << "x\n";
    }

    // Half float is plenty of range for a tonemapped-at-the-end pipeline and
    // half the bandwidth of R32G32B32A32. Blending has to work on it, because
    // the transparent pass now composites here.
    hdrFormat_ = device_.findSupportedFormat(
        {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT},
        VK_IMAGE_TILING_OPTIMAL,
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT);

    depthFormat_ = device_.findSupportedFormat(
        {VK_FORMAT_D32_SFLOAT, VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT},
        VK_IMAGE_TILING_OPTIMAL, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT);

    // The cube stores a radial distance, so one float channel is enough - but
    // when the scene has transparent casters, three more carry the per-channel
    // transmittance those casters accumulate, so a coloured pane tints what it
    // lets through instead of just dimming it. That doubles the cube to 8 bytes
    // per texel and drops the distance to half precision, so opaque-only scenes
    // keep the single wide R32 channel and pay neither.
    useTransmittance_ = config_.transparentShadows && !scene_.transparentInstances.empty();
    if (useTransmittance_ &&
        !shaders_->hasTechnique(useMultiview_ ? kShadowXmitMultiviewTechnique
                                              : kShadowXmitTechnique,
                                kGraphicsStages)) {
        std::cerr << "note: shader module has no transparent-shadow technique, "
                     "transparent objects will not cast shadows\n";
        useTransmittance_ = false;
    }
    if (useTransmittance_) {
        try {
            shadowColorFormat_ = device_.findSupportedFormat(
                {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT},
                VK_IMAGE_TILING_OPTIMAL,
                VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                    VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT |
                    VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT);
        } catch (const std::exception&) {
            std::cerr << "note: no blendable four-channel shadow format, transparent "
                         "objects will not cast shadows\n";
            useTransmittance_ = false;
        }
    }
    // Frosting is a second, MAX-blended channel: the transmittance product and
    // the widest scatter need different blend ops, and Vulkan picks the op per
    // attachment, so they cannot share one image. R8_UNORM is plenty for a
    // 0..1 blur factor and costs a quarter of what the tint cube does.
    // Below roughly the PCF kernel the softened lookup is NARROWER than the
    // sharp tap it replaces, so it hardens the shadow edge and rings instead of
    // blurring it - worse than not softening at all. The knob has no meaningful
    // range down there, so clamp into it rather than let it invert; 0 or less
    // means "off", which is what --no-shadow-softening already says.
    const float minFrostRadius = 2.0f * config_.pcfTexelRadius;
    if (config_.shadowSoftening && config_.frostTexelRadius <= 0.0f) {
        config_.shadowSoftening = false;
    } else if (config_.frostTexelRadius < minFrostRadius) {
        std::cerr << "note: --frost-radius " << config_.frostTexelRadius
                  << " is narrower than the PCF kernel, clamping to " << minFrostRadius
                  << "\n";
        config_.frostTexelRadius = minFrostRadius;
    }

    useScatter_ = useTransmittance_ && config_.shadowSoftening &&
                  std::any_of(scene_.transparentInstances.begin(),
                              scene_.transparentInstances.end(),
                              [](const TransparentInstance& instance) {
                                  return instance.data.blur > 0.0f;
                              });
    if (useScatter_ &&
        !shaders_->hasTechnique(useMultiview_ ? kShadowXmitFrostMultiviewTechnique
                                              : kShadowXmitFrostTechnique,
                                kGraphicsStages)) {
        std::cerr << "note: shader module has no frosted-caster technique, frosted "
                     "objects will cast sharp-edged shadows\n";
        useScatter_ = false;
    }
    if (useScatter_ && !device_.independentBlendSupported()) {
        // The scatter attachment blends with MAX while the transmittance one
        // multiplies, and that needs per-attachment blend state.
        std::cerr << "note: independentBlend unsupported, frosted objects will cast "
                     "sharp-edged shadows\n";
        useScatter_ = false;
    }
    if (useScatter_) {
        try {
            shadowScatterFormat_ = device_.findSupportedFormat(
                {VK_FORMAT_R8_UNORM, VK_FORMAT_R16_SFLOAT, VK_FORMAT_R32_SFLOAT},
                VK_IMAGE_TILING_OPTIMAL,
                VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                    VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT |
                    VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT);
        } catch (const std::exception&) {
            std::cerr << "note: no blendable single-channel scatter format, frosted "
                         "objects will cast sharp-edged shadows\n";
            useScatter_ = false;
        }
    }

    // Refraction needs the opaque colour as a texture, which means splitting
    // the scene pass in two so the transparent half can sample the first half's
    // output. Only worth it when something is actually frosted.
    useRefraction_ = config_.refraction &&
                     std::any_of(scene_.transparentInstances.begin(),
                                 scene_.transparentInstances.end(),
                                 [](const TransparentInstance& instance) {
                                     return instance.data.blur > 0.0f;
                                 });
    if (useRefraction_ && !shaders_->hasTechnique(kRefractTechnique, kGraphicsStages)) {
        std::cerr << "note: shader module has no refraction technique, frosted objects "
                     "will be seen through sharply\n";
        useRefraction_ = false;
    }
    // The backdrop used to be blitted out of the swapchain image, which needed
    // that image to be a legal transfer source. It now comes from the renderer's
    // own HDR resolve target instead, so there is nothing to check - and the
    // backdrop is linear HDR, which is the right space to composite from.

    // The softened lookup reads a mip, not a wider tap loop: twenty discrete
    // taps at a large radius do not blur, they stamp twenty shifted copies of
    // the caster, and the ghosting is plainly visible. A mip chain is a real
    // low-pass, and one trilinear fetch replaces the whole widened loop.
    shadowMipLevels_ =
        useScatter_ ? std::min(kMaxShadowMipLevels,
                               Device::mipLevelsFor({config_.shadowSize, config_.shadowSize}))
                    : 1u;

    if (!useTransmittance_) {
        shadowColorFormat_ = device_.findSupportedFormat(
            {VK_FORMAT_R32_SFLOAT, VK_FORMAT_R16_SFLOAT},
            VK_IMAGE_TILING_OPTIMAL,
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT);
    }
}

void Renderer::createRenderPasses() {
    const bool multisampled = msaaSamples_ != VK_SAMPLE_COUNT_1_BIT;

    // ---------------------------------------------------------------- scene
    //
    // The scene renders into a floating-point target, never into the swapchain
    // image: lighting, fog and above all the transparent blend all happen in
    // linear HDR, and a single tonemap pass at the end turns the result into
    // whatever the display wants. Tonemapping per fragment - as this used to -
    // meant transparent surfaces were blended against ALREADY-COMPRESSED colour,
    // which is simply the wrong space to composite in.
    //
    // With refraction the scene is drawn in two passes over the same colour and
    // depth attachments: opaque first, then - once that colour has been copied
    // into the backdrop - the transparent surfaces that need to sample it. The
    // second pass therefore LOADs what the first STOREd, which on a tile-based
    // GPU is a real flush; it happens only in scenes that have a frosted
    // material.
    auto buildScenePass = [&](bool secondHalf) {
        const bool split = useRefraction_;
        // Whichever attachment the tonemap pass will sample: the resolve target
        // under MSAA, otherwise the colour attachment itself.
        const bool lastHalf = split == secondHalf;

        // Where that attachment has to be left. The backdrop blit reads it
        // between the halves; the tonemap pass samples it after the last one.
        const VkImageLayout sampledFinalLayout =
            lastHalf ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                     : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        const VkImageLayout sampledInitialLayout =
            secondHalf ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;

        std::vector<VkAttachmentDescription> attachments;

        VkAttachmentDescription color{};
        color.format         = hdrFormat_;
        color.samples        = msaaSamples_;
        color.loadOp         = secondHalf ? VK_ATTACHMENT_LOAD_OP_LOAD
                                          : VK_ATTACHMENT_LOAD_OP_CLEAR;
        color.stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;

        if (multisampled) {
            // Multisampled colour is resolved away, so it only has to survive
            // when a second pass still has to draw into it.
            color.storeOp       = (split && !secondHalf) ? VK_ATTACHMENT_STORE_OP_STORE
                                                         : VK_ATTACHMENT_STORE_OP_DONT_CARE;
            color.initialLayout = secondHalf ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                                             : VK_IMAGE_LAYOUT_UNDEFINED;
            color.finalLayout   = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        } else {
            // Attachment 0 IS the image the tonemap pass will sample.
            color.storeOp       = VK_ATTACHMENT_STORE_OP_STORE;
            color.initialLayout = sampledInitialLayout;
            color.finalLayout   = sampledFinalLayout;
        }
        attachments.push_back(color);

        VkAttachmentDescription depth{};
        depth.format         = depthFormat_;
        depth.samples        = msaaSamples_;
        depth.loadOp         = secondHalf ? VK_ATTACHMENT_LOAD_OP_LOAD
                                          : VK_ATTACHMENT_LOAD_OP_CLEAR;
        // Transparent surfaces still depth-test against opaque geometry, so the
        // split has to carry depth across too.
        depth.storeOp        = (split && !secondHalf) ? VK_ATTACHMENT_STORE_OP_STORE
                                                      : VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.initialLayout  = secondHalf ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
                                          : VK_IMAGE_LAYOUT_UNDEFINED;
        depth.finalLayout    = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        attachments.push_back(depth);

        if (multisampled) {
            VkAttachmentDescription resolve{};
            resolve.format         = hdrFormat_;
            resolve.samples        = VK_SAMPLE_COUNT_1_BIT;
            resolve.loadOp         = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            resolve.storeOp        = VK_ATTACHMENT_STORE_OP_STORE;
            resolve.stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            resolve.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            resolve.initialLayout  = sampledInitialLayout;
            resolve.finalLayout    = sampledFinalLayout;
            attachments.push_back(resolve);
        }

        VkAttachmentReference colorRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkAttachmentReference depthRef{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
        VkAttachmentReference resolveRef{2, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};

        // With a prepass the depth-only subpass runs first, so that the shading
        // subpass can reject occluded fragments before running the (expensive)
        // PCF loop. Keeping both in one render pass matters on tile-based GPUs:
        // the depth buffer stays in tile memory instead of round-tripping to RAM.
        // The prepass belongs to the opaque half; the transparent half has no
        // depth to lay down.
        std::vector<VkSubpassDescription> subpasses;
        if (useDepthPrepass_ && !secondHalf) {
            VkSubpassDescription depthOnly{};
            depthOnly.pipelineBindPoint       = VK_PIPELINE_BIND_POINT_GRAPHICS;
            depthOnly.colorAttachmentCount    = 0;
            depthOnly.pDepthStencilAttachment = &depthRef;
            subpasses.push_back(depthOnly);
        }

        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint       = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount    = 1;
        subpass.pColorAttachments       = &colorRef;
        subpass.pDepthStencilAttachment = &depthRef;
        if (multisampled) subpass.pResolveAttachments = &resolveRef;
        subpasses.push_back(subpass);

        std::vector<VkSubpassDependency> dependencies(2);
        // Wait for the previous frame's tonemap read - or, in the second half,
        // for the first half's colour and depth writes - before touching either.
        dependencies[0].srcSubpass    = VK_SUBPASS_EXTERNAL;
        dependencies[0].dstSubpass    = 0;
        dependencies[0].srcStageMask  = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                        VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        dependencies[0].dstStageMask  = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
        // Unconditional, and load-bearing. hdrResolve_, colorTarget_ and
        // depthTarget_ are single images shared by every frame in flight, and
        // nothing fences frame N against frame N-1 for them - so this is the
        // only thing ordering the next frame's clear and layout transition
        // against the previous frame's attachment writes. The stage masks alone
        // give an execution dependency; a write-after-write needs the access
        // bits too, or the transition is undefined. The shadow pass already
        // gets this right for the same reason, six faces sharing one depth
        // image; the scene pass did not until synchronization validation - off
        // unless asked for - was turned on and said so.
        dependencies[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT |
                                        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        dependencies[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                        (secondHalf
                                             ? VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                                   VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT
                                             : 0);
        // The shadow cubemap written earlier this frame is sampled here - and in
        // the second half, so is the backdrop.
        dependencies[1].srcSubpass    = VK_SUBPASS_EXTERNAL;
        dependencies[1].dstSubpass    = 0;
        dependencies[1].srcStageMask  = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                        VK_PIPELINE_STAGE_TRANSFER_BIT;
        dependencies[1].dstStageMask  = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        dependencies[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                        VK_ACCESS_TRANSFER_WRITE_BIT;
        dependencies[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

        if (subpasses.size() == 2) {
            // dependencies[0] targets subpass 0, which under a prepass is
            // depth-only - so the colour attachment's first use, in subpass 1,
            // would have no external dependency covering its transition at all.
            VkSubpassDependency colorReady{};
            colorReady.srcSubpass    = VK_SUBPASS_EXTERNAL;
            colorReady.dstSubpass    = 1;
            colorReady.srcStageMask  = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                       VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            colorReady.dstStageMask  = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            colorReady.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                       VK_ACCESS_SHADER_READ_BIT;
            colorReady.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                       VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
            dependencies.push_back(colorReady);

            // The shading subpass must see the depth the prepass wrote.
            VkSubpassDependency depthReady{};
            depthReady.srcSubpass      = 0;
            depthReady.dstSubpass      = 1;
            depthReady.srcStageMask    = VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
            depthReady.dstStageMask    = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
            depthReady.srcAccessMask   = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            depthReady.dstAccessMask   = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
            depthReady.dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;
            dependencies.push_back(depthReady);
        }
        // What comes after: the backdrop blit between the halves, or the tonemap
        // pass that samples the finished HDR image.
        VkSubpassDependency after{};
        after.srcSubpass    = static_cast<uint32_t>(subpasses.size() - 1);
        after.dstSubpass    = VK_SUBPASS_EXTERNAL;
        after.srcStageMask  = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        after.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        if (lastHalf) {
            after.dstStageMask  = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            after.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        } else {
            after.dstStageMask  = VK_PIPELINE_STAGE_TRANSFER_BIT;
            after.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        }
        dependencies.push_back(after);

        VkRenderPassCreateInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        info.attachmentCount = static_cast<uint32_t>(attachments.size());
        info.pAttachments    = attachments.data();
        info.subpassCount    = static_cast<uint32_t>(subpasses.size());
        info.pSubpasses      = subpasses.data();
        info.dependencyCount = static_cast<uint32_t>(dependencies.size());
        info.pDependencies   = dependencies.data();

        VkRenderPass pass = VK_NULL_HANDLE;
        VK_CHECK(vkCreateRenderPass(device_.handle(), &info, nullptr, &pass));
        return pass;
    };

    sceneRenderPass_ = buildScenePass(false);
    if (useRefraction_) refractRenderPass_ = buildScenePass(true);

    // -------------------------------------------------------------- tonemap
    // One fullscreen triangle turning the linear HDR image into whatever the
    // swapchain's colour space wants. This is the only pass that knows the
    // swapchain format exists.
    {
        VkAttachmentDescription present{};
        present.format         = swapchain_.imageFormat();
        present.samples        = VK_SAMPLE_COUNT_1_BIT;
        present.loadOp         = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        present.storeOp        = VK_ATTACHMENT_STORE_OP_STORE;
        present.stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        present.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        present.initialLayout  = VK_IMAGE_LAYOUT_UNDEFINED;
        present.finalLayout    = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

        VkAttachmentReference presentRef{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};

        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint    = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments    = &presentRef;

        std::array<VkSubpassDependency, 2> dependencies{};
        // Do not overwrite an image still being presented.
        dependencies[0].srcSubpass    = VK_SUBPASS_EXTERNAL;
        dependencies[0].dstSubpass    = 0;
        dependencies[0].srcStageMask  = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dependencies[0].dstStageMask  = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dependencies[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        // ...and do not read the HDR image before the scene finished writing it.
        dependencies[1].srcSubpass    = VK_SUBPASS_EXTERNAL;
        dependencies[1].dstSubpass    = 0;
        dependencies[1].srcStageMask  = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dependencies[1].dstStageMask  = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        dependencies[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        dependencies[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

        VkRenderPassCreateInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        info.attachmentCount = 1;
        info.pAttachments    = &present;
        info.subpassCount    = 1;
        info.pSubpasses      = &subpass;
        info.dependencyCount = static_cast<uint32_t>(dependencies.size());
        info.pDependencies   = dependencies.data();
        VK_CHECK(vkCreateRenderPass(device_.handle(), &info, nullptr, &tonemapRenderPass_));
    }

    // --------------------------------------------------------------- shadow
    std::array<VkAttachmentDescription, 2> shadowAttachments{};
    shadowAttachments[0].format         = shadowColorFormat_;
    shadowAttachments[0].samples        = VK_SAMPLE_COUNT_1_BIT;
    shadowAttachments[0].loadOp         = VK_ATTACHMENT_LOAD_OP_CLEAR;
    shadowAttachments[0].storeOp        = VK_ATTACHMENT_STORE_OP_STORE;
    shadowAttachments[0].stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    shadowAttachments[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    shadowAttachments[0].initialLayout  = VK_IMAGE_LAYOUT_UNDEFINED;
    shadowAttachments[0].finalLayout    = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    shadowAttachments[1].format         = depthFormat_;
    shadowAttachments[1].samples        = VK_SAMPLE_COUNT_1_BIT;
    shadowAttachments[1].loadOp         = VK_ATTACHMENT_LOAD_OP_CLEAR;
    shadowAttachments[1].storeOp        = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    shadowAttachments[1].stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    shadowAttachments[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    shadowAttachments[1].initialLayout  = VK_IMAGE_LAYOUT_UNDEFINED;
    shadowAttachments[1].finalLayout    = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    // The scatter channel rides as a second colour attachment of the same pass,
    // so frosted casters write both in the draw they were already doing.
    std::vector<VkAttachmentDescription> shadowAttachmentList(shadowAttachments.begin(),
                                                              shadowAttachments.end());
    if (useScatter_) {
        VkAttachmentDescription scatter = shadowAttachments[0];
        scatter.format = shadowScatterFormat_;
        shadowAttachmentList.push_back(scatter);
        // Depth must stay last in the reference indices, so swap the order:
        // colour 0, colour 2, depth 1 is legal - references carry the index.
    }

    std::array<VkAttachmentReference, 2> shadowColorRefs{
        VkAttachmentReference{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
        VkAttachmentReference{2, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}};
    VkAttachmentReference shadowDepthRef{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};

    VkSubpassDescription shadowSubpass{};
    shadowSubpass.pipelineBindPoint       = VK_PIPELINE_BIND_POINT_GRAPHICS;
    shadowSubpass.colorAttachmentCount    = useScatter_ ? 2u : 1u;
    shadowSubpass.pColorAttachments       = shadowColorRefs.data();
    shadowSubpass.pDepthStencilAttachment = &shadowDepthRef;

    std::array<VkSubpassDependency, 2> shadowDependencies{};
    // Two hazards to cover here:
    //  - the cube must not be overwritten while a previous frame still samples it;
    //  - all six faces share one depth image, so face N+1's clear has to wait
    //    for face N's depth writes.
    shadowDependencies[0].srcSubpass   = VK_SUBPASS_EXTERNAL;
    shadowDependencies[0].dstSubpass   = 0;
    shadowDependencies[0].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                         VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    shadowDependencies[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                         VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    shadowDependencies[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT |
                                          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    shadowDependencies[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    // Make the written face visible to the scene pass's sampler.
    shadowDependencies[1].srcSubpass    = 0;
    shadowDependencies[1].dstSubpass    = VK_SUBPASS_EXTERNAL;
    shadowDependencies[1].srcStageMask  = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    shadowDependencies[1].dstStageMask  = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    shadowDependencies[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    shadowDependencies[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

    // With multiview the single subpass is broadcast to all six views, so one
    // begin/draw replaces six. Correlating the views tells the driver they can
    // be rendered together.
    const uint32_t viewMask        = kAllFacesViewMask;
    const uint32_t correlationMask = kAllFacesViewMask;
    VkRenderPassMultiviewCreateInfo multiviewInfo{
        VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO};
    multiviewInfo.subpassCount         = 1;
    multiviewInfo.pViewMasks           = &viewMask;
    multiviewInfo.correlationMaskCount = 1;
    multiviewInfo.pCorrelationMasks    = &correlationMask;

    VkRenderPassCreateInfo shadowInfo{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    if (useMultiview_) shadowInfo.pNext = &multiviewInfo;
    shadowInfo.attachmentCount = static_cast<uint32_t>(shadowAttachmentList.size());
    shadowInfo.pAttachments    = shadowAttachmentList.data();
    shadowInfo.subpassCount    = 1;
    shadowInfo.pSubpasses      = &shadowSubpass;
    shadowInfo.dependencyCount = static_cast<uint32_t>(shadowDependencies.size());
    shadowInfo.pDependencies   = shadowDependencies.data();
    VK_CHECK(vkCreateRenderPass(device_.handle(), &shadowInfo, nullptr, &shadowRenderPass_));
}

void Renderer::createShadowResources() {
    const VkExtent2D extent{config_.shadowSize, config_.shadowSize};
    // Linear filtering across the distance map is cheap extra smoothing on top
    // of the PCF kernel, but it is not guaranteed for float formats. This one
    // sampler serves both cubes, so it may only ask for linear if BOTH formats
    // allow it.
    auto filtersLinearly = [this](VkFormat format) {
        return format == VK_FORMAT_UNDEFINED ||
               device_.formatSupports(format, VK_IMAGE_TILING_OPTIMAL,
                                      VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT);
    };
    const bool canFilterLinearly =
        filtersLinearly(shadowColorFormat_) && filtersLinearly(shadowScatterFormat_);
    const VkFilter filter = canFilterLinearly ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;

    VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.magFilter    = filter;
    samplerInfo.minFilter    = filter;
    // LINEAR between levels, so a fractional scatter LOD does not step - but
    // under the SAME guard as min/mag, not unconditionally. Vulkan requires the
    // linear-filter format feature for MIPMAP_MODE_LINEAR whatever the image's
    // level count (VUID-vkCmdDraw-mipmapMode-04770), so leaving this LINEAR on
    // a device without it is invalid usage even where nothing is interpolated.
    samplerInfo.mipmapMode   = canFilterLinearly ? VK_SAMPLER_MIPMAP_MODE_LINEAR
                                                 : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.borderColor  = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    samplerInfo.maxLod       = static_cast<float>(shadowMipLevels_);
    VK_CHECK(vkCreateSampler(device_.handle(), &samplerInfo, nullptr, &shadowSampler_));

    // The backdrop's own sampler: trilinear, so a fractional frosting LOD does
    // not step, and clamped so a surface at the screen edge does not wrap.
    VkSamplerCreateInfo backdropSamplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    backdropSamplerInfo.magFilter    = VK_FILTER_LINEAR;
    backdropSamplerInfo.minFilter    = VK_FILTER_LINEAR;
    backdropSamplerInfo.mipmapMode   = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    backdropSamplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    backdropSamplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    backdropSamplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    backdropSamplerInfo.maxLod       = VK_LOD_CLAMP_NONE;
    VK_CHECK(vkCreateSampler(device_.handle(), &backdropSamplerInfo, nullptr,
                             &backdropSampler_));

    // The tonemap pass reads the HDR image one texel per pixel, so NEAREST is
    // exact - and it avoids asking a float format for a filter it need not
    // support.
    VkSamplerCreateInfo hdrSamplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    hdrSamplerInfo.magFilter    = VK_FILTER_NEAREST;
    hdrSamplerInfo.minFilter    = VK_FILTER_NEAREST;
    hdrSamplerInfo.mipmapMode   = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    hdrSamplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    hdrSamplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    hdrSamplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VK_CHECK(vkCreateSampler(device_.handle(), &hdrSamplerInfo, nullptr, &hdrSampler_));

    for (FrameResources& frame : frames_) {
        // The blit chain that builds the mips needs both transfer usages, but
        // only a mipped image has a chain to build.
        VkImageUsageFlags cubeUsage =
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        if (shadowMipLevels_ > 1) {
            cubeUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        }

        frame.shadow.color = device_.createImage(
            extent, shadowColorFormat_, VK_IMAGE_TILING_OPTIMAL, cubeUsage,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, kShadowViewCount, VK_SAMPLE_COUNT_1_BIT,
            VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT, shadowMipLevels_);

        // Multiview gives every view its own depth slice, so the depth image
        // needs six layers there; the per-face path reuses a single one.
        const uint32_t depthLayers = useMultiview_ ? kShadowViewCount : 1;
        frame.shadow.depth = device_.createImage(
            extent, depthFormat_, VK_IMAGE_TILING_OPTIMAL,
            VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, depthLayers);
        frame.shadow.depth.view = device_.createImageView(
            frame.shadow.depth.handle, depthFormat_, VK_IMAGE_ASPECT_DEPTH_BIT,
            useMultiview_ ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D, 0,
            depthLayers);

        // A cube view, for sampling in the scene pass.
        frame.shadow.cubeView = device_.createImageView(
            frame.shadow.color.handle, shadowColorFormat_, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, 0, kShadowViewCount, 0, shadowMipLevels_);

        if (useScatter_) {
            frame.shadow.scatter = device_.createImage(
                extent, shadowScatterFormat_, VK_IMAGE_TILING_OPTIMAL, cubeUsage,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, kShadowViewCount, VK_SAMPLE_COUNT_1_BIT,
                VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT, shadowMipLevels_);
            // Mipped for the same reason, and it does double duty: a coarse
            // level is already the dilation, so "is there frosting near here"
            // costs one fetch instead of a ring of MAX taps.
            frame.shadow.scatterCubeView = device_.createImageView(
                frame.shadow.scatter.handle, shadowScatterFormat_, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, 0, kShadowViewCount, 0, shadowMipLevels_);
        }

        if (useMultiview_) {
            // One layered framebuffer covering all six faces. Note layers must
            // be 1: the view mask, not this field, drives the layer count.
            frame.shadow.colorArrayView = device_.createImageView(
                frame.shadow.color.handle, shadowColorFormat_, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_VIEW_TYPE_2D_ARRAY, 0, kShadowViewCount);

            std::vector<VkImageView> views{frame.shadow.colorArrayView,
                                           frame.shadow.depth.view};
            if (useScatter_) {
                frame.shadow.scatterArrayView = device_.createImageView(
                    frame.shadow.scatter.handle, shadowScatterFormat_,
                    VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_VIEW_TYPE_2D_ARRAY, 0,
                    kShadowViewCount);
                views.push_back(frame.shadow.scatterArrayView);
            }
            VkFramebufferCreateInfo info{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
            info.renderPass      = shadowRenderPass_;
            info.attachmentCount = static_cast<uint32_t>(views.size());
            info.pAttachments    = views.data();
            info.width           = extent.width;
            info.height          = extent.height;
            info.layers          = 1;
            VK_CHECK(vkCreateFramebuffer(device_.handle(), &info, nullptr,
                                         &frame.shadow.layeredFramebuffer));
        } else {
            // Six single-layer 2D views, one framebuffer each.
            for (uint32_t face = 0; face < kShadowViewCount; ++face) {
                frame.shadow.faceViews[face] = device_.createImageView(
                    frame.shadow.color.handle, shadowColorFormat_, VK_IMAGE_ASPECT_COLOR_BIT,
                    VK_IMAGE_VIEW_TYPE_2D, face, 1);

                std::vector<VkImageView> views{frame.shadow.faceViews[face],
                                               frame.shadow.depth.view};
                if (useScatter_) {
                    frame.shadow.scatterFaceViews[face] = device_.createImageView(
                        frame.shadow.scatter.handle, shadowScatterFormat_,
                        VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_VIEW_TYPE_2D, face, 1);
                    views.push_back(frame.shadow.scatterFaceViews[face]);
                }
                VkFramebufferCreateInfo info{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
                info.renderPass      = shadowRenderPass_;
                info.attachmentCount = static_cast<uint32_t>(views.size());
                info.pAttachments    = views.data();
                info.width           = extent.width;
                info.height          = extent.height;
                info.layers          = 1;
                VK_CHECK(vkCreateFramebuffer(device_.handle(), &info, nullptr,
                                             &frame.shadow.framebuffers[face]));
            }
        }
    }
}

// The techniques that share one pipeline layout, and therefore one descriptor
// set layout. Naming them here rather than listing bindings is the whole point:
// what each technique needs comes from the compiled module.
const std::vector<std::string>& Renderer::sceneSetTechniques() {
    static const std::vector<std::string> techniques{kSceneTechnique, kDepthTechnique,
                                                    kRefractTechnique, kTonemapTechnique};
    return techniques;
}

const std::vector<std::string>& Renderer::shadowSetTechniques() {
    static const std::vector<std::string> techniques{
        kShadowTechnique, kShadowMultiviewTechnique,
        kShadowXmitTechnique, kShadowXmitMultiviewTechnique,
        kShadowXmitFrostTechnique, kShadowXmitFrostMultiviewTechnique};
    return techniques;
}

void Renderer::createDescriptors() {
    // Both layouts are whatever their techniques actually reach: the scene set
    // comes out as the uniform block plus the shadow cube, the shadow set as
    // the six face matrices at binding 2. Neither list is written down twice.
    const std::vector<VkDescriptorSetLayoutBinding> sceneBindings =
        shaders_->descriptorBindingsFor(sceneSetTechniques());
    const std::vector<VkDescriptorSetLayoutBinding> shadowBindings =
        shaders_->descriptorBindingsFor(shadowSetTechniques());

    VkDescriptorSetLayoutCreateInfo layoutInfo{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layoutInfo.bindingCount = static_cast<uint32_t>(sceneBindings.size());
    layoutInfo.pBindings    = sceneBindings.data();
    VK_CHECK(vkCreateDescriptorSetLayout(device_.handle(), &layoutInfo, nullptr,
                                         &descriptorSetLayout_));

    VkDescriptorSetLayoutCreateInfo shadowLayoutInfo{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    shadowLayoutInfo.bindingCount = static_cast<uint32_t>(shadowBindings.size());
    shadowLayoutInfo.pBindings    = shadowBindings.data();
    VK_CHECK(vkCreateDescriptorSetLayout(device_.handle(), &shadowLayoutInfo, nullptr,
                                         &shadowDescriptorSetLayout_));

    // Pool sizes follow from the layouts for the same reason: adding a binding
    // to a shader should not also mean remembering to widen the pool.
    std::map<VkDescriptorType, uint32_t> counts;
    for (const auto* set : {&sceneBindings, &shadowBindings}) {
        for (const VkDescriptorSetLayoutBinding& binding : *set) {
            counts[binding.descriptorType] += binding.descriptorCount * kFramesInFlight;
        }
    }

    std::vector<VkDescriptorPoolSize> poolSizes;
    poolSizes.reserve(counts.size());
    for (const auto& [type, count] : counts) poolSizes.push_back({type, count});

    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.maxSets       = kFramesInFlight * 2;
    poolInfo.poolSizeCount = static_cast<uint32_t>(poolSizes.size());
    poolInfo.pPoolSizes    = poolSizes.data();
    VK_CHECK(vkCreateDescriptorPool(device_.handle(), &poolInfo, nullptr, &descriptorPool_));
}

void Renderer::createPipelines() {
    // ------------------------------------------------------ pipeline layouts
    VkPipelineLayoutCreateInfo sceneLayoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    sceneLayoutInfo.setLayoutCount = 1;
    sceneLayoutInfo.pSetLayouts    = &descriptorSetLayout_;
    VK_CHECK(vkCreatePipelineLayout(device_.handle(), &sceneLayoutInfo, nullptr,
                                    &scenePipelineLayout_));

    // Which stages read the push block comes from the module; its size cannot,
    // because that is the C++ struct's business.
    VkPushConstantRange pushRange{};
    shadowPushStages_    = shaders_->pushConstantStagesFor(shadowSetTechniques());
    pushRange.stageFlags = shadowPushStages_;
    pushRange.offset     = 0;
    pushRange.size       = sizeof(ShadowPushConstants);

    VkPipelineLayoutCreateInfo shadowLayoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    shadowLayoutInfo.setLayoutCount         = 1;
    shadowLayoutInfo.pSetLayouts            = &shadowDescriptorSetLayout_;
    shadowLayoutInfo.pushConstantRangeCount = 1;
    shadowLayoutInfo.pPushConstantRanges    = &pushRange;
    VK_CHECK(vkCreatePipelineLayout(device_.handle(), &shadowLayoutInfo, nullptr,
                                    &shadowPipelineLayout_));

    // ------------------------------------------------------- shared pipeline state
    // Each pipeline reads the locations its own vertex entry point declares.
    const auto declaredAttributes = allVertexAttributeDescriptions();
    const auto sceneAttributes =
        shaders_->vertexAttributesFor(kSceneTechnique, declaredAttributes);
    const auto positionOnlyAttributes = shaders_->vertexAttributesFor(
        useMultiview_ ? kShadowMultiviewTechnique : kShadowTechnique, declaredAttributes);

    VkPipelineInputAssemblyStateCreateInfo inputAssembly{
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo viewportState{
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewportState.viewportCount = 1;
    viewportState.scissorCount  = 1;

    const std::array<VkDynamicState, 2> dynamicStates{VK_DYNAMIC_STATE_VIEWPORT,
                                                      VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamicState{
        VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamicState.dynamicStateCount = static_cast<uint32_t>(dynamicStates.size());
    dynamicState.pDynamicStates    = dynamicStates.data();

    VkPipelineDepthStencilStateCreateInfo depthStencil{
        VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depthStencil.depthTestEnable  = VK_TRUE;
    depthStencil.depthWriteEnable = VK_TRUE;
    depthStencil.depthCompareOp   = VK_COMPARE_OP_LESS;
    depthStencil.maxDepthBounds   = 1.0f;

    // With a prepass the depth buffer is already final, so the shading pass
    // tests equal-or-nearer and stops writing: each visible fragment is shaded
    // once, and occluded ones are rejected before the PCF loop runs.
    VkPipelineDepthStencilStateCreateInfo sceneDepthStencil = depthStencil;
    if (useDepthPrepass_) {
        sceneDepthStencil.depthWriteEnable = VK_FALSE;
        sceneDepthStencil.depthCompareOp   = VK_COMPARE_OP_LESS_OR_EQUAL;
    }

    // ------------------------------------------------------------ scene pipeline
    VkPipelineVertexInputStateCreateInfo sceneVertexInput{
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    const auto sceneBindings = vertexBindingsFor(sceneAttributes);
    sceneVertexInput.vertexBindingDescriptionCount =
        static_cast<uint32_t>(sceneBindings.size());
    sceneVertexInput.pVertexBindingDescriptions      = sceneBindings.data();
    sceneVertexInput.vertexAttributeDescriptionCount =
        static_cast<uint32_t>(sceneAttributes.size());
    sceneVertexInput.pVertexAttributeDescriptions = sceneAttributes.data();

    VkPipelineRasterizationStateCreateInfo sceneRaster{
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    sceneRaster.polygonMode = VK_POLYGON_MODE_FILL;
    sceneRaster.cullMode    = VK_CULL_MODE_BACK_BIT;
    // Cube faces are wound CCW when seen from outside. Camera::projection flips
    // clip-space Y, and Vulkan's framebuffer Y already points down; the two
    // cancel, so outward faces still count as counter-clockwise here.
    sceneRaster.frontFace   = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    sceneRaster.lineWidth   = 1.0f;

    VkPipelineMultisampleStateCreateInfo sceneMultisample{
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    sceneMultisample.rasterizationSamples = msaaSamples_;

    VkPipelineColorBlendAttachmentState sceneBlendAttachment{};
    sceneBlendAttachment.colorWriteMask =
        VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
        VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

    VkPipelineColorBlendStateCreateInfo sceneBlend{
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    sceneBlend.attachmentCount = 1;
    sceneBlend.pAttachments    = &sceneBlendAttachment;

    const std::vector<VkPipelineShaderStageCreateInfo> sceneStages =
        shaders_->stagesFor(kSceneTechnique, kGraphicsStages);

    VkGraphicsPipelineCreateInfo sceneInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    sceneInfo.stageCount          = static_cast<uint32_t>(sceneStages.size());
    sceneInfo.pStages             = sceneStages.data();
    sceneInfo.pVertexInputState   = &sceneVertexInput;
    sceneInfo.pInputAssemblyState = &inputAssembly;
    sceneInfo.pViewportState      = &viewportState;
    sceneInfo.pRasterizationState = &sceneRaster;
    sceneInfo.pMultisampleState   = &sceneMultisample;
    sceneInfo.pDepthStencilState  = &sceneDepthStencil;
    sceneInfo.pColorBlendState    = &sceneBlend;
    sceneInfo.pDynamicState       = &dynamicState;
    sceneInfo.layout              = scenePipelineLayout_;
    sceneInfo.renderPass          = sceneRenderPass_;
    sceneInfo.subpass             = useDepthPrepass_ ? 1u : 0u;
    VK_CHECK(vkCreateGraphicsPipelines(device_.handle(), VK_NULL_HANDLE, 1, &sceneInfo,
                                       nullptr, &scenePipeline_));

    // ----------------------------------------------------------- shadow pipeline
    VkPipelineVertexInputStateCreateInfo shadowVertexInput{
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    const auto shadowBindings = vertexBindingsFor(positionOnlyAttributes);
    shadowVertexInput.vertexBindingDescriptionCount =
        static_cast<uint32_t>(shadowBindings.size());
    shadowVertexInput.pVertexBindingDescriptions = shadowBindings.data();
    shadowVertexInput.vertexAttributeDescriptionCount =
        static_cast<uint32_t>(positionOnlyAttributes.size());
    shadowVertexInput.pVertexAttributeDescriptions = positionOnlyAttributes.data();

    VkPipelineRasterizationStateCreateInfo shadowRaster{
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    shadowRaster.polygonMode = VK_POLYGON_MODE_FILL;
    // No culling: the cube faces are rendered with an unflipped projection, and
    // the depth test alone picks the surface nearest the light.
    shadowRaster.cullMode  = VK_CULL_MODE_NONE;
    shadowRaster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    shadowRaster.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo shadowMultisample{
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    shadowMultisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    std::array<VkPipelineColorBlendAttachmentState, 2> shadowBlendAttachments{};
    // Load-bearing: shadowFragmentMain returns a scalar, so widening this mask
    // would leave the transmittance channels undefined rather than 1.0.
    shadowBlendAttachments[0].colorWriteMask = VK_COLOR_COMPONENT_R_BIT;
    // Opaque casters are not frosted and the shader writes nothing here, so the
    // mask is empty and the scatter attachment keeps its cleared 0.
    shadowBlendAttachments[1].colorWriteMask = 0;

    VkPipelineColorBlendStateCreateInfo shadowBlend{
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    shadowBlend.attachmentCount = useScatter_ ? 2u : 1u;
    shadowBlend.pAttachments    = shadowBlendAttachments.data();

    // Switching the shadow pass to multiview is now a change of technique name.
    const std::vector<VkPipelineShaderStageCreateInfo> shadowStages = shaders_->stagesFor(
        useMultiview_ ? kShadowMultiviewTechnique : kShadowTechnique, kGraphicsStages);

    VkGraphicsPipelineCreateInfo shadowInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    shadowInfo.stageCount          = static_cast<uint32_t>(shadowStages.size());
    shadowInfo.pStages             = shadowStages.data();
    shadowInfo.pVertexInputState   = &shadowVertexInput;
    shadowInfo.pInputAssemblyState = &inputAssembly;
    shadowInfo.pViewportState      = &viewportState;
    shadowInfo.pRasterizationState = &shadowRaster;
    shadowInfo.pMultisampleState   = &shadowMultisample;
    shadowInfo.pDepthStencilState  = &depthStencil;
    shadowInfo.pColorBlendState    = &shadowBlend;
    shadowInfo.pDynamicState       = &dynamicState;
    shadowInfo.layout              = shadowPipelineLayout_;
    shadowInfo.renderPass          = shadowRenderPass_;
    shadowInfo.subpass             = 0;
    VK_CHECK(vkCreateGraphicsPipelines(device_.handle(), VK_NULL_HANDLE, 1, &shadowInfo,
                                       nullptr, &shadowPipeline_));


    // -------------------------------------------------- transmittance pipeline
    if (useTransmittance_) {
        // Every piece of state below is a fresh local. Copying shadowInfo and
        // patching it would alias the opaque pipeline's raster/depth/blend
        // structs through their pointers and change both pipelines at once.
        // Frosted or not, both techniques share shadowXmitVertexMain - but ask
        // for the one actually being built, so they may diverge later.
        const std::string xmitTechnique =
            useScatter_ ? (useMultiview_ ? kShadowXmitFrostMultiviewTechnique
                                         : kShadowXmitFrostTechnique)
                        : (useMultiview_ ? kShadowXmitMultiviewTechnique
                                         : kShadowXmitTechnique);
        const auto xmitAttributes =
            shaders_->vertexAttributesFor(xmitTechnique, declaredAttributes);

        VkPipelineVertexInputStateCreateInfo xmitVertexInput{
            VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        const auto xmitBindings = vertexBindingsFor(xmitAttributes);
        xmitVertexInput.vertexBindingDescriptionCount =
            static_cast<uint32_t>(xmitBindings.size());
        xmitVertexInput.pVertexBindingDescriptions = xmitBindings.data();
        xmitVertexInput.vertexAttributeDescriptionCount =
            static_cast<uint32_t>(xmitAttributes.size());
        xmitVertexInput.pVertexAttributeDescriptions = xmitAttributes.data();

        VkPipelineRasterizationStateCreateInfo xmitRaster{
            VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        xmitRaster.polygonMode = VK_POLYGON_MODE_FILL;
        // One surface's worth of transmittance per closed object. CLOCKWISE,
        // not counter-clockwise: the cube-face projection is deliberately not
        // Y-flipped, so outward-wound faces reach the rasteriser the opposite
        // way round from the scene pass.
        xmitRaster.cullMode  = VK_CULL_MODE_BACK_BIT;
        xmitRaster.frontFace = VK_FRONT_FACE_CLOCKWISE;
        xmitRaster.lineWidth = 1.0f;

        VkPipelineMultisampleStateCreateInfo xmitMultisample{
            VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        xmitMultisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

        VkPipelineDepthStencilStateCreateInfo xmitDepth{
            VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        // Test against the opaque distance already laid down, so the product
        // covers only surfaces in front of it; never write, so casters do not
        // hide one another.
        xmitDepth.depthTestEnable  = VK_TRUE;
        xmitDepth.depthWriteEnable = VK_FALSE;
        xmitDepth.depthCompareOp   = VK_COMPARE_OP_LESS;
        xmitDepth.maxDepthBounds   = 1.0f;

        std::array<VkPipelineColorBlendAttachmentState, 2> xmitBlendAttachments{};
        VkPipelineColorBlendAttachmentState& xmitBlendAttachment = xmitBlendAttachments[0];
        // GBA ONLY. Letting R through would multiply the distance channel by the
        // shader's 0.0 and turn every covered texel into an occluder at zero
        // distance - a large hard black region, not a subtle artefact.
        xmitBlendAttachment.colorWriteMask = VK_COLOR_COMPONENT_G_BIT |
                                             VK_COLOR_COMPONENT_B_BIT |
                                             VK_COLOR_COMPONENT_A_BIT;
        xmitBlendAttachment.blendEnable         = VK_TRUE;
        xmitBlendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_ZERO;
        xmitBlendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_SRC_COLOR;
        xmitBlendAttachment.colorBlendOp        = VK_BLEND_OP_ADD;  // dst = dst * src
        // A is the blue channel now, not a spare: it needs the same
        // multiplicative rule as RGB, and Vulkan blends it through the separate
        // alpha factors. Leaving this at ONE (which merely preserved dst back
        // when A was unused) would drop blue out of the tint entirely.
        xmitBlendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        xmitBlendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        xmitBlendAttachment.alphaBlendOp        = VK_BLEND_OP_ADD;  // dst = dst * src

        // The scatter channel takes MAX, not a product: "how frosted is the
        // blurriest caster in front of this texel". MAX ignores the blend
        // factors entirely, and like the product it does not care about draw
        // order - which is what lets casters keep drawing unsorted.
        xmitBlendAttachments[1].colorWriteMask      = VK_COLOR_COMPONENT_R_BIT;
        xmitBlendAttachments[1].blendEnable         = VK_TRUE;
        xmitBlendAttachments[1].srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        xmitBlendAttachments[1].dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
        xmitBlendAttachments[1].colorBlendOp        = VK_BLEND_OP_MAX;
        xmitBlendAttachments[1].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        xmitBlendAttachments[1].dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        xmitBlendAttachments[1].alphaBlendOp        = VK_BLEND_OP_MAX;

        VkPipelineColorBlendStateCreateInfo xmitBlend{
            VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        xmitBlend.attachmentCount = useScatter_ ? 2u : 1u;
        xmitBlend.pAttachments    = xmitBlendAttachments.data();

        const std::vector<VkPipelineShaderStageCreateInfo> xmitStages =
            shaders_->stagesFor(xmitTechnique, kGraphicsStages);

        VkGraphicsPipelineCreateInfo xmitInfo{
            VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        xmitInfo.stageCount          = static_cast<uint32_t>(xmitStages.size());
        xmitInfo.pStages             = xmitStages.data();
        xmitInfo.pVertexInputState   = &xmitVertexInput;
        xmitInfo.pInputAssemblyState = &inputAssembly;
        xmitInfo.pViewportState      = &viewportState;
        xmitInfo.pRasterizationState = &xmitRaster;
        xmitInfo.pMultisampleState   = &xmitMultisample;
        xmitInfo.pDepthStencilState  = &xmitDepth;
        xmitInfo.pColorBlendState    = &xmitBlend;
        xmitInfo.pDynamicState       = &dynamicState;
        xmitInfo.layout              = shadowPipelineLayout_;
        xmitInfo.renderPass          = shadowRenderPass_;
        xmitInfo.subpass             = 0;
        VK_CHECK(vkCreateGraphicsPipelines(device_.handle(), VK_NULL_HANDLE, 1, &xmitInfo,
                                           nullptr, &shadowTransmittancePipeline_));
    }

    // ------------------------------------------------------ transparent pipeline
    if (!scene_.transparentInstances.empty()) {
        VkPipelineDepthStencilStateCreateInfo blendDepth = depthStencil;
        // Test against opaque geometry, but never write: blended surfaces must
        // not occlude each other, which is why they are sorted instead.
        blendDepth.depthWriteEnable = VK_FALSE;
        blendDepth.depthCompareOp   = VK_COMPARE_OP_LESS_OR_EQUAL;

        VkPipelineColorBlendAttachmentState blendAttachment = sceneBlendAttachment;
        blendAttachment.blendEnable         = VK_TRUE;
        blendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        blendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        blendAttachment.colorBlendOp        = VK_BLEND_OP_ADD;
        blendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        blendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        blendAttachment.alphaBlendOp        = VK_BLEND_OP_ADD;

        VkPipelineColorBlendStateCreateInfo blendState{
            VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        blendState.attachmentCount = 1;
        blendState.pAttachments    = &blendAttachment;

        VkGraphicsPipelineCreateInfo blendInfo = sceneInfo;
        blendInfo.pDepthStencilState = &blendDepth;
        blendInfo.pColorBlendState   = &blendState;
        if (useRefraction_) {
            // Transparent surfaces move to the second half of the split, whose
            // subpass structure differs from the first (no prepass), so this
            // pipeline has to be built against that pass rather than merely a
            // compatible one.
            blendInfo.renderPass = refractRenderPass_;
            blendInfo.subpass    = 0;
        }
        VK_CHECK(vkCreateGraphicsPipelines(device_.handle(), VK_NULL_HANDLE, 1, &blendInfo,
                                           nullptr, &transparentPipeline_));
    }

    // -------------------------------------------------------- refraction pipeline
    if (useRefraction_) {
        VkPipelineDepthStencilStateCreateInfo refractDepth = depthStencil;
        refractDepth.depthWriteEnable = VK_FALSE;
        refractDepth.depthCompareOp   = VK_COMPARE_OP_LESS_OR_EQUAL;

        // PREMULTIPLIED. The shader has already folded the surface and the
        // blurred backdrop together, so the blend's only job is to bring in the
        // sharp view through as dst - which is what keeps a full-resolution
        // sharp copy of the scene from being needed at all.
        VkPipelineColorBlendAttachmentState refractBlend = sceneBlendAttachment;
        refractBlend.blendEnable         = VK_TRUE;
        refractBlend.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        refractBlend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        refractBlend.colorBlendOp        = VK_BLEND_OP_ADD;
        refractBlend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        refractBlend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        refractBlend.alphaBlendOp        = VK_BLEND_OP_ADD;

        VkPipelineColorBlendStateCreateInfo refractBlendState{
            VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        refractBlendState.attachmentCount = 1;
        refractBlendState.pAttachments    = &refractBlend;

        // One attribute more than the scene technique - the frosting - and
        // reflection works that out from the entry point rather than from a
        // list here.
        const auto refractAttributes =
            shaders_->vertexAttributesFor(kRefractTechnique, declaredAttributes);
        VkPipelineVertexInputStateCreateInfo refractVertexInput{
            VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        const auto refractBindings = vertexBindingsFor(refractAttributes);
        refractVertexInput.vertexBindingDescriptionCount =
            static_cast<uint32_t>(refractBindings.size());
        refractVertexInput.pVertexBindingDescriptions = refractBindings.data();
        refractVertexInput.vertexAttributeDescriptionCount =
            static_cast<uint32_t>(refractAttributes.size());
        refractVertexInput.pVertexAttributeDescriptions = refractAttributes.data();

        const std::vector<VkPipelineShaderStageCreateInfo> refractStages =
            shaders_->stagesFor(kRefractTechnique, kGraphicsStages);

        VkGraphicsPipelineCreateInfo refractInfo = sceneInfo;
        refractInfo.stageCount         = static_cast<uint32_t>(refractStages.size());
        refractInfo.pStages            = refractStages.data();
        refractInfo.pVertexInputState  = &refractVertexInput;
        refractInfo.pDepthStencilState = &refractDepth;
        refractInfo.pColorBlendState   = &refractBlendState;
        refractInfo.renderPass         = refractRenderPass_;
        refractInfo.subpass            = 0;
        VK_CHECK(vkCreateGraphicsPipelines(device_.handle(), VK_NULL_HANDLE, 1, &refractInfo,
                                           nullptr, &refractPipeline_));
    }

    // ------------------------------------------------------------ tonemap pipeline
    {
        // Position only, from binding 0 - reflection says so, and
        // vertexBindingsFor then declares only the binding that reaches.
        const auto tonemapAttributes =
            shaders_->vertexAttributesFor(kTonemapTechnique, declaredAttributes);
        VkPipelineVertexInputStateCreateInfo tonemapVertexInput{
            VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        const auto tonemapBindings = vertexBindingsFor(tonemapAttributes);
        tonemapVertexInput.vertexBindingDescriptionCount =
            static_cast<uint32_t>(tonemapBindings.size());
        tonemapVertexInput.pVertexBindingDescriptions = tonemapBindings.data();
        tonemapVertexInput.vertexAttributeDescriptionCount =
            static_cast<uint32_t>(tonemapAttributes.size());
        tonemapVertexInput.pVertexAttributeDescriptions = tonemapAttributes.data();

        VkPipelineRasterizationStateCreateInfo tonemapRaster{
            VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        tonemapRaster.polygonMode = VK_POLYGON_MODE_FILL;
        tonemapRaster.cullMode    = VK_CULL_MODE_NONE;
        tonemapRaster.frontFace   = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        tonemapRaster.lineWidth   = 1.0f;

        // The swapchain image is never multisampled; the resolve already
        // happened at the end of the scene pass.
        VkPipelineMultisampleStateCreateInfo tonemapMultisample{
            VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        tonemapMultisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

        VkPipelineDepthStencilStateCreateInfo tonemapDepth{
            VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        tonemapDepth.maxDepthBounds = 1.0f;

        VkPipelineColorBlendAttachmentState tonemapBlendAttachment{};
        tonemapBlendAttachment.colorWriteMask =
            VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
            VK_COLOR_COMPONENT_A_BIT;

        VkPipelineColorBlendStateCreateInfo tonemapBlend{
            VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        tonemapBlend.attachmentCount = 1;
        tonemapBlend.pAttachments    = &tonemapBlendAttachment;

        const std::vector<VkPipelineShaderStageCreateInfo> tonemapStages =
            shaders_->stagesFor(kTonemapTechnique, kGraphicsStages);

        VkGraphicsPipelineCreateInfo tonemapInfo{
            VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        tonemapInfo.stageCount          = static_cast<uint32_t>(tonemapStages.size());
        tonemapInfo.pStages             = tonemapStages.data();
        tonemapInfo.pVertexInputState   = &tonemapVertexInput;
        tonemapInfo.pInputAssemblyState = &inputAssembly;
        tonemapInfo.pViewportState      = &viewportState;
        tonemapInfo.pRasterizationState = &tonemapRaster;
        tonemapInfo.pMultisampleState   = &tonemapMultisample;
        tonemapInfo.pDepthStencilState  = &tonemapDepth;
        tonemapInfo.pColorBlendState    = &tonemapBlend;
        tonemapInfo.pDynamicState       = &dynamicState;
        tonemapInfo.layout              = scenePipelineLayout_;
        tonemapInfo.renderPass          = tonemapRenderPass_;
        tonemapInfo.subpass             = 0;
        VK_CHECK(vkCreateGraphicsPipelines(device_.handle(), VK_NULL_HANDLE, 1, &tonemapInfo,
                                           nullptr, &tonemapPipeline_));
    }

    // ------------------------------------------------------------ depth prepass
    if (useDepthPrepass_) {
        // A technique with no fragment stage: nothing is written but depth, so
        // the pipeline needs no colour blend attachments at all.
        VkPipelineColorBlendStateCreateInfo depthBlend{
            VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        depthBlend.attachmentCount = 0;

        const std::vector<VkPipelineShaderStageCreateInfo> depthStages =
            shaders_->stagesFor(kDepthTechnique, VK_SHADER_STAGE_VERTEX_BIT);

        VkGraphicsPipelineCreateInfo depthInfo{
            VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        depthInfo.stageCount          = static_cast<uint32_t>(depthStages.size());
        depthInfo.pStages             = depthStages.data();
        // The depth technique shares the scene's vertex entry point, so it
        // must feed it the same vertex input.
        depthInfo.pVertexInputState   = &sceneVertexInput;
        depthInfo.pInputAssemblyState = &inputAssembly;
        depthInfo.pViewportState      = &viewportState;
        // Same culling as the scene pass, or the depths would not match.
        depthInfo.pRasterizationState = &sceneRaster;
        depthInfo.pMultisampleState   = &sceneMultisample;
        depthInfo.pDepthStencilState  = &depthStencil;  // test LESS, write on
        depthInfo.pColorBlendState    = &depthBlend;
        depthInfo.pDynamicState       = &dynamicState;
        depthInfo.layout              = scenePipelineLayout_;
        depthInfo.renderPass          = sceneRenderPass_;
        depthInfo.subpass             = 0;
        VK_CHECK(vkCreateGraphicsPipelines(device_.handle(), VK_NULL_HANDLE, 1, &depthInfo,
                                           nullptr, &depthPipeline_));
    }
}

uint32_t Renderer::triangleCount() const {
    uint32_t total = 0;
    for (const DrawBatch& batch : scene_.opaqueBatches) {
        total += scene_.triangleCountFor(batch.primitive) * batch.instanceCount;
    }
    for (const TransparentInstance& instance : scene_.transparentInstances) {
        total += scene_.triangleCountFor(instance.primitive);
    }
    return total + scene_.triangleCountFor(Primitive::Box);  // the light marker
}

void Renderer::createSceneBuffers() {
    // Every primitive's geometry shares one vertex/index buffer; each draw
    // selects its own range.
    vertexBuffer_ = device_.createDeviceLocalBuffer(
        scene_.vertices.data(), sizeof(Vertex) * scene_.vertices.size(),
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    indexBuffer_ = device_.createDeviceLocalBuffer(
        scene_.indices.data(), sizeof(uint32_t) * scene_.indices.size(),
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT);

    if (!scene_.opaqueInstances.empty()) {
        opaqueInstanceBuffer_ = device_.createDeviceLocalBuffer(
            scene_.opaqueInstances.data(),
            sizeof(InstanceData) * scene_.opaqueInstances.size(),
            VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    }
    if (!scene_.transparentShadowInstances.empty()) {
        transparentShadowInstanceBuffer_ = device_.createDeviceLocalBuffer(
            scene_.transparentShadowInstances.data(),
            sizeof(InstanceData) * scene_.transparentShadowInstances.size(),
            VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    }
    transparentOrder_.resize(scene_.transparentInstances.size());
}

void Renderer::createFrameResources() {
    std::array<VkCommandBuffer, kFramesInFlight> commandBuffers{};
    VkCommandBufferAllocateInfo allocInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    allocInfo.commandPool        = device_.commandPool();
    allocInfo.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = kFramesInFlight;
    VK_CHECK(vkAllocateCommandBuffers(device_.handle(), &allocInfo, commandBuffers.data()));

    std::array<VkDescriptorSetLayout, kFramesInFlight> layouts{};
    layouts.fill(descriptorSetLayout_);
    std::array<VkDescriptorSet, kFramesInFlight> descriptorSets{};
    VkDescriptorSetAllocateInfo setAlloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    setAlloc.descriptorPool     = descriptorPool_;
    setAlloc.descriptorSetCount = kFramesInFlight;
    setAlloc.pSetLayouts        = layouts.data();
    VK_CHECK(vkAllocateDescriptorSets(device_.handle(), &setAlloc, descriptorSets.data()));

    std::array<VkDescriptorSetLayout, kFramesInFlight> shadowLayouts{};
    shadowLayouts.fill(shadowDescriptorSetLayout_);
    std::array<VkDescriptorSet, kFramesInFlight> shadowSets{};
    VkDescriptorSetAllocateInfo shadowSetAlloc{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    shadowSetAlloc.descriptorPool     = descriptorPool_;
    shadowSetAlloc.descriptorSetCount = kFramesInFlight;
    shadowSetAlloc.pSetLayouts        = shadowLayouts.data();
    VK_CHECK(vkAllocateDescriptorSets(device_.handle(), &shadowSetAlloc, shadowSets.data()));

    VkSemaphoreCreateInfo semaphoreInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;

    for (uint32_t i = 0; i < kFramesInFlight; ++i) {
        FrameResources& frame     = frames_[i];
        frame.commandBuffer       = commandBuffers[i];
        frame.descriptorSet       = descriptorSets[i];
        frame.shadowDescriptorSet = shadowSets[i];

        if (timestampsEnabled_) {
            VkQueryPoolCreateInfo poolCreate{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            poolCreate.queryType  = VK_QUERY_TYPE_TIMESTAMP;
            poolCreate.queryCount = kTimestampCount;
            VK_CHECK(vkCreateQueryPool(device_.handle(), &poolCreate, nullptr,
                                       &frame.timestampPool));
        }

        VK_CHECK(vkCreateSemaphore(device_.handle(), &semaphoreInfo, nullptr,
                                   &frame.imageAvailable));
        VK_CHECK(vkCreateFence(device_.handle(), &fenceInfo, nullptr, &frame.inFlight));

        frame.uniforms = device_.createBuffer(
            sizeof(SceneUniforms), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, true);
        // The little cube drawn on the light itself; rewritten every frame.
        frame.lightMarker = device_.createBuffer(
            sizeof(InstanceData) * kLightCount, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, true);
        // Transparent instances are re-sorted against the camera every frame,
        // so they live in host-visible memory rather than being uploaded once.
        if (!scene_.transparentInstances.empty()) {
            frame.transparentInstances = device_.createBuffer(
                sizeof(InstanceData) * scene_.transparentInstances.size(),
                VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                true);
        }

        frame.shadowUniforms = device_.createBuffer(
            sizeof(ShadowUniforms), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, true);

        VkDescriptorBufferInfo bufferInfo{frame.uniforms.handle, 0, sizeof(SceneUniforms)};
        VkDescriptorImageInfo imageInfo{shadowSampler_, frame.shadow.cubeView,
                                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        // shadowFactor can sample the scatter cube, so the reflected layout
        // always has binding 4 and it always needs a valid image - even in a
        // scene with no frosted material, where ubo.frost.x is 0 and the sample
        // never happens. Point it at the shadow cube rather than allocate a
        // second one nothing will read.
        VkDescriptorImageInfo scatterInfo{
            shadowSampler_,
            useScatter_ ? frame.shadow.scatterCubeView : frame.shadow.cubeView,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorBufferInfo shadowBufferInfo{frame.shadowUniforms.handle, 0,
                                                sizeof(ShadowUniforms)};

        // Binding 3, the backdrop, is written in createSwapchainDependents()
        // instead: it is sized from the swapchain, so it does not exist yet and
        // is replaced on every resize.
        std::array<VkWriteDescriptorSet, 4> writes{};
        writes[0]                 = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[0].dstSet          = frame.descriptorSet;
        writes[0].dstBinding      = 0;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType  = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        writes[0].pBufferInfo     = &bufferInfo;
        writes[1]                 = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[1].dstSet          = frame.descriptorSet;
        writes[1].dstBinding      = 1;
        writes[1].descriptorCount = 1;
        writes[1].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[1].pImageInfo      = &imageInfo;
        writes[2]                 = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[2].dstSet          = frame.descriptorSet;
        writes[2].dstBinding      = 4;
        writes[2].descriptorCount = 1;
        writes[2].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[2].pImageInfo      = &scatterInfo;
        writes[3]                 = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[3].dstSet          = frame.shadowDescriptorSet;
        writes[3].dstBinding      = 2;
        writes[3].descriptorCount = 1;
        writes[3].descriptorType  = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        writes[3].pBufferInfo     = &shadowBufferInfo;

        vkUpdateDescriptorSets(device_.handle(), static_cast<uint32_t>(writes.size()),
                               writes.data(), 0, nullptr);
    }
}

void Renderer::createSwapchainDependents() {
    const VkExtent2D extent = swapchain_.extent();

    // The image the scene is composited into, and the one everything after it
    // samples. Under MSAA the two differ; without it they are the same image.
    VkImageUsageFlags resolveUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                     VK_IMAGE_USAGE_SAMPLED_BIT |
                                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    hdrResolve_ = device_.createImage(extent, hdrFormat_, VK_IMAGE_TILING_OPTIMAL,
                                      resolveUsage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    hdrResolve_.view = device_.createImageView(hdrResolve_.handle, hdrFormat_,
                                               VK_IMAGE_ASPECT_COLOR_BIT,
                                               VK_IMAGE_VIEW_TYPE_2D);

    if (msaaSamples_ != VK_SAMPLE_COUNT_1_BIT) {
        colorTarget_ = device_.createImage(
            extent, hdrFormat_, VK_IMAGE_TILING_OPTIMAL,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 1,
            msaaSamples_);
        colorTarget_.view =
            device_.createImageView(colorTarget_.handle, hdrFormat_,
                                    VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_VIEW_TYPE_2D);
    }

    depthTarget_ = device_.createImage(extent, depthFormat_, VK_IMAGE_TILING_OPTIMAL,
                                       VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 1, msaaSamples_);
    depthTarget_.view = device_.createImageView(depthTarget_.handle, depthFormat_,
                                                VK_IMAGE_ASPECT_DEPTH_BIT,
                                                VK_IMAGE_VIEW_TYPE_2D);

    // The backdrop: the opaque scene, small, and in the same linear HDR space
    // the transparent pass composites in. Nothing ever reads it sharp, so it
    // does not have to be sharp - which is what keeps a full screen-space copy
    // per frame affordable.
    backdropExtent_ = {std::max(1u, extent.width / kBackdropScale),
                       std::max(1u, extent.height / kBackdropScale)};
    backdropMipLevels_ =
        std::min(kMaxBackdropLod + 1, Device::mipLevelsFor(backdropExtent_));
    backdrop_ = device_.createImage(
        backdropExtent_, hdrFormat_, VK_IMAGE_TILING_OPTIMAL,
        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
            VK_IMAGE_USAGE_SAMPLED_BIT,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 1, VK_SAMPLE_COUNT_1_BIT, 0,
        backdropMipLevels_);
    backdrop_.view = device_.createImageView(
        backdrop_.handle, hdrFormat_, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_VIEW_TYPE_2D, 0, 1,
        0, backdropMipLevels_);

    {
        // Give both a defined layout up front: the backdrop's descriptor is
        // written whether or not refraction is on, and the tonemap pass samples
        // the HDR image on the very first frame.
        VkCommandBuffer setup = device_.beginOneTimeCommands();
        transitionImageLayout(setup, backdrop_.handle, VK_IMAGE_LAYOUT_UNDEFINED,
                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0,
                              VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                              VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, backdropMipLevels_);
        device_.endOneTimeCommands(setup);
    }

    auto buildSceneFramebuffer = [&](VkRenderPass pass) {
        std::vector<VkImageView> views;
        if (msaaSamples_ != VK_SAMPLE_COUNT_1_BIT) {
            views = {colorTarget_.view, depthTarget_.view, hdrResolve_.view};
        } else {
            views = {hdrResolve_.view, depthTarget_.view};
        }

        VkFramebufferCreateInfo info{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        info.renderPass      = pass;
        info.attachmentCount = static_cast<uint32_t>(views.size());
        info.pAttachments    = views.data();
        info.width           = extent.width;
        info.height          = extent.height;
        info.layers          = 1;
        VkFramebuffer framebuffer = VK_NULL_HANDLE;
        VK_CHECK(vkCreateFramebuffer(device_.handle(), &info, nullptr, &framebuffer));
        return framebuffer;
    };
    // Both halves draw into the same attachments; only the load and store ops
    // differ, and those live in the render pass, not the framebuffer.
    sceneFramebuffer_ = buildSceneFramebuffer(sceneRenderPass_);
    if (useRefraction_) refractFramebuffer_ = buildSceneFramebuffer(refractRenderPass_);

    tonemapFramebuffers_.resize(swapchain_.imageCount());
    for (uint32_t i = 0; i < swapchain_.imageCount(); ++i) {
        VkImageView             view = swapchain_.imageView(i);
        VkFramebufferCreateInfo info{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        info.renderPass      = tonemapRenderPass_;
        info.attachmentCount = 1;
        info.pAttachments    = &view;
        info.width           = extent.width;
        info.height          = extent.height;
        info.layers          = 1;
        VK_CHECK(vkCreateFramebuffer(device_.handle(), &info, nullptr,
                                     &tonemapFramebuffers_[i]));
    }

    // Point every frame at the images just created. This runs again after a
    // resize, when the old ones are gone and the sets would otherwise still
    // reference them - recreateSwapchain waits for idle first, so no in-flight
    // frame is reading them.
    VkDescriptorImageInfo backdropInfo{backdropSampler_, backdrop_.view,
                                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo hdrInfo{hdrSampler_, hdrResolve_.view,
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const bool hasBackdropBinding =
        shaders_->hasTechnique(kRefractTechnique, kGraphicsStages);
    const bool hasHdrBinding = shaders_->hasTechnique(kTonemapTechnique, kGraphicsStages);

    std::vector<VkWriteDescriptorSet> writes;
    for (FrameResources& frame : frames_) {
        if (!frame.descriptorSet) continue;  // first call: sets do not exist yet
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet          = frame.descriptorSet;
        write.descriptorCount = 1;
        write.descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        if (hasBackdropBinding) {
            write.dstBinding = 3;
            write.pImageInfo = &backdropInfo;
            writes.push_back(write);
        }
        if (hasHdrBinding) {
            write.dstBinding = 5;
            write.pImageInfo = &hdrInfo;
            writes.push_back(write);
        }
    }
    if (!writes.empty()) {
        vkUpdateDescriptorSets(device_.handle(), static_cast<uint32_t>(writes.size()),
                               writes.data(), 0, nullptr);
    }

    // Signalling "rendering finished" per frame in flight would be ambiguous
    // when the swapchain has more images than frames, so it is per image.
    VkSemaphoreCreateInfo semaphoreInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    renderFinished_.resize(swapchain_.imageCount());
    for (VkSemaphore& semaphore : renderFinished_) {
        VK_CHECK(vkCreateSemaphore(device_.handle(), &semaphoreInfo, nullptr, &semaphore));
    }
    imagesInFlight_.assign(swapchain_.imageCount(), VK_NULL_HANDLE);
}

void Renderer::destroySwapchainDependents() {
    VkDevice dev = device_.handle();
    if (sceneFramebuffer_) vkDestroyFramebuffer(dev, sceneFramebuffer_, nullptr);
    sceneFramebuffer_ = VK_NULL_HANDLE;
    if (refractFramebuffer_) vkDestroyFramebuffer(dev, refractFramebuffer_, nullptr);
    refractFramebuffer_ = VK_NULL_HANDLE;
    for (VkFramebuffer framebuffer : tonemapFramebuffers_) {
        vkDestroyFramebuffer(dev, framebuffer, nullptr);
    }
    tonemapFramebuffers_.clear();
    device_.destroyImage(backdrop_);

    for (VkSemaphore semaphore : renderFinished_) vkDestroySemaphore(dev, semaphore, nullptr);
    renderFinished_.clear();
    imagesInFlight_.clear();

    device_.destroyImage(colorTarget_);
    device_.destroyImage(hdrResolve_);
    device_.destroyImage(depthTarget_);
}

void Renderer::recreateSwapchain() {
    const VkExtent2D extent = extentProvider_();
    device_.waitIdle();
    destroySwapchainDependents();
    swapchain_.recreate(extent);
    createSwapchainDependents();
    // The readback buffer is sized for the old extent.
    device_.destroyBuffer(screenshotBuffer_);
    screenshotExtent_ = {0, 0};
}

namespace {
// Linear-space sky/fog colour; also used as the clear colour so the fogged
// horizon and the empty background meet seamlessly.
constexpr glm::vec3 kSkyColor{0.055f, 0.065f, 0.085f};
constexpr glm::vec3 kAmbientColor{0.42f, 0.52f, 0.72f};
constexpr float     kAmbientIntensity = 0.26f;
constexpr float     kFogDensity       = 0.0016f;
// Frosting reaches full softness at a quarter blur; past that only the radius
// grows. Ramping rather than switching keeps blur = 0.01 from jumping.
constexpr float     kFrostRampGain    = 4.0f;
// Must match kReferenceWhiteNits in shaders/demo.slang: the nits that the
// HDR10 encode calls display white, which the screenshot decoder undoes.
constexpr float     kReferenceWhiteNits = 200.0f;
constexpr float     kLightMarkerSize  = 0.9f;
}  // namespace

void Renderer::updateUniforms(FrameResources& frame, const FrameContext& frameContext) {
    SceneUniforms uniforms{};
    uniforms.view       = frameContext.view;
    uniforms.proj       = frameContext.proj;
    uniforms.cameraPos  = glm::vec4(frameContext.cameraPos, 1.0f);
    for (uint32_t light = 0; light < kLightCount; ++light) {
        const LightState& state = frameContext.lights[light];
        uniforms.lightPos[light]   = glm::vec4(state.position, config_.shadowFar);
        uniforms.lightColor[light] = glm::vec4(state.color, state.intensity);
    }
    uniforms.ambient    = glm::vec4(kAmbientColor, kAmbientIntensity);
    uniforms.fog        = glm::vec4(kSkyColor, kFogDensity);
    uniforms.params     = glm::vec4(
        config_.constBias, config_.normalBias,
        // One shadow texel spans 2*distance/size world units on a 90-degree face.
        config_.pcfTexelRadius * 2.0f / static_cast<float>(config_.shadowSize),
        // w enables the transmittance channels. At 0 the sampling maths
        // collapses to exactly what it was before tinting existed - which
        // matters, because a single-channel cube reads back GBA as (0, 0, 1)
        // and that must not reach the light. The result is the same value, not
        // the same bits: the accumulator is a float3 now and the compiler
        // reassociates it, which moves 2-4 pixels in 1.6M by one LSB.
        useTransmittance_ ? 1.0f : 0.0f);
    // x: how far the transmittance lookup spreads at full frosting, in shadow
    // texels - the shader turns it into a mip level. 0 switches the whole
    // scatter path off, including its sample of the scatter cube.
    // y: how quickly frosting takes over from the sharp tap, so a nearly-clear
    // material does not step.
    uniforms.frost = glm::vec4(useScatter_ ? config_.frostTexelRadius : 0.0f,
                               kFrostRampGain, 0.0f, 0.0f);
    const VkExtent2D extent = swapchain_.extent();
    uniforms.screen = glm::vec4(1.0f / static_cast<float>(extent.width),
                                1.0f / static_cast<float>(extent.height),
                                static_cast<float>(backdropMipLevels_ - 1),
                                useRefraction_ ? 1.0f : 0.0f);
    uniforms.tonemap = glm::vec4(config_.exposure,
                                 static_cast<float>(swapchain_.colorMode()), 0.0f, 0.0f);
    std::memcpy(frame.uniforms.mapped, &uniforms, sizeof(uniforms));

    // Six views per light. Deliberately *not* Y-flipped: with the up vectors in
    // kCubeFaces this is what makes rendered texels line up with the directions
    // the cubemap sampler will use.
    const glm::mat4 faceProjection =
        glm::perspective(glm::radians(90.0f), 1.0f, config_.shadowNear, config_.shadowFar);

    ShadowUniforms shadowUniforms{};
    for (uint32_t light = 0; light < kLightCount; ++light) {
        const glm::vec3 position = frameContext.lights[light].position;
        shadowUniforms.lightPos[light] = glm::vec4(position, config_.shadowFar);
        for (uint32_t face = 0; face < kCubeFaceCount; ++face) {
            shadowUniforms.faceViewProj[light * kCubeFaceCount + face] =
                faceProjection * glm::lookAt(position,
                                             position + kCubeFaces[face].direction,
                                             kCubeFaces[face].up);
        }
    }
    std::memcpy(frame.shadowUniforms.mapped, &shadowUniforms, sizeof(shadowUniforms));

    // Transparent surfaces are blended, so they must be drawn back to front.
    if (!scene_.transparentInstances.empty()) {
        std::iota(transparentOrder_.begin(), transparentOrder_.end(), 0u);
        const glm::vec3 eye = frameContext.cameraPos;
        std::sort(transparentOrder_.begin(), transparentOrder_.end(),
                  [&](uint32_t a, uint32_t b) {
                      const glm::vec3 da = scene_.transparentInstances[a].center - eye;
                      const glm::vec3 db = scene_.transparentInstances[b].center - eye;
                      return glm::dot(da, da) > glm::dot(db, db);  // farthest first
                  });

        auto* target = static_cast<InstanceData*>(frame.transparentInstances.mapped);
        for (size_t slot = 0; slot < transparentOrder_.size(); ++slot) {
            target[slot] = scene_.transparentInstances[transparentOrder_[slot]].data;
        }
    }

    // One little emissive cube sitting on each light, so a moving light is
    // visible rather than merely inferred from its shadows.
    std::array<InstanceData, kLightCount> markers{};
    for (uint32_t light = 0; light < kLightCount; ++light) {
        const LightState& state = frameContext.lights[light];
        markers[light].model =
            glm::scale(glm::translate(glm::mat4(1.0f), state.position),
                       glm::vec3(kLightMarkerSize));
        markers[light].color   = glm::vec4(state.color, 1.0f);
        markers[light].surface = glm::vec4(0.0f, 1.0f, 1.0f, 0.0f);  // z = emissive
    }
    std::memcpy(frame.lightMarker.mapped, markers.data(), sizeof(markers));
}

void Renderer::recordShadowPass(VkCommandBuffer cmd, FrameResources& frame,
                                const FrameContext& frameContext) {
    const float size = static_cast<float>(config_.shadowSize);

    std::array<VkClearValue, 3> clearStorage{};
    // R = 1.0 "no occluder here"; GBA = 1.0 "fully transmissive and untinted",
    // the identity for the multiplicative transmittance blend.
    clearStorage[0].color        = {{1.0f, 1.0f, 1.0f, 1.0f}};
    clearStorage[1].depthStencil = {1.0f, 0};
    // 0 = "nothing frosted in front of this texel", the identity for MAX.
    clearStorage[2].color        = {{0.0f, 0.0f, 0.0f, 0.0f}};
    const uint32_t clearCount = useScatter_ ? 3u : 2u;

    VkViewport viewport{0.0f, 0.0f, size, size, 0.0f, 1.0f};
    VkRect2D   scissor{{0, 0}, {config_.shadowSize, config_.shadowSize}};

    ShadowPushConstants push{};

    // Shared per-face setup; the face matrices already live in the shadow UBO.
    auto recordFace = [&](VkFramebuffer framebuffer, uint32_t viewIndex) {
        VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        begin.renderPass      = shadowRenderPass_;
        begin.framebuffer     = framebuffer;
        begin.renderArea      = scissor;
        begin.clearValueCount = clearCount;
        begin.pClearValues    = clearStorage.data();
        vkCmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);

        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowPipeline_);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowPipelineLayout_, 0,
                                1, &frame.shadowDescriptorSet, 0, nullptr);

        push.viewIndex = viewIndex;
        vkCmdPushConstants(cmd, shadowPipelineLayout_, shadowPushStages_, 0, sizeof(push),
                           &push);

        vkCmdBindIndexBuffer(cmd, indexBuffer_.handle, 0, VK_INDEX_TYPE_UINT32);
        // The light marker is excluded - it surrounds the light itself.
        recordOpaque(cmd);
        // Then transparent casters, which need the opaque distance and depth to
        // already be there.
        recordShadowTransmittance(cmd);

        vkCmdEndRenderPass(cmd);
    };

    if (useMultiview_) {
        // One begin/draw for every light's every face; the vertex shader reads
        // SV_ViewID to pick its matrix, so the push constant here is unused.
        recordFace(frame.shadow.layeredFramebuffer, 0);
    } else {
        for (uint32_t view = 0; view < kShadowViewCount; ++view) {
            recordFace(frame.shadow.framebuffers[view], view);
        }
    }

    // Every face is down; now the chain the softened lookup reads.
    generateShadowMips(cmd, frame);
}

void Renderer::recordOpaque(VkCommandBuffer cmd) {
    if (scene_.opaqueBatches.empty()) return;

    const VkBuffer     vertexBuffers[] = {vertexBuffer_.handle, opaqueInstanceBuffer_.handle};
    const VkDeviceSize offsets[]       = {0, 0};
    vkCmdBindVertexBuffers(cmd, 0, 2, vertexBuffers, offsets);

    // Instances were grouped by primitive when the scene was built, so each
    // primitive is one instanced draw over a contiguous run.
    for (const DrawBatch& batch : scene_.opaqueBatches) {
        const PrimitiveRange& range = scene_.ranges[static_cast<uint32_t>(batch.primitive)];
        vkCmdDrawIndexed(cmd, range.indexCount, batch.instanceCount, range.firstIndex,
                         range.vertexOffset, batch.firstInstance);
    }
}

void Renderer::recordLightMarker(VkCommandBuffer cmd, FrameResources& frame) {
    // Bind BOTH bindings rather than inheriting binding 0 from recordOpaque:
    // a scene with no opaque objects makes that draw return early, leaving
    // binding 0 unbound for this one. Self-contained is also simply correct.
    const VkBuffer     vertexBuffers[] = {vertexBuffer_.handle, frame.lightMarker.handle};
    const VkDeviceSize offsets[]       = {0, 0};
    vkCmdBindVertexBuffers(cmd, 0, 2, vertexBuffers, offsets);

    const PrimitiveRange& range = scene_.ranges[static_cast<uint32_t>(Primitive::Box)];
    vkCmdDrawIndexed(cmd, range.indexCount, kLightCount, range.firstIndex, range.vertexOffset,
                     0);
}

void Renderer::recordTransparent(VkCommandBuffer cmd, FrameResources& frame) {
    if (transparentOrder_.empty()) return;

    const VkBuffer     vertexBuffers[] = {vertexBuffer_.handle,
                                          frame.transparentInstances.handle};
    const VkDeviceSize offsets[]       = {0, 0};
    vkCmdBindVertexBuffers(cmd, 0, 2, vertexBuffers, offsets);

    // Blending is order-dependent, so these cannot be batched: one draw each,
    // in the back-to-front order computed for this frame.
    //
    // Clear glass keeps the original pipeline even in a scene that refracts.
    // Its sharp view through is the framebuffer's own dst, which the ordinary
    // blend already delivers exactly - so there is nothing for the refraction
    // path to add, and staying off it keeps clear glass bit-for-bit unchanged.
    VkPipeline bound = VK_NULL_HANDLE;
    for (uint32_t slot = 0; slot < transparentOrder_.size(); ++slot) {
        const TransparentInstance& instance =
            scene_.transparentInstances[transparentOrder_[slot]];

        VkPipeline wanted = (useRefraction_ && instance.data.blur > 0.0f)
                                ? refractPipeline_
                                : transparentPipeline_;
        if (wanted != bound) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, wanted);
            bound = wanted;
        }

        const PrimitiveRange& range = scene_.ranges[static_cast<uint32_t>(instance.primitive)];
        vkCmdDrawIndexed(cmd, range.indexCount, 1, range.firstIndex, range.vertexOffset, slot);
    }
}

void Renderer::recordShadowTransmittance(VkCommandBuffer cmd) {
    if (!shadowTransmittancePipeline_ || scene_.transparentShadowBatches.empty()) return;

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowTransmittancePipeline_);

    // Deliberately the primitive-grouped buffer, not the camera-sorted one the
    // scene pass uses: the transmittance blend multiplies, and multiplication
    // commutes, so casters need no ordering and batch into one draw each.
    const VkBuffer     vertexBuffers[] = {vertexBuffer_.handle,
                                          transparentShadowInstanceBuffer_.handle};
    const VkDeviceSize offsets[]       = {0, 0};
    vkCmdBindVertexBuffers(cmd, 0, 2, vertexBuffers, offsets);

    for (const DrawBatch& batch : scene_.transparentShadowBatches) {
        const PrimitiveRange& range = scene_.ranges[static_cast<uint32_t>(batch.primitive)];
        vkCmdDrawIndexed(cmd, range.indexCount, batch.instanceCount, range.firstIndex,
                         range.vertexOffset, batch.firstInstance);
    }
}

void Renderer::generateShadowMips(VkCommandBuffer cmd, FrameResources& frame) {
    if (shadowMipLevels_ <= 1) return;

    auto barrier = [&](VkImage image, uint32_t level, uint32_t levelCount,
                       VkImageLayout oldLayout, VkImageLayout newLayout,
                       VkAccessFlags srcAccess, VkAccessFlags dstAccess,
                       VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage) {
        VkImageMemoryBarrier info{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        info.oldLayout                       = oldLayout;
        info.newLayout                       = newLayout;
        info.srcQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
        info.dstQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
        info.image                           = image;
        info.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
        info.subresourceRange.baseMipLevel   = level;
        info.subresourceRange.levelCount     = levelCount;
        info.subresourceRange.baseArrayLayer = 0;
        info.subresourceRange.layerCount     = kShadowViewCount;
        info.srcAccessMask                   = srcAccess;
        info.dstAccessMask                   = dstAccess;
        vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &info);
    };

    const std::array<VkImage, 2> images{frame.shadow.color.handle,
                                        frame.shadow.scatter.handle};
    for (VkImage image : images) {
        if (image == VK_NULL_HANDLE) continue;

        // The render pass left level 0 readable; everything above it has never
        // been written and starts UNDEFINED.
        barrier(image, 0, 1, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT);
        barrier(image, 1, shadowMipLevels_ - 1, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

        int32_t width  = static_cast<int32_t>(config_.shadowSize);
        int32_t height = static_cast<int32_t>(config_.shadowSize);
        for (uint32_t level = 1; level < shadowMipLevels_; ++level) {
            const int32_t nextWidth  = std::max(1, width / 2);
            const int32_t nextHeight = std::max(1, height / 2);

            // Successive halving, so every level is a real average of the one
            // above. Downscaling straight from level 0 would be a 2x2 bilinear
            // fetch over a much larger footprint, which aliases rather than
            // filters.
            VkImageBlit blit{};
            blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 0, kShadowViewCount};
            blit.srcOffsets[1]  = {width, height, 1};
            blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, kShadowViewCount};
            blit.dstOffsets[1]  = {nextWidth, nextHeight, 1};
            vkCmdBlitImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);

            // This level is the next one's source.
            barrier(image, level, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT);

            width  = nextWidth;
            height = nextHeight;
        }

        barrier(image, 0, shadowMipLevels_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    }
}

void Renderer::updateBackdrop(VkCommandBuffer cmd) {
    if (!useRefraction_) return;

    // The opaque half left the HDR resolve in TRANSFER_SRC - it holds the
    // opaque scene in linear floating point, which is exactly what a frosted
    // surface looks through, and in the space the blend wants it in.
    VkImage          source = hdrResolve_.handle;
    const VkExtent2D extent = swapchain_.extent();

    transitionImageLayout(cmd, backdrop_.handle, VK_IMAGE_LAYOUT_UNDEFINED,
                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                          VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, backdropMipLevels_);

    int32_t width  = static_cast<int32_t>(backdropExtent_.width);
    int32_t height = static_cast<int32_t>(backdropExtent_.height);

    VkImageBlit down{};
    down.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    down.srcOffsets[1]  = {static_cast<int32_t>(extent.width),
                           static_cast<int32_t>(extent.height), 1};
    down.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    down.dstOffsets[1]  = {width, height, 1};
    vkCmdBlitImage(cmd, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, backdrop_.handle,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &down, VK_FILTER_LINEAR);

    // Then the chain, one exact halving at a time - the same reason the shadow
    // cubes are mipped rather than sampled with a wider tap loop.
    for (uint32_t level = 1; level < backdropMipLevels_; ++level) {
        transitionImageLayout(cmd, backdrop_.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              1, level - 1);

        const int32_t nextWidth  = std::max(1, width / 2);
        const int32_t nextHeight = std::max(1, height / 2);

        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 0, 1};
        blit.srcOffsets[1]  = {width, height, 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1};
        blit.dstOffsets[1]  = {nextWidth, nextHeight, 1};
        vkCmdBlitImage(cmd, backdrop_.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       backdrop_.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                       VK_FILTER_LINEAR);

        width  = nextWidth;
        height = nextHeight;
    }

    // Everything but the last level is already TRANSFER_SRC; take the lot to
    // shader-readable in two barriers rather than one per level.
    if (backdropMipLevels_ > 1) {
        transitionImageLayout(cmd, backdrop_.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT,
                              VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                              backdropMipLevels_ - 1, 0);
    }
    transitionImageLayout(cmd, backdrop_.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 1,
                          backdropMipLevels_ - 1);
}

void Renderer::recordScenePass(VkCommandBuffer cmd, FrameResources& frame, uint32_t imageIndex,
                               const FrameContext& /*frameContext*/) {
    const VkExtent2D extent = swapchain_.extent();

    std::vector<VkClearValue> clears(msaaSamples_ != VK_SAMPLE_COUNT_1_BIT ? 3 : 2);
    clears[0].color        = {{kSkyColor.r, kSkyColor.g, kSkyColor.b, 1.0f}};
    clears[1].depthStencil = {1.0f, 0};
    if (clears.size() == 3) clears[2].color = clears[0].color;

    VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    begin.renderPass      = sceneRenderPass_;
    begin.framebuffer     = sceneFramebuffer_;
    begin.renderArea      = {{0, 0}, extent};
    begin.clearValueCount = static_cast<uint32_t>(clears.size());
    begin.pClearValues    = clears.data();
    vkCmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport viewport{0.0f, 0.0f, static_cast<float>(extent.width),
                        static_cast<float>(extent.height), 0.0f, 1.0f};
    VkRect2D   scissor{{0, 0}, extent};
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    vkCmdSetScissor(cmd, 0, 1, &scissor);

    vkCmdBindIndexBuffer(cmd, indexBuffer_.handle, 0, VK_INDEX_TYPE_UINT32);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, scenePipelineLayout_, 0, 1,
                            &frame.descriptorSet, 0, nullptr);

    if (useDepthPrepass_) {
        // Subpass 0: lay down opaque depth only, no shading. Transparent
        // surfaces are excluded - they must not occlude what is behind them.
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, depthPipeline_);
        recordOpaque(cmd);
        recordLightMarker(cmd, frame);
        vkCmdNextSubpass(cmd, VK_SUBPASS_CONTENTS_INLINE);
    }

    // Shading subpass: opaque first, so the depth buffer is complete before any
    // blending happens.
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, scenePipeline_);
    recordOpaque(cmd);
    recordLightMarker(cmd, frame);

    // Then transparent surfaces, blended back to front with depth writes off -
    // unless refraction split them into a second pass, which cannot start until
    // this one's colour has been copied into the backdrop.
    if (!useRefraction_) {
        recordTransparent(cmd, frame);
        vkCmdEndRenderPass(cmd);
        recordTonemap(cmd, frame, imageIndex);
        return;
    }

    vkCmdEndRenderPass(cmd);
    updateBackdrop(cmd);

    begin.renderPass  = refractRenderPass_;
    begin.framebuffer = refractFramebuffer_;
    // Everything is LOADed now, so there is nothing left to clear.
    begin.clearValueCount = 0;
    begin.pClearValues    = nullptr;
    vkCmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);

    // Bindings survive a render pass boundary, but restating them keeps the
    // second half readable on its own.
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    vkCmdSetScissor(cmd, 0, 1, &scissor);
    vkCmdBindIndexBuffer(cmd, indexBuffer_.handle, 0, VK_INDEX_TYPE_UINT32);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, scenePipelineLayout_, 0, 1,
                            &frame.descriptorSet, 0, nullptr);
    recordTransparent(cmd, frame);

    vkCmdEndRenderPass(cmd);
    recordTonemap(cmd, frame, imageIndex);
}

void Renderer::recordTonemap(VkCommandBuffer cmd, FrameResources& frame,
                             uint32_t imageIndex) {
    const VkExtent2D extent = swapchain_.extent();

    VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    begin.renderPass  = tonemapRenderPass_;
    begin.framebuffer = tonemapFramebuffers_[imageIndex];
    begin.renderArea  = {{0, 0}, extent};
    vkCmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport viewport{0.0f, 0.0f, static_cast<float>(extent.width),
                        static_cast<float>(extent.height), 0.0f, 1.0f};
    VkRect2D   scissor{{0, 0}, extent};
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    vkCmdSetScissor(cmd, 0, 1, &scissor);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, tonemapPipeline_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, scenePipelineLayout_, 0, 1,
                            &frame.descriptorSet, 0, nullptr);
    const VkBuffer     vertexBuffers[] = {vertexBuffer_.handle};
    const VkDeviceSize offsets[]       = {0};
    vkCmdBindVertexBuffers(cmd, 0, 1, vertexBuffers, offsets);
    vkCmdDraw(cmd, 3, 1, scene_.fullscreenFirstVertex, 0);

    vkCmdEndRenderPass(cmd);
}

void Renderer::recordScreenshotCopy(VkCommandBuffer cmd, uint32_t imageIndex) {
    const VkExtent2D extent = swapchain_.extent();
    VkImage          image  = swapchain_.image(imageIndex);

    // The render pass left the image in PRESENT_SRC_KHR; we still own it here.
    transitionImageLayout(cmd, image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                          VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT);

    VkBufferImageCopy region{};
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.layerCount = 1;
    region.imageExtent                 = {extent.width, extent.height, 1};
    vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           screenshotBuffer_.handle, 1, &region);

    transitionImageLayout(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_READ_BIT, 0,
                          VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);

    VkBufferMemoryBarrier hostBarrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    hostBarrier.srcAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;
    hostBarrier.dstAccessMask       = VK_ACCESS_HOST_READ_BIT;
    hostBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    hostBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    hostBarrier.buffer              = screenshotBuffer_.handle;
    hostBarrier.size                = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0,
                         nullptr, 1, &hostBarrier, 0, nullptr);
}

void Renderer::writeScreenshotFile() {
    const uint32_t width  = screenshotExtent_.width;
    const uint32_t height = screenshotExtent_.height;
    const auto* pixels = static_cast<const uint8_t*>(screenshotBuffer_.mapped);

    // Swapchain formats here are four OR eight bytes per texel, and in HDR they
    // carry a PQ or linear signal rather than sRGB bytes - so a BMP, which is
    // 8-bit sRGB by definition, has to be brought back down deliberately rather
    // than by reinterpreting bytes.
    const VkFormat format = swapchain_.imageFormat();
    const uint32_t texelBytes = swapchainBytesPerTexel(format);
    const bool     halfFloat  = format == VK_FORMAT_R16G16B16A16_SFLOAT;
    const bool bgra = format == VK_FORMAT_B8G8R8A8_SRGB ||
                      format == VK_FORMAT_B8G8R8A8_UNORM;
    const bool packed10 = format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ||
                          format == VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    const bool bgrPacked = format == VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    const ColorMode colorMode = swapchain_.colorMode();

    const uint32_t rowStride  = width * 3;
    const uint32_t rowPadding = (4 - (rowStride % 4)) % 4;
    const uint32_t imageBytes = (rowStride + rowPadding) * height;

    std::ofstream out(screenshotPath_, std::ios::binary);
    if (!out) {
        std::cerr << "failed to open " << screenshotPath_ << " for writing\n";
        screenshotPath_.clear();
        return;
    }

    auto put16 = [&out](uint16_t v) { out.write(reinterpret_cast<const char*>(&v), 2); };
    auto put32 = [&out](uint32_t v) { out.write(reinterpret_cast<const char*>(&v), 4); };

    out.write("BM", 2);
    put32(54 + imageBytes);
    put32(0);
    put32(54);
    put32(40);
    put32(width);
    put32(height);
    put16(1);
    put16(24);
    put32(0);
    put32(imageBytes);
    put32(2835);
    put32(2835);
    put32(0);
    put32(0);

    // The inverse of the shader's ST.2084 encode, so an HDR capture can be shown
    // as an ordinary image instead of as noise.
    auto decodePq = [](float encoded) {
        constexpr float m1 = 0.1593017578125f;
        constexpr float m2 = 78.84375f;
        constexpr float c1 = 0.8359375f;
        constexpr float c2 = 18.8515625f;
        constexpr float c3 = 18.6875f;
        const float     e  = std::pow(std::clamp(encoded, 0.0f, 1.0f), 1.0f / m2);
        return std::pow(std::max(e - c1, 0.0f) / (c2 - c3 * e), 1.0f / m1);
    };
    auto toSrgbByte = [](float linear) {
        const float clamped = std::clamp(linear, 0.0f, 1.0f);
        const float encoded = clamped <= 0.0031308f
                                  ? clamped * 12.92f
                                  : 1.055f * std::pow(clamped, 1.0f / 2.4f) - 0.055f;
        return static_cast<uint8_t>(std::lround(encoded * 255.0f));
    };

    std::vector<uint8_t> row(rowStride + rowPadding, 0);
    for (uint32_t y = 0; y < height; ++y) {
        // BMP rows run bottom-up.
        const uint8_t* src =
            pixels + static_cast<size_t>(height - 1 - y) * width * texelBytes;
        for (uint32_t x = 0; x < width; ++x) {
            if (halfFloat) {
                // scRGB: already linear Rec.709 with 1.0 as display white, so
                // only the SDR curve is left to apply.
                float rgb[3];
                for (int channel = 0; channel < 3; ++channel) {
                    uint16_t bits = 0;
                    std::memcpy(&bits, src + x * texelBytes + channel * 2, sizeof(bits));
                    const float linear = halfToFloat(bits);
                    rgb[channel]       = linear / (std::max(linear, 0.0f) + 1.0f);
                }
                row[x * 3 + 0] = toSrgbByte(rgb[2]);
                row[x * 3 + 1] = toSrgbByte(rgb[1]);
                row[x * 3 + 2] = toSrgbByte(rgb[0]);
                continue;
            }
            if (!packed10) {
                const uint8_t c0 = src[x * texelBytes + 0];
                const uint8_t c1 = src[x * texelBytes + 1];
                const uint8_t c2 = src[x * texelBytes + 2];
                // BMP stores B, G, R.
                row[x * 3 + 0] = bgra ? c0 : c2;
                row[x * 3 + 1] = c1;
                row[x * 3 + 2] = bgra ? c2 : c0;
                continue;
            }

            uint32_t packed = 0;
            std::memcpy(&packed, src + x * texelBytes, sizeof(packed));
            // A2B10G10R10 stores R in the low bits; A2R10G10B10 swaps R and B.
            float low  = static_cast<float>(packed & 0x3ffu) / 1023.0f;
            float mid  = static_cast<float>((packed >> 10) & 0x3ffu) / 1023.0f;
            float high = static_cast<float>((packed >> 20) & 0x3ffu) / 1023.0f;
            if (bgrPacked) std::swap(low, high);

            float rgb[3] = {low, mid, high};
            if (colorMode == ColorMode::Hdr10) {
                // PQ back to absolute luminance, then back to the scene's
                // "1.0 is display white" units...
                for (float& channel : rgb) {
                    channel = decodePq(channel) * (10000.0f / kReferenceWhiteNits);
                }
                // ...and Rec.2020 back to Rec.709, the inverse of the matrix
                // the tonemap shader applied. Without this the capture is a
                // legible image in the wrong primaries, which looks like a
                // subtle desaturation rather than like a bug.
                const float wide[3] = {rgb[0], rgb[1], rgb[2]};
                rgb[0] = 1.660491f * wide[0] - 0.587641f * wide[1] - 0.072850f * wide[2];
                rgb[1] = -0.124550f * wide[0] + 1.132900f * wide[1] - 0.008349f * wide[2];
                rgb[2] = -0.018151f * wide[0] - 0.100579f * wide[1] + 1.118730f * wide[2];
            }
            for (float& channel : rgb) {
                // Reinhard, matching what the sRGB path would have produced, so
                // an HDR capture is comparable with an SDR one.
                channel = channel / (std::max(channel, 0.0f) + 1.0f);
            }
            row[x * 3 + 0] = toSrgbByte(rgb[2]);
            row[x * 3 + 1] = toSrgbByte(rgb[1]);
            row[x * 3 + 2] = toSrgbByte(rgb[0]);
        }
        out.write(reinterpret_cast<const char*>(row.data()), row.size());
    }

    if (packed10 || halfFloat) {
        std::cout << "note: the swapchain is HDR, so this capture was brought back to "
                     "sRGB for the BMP\n";
    }

    std::cout << "wrote " << screenshotPath_ << " (" << width << "x" << height << ")\n";
    screenshotPath_.clear();
}

void Renderer::collectTimestamps(FrameResources& frame) {
    if (!frame.timestampsQueued) return;
    frame.timestampsQueued = false;

    std::array<uint64_t, kTimestampCount> ticks{};
    const VkResult result = vkGetQueryPoolResults(
        device_.handle(), frame.timestampPool, 0, kTimestampCount, sizeof(ticks), ticks.data(),
        sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
    if (result != VK_SUCCESS) return;  // VK_NOT_READY: skip this sample

    const double period = device_.timestampPeriodNs();
    accumulatedShadowNs_ += static_cast<double>(ticks[1] - ticks[0]) * period;
    accumulatedSceneNs_  += static_cast<double>(ticks[2] - ticks[1]) * period;
    ++timestampSamples_;
}

Renderer::GpuTimings Renderer::gpuTimings() const {
    GpuTimings timings;
    timings.samples = timestampSamples_;
    if (timestampSamples_ > 0) {
        const double n = static_cast<double>(timestampSamples_);
        timings.shadowMs = accumulatedShadowNs_ / n / 1.0e6;
        timings.sceneMs  = accumulatedSceneNs_ / n / 1.0e6;
    }
    return timings;
}

void Renderer::drawFrame(const FrameContext& frameContext) {
    VkDevice        dev   = device_.handle();
    FrameResources& frame = frames_[currentFrame_];

    VK_CHECK(vkWaitForFences(dev, 1, &frame.inFlight, VK_TRUE, UINT64_MAX));
    collectTimestamps(frame);

    uint32_t imageIndex = 0;
    VkResult acquired = vkAcquireNextImageKHR(dev, swapchain_.handle(), UINT64_MAX,
                                              frame.imageAvailable, VK_NULL_HANDLE, &imageIndex);
    if (acquired == VK_ERROR_OUT_OF_DATE_KHR) {
        recreateSwapchain();
        return;
    }
    if (acquired != VK_SUCCESS && acquired != VK_SUBOPTIMAL_KHR) VK_CHECK(acquired);

    // A different frame in flight may still be using this swapchain image.
    if (imagesInFlight_[imageIndex] != VK_NULL_HANDLE) {
        VK_CHECK(vkWaitForFences(dev, 1, &imagesInFlight_[imageIndex], VK_TRUE, UINT64_MAX));
    }
    imagesInFlight_[imageIndex] = frame.inFlight;

    const bool wantScreenshot = !screenshotPath_.empty() && swapchain_.supportsReadback();
    if (wantScreenshot && screenshotExtent_.width != swapchain_.extent().width) {
        device_.destroyBuffer(screenshotBuffer_);
        screenshotExtent_ = swapchain_.extent();
        screenshotBuffer_ = device_.createBuffer(
            static_cast<VkDeviceSize>(screenshotExtent_.width) * screenshotExtent_.height *
                swapchainBytesPerTexel(swapchain_.imageFormat()),
            VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, true);
    }
    if (!screenshotPath_.empty() && !swapchain_.supportsReadback()) {
        std::cerr << "screenshots unsupported: this surface cannot be a transfer source\n";
        screenshotPath_.clear();
    }

    updateUniforms(frame, frameContext);

    VK_CHECK(vkResetFences(dev, 1, &frame.inFlight));
    VK_CHECK(vkResetCommandBuffer(frame.commandBuffer, 0));

    VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(frame.commandBuffer, &beginInfo));

    if (timestampsEnabled_) {
        vkCmdResetQueryPool(frame.commandBuffer, frame.timestampPool, 0, kTimestampCount);
        vkCmdWriteTimestamp(frame.commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                            frame.timestampPool, 0);
    }

    recordShadowPass(frame.commandBuffer, frame, frameContext);

    if (timestampsEnabled_) {
        vkCmdWriteTimestamp(frame.commandBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                            frame.timestampPool, 1);
    }

    recordScenePass(frame.commandBuffer, frame, imageIndex, frameContext);

    if (timestampsEnabled_) {
        vkCmdWriteTimestamp(frame.commandBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                            frame.timestampPool, 2);
        frame.timestampsQueued = true;
    }
    if (wantScreenshot) recordScreenshotCopy(frame.commandBuffer, imageIndex);

    VK_CHECK(vkEndCommandBuffer(frame.commandBuffer));

    const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.waitSemaphoreCount   = 1;
    submit.pWaitSemaphores      = &frame.imageAvailable;
    submit.pWaitDstStageMask    = &waitStage;
    submit.commandBufferCount   = 1;
    submit.pCommandBuffers      = &frame.commandBuffer;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores    = &renderFinished_[imageIndex];
    VK_CHECK(vkQueueSubmit(device_.graphicsQueue(), 1, &submit, frame.inFlight));

    VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores    = &renderFinished_[imageIndex];
    present.swapchainCount     = 1;
    VkSwapchainKHR swapchainHandle = swapchain_.handle();
    present.pSwapchains            = &swapchainHandle;
    present.pImageIndices          = &imageIndex;

    const VkResult presented = vkQueuePresentKHR(device_.presentQueue(), &present);

    if (wantScreenshot) {
        VK_CHECK(vkWaitForFences(dev, 1, &frame.inFlight, VK_TRUE, UINT64_MAX));
        writeScreenshotFile();
    }

    if (presented == VK_ERROR_OUT_OF_DATE_KHR || presented == VK_SUBOPTIMAL_KHR ||
        framebufferResized_) {
        framebufferResized_ = false;
        recreateSwapchain();
    } else if (presented != VK_SUCCESS) {
        VK_CHECK(presented);
    }

    currentFrame_ = (currentFrame_ + 1) % kFramesInFlight;
}

}  // namespace vsd
