#pragma once

#include "dof_lens.hpp"
#include "vk_common.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace vsd {

// Animated point lights. The uniform blocks are sized for the most the demo
// allows; Config::lightCount says how many are live. The first
// Config::shadowLightCount of them each cast an omnidirectional shadow, and
// they all share one cube-array shadow map, so that is also how many six-face
// cubes the shadow pass fills every frame. shaders/demo.slang has the same
// maximum written out as a literal.
constexpr uint32_t kMaxLights = 8;

struct Config {
    uint32_t windowWidth  = 1600;
    uint32_t windowHeight = 900;

    // Scene. The JSON file defines materials, objects and any procedural
    // "scatter" blocks; boxCount/seed override a scatter block when non-zero.
    std::string scenePath = "default";
    uint32_t    boxCount  = 0;
    uint32_t    seed      = 0;

    // Lights. --lights picks how many of the kMaxLights paths are live, and
    // --shadow-lights how many of those (the first ones) cast shadows.
    uint32_t lightCount       = 3;
    uint32_t shadowLightCount = 3;

    // Shadows
    // One render pass for every light's six faces, if supported. The view mask
    // is 32 bits, so past five shadow-casting lights this falls back to one
    // pass per face.
    bool     multiview      = true;
    // Transparent objects cast partial, colour-tinted shadows via extra channels in
    // the shadow cube. Off => they cast nothing, and the cube stays R32_SFLOAT.
    bool     transparentShadows = true;
    // Frosted (blur > 0) transparent objects soften the shadow they cast, via a
    // second scatter channel in the shadow pass. Off => they still tint, but
    // their shadow edge stays as sharp as clear glass.
    bool     shadowSoftening    = true;
    // Scatter kernel width at full frosting, in shadow texels. The receiver
    // widens its transmittance lookup by this much, scaled by blur.
    float    frostTexelRadius   = 40.0f;

    // Frosted materials also blur the view *through* them, which needs the
    // opaque scene behind the surface as a texture. Off => frosted glass still
    // softens its shadow, but you see through it sharply.
    bool     refraction    = true;
    // The backdrop is only ever read blurred, so it is kept small - see
    // Renderer::kBackdropScale for why the first step down is exactly a half.
    // Off by default: measured slower on tile-based GPUs, which already discard
    // occluded fragments in hardware. Usually a win on immediate-mode desktop
    // GPUs, so it is one flag away.
    bool     depthPrepass   = false;  // depth-only subpass before shading
    bool     stats          = false;  // report per-pass GPU time on exit
    // Skip instances whose bounding sphere misses the camera, or the shadow
    // face being drawn. Conservative, so the image is the same either way;
    // off is for measuring what it saves.
    bool     frustumCulling = true;
    // Benchmarking only: record the shadow passes, then the scene pass, this
    // many times per presented frame. The window system paces presentation
    // whatever the present mode, so a light frame leaves the GPU idle and its
    // clocks drop; repeating the work keeps it saturated. --stats divides
    // by this, so it still reports the cost of one frame.
    uint32_t benchRepeat    = 1;
    // Per cube face, per light. Three lights means eighteen faces, so this is
    // deliberately lower than a single-light renderer would pick: at 1024 the
    // cube array alone would be 300 MB across both frames in flight.
    uint32_t shadowSize     = 512;
    float    shadowFar      = 300.0f; // must cover the whole ground plane
    float    shadowNear     = 0.5f;
    float    constBias      = 0.0015f;
    float    normalBias     = 0.08f;
    float    pcfTexelRadius = 1.5f;   // filter kernel width, in shadow texels

    // HDR. The scene always renders into a floating-point target and is
    // tonemapped once at the end; this asks for an HDR *swapchain* on top of
    // that, so the tonemapped result is delivered in a wide colour space
    // instead of 8-bit sRGB.
    bool  hdrOutput = false;
    // Linear scale applied before the tonemap curve. 1 reproduces the exposure
    // the per-fragment tonemap used to give.
    float exposure  = 1.0f;

    // Camera. Without --camera the view orbits the scene; with it the view starts
    // at that point, still, until input takes over. --look-at is what either
    // one faces (the orbit's default target when absent). R returns here.
    std::optional<glm::vec3> cameraPosition;
    std::optional<glm::vec3> cameraLookAt;

    // Starting values for the controls in the UI, which owns them from then on.
    glm::vec3 ambientColor{0.42f, 0.52f, 0.72f};
    float     ambientIntensity = 0.26f;
    // Draw the ImGui panel. Forced off for a fixed-frame capture, so
    // --frames/--screenshot stays reproducible.
    bool      ui = true;
    // Pins the glTF animation clock to this many seconds and stops it there, so
    // a capture shows a chosen pose. Negative means "run normally".
    float     animationTime = -1.0f;

    // Depth of field. `dof` seeds the panel, which owns the settings from then
    // on. Everything is built only when it can be used: an interactive run, or
    // --dof / --dof-standby. A capture without either creates exactly the
    // Vulkan objects it did before depth of field existed.
    DofSettings dof;
    bool        noDof          = false;  // kill switch: build nothing, whatever else is asked
    bool        dofStandby     = false;  // build everything, start with it off
    bool        dofForcePasses = false;  // run the blur passes even when nothing could blur
    int         dofCycle       = 0;      // toggle every N frames (validation coverage); 0 = never

    // Presentation
    uint32_t msaaSamples = 4;      // 1, 2, 4 or 8 (clamped to what the GPU supports)
    bool     vsync       = true;
    bool     validation  = false;  // -DDEMO_DEBUG flips the default in main()
    // What the Khronos layer checks beyond the core rules, when `validation`
    // is on. Synchronization validation finds missing dependencies between
    // passes and frames in flight, which the core checks say nothing about.
    // GPU-assisted validation instruments the shaders to catch out-of-bounds
    // descriptor and buffer access; it is much slower, so off by default, and
    // ignored on Apple platforms, where MoltenVK cannot compile the
    // instrumented shaders.
    // Device::validationErrorCount() counts what either one reports.
    bool     syncValidation = true;
    bool     gpuValidation  = false;

    // Library use. Where the compiled shaders (demo.spv, demo_single.spv and
    // their .techniques manifests) live; empty searches $VSD_SHADER_DIR, then
    // the build tree they were compiled into, then ./shaders.
    std::string shaderDir;
    // Keep a per-frame copy of every instance buffer so objects can be moved
    // with Renderer::setObjectTransform. Off keeps a still scene in one
    // device-local upload; the demo's panel and animated scenes turn the same
    // copies on for their own reasons.
    bool        dynamicObjects = false;

    // Headless-ish smoke testing
    int         frameLimit = 0;    // 0 = run until the window closes
    std::string screenshotPath;    // writes a .bmp of the final frame
};

}  // namespace vsd
