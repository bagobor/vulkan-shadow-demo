#pragma once

#include "camera.hpp"
#include "config.hpp"
#include "device.hpp"
#include "renderer.hpp"
#include "swapchain.hpp"

#include <memory>

struct GLFWwindow;

namespace vsd {

class App {
public:
    explicit App(const Config& config);
    ~App();

    App(const App&) = delete;
    App& operator=(const App&) = delete;

    void run();

private:
    void        initWindow();
    CameraInput pollInput();
    glm::vec3   lightPosition(uint32_t light) const;
    void        updateWindowTitle(float fps);

    static void framebufferResizeCallback(GLFWwindow* window, int width, int height);
    static void keyCallback(GLFWwindow* window, int key, int scancode, int action, int mods);

    Config      config_;
    GLFWwindow* window_ = nullptr;

    std::unique_ptr<Device>    device_;
    std::unique_ptr<Swapchain> swapchain_;
    std::unique_ptr<Renderer>  renderer_;

    Camera camera_;
    double lastMouseX_ = 0.0;
    double lastMouseY_ = 0.0;
    bool   looking_    = false;

    float lightTime_   = 0.0f;
    bool  lightPaused_ = false;
};

}  // namespace vsd
