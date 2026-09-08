#include "app.hpp"

#include "scene_file.hpp"

#include <GLFW/glfw3.h>

#include <chrono>
#include <cmath>
#include <cstdio>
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
constexpr LightPath kLightPaths[kLightCount] = {
    // Warm key light, the closest thing to the original single lamp.
    {0.35f, 30.0f, 30.0f, 18.0f, 6.0f, 0.0f, 1.3f, 0.70f, {1.00f, 0.90f, 0.78f}, 4.2f},
    // Cool fill, sweeping the other way and lower.
    {0.27f, 38.0f, 22.0f, 13.0f, 4.0f, 2.1f, 0.8f, 1.10f, {0.42f, 0.62f, 1.00f}, 2.6f},
    // A green accent, faster and tighter.
    {0.46f, 22.0f, 34.0f, 21.0f, 7.0f, 4.2f, 1.7f, 0.55f, {0.40f, 1.00f, 0.55f}, 2.2f},
};

// Fixed timestep when a frame budget is set, so --screenshot is reproducible.
constexpr float kFixedDeltaTime = 1.0f / 60.0f;

}  // namespace

App::App(const Config& config) : config_(config) {
    initWindow();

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

    int width = 0, height = 0;
    glfwGetFramebufferSize(window_, &width, &height);
    const VkExtent2D extent{static_cast<uint32_t>(width), static_cast<uint32_t>(height)};

    swapchain_ = std::make_unique<Swapchain>(*device_, extent, config_.vsync, config_.hdrOutput);

    const std::string      scenePath   = resolveScenePath(config_.scenePath);
    const SceneDescription description = loadSceneFile(scenePath, config_.boxCount, config_.seed);
    SceneData              sceneData   = buildScene(description.name, description.objects);
    const uint32_t transparentCount =
        static_cast<uint32_t>(sceneData.transparentInstances.size());

    renderer_ = std::make_unique<Renderer>(*device_, *swapchain_, config_, std::move(sceneData),
                                           [this]() {
        int w = 0, h = 0;
        glfwGetFramebufferSize(window_, &w, &h);
        // Block while minimised rather than creating a zero-sized swapchain.
        while (w == 0 || h == 0) {
            glfwWaitEvents();
            glfwGetFramebufferSize(window_, &w, &h);
        }
        return VkExtent2D{static_cast<uint32_t>(w), static_cast<uint32_t>(h)};
                                           });

    std::cout << "GPU:      " << device_->deviceName() << "\n"
              << "Surface:  " << swapchain_->extent().width << "x"
              << swapchain_->extent().height << ", " << swapchain_->imageCount()
              << " images, " << static_cast<uint32_t>(renderer_->sampleCount()) << "x MSAA, "
              << swapchain_->presentModeName() << "\n"
              << "Output:   linear HDR scene target, tonemapped once to "
              << swapchain_->colorModeName() << "\n"
              << "Scene:    \"" << description.name << "\" from " << scenePath << "\n"
              << "          " << renderer_->scene().objectCount() << " objects ("
              << transparentCount << " transparent), " << renderer_->triangleCount()
              << " triangles\n"
              << "Shaders:  techniques ";
    const std::vector<std::string> techniques = renderer_->shaderTechniques();
    for (size_t i = 0; i < techniques.size(); ++i) {
        std::cout << (i ? ", " : "") << techniques[i];
    }
    std::cout << "\n"
              << "Depth:    "
              << (renderer_->usesDepthPrepass() ? "depth-only prepass, then shading"
                                                : "single pass, no prepass")
              << "\n"
              << "Lights:   " << kLightCount << " animated point lights, each casting shadows\n"
              << "Shadows:  " << config_.shadowSize << "^2 cubemap x " << kLightCount << ", "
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
              << "Controls: WASD/QE move, hold RMB to look, Shift boost,\n"
              << "          Space pause light, R reset camera, P screenshot, Esc quit\n";
}

App::~App() {
    // Renderer must die before the swapchain and device.
    renderer_.reset();
    swapchain_.reset();
    device_.reset();
    if (window_) glfwDestroyWindow(window_);
    glfwTerminate();
}

void App::initWindow() {
    if (!glfwInit()) throw std::runtime_error("glfwInit failed");
    if (!glfwVulkanSupported()) {
        glfwTerminate();
        throw std::runtime_error(
            "GLFW reports no Vulkan loader. On macOS install MoltenVK "
            "(brew install molten-vk vulkan-loader) or the LunarG Vulkan SDK.");
    }

    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    window_ = glfwCreateWindow(static_cast<int>(config_.windowWidth),
                               static_cast<int>(config_.windowHeight),
                               "Vulkan shadow demo", nullptr, nullptr);
    if (!window_) {
        glfwTerminate();
        throw std::runtime_error("failed to create a window");
    }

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
        default: break;
    }
}

CameraInput App::pollInput() {
    CameraInput input;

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
                  "Vulkan shadow demo - %.0f fps - %u objects - %u^2 shadow cube - %ux MSAA",
                  fps, renderer_->scene().objectCount(), config_.shadowSize,
                  static_cast<uint32_t>(renderer_->sampleCount()));
    glfwSetWindowTitle(window_, title);
}

void App::run() {
    using Clock = std::chrono::steady_clock;

    auto previous       = Clock::now();
    auto titleTimestamp = previous;
    int  framesThisSecond = 0;
    int  frameIndex       = 0;

    const bool fixedStep = config_.frameLimit > 0;

    while (!glfwWindowShouldClose(window_)) {
        glfwPollEvents();

        const auto  now = Clock::now();
        const float realDelta =
            std::chrono::duration<float>(now - previous).count();
        previous = now;

        const float delta = fixedStep ? kFixedDeltaTime : std::min(realDelta, 0.1f);
        if (!lightPaused_) lightTime_ += delta;

        // Same reason: no interactive camera control during a fixed-budget run.
        camera_.update(delta, fixedStep ? CameraInput{} : pollInput());

        FrameContext frameContext;
        frameContext.view           = camera_.view();
        frameContext.proj           = camera_.projection(swapchain_->aspectRatio());
        frameContext.cameraPos      = camera_.position();
        for (uint32_t light = 0; light < kLightCount; ++light) {
            frameContext.lights[light].position  = lightPosition(light);
            frameContext.lights[light].color     = kLightPaths[light].color;
            frameContext.lights[light].intensity = kLightPaths[light].intensity;
        }

        // Capture on the final frame, once the scene has settled.
        if (config_.frameLimit > 0 && !config_.screenshotPath.empty() &&
            frameIndex == config_.frameLimit - 1) {
            renderer_->requestScreenshot(config_.screenshotPath);
        }

        renderer_->drawFrame(frameContext);

        ++frameIndex;
        ++framesThisSecond;
        if (std::chrono::duration<float>(now - titleTimestamp).count() >= 0.25f) {
            const float elapsed = std::chrono::duration<float>(now - titleTimestamp).count();
            updateWindowTitle(static_cast<float>(framesThisSecond) / elapsed);
            framesThisSecond = 0;
            titleTimestamp   = now;
        }

        if (config_.frameLimit > 0 && frameIndex >= config_.frameLimit) break;
    }

    device_->waitIdle();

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
            std::printf("  total        %7.3f ms\n", timings.shadowMs + timings.sceneMs);
        }
    }
}

}  // namespace vsd
