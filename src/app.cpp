#include "app.hpp"

#include "vsd/imgui_properties.hpp"
#include "vsd/picking.hpp"
#include "vsd/scene_file.hpp"

#include <imgui.h>
#include <backends/imgui_impl_glfw.h>
#ifdef __EMSCRIPTEN__
#include <backends/imgui_impl_wgpu.h>
#include <emscripten/emscripten.h>
#include <GLFW/emscripten_glfw3.h>
#else
#include <backends/imgui_impl_vulkan.h>
#endif

#include <GLFW/glfw3.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <utility>
#include <iostream>

namespace vsd {
namespace {

// Each light gets its own lissajous path, so they sweep across the scene
// independently instead of orbiting in formation. The frequency pairs are
// deliberately not integer ratios of one another: the arrangement never quite
// repeats, so the shadows keep finding new overlaps.
struct LightPath {
    float     speed;
    float     radiusX, radiusZ;
    float     height, bob;
    float     phase;
    float     freqZ, freqY;
    glm::vec3 color;
    float     intensity;
};

// The BRDF divides diffuse by pi, so radiance has to be about pi times what a
// normalised-Lambert model would need for the same apparent brightness. Three
// lights share the load, so each is dimmer than the single one used to be.
// The intensities sum to roughly what the single lamp used to be, not to three
// times it: three lights reaching a surface from three directions already
// flatten the shading, and matching the old per-light brightness washed the
// scene out and left almost nothing fully shadowed.
constexpr LightPath kLightPaths[kMaxLights] = {
    // Warm key light, the closest thing to the original single lamp.
    {0.35f, 30.0f, 30.0f, 18.0f, 6.0f, 0.0f, 1.3f, 0.70f, {1.00f, 0.90f, 0.78f}, 4.2f},
    // Cool fill, sweeping the other way and lower.
    {0.27f, 38.0f, 22.0f, 13.0f, 4.0f, 2.1f, 0.8f, 1.10f, {0.42f, 0.62f, 1.00f}, 2.6f},
    // A green accent, faster and tighter.
    {0.46f, 22.0f, 34.0f, 21.0f, 7.0f, 4.2f, 1.7f, 0.55f, {0.40f, 1.00f, 0.55f}, 2.2f},
    // The rest only exist for --lights: the profiling sweeps add them one at a
    // time, and the default scene never shows them. Same recipe, new phases.
    {0.31f, 26.0f, 40.0f, 16.0f, 5.0f, 1.0f, 1.1f, 0.90f, {1.00f, 0.55f, 0.35f}, 2.0f},
    {0.39f, 42.0f, 18.0f, 19.0f, 6.0f, 3.3f, 0.7f, 1.30f, {0.75f, 0.45f, 1.00f}, 2.0f},
    {0.24f, 18.0f, 28.0f, 14.0f, 4.0f, 5.1f, 1.5f, 0.65f, {1.00f, 0.95f, 0.45f}, 2.0f},
    {0.43f, 34.0f, 36.0f, 22.0f, 6.0f, 0.6f, 0.9f, 1.20f, {0.45f, 0.95f, 1.00f}, 2.0f},
    {0.29f, 40.0f, 26.0f, 17.0f, 5.0f, 2.7f, 1.4f, 0.80f, {1.00f, 0.50f, 0.75f}, 2.0f},
};

// Fixed timestep when a frame budget is set, so --screenshot is reproducible.
constexpr float kFixedDeltaTime = 1.0f / 60.0f;

// Sensor heights the depth-of-field panel offers by name. The field of view is
// fixed, so a bigger sensor means a longer lens and a shallower focus - and
// this scene is tens of metres across, which only a sensor far bigger than any
// camera's blurs visibly. Hence "Miniature": the look of a tilt-shift model
// shot, where the world reads as a tabletop.
struct DofFormat {
    const char* name;
    float       heightMm;
};
constexpr DofFormat kDofFormats[] = {
    {"Full frame", 24.0f},    {"APS-C", 15.6f},        {"Medium format", 33.0f},
    {"Large format", 97.0f},  {"Miniature", 1200.0f},
};

// The preset a sensor height matches, or null for a custom one.
const DofFormat* dofFormatFor(float heightMm) {
    for (const DofFormat& format : kDofFormats) {
        if (std::abs(format.heightMm - heightMm) < 0.05f) return &format;
    }
    return nullptr;
}

std::string formatFixed(float value, int decimals) {
    char text[32];
    std::snprintf(text, sizeof(text), "%.*f", decimals, static_cast<double>(value));
    return text;
}

// Three significant figures, the precision the readouts are worth. ASCII only:
// ImGui's built-in font has no infinity sign or en dash.
std::string formatMetres(float metres) {
    if (!std::isfinite(metres)) return "infinity";
    return formatFixed(metres, metres < 10.0f ? 2 : metres < 100.0f ? 1 : 0) + " m";
}

// Full stops, for the aperture slider's detents.
constexpr float kFullStops[] = {0.95f, 1.0f, 1.4f, 2.0f, 2.8f, 4.0f,
                                5.6f,  8.0f, 11.0f, 16.0f, 22.0f};

// The nearest full stop, measured in stops (log space): f/1.4 is as far from
// f/1 as f/16 is from f/11.
float nearestFullStop(float fNumber) {
    float best = kFullStops[0];
    for (const float stop : kFullStops) {
        if (std::abs(std::log(fNumber / stop)) < std::abs(std::log(fNumber / best))) best = stop;
    }
    return best;
}

// Glass and smoke write no depth, so the depth of field cannot see them; focus on
// the first opaque surface along the ray instead. The distance returned is along
// the ORIGINAL ray, so callers convert it with the ray they already hold.
PickHit opaqueHit(const SceneData& scene, PickRay ray) {
    constexpr int   kMaxHops = 16;     // a closed volume costs two; no scene nests eight
    constexpr float kPastHit = 1e-3f;  // 1 mm, so the surface just hit is not hit again
    float travelled = 0.0f;
    for (int hop = 0; hop < kMaxHops; ++hop) {
        PickHit hit = pickScene(scene, ray);
        if (!hit) return hit;  // a miss (sky)
        if (!scene.materials[static_cast<size_t>(hit.material)].transparent) {
            hit.distance += travelled;
            return hit;
        }
        const float step = hit.distance + kPastHit;
        ray.origin += ray.direction * step;
        travelled  += step;
    }
    return PickHit{};  // give up: treated as a miss, focus holds
}

}  // namespace

std::string App::dofBanner() const {
    if (config_.noDof) return "off (--no-dof)";
    if (!renderer_->usesDof()) return "unavailable: " + renderer_->dofUnavailableReason();
    if (!dof_.enabled) return "available, off";
    const LensModel lens =
        evaluateLens(dof_, camera_.projection(swapchain_->aspectRatio()),
                     static_cast<float>(swapchain_->extent().height), swapchain_->aspectRatio());
    const DofFormat* format = dofFormatFor(dof_.sensorHeightMm);
    char aperture[16];
    std::snprintf(aperture, sizeof(aperture), "f/%.2g", static_cast<double>(dof_.fNumber));
    return std::string("on, ") + aperture + ", " +
           (dof_.autofocus ? std::string("autofocus")
                           : "focus " + formatFixed(dof_.focusDistance, 2) + " m") +
           ", " + (format ? format->name : "custom") + " " +
           formatFixed(dof_.sensorHeightMm, dof_.sensorHeightMm < 100.0f ? 1 : 0) + " mm (" +
           formatFixed(lens.focalM * 1000.0f, 0) + " mm lens), cap " +
           formatFixed(lens.maxRadiusPx, 0) + " px";
}

App::App(const Config& config) : config_(config) {
    ambientColor_     = config_.ambientColor;
    ambientIntensity_ = config_.ambientIntensity;
    exposure_         = config_.exposure;
    dof_              = config_.dof;
    // Aim first: a fixed start faces whatever target is set when it is placed.
    if (config_.cameraLookAt) camera_.aimAt(*config_.cameraLookAt);
    if (config_.cameraPosition) camera_.startAt(*config_.cameraPosition);
    if (config_.animationTime >= 0.0f) {
        animationTime_   = config_.animationTime;
        animationPaused_ = true;
    }
    // The panel is suppressed for the two things it would falsify: a screenshot,
    // which must be reproducible, and a --stats run, whose numbers should be the
    // renderer's and not the renderer's plus a UI. A plain --frames run keeps
    // it, which is also what makes it testable without a human at the keyboard.
    if (!config_.screenshotPath.empty() || config_.stats) config_.ui = false;

    initWindow();

#ifdef __EMSCRIPTEN__
    // main() already holds the WebGPU device; these just wrap it and the canvas.
    device_ = std::make_unique<Device>(config_);
#else
    uint32_t     glfwExtensionCount = 0;
    const char** glfwExtensions = glfwGetRequiredInstanceExtensions(&glfwExtensionCount);
    if (!glfwExtensions) {
        throw std::runtime_error("GLFW could not report the required Vulkan extensions");
    }
    std::vector<const char*> instanceExtensions(glfwExtensions,
                                                glfwExtensions + glfwExtensionCount);

    device_ = std::make_unique<Device>(
        config_, instanceExtensions, [this](VkInstance instance) {
            VkSurfaceKHR surface = VK_NULL_HANDLE;
            VK_CHECK(glfwCreateWindowSurface(instance, window_, nullptr, &surface));
            return surface;
        });
#endif

    int width = 0, height = 0;
    glfwGetFramebufferSize(window_, &width, &height);
    const VkExtent2D extent{static_cast<uint32_t>(width), static_cast<uint32_t>(height)};

    swapchain_ = std::make_unique<Swapchain>(*device_, extent, config_.vsync, config_.hdrOutput);

    // The ImGui context and its GLFW half outlive any one renderer; only the
    // Vulkan half is tied to the render pass, and the renderer owns that.
    initUi();

    sceneNames_ = availableSceneNames();
    loadScene(config_.scenePath);

    const auto selected = std::find(sceneNames_.begin(), sceneNames_.end(), sceneLabel_);
    if (selected != sceneNames_.end()) {
        selectedScene_ = static_cast<int>(std::distance(sceneNames_.begin(), selected));
    }
}

void App::initUi() {
    if (!config_.ui) return;
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::StyleColorsDark();
    // Installs its own GLFW callbacks, which chain to the ones initWindow set.
#ifdef __EMSCRIPTEN__
    ImGui_ImplGlfw_InitForOther(window_, true);
    // The page is the persistent store here, and there is no file to keep.
    ImGui::GetIO().IniFilename = nullptr;
#else
    ImGui_ImplGlfw_InitForVulkan(window_, true);
#endif
}

void App::startUiBackend() {
#ifdef __EMSCRIPTEN__
    // The WebGPU renderer starts its own backend.
#else
    if (!config_.ui) return;

    ImGui_ImplVulkan_InitInfo info{};
    info.ApiVersion     = VK_API_VERSION_1_1;
    info.Instance       = device_->instance();
    info.PhysicalDevice = device_->physicalDevice();
    info.Device         = device_->handle();
    info.QueueFamily    = device_->graphicsFamily();
    info.Queue          = device_->graphicsQueue();
    // Let the backend own a pool sized for its own textures rather than
    // widening the renderer's, whose sizes are reflected from the shader.
    info.DescriptorPoolSize = 8;
    info.MinImageCount      = swapchain_->imageCount();
    info.ImageCount         = swapchain_->imageCount();
    // The overlay pass is single-sampled: the scene's MSAA has already been
    // resolved and tonemapped by the time it runs, so the UI is not itself
    // tonemapped.
    info.PipelineInfoMain.RenderPass  = renderer_->overlayRenderPass();
    info.PipelineInfoMain.Subpass     = 0;
    info.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    info.CheckVkResultFn = [](VkResult result) { VK_CHECK(result); };

    uiBackendReady_ = ImGui_ImplVulkan_Init(&info);
    if (!uiBackendReady_) {
        std::cerr << "note: Dear ImGui's Vulkan backend failed to start, "
                     "continuing without the panel\n";
        return;
    }
    renderer_->setOverlay([](VkCommandBuffer cmd) {
        if (ImDrawData* drawData = ImGui::GetDrawData()) {
            ImGui_ImplVulkan_RenderDrawData(drawData, cmd);
        }
    });
#endif
}

void App::stopUiBackend() {
#ifndef __EMSCRIPTEN__
    if (!uiBackendReady_) return;
    // Before anything it drew with goes away - and before the ImGui context.
    if (renderer_) renderer_->setOverlay({});
    ImGui_ImplVulkan_Shutdown();
    uiBackendReady_ = false;
#endif
}

bool App::uiActive() const {
#ifdef __EMSCRIPTEN__
    return renderer_->usesUi();
#else
    return uiBackendReady_;
#endif
}

void App::loadScene(const std::string& nameOrPath) {
    // Everything that can fail happens first, while the old renderer is still
    // standing: a typo in a scene file should be a message, not a black window.
    const std::string      path        = resolveScenePath(nameOrPath);
    const SceneDescription description = loadSceneFile(path, config_.boxCount, config_.seed);
    SceneData              sceneData   = buildScene(description.name, description.objects);
    const uint32_t         transparentCount =
        static_cast<uint32_t>(sceneData.transparentInstances.size());

    // Past the point where anything can throw, so the old scene is genuinely
    // going away: the selection indexes it and would address a retired
    // SceneData a frame later.
    selectedObject_   = -1;
    selectedMaterial_ = -1;
    // Autofocus snaps onto the new scene rather than racking in from the old one.
    focusLocked_      = false;

    // Scene contents decide formats, techniques and whole passes, so a new
    // scene means a new renderer rather than a buffer refill.
    if (renderer_) {
        device_->waitIdle();
        stopUiBackend();
        renderer_.reset();
    }

    renderer_ = std::make_unique<Renderer>(*device_, *swapchain_, config_, std::move(sceneData),
                                           [this]() {
        int w = 0, h = 0;
        glfwGetFramebufferSize(window_, &w, &h);
#ifdef __EMSCRIPTEN__
        // Nothing to wait on in a page: a hidden canvas just renders at 1x1.
        w = std::max(w, 1);
        h = std::max(h, 1);
#endif
        // Block while minimised rather than creating a zero-sized swapchain.
        while (w == 0 || h == 0) {
            glfwWaitEvents();
            glfwGetFramebufferSize(window_, &w, &h);
        }
        return VkExtent2D{static_cast<uint32_t>(w), static_cast<uint32_t>(h)};
                                           });
    startUiBackend();

    sceneLabel_ = std::filesystem::path(path).stem().string();
    // A pinned clock survives a scene reload; a running one restarts.
    if (config_.animationTime < 0.0f) animationTime_ = 0.0f;

    std::cout << "GPU:      " << device_->deviceName() << "\n"
              << "Surface:  " << swapchain_->extent().width << "x"
              << swapchain_->extent().height << ", " << swapchain_->imageCount()
              << " images, " << static_cast<uint32_t>(renderer_->sampleCount()) << "x MSAA, "
              << swapchain_->presentModeName() << "\n"
              << "Output:   linear HDR scene target, tonemapped once to "
              << swapchain_->colorModeName() << "\n"
              << "Scene:    \"" << description.name << "\" from " << path << "\n"
              << "          " << renderer_->scene().objects.size() << " objects, "
              << renderer_->scene().instanceCount() << " instances ("
              << transparentCount << " transparent), " << renderer_->triangleCount()
              << " triangles, " << renderer_->scene().meshes.size() << " meshes\n";

    // Only for a scene that has any. Every built-in primitive shares the one
    // untextured material set, so the line would otherwise read as noise on
    // every scene that predates textures.
    const Renderer::TextureStats& texturing = renderer_->textureStats();
    if (texturing.images > 0) {
        std::cout << "Textures: " << texturing.images << " images -> "
                  << texturing.uploads << " GPU textures, "
                  << (texturing.bytes / (1024 * 1024)) << " MB with mips\n"
                  << "          " << texturing.sets << " material sets, "
                  << texturing.samplers
                  << (texturing.samplers == 1 ? " sampler\n" : " samplers\n");
    }

    std::cout << "Shaders:  techniques ";
    const std::vector<std::string> techniques = renderer_->shaderTechniques();
    for (size_t i = 0; i < techniques.size(); ++i) {
        std::cout << (i ? ", " : "") << techniques[i];
    }
    std::cout << "\n"
              << "Depth:    "
              << (renderer_->usesDepthPrepass() ? "depth-only prepass, then shading"
                                                : "single pass, no prepass")
              << "\n"
              << "Lights:   " << config_.lightCount << " animated point lights, "
              << config_.shadowLightCount << " casting shadows\n"
              << "Shadows:  " << config_.shadowSize << "^2 cubemap x " << config_.shadowLightCount
              << ", "
              << (renderer_->usesMultiview()
                      ? "1 multiview pass for every light and face"
                      : "one pass per light per face")
              << "\n"
              << "          transparent casters: "
              << (renderer_->usesTransmittance() ? "tinted partial shadows via transmittance channels"
                                                 : "none")
              << "\n"
              << "          frosted casters:     "
              << (renderer_->usesShadowSoftening() ? "softened shadow edges via scatter channel"
                                                   : "none")
              << "\n"
              << "          see-through blur:    "
              << (renderer_->usesRefraction() ? "on" : "off")
              << "\n"
              << "Animation:"
              << (renderer_->animationDuration() > 0.0f
                      ? "  " + std::to_string(renderer_->animationDuration()) + "s of glTF animation"
                      : "  none")
              << "\n"
              << "UI:       " << (uiActive() ? "ImGui panel active" : "off")
              << "\n"
              << "DoF:      " << dofBanner() << "\n"
              << "Controls: WASD/QE move, hold RMB to look, Shift boost,\n"
              << "          Space pause light, R reset camera, P screenshot,\n"
              << "          F focus centre, Alt/middle-click focus,\n"
              << "          F1 toggle the panel, Esc quit\n";
}

App::~App() {
    // Renderer must die before the swapchain and device - and the ImGui Vulkan
    // backend drawing through it before the context that backend belongs to.
    if (device_) device_->waitIdle();
    stopUiBackend();
    renderer_.reset();
    if (config_.ui && ImGui::GetCurrentContext()) {
        ImGui_ImplGlfw_Shutdown();
        ImGui::DestroyContext();
    }
    swapchain_.reset();
    device_.reset();
    if (window_) glfwDestroyWindow(window_);
    glfwTerminate();
}

void App::initWindow() {
    if (!glfwInit()) throw std::runtime_error("glfwInit failed");
#ifndef __EMSCRIPTEN__
    if (!glfwVulkanSupported()) {
        glfwTerminate();
        throw std::runtime_error(
            "GLFW reports no Vulkan loader. On macOS install MoltenVK "
            "(brew install molten-vk vulkan-loader) or the LunarG Vulkan SDK.");
    }
#endif

    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    window_ = glfwCreateWindow(static_cast<int>(config_.windowWidth),
                               static_cast<int>(config_.windowHeight),
                               "Vulkan shadow demo", nullptr, nullptr);
    if (!window_) {
        glfwTerminate();
        throw std::runtime_error("failed to create a window");
    }

#ifdef __EMSCRIPTEN__
    // The canvas follows the page's window, at device pixels.
    emscripten_glfw_make_canvas_resizable(window_, "window", nullptr);
#endif
    glfwSetWindowUserPointer(window_, this);
    glfwSetFramebufferSizeCallback(window_, framebufferResizeCallback);
    glfwSetKeyCallback(window_, keyCallback);
}

void App::framebufferResizeCallback(GLFWwindow* window, int /*width*/, int /*height*/) {
    auto* app = static_cast<App*>(glfwGetWindowUserPointer(window));
    if (app && app->renderer_) app->renderer_->notifyResize();
}

void App::keyCallback(GLFWwindow* window, int key, int /*scancode*/, int action, int /*mods*/) {
    auto* app = static_cast<App*>(glfwGetWindowUserPointer(window));
    if (!app || action != GLFW_PRESS) return;

    // Escape always works, but a fixed frame budget means this run is a
    // reproducible capture: stray key events must not perturb it.
    if (key != GLFW_KEY_ESCAPE && app->config_.frameLimit > 0) return;

    switch (key) {
        case GLFW_KEY_ESCAPE: glfwSetWindowShouldClose(window, GLFW_TRUE); break;
        case GLFW_KEY_SPACE:  app->lightPaused_ = !app->lightPaused_; break;
        case GLFW_KEY_R:      app->camera_.reset(); break;
        case GLFW_KEY_P:      app->renderer_->requestScreenshot("screenshot.bmp"); break;
        case GLFW_KEY_F1:     app->uiVisible_ = !app->uiVisible_; break;
        case GLFW_KEY_F:
            // Typing an "f" into a panel field is not a request to refocus.
            if (app->uiActive() && ImGui::GetIO().WantTextInput) break;
            app->focusCentreRequested_ = true;
            break;
        default: break;
    }
}

void App::drawUi() {
    if (!uiVisible_) return;

    ImGui::SetNextWindowPos(ImVec2(16.0f, 16.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(340.0f, 0.0f), ImGuiCond_FirstUseEver);
    if (ImGui::Begin("Scene controls")) {
        ImGui::SeparatorText("Ambient");
        // Linear colour, so no sRGB conversion on the picker: what is edited is
        // what reaches the shader.
        ImGui::ColorEdit3("Colour", &ambientColor_.x,
                          ImGuiColorEditFlags_Float | ImGuiColorEditFlags_HDR);
        ImGui::SliderFloat("Intensity", &ambientIntensity_, 0.0f, 2.0f, "%.3f");

        ImGui::SeparatorText("Exposure");
        // Logarithmic, because exposure is a multiplier: the interesting range
        // either side of 1 is the same size in stops, not in linear units.
        ImGui::SliderFloat("Stops", &exposure_, 0.05f, 16.0f, "%.3f x",
                           ImGuiSliderFlags_Logarithmic);
        ImGui::SameLine();
        if (ImGui::SmallButton("Reset")) exposure_ = config_.exposure;

        drawDofUi();

        if (renderer_->animationDuration() > 0.0f) {
            ImGui::SeparatorText("Animation");
            if (ImGui::Button(animationPaused_ ? "Play" : "Pause")) {
                animationPaused_ = !animationPaused_;
            }
            ImGui::SameLine();
            ImGui::SetNextItemWidth(-90.0f);
            ImGui::SliderFloat("Speed", &animationSpeed_, 0.0f, 4.0f, "%.2f x");
            const float duration = renderer_->animationDuration();
            float       position = std::fmod(animationTime_, duration);
            ImGui::SetNextItemWidth(-90.0f);
            // Scrubbing sets the clock outright, so dragging works whether or
            // not it is running.
            if (ImGui::SliderFloat("Time", &position, 0.0f, duration, "%.2f s")) {
                animationTime_ = position;
            }
        }

        ImGui::SeparatorText("Scene");
        if (sceneNames_.empty()) {
            ImGui::TextUnformatted("no scenes directory found");
        } else {
            std::vector<const char*> items;
            items.reserve(sceneNames_.size());
            for (const std::string& name : sceneNames_) items.push_back(name.c_str());
            ImGui::SetNextItemWidth(-70.0f);
            ImGui::Combo("##scene", &selectedScene_, items.data(),
                         static_cast<int>(items.size()));
            ImGui::SameLine();
            if (ImGui::Button("Load")) {
                pendingScene_ = sceneNames_[static_cast<size_t>(selectedScene_)];
            }
        }
        if (!sceneStatus_.empty()) {
            ImGui::TextWrapped("%s", sceneStatus_.c_str());
        }

        // Feedback for a click even when the Selection window is scrolled off
        // or buried. The index is not decoration: default.json scatters 170
        // boxes and every one of them is called "box".
        const SceneData& scene = renderer_->scene();
        if (selectedObject_ >= 0 &&
            static_cast<size_t>(selectedObject_) < scene.objects.size()) {
            ImGui::Text("Selected: %s #%d",
                        scene.objects[static_cast<size_t>(selectedObject_)].name.c_str(),
                        selectedObject_);
        } else {
            ImGui::TextDisabled("Selected: none");
        }

        ImGui::Separator();
        ImGui::Text("%.1f fps", static_cast<double>(ImGui::GetIO().Framerate));
        ImGui::SameLine();
        ImGui::TextDisabled("(F1 hides this)");
    }
    ImGui::End();
}

void App::servicePick() {
    // Same guard keyCallback uses: a --frames run keeps the panel on so a
    // capture looks like the real thing, and a stray click must not change what
    // it captures.
    if (config_.frameLimit > 0) return;

    // A middle click, or Option+click for a trackpad, puts the focus plane where
    // it lands; a plain click selects. Neither ever does the other's job.
    const ImGuiIO& io          = ImGui::GetIO();
    const bool     leftClick   = ImGui::IsMouseClicked(ImGuiMouseButton_Left);
    const bool     focusClick  = ImGui::IsMouseClicked(ImGuiMouseButton_Middle) ||
                                 (leftClick && io.KeyAlt);
    const bool     selectClick = leftClick && !io.KeyAlt;
    if (!focusClick && !selectClick) return;
    // The panel gets the click. WantCaptureMouse is computed in NewFrame from
    // the previous frame's hover, so a click made in the same frame the cursor
    // leaves the panel is swallowed - one frame, against duplicating ImGui's
    // own hit-testing.
    if (io.WantCaptureMouse) return;
    // A right-drag sets GLFW_CURSOR_DISABLED, and MousePos stops being a
    // position on screen.
    if (looking_) return;
    if (io.DisplaySize.x <= 0.0f || io.DisplaySize.y <= 0.0f) return;

    // Points over points. glfwGetCursorPos reports window points and
    // glfwGetFramebufferSize reports pixels, 2x apart on this display; dividing
    // the cursor by the size ImGui measured it against is what makes the ratio
    // cancel. y is not flipped: GLFW reports it downward and camera.cpp already
    // flips clip space to match.
    const glm::vec2 ndc(2.0f * io.MousePos.x / io.DisplaySize.x - 1.0f,
                        2.0f * io.MousePos.y / io.DisplaySize.y - 1.0f);

    // The same view and projection the frame a few lines below will be drawn
    // with, so the ray is aimed at the image the click was aimed at.
    const glm::mat4 view = camera_.view();
    const PickRay   ray  = cameraRay(view, camera_.projection(swapchain_->aspectRatio()), ndc);

    if (focusClick) {
        // Not pickScene: glass and smoke have no depth, so focus goes to what
        // is behind them. A miss (sky) leaves focus where it was.
        const PickHit target =
            renderer_->usesDof() ? opaqueHit(renderer_->scene(), ray) : PickHit{};
        if (target) {
            dof_.focusDistance = planarDepth(view, ray.origin + ray.direction * target.distance);
            dof_.autofocus     = false;
        }
        return;
    }

    // Selection still picks glass.
    const PickHit hit = pickScene(renderer_->scene(), ray);

    // A miss clears, which is how empty sky deselects.
    selectedObject_   = hit.object;
    selectedMaterial_ = hit.material;
}

void App::drawDofUi() {
    ImGui::SeparatorText("Depth of field");
    // The section's widget labels ("Enabled", "View") are generic enough to
    // collide with a later section's.
    ImGui::PushID("dof");

    if (!renderer_->usesDof()) {
        // Greyed with a reason rather than hidden, like the material panel's
        // latched sliders.
        bool enabled = false;
        ImGui::BeginDisabled(true);
        ImGui::Checkbox("Enabled", &enabled);
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("Not available in this run: %s",
                              renderer_->dofUnavailableReason().c_str());
        }
        ImGui::PopID();
        return;
    }

    ImGui::Checkbox("Enabled", &dof_.enabled);

    if (ImGui::RadioButton("Autofocus", dof_.autofocus) && !dof_.autofocus) {
        dof_.autofocus = true;
        focusLocked_   = false;  // snap to what is in the centre now, then track it
    }
    ImGui::SetItemTooltip("Focuses on whatever is at the centre of the screen, looking\n"
                          "past glass and smoke, which the blur cannot see.");
    ImGui::SameLine();
    if (ImGui::RadioButton("Manual", !dof_.autofocus)) dof_.autofocus = false;
    ImGui::SetItemTooltip("F focuses on the centre once; Option+click or a middle click\n"
                          "focuses on the point under the cursor.");

    constexpr ImGuiSliderFlags kLog =
        ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp;
    // Autofocus writes the same value, so in that mode this shows it live.
    if (ImGui::SliderFloat("Focus", &dof_.focusDistance, 0.1f, 800.0f, "%.2f m", kLog)) {
        dof_.autofocus = false;
    }
    ImGui::SetItemTooltip("Distance to the focus plane, along the view axis.");

    if (ImGui::SliderFloat("Aperture", &dof_.fNumber, 0.95f, 22.0f, "f/%.2g", kLog) &&
        !ImGui::GetIO().KeyShift) {
        dof_.fNumber = nearestFullStop(dof_.fNumber);
    }
    ImGui::SetItemTooltip("Snaps to full stops; hold Shift for the values between.\n"
                          "Each stop wider makes every blur 1.4 times larger.");

    const DofFormat* format = dofFormatFor(dof_.sensorHeightMm);
    if (ImGui::BeginCombo("Format", format ? format->name : "Custom")) {
        for (const DofFormat& preset : kDofFormats) {
            char label[48];
            std::snprintf(label, sizeof(label), "%s, %g mm", preset.name,
                          static_cast<double>(preset.heightMm));
            if (ImGui::Selectable(label, &preset == format)) {
                dof_.sensorHeightMm = preset.heightMm;
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SetItemTooltip("The field of view is fixed, so a larger sensor means a longer\n"
                          "lens and shallower focus. This scene is tens of metres across:\n"
                          "only Miniature blurs it the way a tabletop model shot would.");
    ImGui::SliderFloat("Sensor height", &dof_.sensorHeightMm, 1.0f, 2000.0f, "%.1f mm", kLog);

    const float     aspect = swapchain_->aspectRatio();
    const glm::mat4 proj   = camera_.projection(aspect);
    const LensModel lens   = evaluateLens(dof_, proj, static_cast<float>(swapchain_->extent().height),
                                          aspect);
    const float     fovDeg = glm::degrees(2.0f * std::atan(1.0f / std::abs(proj[1][1])));
    ImGui::Text("Lens %.0f mm f/%.2g", static_cast<double>(lens.focalM * 1000.0f),
                static_cast<double>(dof_.fNumber));
    ImGui::SameLine();
    ImGui::TextDisabled("(%.0f deg view, fixed)", static_cast<double>(fovDeg));

    const std::string sharp = std::isfinite(lens.farSharpM)
        ? formatMetres(lens.nearSharpM) + " - " + formatMetres(lens.farSharpM)
        : formatMetres(lens.nearSharpM) + " to infinity";
    ImGui::Text("Sharp %s, hyperfocal %s", sharp.c_str(), formatMetres(lens.hyperfocalM).c_str());
    ImGui::SetItemTooltip(
        "Judged by the usual circle of confusion, the sensor diagonal / 1500:\n"
        "the blur a print seen at arm's length hides. A smaller format needs a\n"
        "shorter lens for the same view, and a shorter lens keeps more in focus,\n"
        "which is why Full frame looks sharp everywhere at this scene's scale.");

    // r(z) is monotonic, so the far plane is where the background blurs most.
    ImGui::Text("Background blur %.1f px (cap %.0f px)",
                static_cast<double>(std::abs(signedCocPx(lens, lens.zFar))),
                static_cast<double>(lens.maxRadiusPx));
    // Not a promise that the passes are skipped: that test also takes the near
    // plane, which at 0.1 m reaches the cap for almost any lens.
    ImGui::SetItemTooltip("Blur radius of the most distant background, in framebuffer\n"
                          "pixels. Below half a pixel the background stays sharp, but\n"
                          "anything close to the camera can still blur.");

    ImGui::SliderFloat("Max blur", &dof_.maxBlurPx, 1.0f, kDofMaxRadiusPx, "%.0f px",
                       ImGuiSliderFlags_AlwaysClamp);
    ImGui::SetItemTooltip("The largest blur radius, in full-resolution pixels. A larger\n"
                          "cap gathers over more taps, so it costs more.");

    // Blades are 0 (circular) or 3-9; the slider runs over those eight
    // choices so that 1 and 2 are never under the cursor.
    int  shape  = dof_.blades >= 3 ? dof_.blades - 2 : 0;
    char blades[16];
    std::snprintf(blades, sizeof(blades), "%d", dof_.blades);
    if (ImGui::SliderInt("Blades", &shape, 0, 7, shape == 0 ? "circular" : blades,
                         ImGuiSliderFlags_NoInput)) {
        dof_.blades = shape == 0 ? 0 : shape + 2;
    }
    const bool polygon = dof_.blades >= 3;
    ImGui::BeginDisabled(!polygon);
    // A B-bladed opening repeats every 360/B degrees, so that is the whole range.
    const float period = 360.0f / static_cast<float>(std::max(dof_.blades, 3));
    if (polygon) dof_.bladeRotationDeg = std::fmod(dof_.bladeRotationDeg, period);
    ImGui::SliderFloat("Rotation", &dof_.bladeRotationDeg, 0.0f, period, "%.0f deg");
    ImGui::SliderFloat("Roundness", &dof_.roundness, 0.0f, 1.0f, "%.2f");
    ImGui::EndDisabled();

    ImGui::Combo("View", &dof_.debugView,
                 "Final\0Blur radius (CoC)\0Near field\0Behind\0Tiles\0Focus plane\0");
    ImGui::SetItemTooltip("Blur radius: red in front of the focus plane, blue behind,\n"
                          "green where sharp.\n"
                          "Near field: the blurred foreground; magenta where it leaves\n"
                          "the background uncovered.\n"
                          "Behind: what shows through that foreground.\n"
                          "Tiles: the widest foreground blur that can reach each tile.\n"
                          "Focus plane: the image tinted the same way as the blur radius.");

    ImGui::PopID();
}

void App::updateFocus(float delta, int frameIndex) {
    // Consumed whatever happens, so an F pressed where it could not act is not
    // acted on later.
    const bool oneShot = std::exchange(focusCentreRequested_, false);
    if (!renderer_->usesDof()) return;
    // F works with depth of field off, like a focus click: it only sets where
    // the focus plane will be. Tracking is for when something shows it.
    if (!oneShot && (!dof_.enabled || !dof_.autofocus)) return;

    const glm::mat4 view = camera_.view();
    if (oneShot || frameIndex % kAutofocusInterval == 0) {
        const glm::mat4 proj = camera_.projection(swapchain_->aspectRatio());
        const PickRay   ray  = cameraRay(view, proj, glm::vec2(0.0f));  // screen centre
        const PickHit   hit  = opaqueHit(renderer_->scene(), ray);
        if (hit) {  // a miss (sky) holds the last target
            focusTarget_ = planarDepth(view, ray.origin + ray.direction * hit.distance);
            if (oneShot || !focusLocked_) {  // the first lock snaps
                dof_.focusDistance = focusTarget_;
                focusLocked_       = true;
            }
        }
    }
    if (oneShot) {
        dof_.autofocus = false;
        return;
    }
    if (!focusLocked_) return;
    // Smooth in diopters: equal steps of 1/s are equal steps of blur, so a rack
    // from 2 m to 60 m neither jumps at the start nor crawls at the end. delta
    // is the fixed step under --frames, which keeps a capture reproducible.
    const float alpha = 1.0f - std::exp(-delta / kFocusTimeConstant);
    dof_.focusDistance =
        1.0f / glm::mix(1.0f / dof_.focusDistance, 1.0f / focusTarget_, alpha);
}

void App::drawMaterialControls(uint32_t materialIndex, const SceneMaterial& entry) {
    Material edited = entry.material;

    // Leave room for the longest label; the nodes are indented, so the default
    // 65% split clips "Transparency".
    ImGui::PushItemWidth(-104.0f);

    // Every widget, its range and its tooltip come from Material's property
    // description (vsd-render's src/vsd/properties.cpp). Transparency is fixed=1, so
    // lockFixed greys it out with the reason; frost needs the two reasons only
    // this run knows.
    //
    // Frosting is only ever read by two things, and both are latched at
    // construction from the scene's authored blur and the command line. Showing
    // the slider greyed with a reason beats hiding it and leaving the panel
    // quietly incomplete.
    const bool blurRead  = renderer_->usesRefraction() || renderer_->usesShadowSoftening();
    const bool frostLive = entry.transparent && blurRead;
    vsd::ui::PropertyEditOptions options;
    options.lockFixed      = true;
    options.disabledReason = [&](const props::property& p) -> const char* {
        if (p.name != "blur" || frostLive) return nullptr;
        return entry.transparent
                   ? "Nothing in this run reads blur: neither see-through blur\n"
                     "nor softened transparent shadows is active."
                   : "Frosting scatters the view through a surface, so it means\n"
                     "nothing on an opaque one.";
    };
    const bool changed = vsd::ui::editProperties(edited, options);

    ImGui::PopItemWidth();

    if (changed) renderer_->editMaterial(materialIndex, edited);
}

void App::drawSelectionUi() {
    if (!uiVisible_ || selectedObject_ < 0) return;

    const SceneData& scene = renderer_->scene();
    if (static_cast<size_t>(selectedObject_) >= scene.objects.size()) return;
    const SceneObjectInfo& object = scene.objects[static_cast<size_t>(selectedObject_)];

    ImGui::SetNextWindowPos(ImVec2(ImGui::GetIO().DisplaySize.x - 396.0f, 16.0f),
                            ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(380.0f, 0.0f), ImGuiCond_FirstUseEver);
    // The title is the fixed string, never the object's name: ImGui keys the
    // geometry it saves to imgui.ini on the title, so a per-object title would
    // mint an entry per click.
    if (ImGui::Begin("Selection")) {
        ImGui::Text("%s #%d", object.name.c_str(), selectedObject_);
        ImGui::Separator();

        // Above the materials, because it is what decides which materials the
        // headings below are showing. The watch's four variants reach seventeen
        // materials its primitives never name - without this they are loaded,
        // batched and unreachable.
        if (object.variantSet >= 0) {
            const SceneVariantSet& variants =
                scene.variantSets[static_cast<size_t>(object.variantSet)];
            // Entry 0 is not one of the file's variants: glTF has no default
            // variant, and what the primitives themselves assign is a real
            // choice the dropdown has to offer back after a switch.
            const char* current = variants.active == 0
                                      ? "as authored"
                                      : variants.names[variants.active - 1].c_str();
            const auto options = static_cast<uint32_t>(variants.names.size() + 1);
            // Applied after the combo closes rather than inside it: the call
            // rewrites the material entries the loop below is about to read.
            int32_t    chosen = -1;
            ImGui::PushItemWidth(-1.0f);
            if (ImGui::BeginCombo("##variant", current)) {
                for (uint32_t option = 0; option < options; ++option) {
                    const char* label =
                        option == 0 ? "as authored" : variants.names[option - 1].c_str();
                    if (ImGui::Selectable(label, option == variants.active)) {
                        chosen = static_cast<int32_t>(option);
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::PopItemWidth();
            if (chosen >= 0) {
                renderer_->selectVariant(static_cast<uint32_t>(object.variantSet),
                                         static_cast<uint32_t>(chosen));
            }
            ImGui::Separator();
        }

        for (const uint32_t materialIndex : object.materials) {
            const SceneMaterial& entry = scene.materials[materialIndex];
            // Twelve nodes on the watch share every widget label below.
            ImGui::PushID(static_cast<int>(materialIndex));

            // Always, not Once: Once fires one time per session, and what is
            // wanted is one time per pick. The ray reports which material it
            // hit, so a click on the bezel opens the bezel.
            if (static_cast<int32_t>(materialIndex) == selectedMaterial_) {
                ImGui::SetNextItemOpen(true, ImGuiCond_Always);
            }
            if (ImGui::TreeNodeEx("material", ImGuiTreeNodeFlags_SpanAvailWidth, "%s%s",
                                  entry.name.empty() ? "material" : entry.name.c_str(),
                                  entry.transparent ? "  (transparent)" : "")) {
                drawMaterialControls(materialIndex, entry);
                ImGui::TreePop();
            }
            ImGui::PopID();
        }
    }
    ImGui::End();

    // The forced open belongs to the frame the pick landed on. Leaving it set
    // would make the node impossible to collapse.
    selectedMaterial_ = -1;
}

CameraInput App::pollInput() {
    CameraInput input;

    // Do not drive the camera with keystrokes and drags the panel is using.
    if (config_.ui && ImGui::GetCurrentContext()) {
        const ImGuiIO& io = ImGui::GetIO();
        if (io.WantCaptureMouse || io.WantCaptureKeyboard) {
            lastMouseX_ = 0.0;
            lastMouseY_ = 0.0;
            glfwGetCursorPos(window_, &lastMouseX_, &lastMouseY_);
            return input;
        }
    }

    auto held = [this](int key) { return glfwGetKey(window_, key) == GLFW_PRESS; };
    if (held(GLFW_KEY_W)) input.move.z += 1.0f;
    if (held(GLFW_KEY_S)) input.move.z -= 1.0f;
    if (held(GLFW_KEY_D)) input.move.x += 1.0f;
    if (held(GLFW_KEY_A)) input.move.x -= 1.0f;
    if (held(GLFW_KEY_E)) input.move.y += 1.0f;
    if (held(GLFW_KEY_Q)) input.move.y -= 1.0f;
    input.boost = held(GLFW_KEY_LEFT_SHIFT) || held(GLFW_KEY_RIGHT_SHIFT);

    double mouseX = 0.0, mouseY = 0.0;
    glfwGetCursorPos(window_, &mouseX, &mouseY);

    const bool rightDown =
        glfwGetMouseButton(window_, GLFW_MOUSE_BUTTON_RIGHT) == GLFW_PRESS;
    if (rightDown && !looking_) {
        // Start of a drag: swallow the first delta so the view doesn't jump.
        glfwSetInputMode(window_, GLFW_CURSOR, GLFW_CURSOR_DISABLED);
        looking_ = true;
    } else if (!rightDown && looking_) {
        glfwSetInputMode(window_, GLFW_CURSOR, GLFW_CURSOR_NORMAL);
        looking_ = false;
    } else if (rightDown) {
        input.lookDelta = {static_cast<float>(mouseX - lastMouseX_),
                           static_cast<float>(mouseY - lastMouseY_)};
    }

    lastMouseX_ = mouseX;
    lastMouseY_ = mouseY;
    return input;
}

glm::vec3 App::lightPosition(uint32_t light) const {
    // A lissajous path, so the light sweeps across the boxes instead of just
    // circling them at a constant distance.
    const LightPath& path = kLightPaths[light];
    const float      t    = lightTime_ * path.speed + path.phase;
    return {std::cos(t) * path.radiusX,
            path.height + std::sin(t * path.freqY) * path.bob,
            std::sin(t * path.freqZ) * path.radiusZ};
}

void App::updateWindowTitle(float fps) {
    char title[160];
    std::snprintf(title, sizeof(title),
                  "Vulkan shadow demo - %.0f fps - %u instances - %u^2 shadow cube - %ux MSAA",
                  fps, renderer_->scene().instanceCount(), config_.shadowSize,
                  static_cast<uint32_t>(renderer_->sampleCount()));
    glfwSetWindowTitle(window_, title);
}

void App::run() {
    previousFrame_    = Clock::now();
    titleTimestamp_   = previousFrame_;
    framesThisSecond_ = 0;
    frameIndex_       = 0;
    steadyFrames_     = 0;

#ifdef __EMSCRIPTEN__
    // The browser calls back once per display refresh; a spent frame budget
    // stops the loop and leaves the last frame on the canvas.
    emscripten_set_main_loop_arg(
        [](void* self) {
            App* app = static_cast<App*>(self);
            if (!app->frame()) {
                emscripten_cancel_main_loop();
                app->reportStats();
            }
        },
        this, 0, false);
#else
    while (!glfwWindowShouldClose(window_) && frame()) {
    }
    device_->waitIdle();
    reportStats();
#endif
}

bool App::frame() {
    const bool fixedStep = config_.frameLimit > 0;
    {
        glfwPollEvents();

        const auto  now = Clock::now();
        const float realDelta =
            std::chrono::duration<float>(now - previousFrame_).count();
        previousFrame_ = now;

        const float delta = fixedStep ? kFixedDeltaTime : std::min(realDelta, 0.1f);
        if (!lightPaused_) lightTime_ += delta;
        if (!animationPaused_) animationTime_ += delta * animationSpeed_;

        // Same reason: no interactive camera control during a fixed-budget run.
        camera_.update(delta, fixedStep ? CameraInput{} : pollInput());

        // Between frames, where restarting the renderer - and with it ImGui's
        // Vulkan backend - is safe.
        if (!pendingScene_.empty()) {
            const std::string wanted = std::exchange(pendingScene_, {});
#ifdef __EMSCRIPTEN__
            // A scene may place glTF models the page has not downloaded yet,
            // and the page fetches them before main() runs - so a new scene
            // is a new page load, keeping the other URL options.
            EM_ASM(
                {
                    const url = new URL(window.location.href);
                    url.searchParams.set('scene', UTF8ToString($0));
                    window.location.href = url.toString();
                },
                wanted.c_str());
            return true;
#endif
            try {
                loadScene(wanted);
                sceneStatus_ = "loaded " + wanted;
            } catch (const std::exception& error) {
                // The old renderer is still standing: loadScene builds the new
                // scene before it retires the old one.
                sceneStatus_ = std::string("failed: ") + error.what();
                std::cerr << "scene load failed: " << error.what() << "\n";
            }
        }

        // Validation coverage: cross the on/off boundary - twin to plain scene
        // pass, depth left read-only then cleared - many times in one run.
        if (config_.dofCycle > 0 && frameIndex_ > 0 && frameIndex_ % config_.dofCycle == 0) {
            dof_.enabled = !dof_.enabled;
        }

        if (uiActive()) {
#ifdef __EMSCRIPTEN__
            ImGui_ImplWGPU_NewFrame();
#else
            ImGui_ImplVulkan_NewFrame();
#endif
            ImGui_ImplGlfw_NewFrame();
            ImGui::NewFrame();
            // Inside the frame and before the panel is laid out: this is where
            // the press edge and a WantCaptureMouse belonging to this frame
            // both exist.
            servicePick();
            drawUi();
            drawSelectionUi();
            ImGui::Render();
        }
        // Outside the ImGui block, so a --screenshot run autofocuses too.
        updateFocus(delta, frameIndex_);

        FrameContext frameContext;
        frameContext.view           = camera_.view();
        frameContext.proj           = camera_.projection(swapchain_->aspectRatio());
        frameContext.cameraPos      = camera_.position();
        frameContext.ambientColor     = ambientColor_;
        frameContext.ambientIntensity = ambientIntensity_;
        frameContext.exposure         = exposure_;
        frameContext.animationTime    = animationTime_;
        frameContext.dof              = dof_;
        for (uint32_t light = 0; light < config_.lightCount; ++light) {
            frameContext.lights[light].position  = lightPosition(light);
            frameContext.lights[light].color     = kLightPaths[light].color;
            frameContext.lights[light].intensity = kLightPaths[light].intensity;
        }

        // Capture on the final frame, once the scene has settled.
        if (config_.frameLimit > 0 && !config_.screenshotPath.empty() &&
            frameIndex_ == config_.frameLimit - 1) {
            renderer_->requestScreenshot(config_.screenshotPath);
        }

        renderer_->drawFrame(frameContext);

        ++frameIndex_;
        // Steady-state frame time for --stats: wall clock from the end of a
        // short warm-up (pipeline first use, the first uploads) to the last
        // frame, so it includes neither process start-up nor scene building.
        if (frameIndex_ == kStatsWarmupFrames) steadyStart_ = Clock::now();
        if (frameIndex_ > kStatsWarmupFrames) ++steadyFrames_;
        ++framesThisSecond_;
        if (std::chrono::duration<float>(now - titleTimestamp_).count() >= 0.25f) {
            const float elapsed = std::chrono::duration<float>(now - titleTimestamp_).count();
            updateWindowTitle(static_cast<float>(framesThisSecond_) / elapsed);
            framesThisSecond_ = 0;
            titleTimestamp_   = now;
        }
    }
    return !(config_.frameLimit > 0 && frameIndex_ >= config_.frameLimit);
}

void App::reportStats() {
    const auto steadyEnd = Clock::now();

    if (config_.stats) {
        const Renderer::GpuTimings timings = renderer_->gpuTimings();
        if (!timings.available()) {
            std::cout << "\nGPU timings unavailable (no timestamp query support)\n";
        } else {
            std::cout << "\nAverage GPU time per frame over " << timings.samples
                      << " frames:\n";
            std::printf("  shadow pass  %7.3f ms\n", timings.shadowMs);
            std::printf("  scene pass   %7.3f ms  (%s)\n", timings.sceneMs,
                        renderer_->usesDepthPrepass() ? "depth prepass + shading"
                                                      : "shading only");
            if (timings.dofSamples > 0) {
                // The widest gather this run could reach: the cap is in
                // full-res pixels, the rings are laid out at half res.
                const float cap = std::clamp(dof_.maxBlurPx, 0.0f, kDofMaxRadiusPx);
                std::printf("  dof passes   %7.3f ms  (half-res gather, up to %d taps)\n",
                            timings.dofMs, dofTapCount(dofRingCount(0.5f * cap)));
            }
            std::printf("  total        %7.3f ms\n",
                        timings.shadowMs + timings.sceneMs + timings.dofMs);
        }
#ifndef __EMSCRIPTEN__
        // The WebGPU renderer draws everything; only the Vulkan one culls.
        const Renderer::CullStats& cull = renderer_->cullStats();
        std::printf("\nFrustum culling (%s), last frame, in instances:\n"
                    "  camera       %u drawn, %u culled\n"
                    "  shadows      %u drawn, %u culled (summed over shadow passes)\n",
                    config_.frustumCulling ? "on" : "off", cull.cameraDrawn, cull.cameraCulled,
                    cull.shadowDrawn, cull.shadowCulled);
#endif
        if (steadyFrames_ > 0) {
            const double ms =
                std::chrono::duration<double, std::milli>(steadyEnd - steadyStart_).count();
            std::printf("\nFrame time (wall clock, frames %d-%d): %.3f ms\n",
                        kStatsWarmupFrames + 1, kStatsWarmupFrames + steadyFrames_,
                        ms / steadyFrames_);
        }
    }
}

}  // namespace vsd
