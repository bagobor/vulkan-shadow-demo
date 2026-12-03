#pragma once

#include "vsd/camera.hpp"
#include "vsd/config.hpp"
#ifdef __EMSCRIPTEN__
#include "web/web_renderer.hpp"
#else
#include "vsd/device.hpp"
#include "vsd/renderer.hpp"
#include "vsd/swapchain.hpp"
#endif

#include <chrono>
#include <memory>
#include <string>
#include <vector>

struct GLFWwindow;

namespace vsd {

class App {
public:
    explicit App(const Config& config);
    ~App();

    App(const App&) = delete;
    App& operator=(const App&) = delete;

    // Natively, runs the frame loop until the window closes or the frame
    // budget is spent. In the browser it hands frame() to the page's
    // animation loop and returns at once; the App then lives as long as the page.
    void run();
#ifndef __EMSCRIPTEN__
    // What the Vulkan validation layer made of the run (Config::validation).
    bool     validationActive() const { return device_ && device_->validationActive(); }
    uint32_t validationErrorCount() const { return device_ ? device_->validationErrorCount() : 0; }
#endif

private:
    using Clock = std::chrono::steady_clock;

    // One iteration of the frame loop. False once a --frames budget is spent.
    bool        frame();
    // The --stats report, after the last frame.
    void        reportStats();
    void        initWindow();
    void        initUi();
    // Dear ImGui's renderer backend, drawn through the renderer's overlay
    // hook. Natively it is compiled for the renderer's final render pass, so
    // it starts after every new renderer and stops before that renderer goes.
    void        startUiBackend();
    void        stopUiBackend();
    bool        uiActive() const;
    void        drawUi();
    // One line for the startup banner: what depth of field will do, or why not.
    std::string dofBanner() const;
    // The Selection window: one collapsible node per material of the picked
    // object. A second window rather than a section of Scene controls, because
    // the watch alone contributes twelve nodes.
    void        drawSelectionUi();
    // The widgets inside one material node. Copy-and-commit: Renderer::scene()
    // is const, so each widget edits a local copy and a change is pushed back
    // through Renderer::editMaterial().
    void        drawMaterialControls(uint32_t materialIndex, const SceneMaterial& entry);
    // Casts a ray through the cursor and updates the selection. Called from
    // inside the ImGui frame, which is where the press edge, a WantCaptureMouse
    // that is current for this frame, and a cursor and window measured in the
    // same units are all available for free.
    void        servicePick();
    // The "Depth of field" section of Scene controls.
    void        drawDofUi();
    // Autofocus and the F key's one-shot centre focus. Runs outside the ImGui
    // block, so a --screenshot run, which has no panel, still focuses.
    void        updateFocus(float delta, int frameIndex);
    // Resolves, parses and builds the scene BEFORE touching the live renderer,
    // so a bad file leaves the current scene on screen instead of nothing.
    void        loadScene(const std::string& nameOrPath);
    CameraInput pollInput();
    glm::vec3   lightPosition(uint32_t light) const;
    void        updateWindowTitle(float fps);

    static void framebufferResizeCallback(GLFWwindow* window, int width, int height);
    static void keyCallback(GLFWwindow* window, int key, int scancode, int action, int mods);

    Config      config_;
    GLFWwindow* window_ = nullptr;

    // Live controls, seeded from the config and owned by the UI thereafter.
    glm::vec3 ambientColor_{0.42f, 0.52f, 0.72f};
    float     ambientIntensity_ = 0.26f;
    float     exposure_         = 1.0f;
    // Depth of field. Lives here, not in the renderer, so it survives a scene
    // reload; the renderer only decides per frame whether it can apply it.
    DofSettings dof_;
    // Where autofocus is heading, as a planar distance; dof_.focusDistance
    // follows it in diopters. Unlocked until the first probe hits something,
    // which then snaps rather than racking in from wherever focus was.
    float       focusTarget_          = kDofDefaultFocusM;
    bool        focusLocked_          = false;
    bool        focusCentreRequested_ = false;  // set by F, consumed by updateFocus()
    // The centre probe is a CPU ray cast over every triangle, so it runs every
    // sixth frame rather than every frame; smoothing hides the cadence.
    static constexpr int   kAutofocusInterval = 6;
    static constexpr float kFocusTimeConstant = 0.12f;  // seconds

    // glTF animation clock. Advances on the same fixed timestep as everything
    // else under --frames, so a capture of an animated scene is reproducible.
    float     animationTime_    = 0.0f;
    float     animationSpeed_   = 1.0f;
    bool      animationPaused_  = false;

    // Scene picker state.
    std::vector<std::string> sceneNames_;
    int                      selectedScene_ = 0;
    std::string              sceneLabel_;
    std::string              sceneStatus_;
    // Set by the Load button, acted on between frames: swapping the renderer
    // also restarts ImGui's Vulkan backend, which must not happen in the middle
    // of an ImGui frame the backend is already recording into.
    std::string              pendingScene_;
    bool                     uiVisible_ = true;
#ifndef __EMSCRIPTEN__
    // Whether ImGui's Vulkan backend is initialised and drawing as the
    // renderer's overlay. The web build draws its panel another way.
    bool                     uiBackendReady_ = false;
#endif

    // Indices into the live SceneData, so loadScene() clears both before it
    // retires the scene that gave them meaning. `selectedMaterial_` is not part
    // of the selection: it names the node the ray hit, is consumed by the next
    // Selection window, and goes back to -1 there.
    int32_t                  selectedObject_   = -1;
    int32_t                  selectedMaterial_ = -1;

    std::unique_ptr<Device>    device_;
    std::unique_ptr<Swapchain> swapchain_;
    std::unique_ptr<Renderer>  renderer_;

    Camera camera_;
    double lastMouseX_ = 0.0;
    double lastMouseY_ = 0.0;
    bool   looking_    = false;

    float lightTime_   = 0.0f;
    bool  lightPaused_ = false;

    // Frame loop bookkeeping, kept across frame() calls.
    static constexpr int kStatsWarmupFrames = 30;
    Clock::time_point previousFrame_{};
    Clock::time_point titleTimestamp_{};
    Clock::time_point steadyStart_{};
    int               framesThisSecond_ = 0;
    int               frameIndex_       = 0;
    int               steadyFrames_     = 0;
};

}  // namespace vsd
