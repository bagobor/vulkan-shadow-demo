// The smallest program that uses vsd::render on its own: a GLFW window, a
// scene built in code - a procedural torus with a checker texture, a frosted
// glass panel, a few built-in primitives - two shadow-casting lights, and an
// object moved every frame with Renderer::setObjectTransform.
//
//     vsd_mesh_viewer                                  # interactive, Esc quits
//     vsd_mesh_viewer --frames 120 --screenshot out.bmp
//
// Nothing here comes from the demo program: no scene file, no ImGui, no App.
#include <vsd/camera.hpp>
#include <vsd/device.hpp>
#include <vsd/model_builder.hpp>
#include <vsd/renderer.hpp>
#include <vsd/swapchain.hpp>

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include <glm/gtc/matrix_transform.hpp>

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <iostream>
#include <memory>
#include <numbers>
#include <string>
#include <vector>

namespace {

// A torus around the Y axis: `ring` is the distance from the centre to the
// middle of the tube, `tube` the tube's radius. UVs run once around each way.
void makeTorus(float ring, float tube, uint32_t segments, uint32_t sides,
               std::vector<vsd::Vertex>& vertices, std::vector<uint32_t>& indices) {
    constexpr float kTau = 2.0f * std::numbers::pi_v<float>;
    for (uint32_t i = 0; i <= segments; ++i) {
        const float u = static_cast<float>(i) / static_cast<float>(segments);
        const float a = u * kTau;
        const glm::vec3 centre{std::cos(a) * ring, 0.0f, std::sin(a) * ring};
        for (uint32_t j = 0; j <= sides; ++j) {
            const float v = static_cast<float>(j) / static_cast<float>(sides);
            const float b = v * kTau;
            const glm::vec3 normal{std::cos(a) * std::cos(b), std::sin(b),
                                   std::sin(a) * std::cos(b)};
            vsd::Vertex vertex{};
            vertex.position = centre + normal * tube;
            vertex.normal   = normal;
            vertex.uv       = {u * 4.0f, v, 0.0f, 0.0f};
            vertices.push_back(vertex);
        }
    }
    const uint32_t stride = sides + 1;
    for (uint32_t i = 0; i < segments; ++i) {
        for (uint32_t j = 0; j < sides; ++j) {
            const uint32_t a = i * stride + j, b = (i + 1) * stride + j;
            // Counter-clockwise seen from outside, which is what the scene
            // pipeline treats as front-facing.
            indices.insert(indices.end(), {a, a + 1, b, b, a + 1, b + 1});
        }
    }
}

// An 8x8 checker of two colours, `size` pixels square, RGBA8.
std::vector<uint8_t> checker(uint32_t size, glm::u8vec3 one, glm::u8vec3 two) {
    std::vector<uint8_t> pixels(static_cast<size_t>(size) * size * 4);
    for (uint32_t y = 0; y < size; ++y) {
        for (uint32_t x = 0; x < size; ++x) {
            const bool     odd = ((x * 8 / size) + (y * 8 / size)) % 2 != 0;
            const auto     c   = odd ? one : two;
            uint8_t* const p   = &pixels[(static_cast<size_t>(y) * size + x) * 4];
            p[0] = c.r; p[1] = c.g; p[2] = c.b; p[3] = 255;
        }
    }
    return pixels;
}

glm::mat4 place(glm::vec3 at, glm::vec3 scale = glm::vec3(1.0f)) {
    return glm::scale(glm::translate(glm::mat4(1.0f), at), scale);
}

// The torus is object 1 (see buildScene below); this is where it sits at `t`.
glm::mat4 torusAt(float t) {
    glm::mat4 m = glm::translate(glm::mat4(1.0f), {0.0f, 2.2f, 0.0f});
    m = glm::rotate(m, t * 0.7f, {0.0f, 1.0f, 0.0f});
    return glm::rotate(m, 1.1f, {1.0f, 0.0f, 0.0f});
}
constexpr uint32_t kTorusObject = 1;

vsd::SceneData buildScene() {
    std::vector<vsd::SceneObject> objects;

    vsd::SceneObject ground;
    ground.primitive      = vsd::Primitive::Plane;
    ground.model          = place({0.0f, 0.0f, 0.0f}, {40.0f, 1.0f, 40.0f});
    ground.material.color = {0.55f, 0.55f, 0.58f};
    ground.material.roughness = 0.9f;
    ground.grid           = true;
    ground.name           = "ground";
    objects.push_back(ground);

    // A mesh built in code, with a texture made in code.
    vsd::ModelBuilder builder;
    const int32_t image =
        builder.addImage(256, 256, checker(256, {230, 180, 60}, {40, 60, 120}), "checker");
    vsd::MaterialTextures maps;
    maps.slots[vsd::MaterialTextures::BaseColor].image = image;
    const uint32_t textured = builder.addTextureSet(maps);

    std::vector<vsd::Vertex> vertices;
    std::vector<uint32_t>    indices;
    makeTorus(1.4f, 0.5f, 96, 32, vertices, indices);
    vsd::Material torusMaterial;
    torusMaterial.color     = {1.0f, 1.0f, 1.0f};  // multiplies the map
    torusMaterial.roughness = 0.35f;
    torusMaterial.metallic  = 0.1f;
    builder.addPart(std::move(vertices), std::move(indices), torusMaterial, textured, "checker");

    vsd::SceneObject torus;
    torus.mesh  = builder.build();
    torus.model = torusAt(0.0f);
    torus.name  = "torus";
    objects.push_back(torus);  // kTorusObject

    // The same mesh again, still: one upload, two placements.
    vsd::SceneObject small = torus;
    small.model = glm::rotate(place({-4.5f, 0.35f, 2.0f}, glm::vec3(0.5f)), 0.0f,
                              {0.0f, 1.0f, 0.0f});
    small.name  = "small torus";
    objects.push_back(small);

    vsd::SceneObject sphere;
    sphere.primitive          = vsd::Primitive::Sphere;
    sphere.model              = place({4.0f, 1.0f, 1.5f}, glm::vec3(2.0f));
    sphere.material.color     = {0.15f, 0.55f, 0.6f};
    sphere.material.roughness = 0.3f;
    objects.push_back(sphere);

    vsd::SceneObject column;
    column.primitive          = vsd::Primitive::Cylinder;
    column.model              = place({-4.5f, 1.5f, -2.0f}, {1.2f, 3.0f, 1.2f});
    column.material.color     = {0.7f, 0.15f, 0.12f};
    column.material.roughness = 0.6f;
    objects.push_back(column);

    // Frosted glass: tints and softens the shadow it casts, blurs the view.
    vsd::SceneObject glass;
    glass.primitive             = vsd::Primitive::Box;
    glass.model                 = place({0.5f, 1.6f, 3.6f}, {5.0f, 3.2f, 0.12f});
    glass.material.color        = {0.55f, 0.85f, 0.75f};
    glass.material.transparency = 0.65f;
    glass.material.roughness    = 0.1f;
    glass.material.blur         = 0.5f;
    objects.push_back(glass);

    return vsd::buildScene("mesh viewer", objects);
}

}  // namespace

int main(int argc, char** argv) {
    int         frameLimit = 0;
    std::string screenshot;
    uint32_t    width = 1280, height = 720;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--frames" && i + 1 < argc) frameLimit = std::atoi(argv[++i]);
        else if (arg == "--screenshot" && i + 1 < argc) screenshot = argv[++i];
        else if (arg == "--width" && i + 1 < argc) width = static_cast<uint32_t>(std::atoi(argv[++i]));
        else if (arg == "--height" && i + 1 < argc) height = static_cast<uint32_t>(std::atoi(argv[++i]));
        else {
            std::cerr << "usage: " << argv[0]
                      << " [--frames N] [--screenshot out.bmp] [--width W] [--height H]\n";
            return 2;
        }
    }
    if (!screenshot.empty() && frameLimit <= 0) frameLimit = 1;

    try {
        if (!glfwInit()) throw std::runtime_error("glfwInit failed");
        // Releases GLFW on every way out of this block, errors included.
        struct Glfw {
            GLFWwindow* window = nullptr;
            ~Glfw() {
                if (window) glfwDestroyWindow(window);
                glfwTerminate();
            }
        } glfw;
        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
        GLFWwindow* window = glfwCreateWindow(static_cast<int>(width), static_cast<int>(height),
                                              "vsd::render mesh viewer", nullptr, nullptr);
        if (!window) throw std::runtime_error("glfwCreateWindow failed");
        glfw.window = window;

        vsd::Config config;
        config.ui               = false;  // no ImGui here
        config.dynamicObjects   = true;   // the torus moves every frame
        config.lightCount       = 2;
        config.shadowLightCount = 2;
        config.vsync            = frameLimit == 0;

        uint32_t     extensionCount = 0;
        const char** extensions     = glfwGetRequiredInstanceExtensions(&extensionCount);
        if (!extensions) throw std::runtime_error("no Vulkan support in GLFW");

        {
            vsd::Device device(config,
                               std::vector<const char*>(extensions, extensions + extensionCount),
                               [window](VkInstance instance) {
                                   VkSurfaceKHR surface = VK_NULL_HANDLE;
                                   VK_CHECK(glfwCreateWindowSurface(instance, window, nullptr,
                                                                    &surface));
                                   return surface;
                               });

            auto framebufferExtent = [window]() {
                int w = 0, h = 0;
                glfwGetFramebufferSize(window, &w, &h);
                while (w == 0 || h == 0) {  // minimised: wait rather than build 0x0
                    glfwWaitEvents();
                    glfwGetFramebufferSize(window, &w, &h);
                }
                return VkExtent2D{static_cast<uint32_t>(w), static_cast<uint32_t>(h)};
            };

            vsd::Swapchain swapchain(device, framebufferExtent(), config.vsync, false);
            vsd::Renderer  renderer(device, swapchain, config, buildScene(), framebufferExtent);
            std::cout << "vsd::render on " << device.deviceName() << ": "
                      << renderer.scene().objects.size() << " objects, "
                      << renderer.triangleCount() << " triangles\n";

            vsd::Camera camera;
            camera.aimAt({0.0f, 1.5f, 0.0f});
            camera.startAt({7.5f, 6.0f, 11.0f});

            glfwSetWindowUserPointer(window, &renderer);
            glfwSetFramebufferSizeCallback(window, [](GLFWwindow* w, int, int) {
                static_cast<vsd::Renderer*>(glfwGetWindowUserPointer(w))->notifyResize();
            });

            for (int frame = 0; !glfwWindowShouldClose(window); ++frame) {
                glfwPollEvents();
                if (glfwGetKey(window, GLFW_KEY_ESCAPE) == GLFW_PRESS) break;
                if (frameLimit > 0 && frame >= frameLimit) break;

                // A fixed step, so a --frames capture is the same every run.
                const float t = static_cast<float>(frame) / 60.0f;
                renderer.setObjectTransform(kTorusObject, torusAt(t));

                const VkExtent2D extent = swapchain.extent();
                vsd::FrameContext context;
                context.view      = camera.view();
                context.proj      = camera.projection(static_cast<float>(extent.width) /
                                                      static_cast<float>(extent.height));
                context.cameraPos = camera.position();
                context.lights[0].position  = {std::cos(t * 0.4f) * 5.0f - 2.0f, 7.0f,
                                               std::sin(t * 0.4f) * 5.0f - 3.0f};
                context.lights[0].color     = {1.0f, 0.92f, 0.8f};
                context.lights[0].intensity = 4.0f;
                context.lights[1].position  = {-6.0f, 6.0f, 8.0f};
                context.lights[1].color     = {0.45f, 0.6f, 1.0f};
                context.lights[1].intensity = 1.5f;

                if (!screenshot.empty() && frame == frameLimit - 1) {
                    renderer.requestScreenshot(screenshot);
                }
                renderer.drawFrame(context);
            }
            // ~Renderer waits for the GPU; the swapchain and device follow it
            // out of this scope in reverse order of construction.
        }
    } catch (const std::exception& error) {
        std::cerr << "error: " << error.what() << "\n";
        return 1;
    }
    return 0;
}
