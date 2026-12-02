// vsd::render without a window or a swapchain, both ways it supports:
//
//   1. Image mode. A headless vsd::Device, and Renderer::render() drawing into
//      a VkImage this program made. The renderer submits; we wait with finish()
//      and copy the image to a buffer.
//   2. Embedded mode. A stand-in for another engine: its own VkInstance,
//      VkDevice, command buffers and fences. vsd::Device adopts that device,
//      and Renderer::recordFrame() records into the engine's command buffer,
//      which the engine follows with its own copy and submits itself.
//
// Both draw the same frames, so the two read-backs must match byte for byte;
// the program also checks the picture is not blank, and that the image mode
// survives setTargetExtent(). It exits 0 when all of that holds, 1 when it
// does not and 77 when there is no Vulkan device to try it on.
//
//     vsd_offscreen                      # the check ctest runs
//     vsd_offscreen --out frame.bmp      # also write the frame out
//     vsd_offscreen --validation         # with the Khronos validation layer
//     vsd_offscreen --strict-validation  # ...and fail on any error it reports
//                                        # (77 when the layer cannot be loaded)
#include <vsd/camera.hpp>
#include <vsd/device.hpp>
#include <vsd/renderer.hpp>
#include <vsd/scene.hpp>

#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <exception>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

constexpr VkExtent2D kExtent{640, 360};
constexpr VkFormat   kFormat = VK_FORMAT_R8G8B8A8_SRGB;
// More frames than the renderer has per-frame slots, so each slot is reused.
constexpr uint32_t   kFrames = 5;
constexpr int        kSkip   = 77;

glm::mat4 place(glm::vec3 at, glm::vec3 scale = glm::vec3(1.0f)) {
    return glm::scale(glm::translate(glm::mat4(1.0f), at), scale);
}

vsd::SceneData buildScene() {
    std::vector<vsd::SceneObject> objects;

    vsd::SceneObject ground;
    ground.primitive          = vsd::Primitive::Plane;
    ground.model              = place({0.0f, 0.0f, 0.0f}, {30.0f, 1.0f, 30.0f});
    ground.material.color     = {0.55f, 0.55f, 0.58f};
    ground.material.roughness = 0.9f;
    ground.grid               = true;
    objects.push_back(ground);

    vsd::SceneObject sphere;
    sphere.primitive          = vsd::Primitive::Sphere;
    sphere.model              = place({1.8f, 1.0f, 0.5f}, glm::vec3(2.0f));
    sphere.material.color     = {0.15f, 0.55f, 0.6f};
    sphere.material.roughness = 0.3f;
    objects.push_back(sphere);

    vsd::SceneObject box;
    box.primitive          = vsd::Primitive::Box;
    box.model              = place({-1.8f, 0.75f, -0.5f}, glm::vec3(1.5f));
    box.material.color     = {0.75f, 0.35f, 0.12f};
    box.material.roughness = 0.5f;
    objects.push_back(box);

    vsd::SceneObject glass;
    glass.primitive             = vsd::Primitive::Box;
    glass.model                 = place({0.0f, 1.2f, 2.6f}, {4.0f, 2.4f, 0.1f});
    glass.material.color        = {0.55f, 0.85f, 0.75f};
    glass.material.transparency = 0.6f;
    glass.material.roughness    = 0.1f;
    objects.push_back(glass);

    return vsd::buildScene("offscreen", objects);
}

vsd::Config makeConfig(bool validation) {
    vsd::Config config;
    config.ui               = false;
    config.lightCount       = 2;
    config.shadowLightCount = 2;
    config.validation       = validation;
    return config;
}

// Frame `i` as both modes see it: the key light moves, so every frame differs.
vsd::FrameContext frameAt(uint32_t i, VkExtent2D extent) {
    vsd::Camera camera;
    camera.aimAt({0.0f, 1.0f, 0.0f});
    camera.startAt({6.0f, 5.0f, 9.0f});

    const float t = static_cast<float>(i) * 0.25f;
    vsd::FrameContext context;
    context.view      = camera.view();
    context.proj      = camera.projection(static_cast<float>(extent.width) /
                                          static_cast<float>(extent.height));
    context.cameraPos = camera.position();
    context.lights[0].position  = {std::cos(t) * 5.0f, 6.5f, std::sin(t) * 5.0f - 2.0f};
    context.lights[0].color     = {1.0f, 0.92f, 0.8f};
    context.lights[0].intensity = 4.0f;
    context.lights[1].position  = {-5.0f, 5.0f, 6.0f};
    context.lights[1].color     = {0.45f, 0.6f, 1.0f};
    context.lights[1].intensity = 1.5f;
    return context;
}

vsd::RenderTarget makeTarget(VkExtent2D extent) {
    vsd::RenderTarget target;
    target.format      = kFormat;
    target.extent      = extent;
    // Left ready for the copy below. A compositor would ask for
    // SHADER_READ_ONLY_OPTIMAL and sample it instead.
    target.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    return target;
}

// The caller's image: anything with COLOR_ATTACHMENT usage, plus what its
// next user needs (TRANSFER_SRC, for the read-back here).
vsd::Image makeImage(const vsd::Device& device, VkExtent2D extent) {
    vsd::Image image = device.createImage(
        extent, kFormat, VK_IMAGE_TILING_OPTIMAL,
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    image.view = device.createImageView(image.handle, kFormat, VK_IMAGE_ASPECT_COLOR_BIT,
                                        VK_IMAGE_VIEW_TYPE_2D);
    return image;
}

vsd::Buffer makeReadback(const vsd::Device& device, VkExtent2D extent) {
    return device.createBuffer(static_cast<VkDeviceSize>(extent.width) * extent.height * 4,
                               VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                               true);
}

// Image (already in TRANSFER_SRC_OPTIMAL) to buffer, then made visible to the
// host. Nothing has to wait for the renderer first: its render pass ends with a
// dependency to everything recorded or submitted after it.
void recordCopy(VkCommandBuffer cmd, const vsd::Image& image, const vsd::Buffer& buffer,
                VkExtent2D extent) {
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent      = {extent.width, extent.height, 1};
    vkCmdCopyImageToBuffer(cmd, image.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           buffer.handle, 1, &region);

    VkBufferMemoryBarrier toHost{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    toHost.srcAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;
    toHost.dstAccessMask       = VK_ACCESS_HOST_READ_BIT;
    toHost.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toHost.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toHost.buffer              = buffer.handle;
    toHost.size                = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0,
                         nullptr, 1, &toHost, 0, nullptr);
}

std::vector<uint8_t> pixelsOf(const vsd::Buffer& buffer) {
    const auto* bytes = static_cast<const uint8_t*>(buffer.mapped);
    return {bytes, bytes + buffer.size};
}

void destroyImage(const vsd::Device& device, vsd::Image& image) {
    device.destroyImage(image);  // also destroys image.view
}

// ------------------------------------------------------------------ image mode

struct Frames {
    std::vector<uint8_t> full;   // kExtent
    std::vector<uint8_t> small;  // after setTargetExtent
    VkExtent2D           smallExtent{};
    std::string          deviceName;
    // What the validation layer reported through vsd::Device's own messenger.
    bool                 validationActive = false;
    uint32_t             validationErrors = 0;
};

Frames renderImageMode(bool validation) {
    vsd::Config config = makeConfig(validation);
    vsd::Device device(config);  // headless: no surface, no swapchain

    Frames out;
    out.deviceName = device.deviceName();

    vsd::Image  image    = makeImage(device, kExtent);
    vsd::Buffer readback = makeReadback(device, kExtent);
    {
        vsd::Renderer renderer(device, config, buildScene(), makeTarget(kExtent));
        for (uint32_t i = 0; i < kFrames; ++i) {
            renderer.render(frameAt(i, kExtent), {image.handle, image.view});
        }
        renderer.finish();

        VkCommandBuffer cmd = device.beginOneTimeCommands();
        recordCopy(cmd, image, readback, kExtent);
        device.endOneTimeCommands(cmd);  // waits for the queue
        out.full = pixelsOf(readback);

        // A new size: the renderer rebuilds what is sized to the target, and
        // the caller brings an image of that size.
        out.smallExtent = {kExtent.width / 2, kExtent.height / 2};
        renderer.setTargetExtent(out.smallExtent);
        vsd::Image  smallImage    = makeImage(device, out.smallExtent);
        vsd::Buffer smallReadback = makeReadback(device, out.smallExtent);
        renderer.render(frameAt(0, out.smallExtent), {smallImage.handle, smallImage.view});
        renderer.finish();
        cmd = device.beginOneTimeCommands();
        recordCopy(cmd, smallImage, smallReadback, out.smallExtent);
        device.endOneTimeCommands(cmd);
        out.small = pixelsOf(smallReadback);
        device.destroyBuffer(smallReadback);
        destroyImage(device, smallImage);
    }
    device.destroyBuffer(readback);
    destroyImage(device, image);
    out.validationActive = device.validationActive();
    out.validationErrors = device.validationErrorCount();
    return out;
}

// --------------------------------------------------------------- embedded mode

bool hasLayer(const char* name) {
    uint32_t count = 0;
    vkEnumerateInstanceLayerProperties(&count, nullptr);
    std::vector<VkLayerProperties> layers(count);
    vkEnumerateInstanceLayerProperties(&count, layers.data());
    return std::any_of(layers.begin(), layers.end(),
                       [&](const VkLayerProperties& l) { return std::strcmp(l.layerName, name) == 0; });
}

bool hasInstanceExtension(const char* name) {
    uint32_t count = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> extensions(count);
    vkEnumerateInstanceExtensionProperties(nullptr, &count, extensions.data());
    return std::any_of(extensions.begin(), extensions.end(), [&](const VkExtensionProperties& e) {
        return std::strcmp(e.extensionName, name) == 0;
    });
}

bool hasDeviceExtension(VkPhysicalDevice gpu, const char* name) {
    uint32_t count = 0;
    vkEnumerateDeviceExtensionProperties(gpu, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> extensions(count);
    vkEnumerateDeviceExtensionProperties(gpu, nullptr, &count, extensions.data());
    return std::any_of(extensions.begin(), extensions.end(), [&](const VkExtensionProperties& e) {
        return std::strcmp(e.extensionName, name) == 0;
    });
}

// Errors the layer reported on the engine's own instance. The adopted
// vsd::Device has no messenger: an engine's instance is the engine's to watch.
std::atomic<uint32_t> engineValidationErrors{0};

VKAPI_ATTR VkBool32 VKAPI_CALL engineDebugCallback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT,
    const VkDebugUtilsMessengerCallbackDataEXT* data, void*) {
    if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) ++engineValidationErrors;
    std::cerr << "[engine validation] " << data->pMessage << "\n";
    return VK_FALSE;
}

VkDebugUtilsMessengerCreateInfoEXT engineMessengerInfo() {
    VkDebugUtilsMessengerCreateInfoEXT info{
        VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    info.messageType     = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
    info.pfnUserCallback = engineDebugCallback;
    return info;
}

// A Vulkan 1.1 instance that also finds portability drivers (MoltenVK).
// Returns VK_NULL_HANDLE when there is no Vulkan at all, or when validation
// was asked for and the layer could not be loaded.
VkInstance createInstance(bool validation) {
    std::vector<const char*> extensions;
    VkInstanceCreateFlags    flags = 0;
    if (hasInstanceExtension(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
        extensions.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
        extensions.push_back(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
        flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }
    const char* layer = "VK_LAYER_KHRONOS_validation";
    const bool  withLayer = validation && hasLayer(layer);
    if (withLayer) extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "vsd offscreen engine";
    app.apiVersion       = VK_API_VERSION_1_1;
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    info.flags                   = flags;
    info.pApplicationInfo        = &app;
    info.enabledExtensionCount   = static_cast<uint32_t>(extensions.size());
    info.ppEnabledExtensionNames = extensions.data();
    info.enabledLayerCount       = withLayer ? 1u : 0u;
    info.ppEnabledLayerNames     = &layer;
    // With the layer, synchronization validation too: it is what would catch a
    // missing dependency between the renderer's passes and the engine's copy.
    const VkValidationFeatureEnableEXT sync =
        VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT;
    VkValidationFeaturesEXT features{VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT};
    features.enabledValidationFeatureCount = 1;
    features.pEnabledValidationFeatures    = &sync;
    // The messenger in the chain also hears vkCreateInstance itself.
    VkDebugUtilsMessengerCreateInfoEXT messenger = engineMessengerInfo();
    messenger.pNext = &features;
    if (withLayer) info.pNext = &messenger;
    VkInstance instance = VK_NULL_HANDLE;
    if (vkCreateInstance(&info, nullptr, &instance) != VK_SUCCESS) return VK_NULL_HANDLE;
    return instance;
}

// Whether there is a device with a graphics queue to run on; false sends the
// program to exit code 77.
bool haveGraphicsDevice() {
    VkInstance instance = createInstance(false);
    if (!instance) return false;
    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    std::vector<VkPhysicalDevice> gpus(count);
    vkEnumeratePhysicalDevices(instance, &count, gpus.data());
    bool found = false;
    for (VkPhysicalDevice gpu : gpus) {
        uint32_t families = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(gpu, &families, nullptr);
        std::vector<VkQueueFamilyProperties> props(families);
        vkGetPhysicalDeviceQueueFamilyProperties(gpu, &families, props.data());
        for (const auto& p : props) found = found || (p.queueFlags & VK_QUEUE_GRAPHICS_BIT);
    }
    vkDestroyInstance(instance, nullptr);
    return found;
}

// Everything an engine would already have: a device it made with the features
// it wanted, a queue, and its own command buffers and fences, one per frame in
// flight.
struct Engine {
    VkInstance       instance = VK_NULL_HANDLE;
    VkPhysicalDevice gpu      = VK_NULL_HANDLE;
    VkDevice         device   = VK_NULL_HANDLE;
    uint32_t         family   = UINT32_MAX;
    VkQueue          queue    = VK_NULL_HANDLE;
    VkPhysicalDeviceFeatures enabled{};
    bool             multiview = false;

    VkDebugUtilsMessengerEXT       messenger = VK_NULL_HANDLE;
    VkCommandPool                  pool = VK_NULL_HANDLE;
    std::array<VkCommandBuffer, 2> commandBuffers{};
    std::array<VkFence, 2>         fences{};

    explicit Engine(bool validation) {
        instance = createInstance(validation);
        if (!instance) throw std::runtime_error("engine: vkCreateInstance failed");
        if (validation) {
            auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
                vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
            const VkDebugUtilsMessengerCreateInfoEXT messengerInfo = engineMessengerInfo();
            if (create) VK_CHECK(create(instance, &messengerInfo, nullptr, &messenger));
        }
        uint32_t count = 0;
        vkEnumeratePhysicalDevices(instance, &count, nullptr);
        std::vector<VkPhysicalDevice> gpus(count);
        vkEnumeratePhysicalDevices(instance, &count, gpus.data());
        for (VkPhysicalDevice candidate : gpus) {
            uint32_t families = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &families, nullptr);
            std::vector<VkQueueFamilyProperties> props(families);
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &families, props.data());
            for (uint32_t f = 0; f < families && family == UINT32_MAX; ++f) {
                if (props[f].queueFlags & VK_QUEUE_GRAPHICS_BIT) family = f;
            }
            if (family != UINT32_MAX) {
                gpu = candidate;
                break;
            }
        }
        if (!gpu) throw std::runtime_error("engine: no device with a graphics queue");

        // What vsd::render wants: imageCubeArray is required, the rest it
        // uses when they are there.
        VkPhysicalDeviceFeatures available{};
        vkGetPhysicalDeviceFeatures(gpu, &available);
        if (!available.imageCubeArray) throw std::runtime_error("engine: no imageCubeArray");
        enabled.imageCubeArray    = VK_TRUE;
        enabled.independentBlend  = available.independentBlend;
        enabled.samplerAnisotropy = available.samplerAnisotropy;

        VkPhysicalDeviceMultiviewFeatures multiviewAvailable{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES};
        VkPhysicalDeviceFeatures2 features2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        features2.pNext = &multiviewAvailable;
        vkGetPhysicalDeviceFeatures2(gpu, &features2);
        multiview = multiviewAvailable.multiview == VK_TRUE;
        VkPhysicalDeviceMultiviewFeatures multiviewEnabled{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES};
        multiviewEnabled.multiview = multiview ? VK_TRUE : VK_FALSE;

        std::vector<const char*> extensions;
        if (hasDeviceExtension(gpu, "VK_KHR_portability_subset")) {
            extensions.push_back("VK_KHR_portability_subset");
        }

        const float             priority = 1.0f;
        VkDeviceQueueCreateInfo queueInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        queueInfo.queueFamilyIndex = family;
        queueInfo.queueCount       = 1;
        queueInfo.pQueuePriorities = &priority;
        VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        info.pNext                   = &multiviewEnabled;
        info.queueCreateInfoCount    = 1;
        info.pQueueCreateInfos       = &queueInfo;
        info.enabledExtensionCount   = static_cast<uint32_t>(extensions.size());
        info.ppEnabledExtensionNames = extensions.data();
        info.pEnabledFeatures        = &enabled;
        VK_CHECK(vkCreateDevice(gpu, &info, nullptr, &device));
        vkGetDeviceQueue(device, family, 0, &queue);

        VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        poolInfo.flags            = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        poolInfo.queueFamilyIndex = family;
        VK_CHECK(vkCreateCommandPool(device, &poolInfo, nullptr, &pool));
        VkCommandBufferAllocateInfo allocInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        allocInfo.commandPool        = pool;
        allocInfo.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocInfo.commandBufferCount = static_cast<uint32_t>(commandBuffers.size());
        VK_CHECK(vkAllocateCommandBuffers(device, &allocInfo, commandBuffers.data()));
        VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        for (VkFence& fence : fences) VK_CHECK(vkCreateFence(device, &fenceInfo, nullptr, &fence));
    }

    ~Engine() {
        if (device) {
            vkDeviceWaitIdle(device);
            for (VkFence fence : fences) vkDestroyFence(device, fence, nullptr);
            vkDestroyCommandPool(device, pool, nullptr);
            vkDestroyDevice(device, nullptr);
        }
        if (messenger) {
            auto destroy = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
                vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
            if (destroy) destroy(instance, messenger, nullptr);
        }
        if (instance) vkDestroyInstance(instance, nullptr);
    }
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    vsd::ExternalDevice describe() const {
        vsd::ExternalDevice external;
        external.instance         = instance;
        external.physicalDevice   = gpu;
        external.device           = device;
        external.queueFamily      = family;
        external.queue            = queue;
        external.enabledFeatures  = enabled;
        external.multiviewEnabled = multiview;
        return external;
    }
};

std::vector<uint8_t> renderEmbeddedMode(bool validation) {
    Engine engine(validation);
    std::vector<uint8_t> pixels;
    {
        vsd::Device device(engine.describe());  // adopts; destroys only its own pool
        const vsd::Config config = makeConfig(validation);

        vsd::Image  image    = makeImage(device, kExtent);
        vsd::Buffer readback = makeReadback(device, kExtent);
        {
            vsd::Renderer renderer(device, config, buildScene(), makeTarget(kExtent));
            for (uint32_t i = 0; i < kFrames; ++i) {
                // The engine's frame loop. Waiting on this slot's fence is the
                // promise recordFrame() asks for: the command buffer from
                // kFramesInFlight frames ago has finished.
                static_assert(vsd::Renderer::kFramesInFlight <= 2);
                const uint32_t  slot = i % 2;
                VkCommandBuffer cmd  = engine.commandBuffers[slot];
                VK_CHECK(vkWaitForFences(engine.device, 1, &engine.fences[slot], VK_TRUE,
                                         UINT64_MAX));
                VK_CHECK(vkResetFences(engine.device, 1, &engine.fences[slot]));
                VK_CHECK(vkResetCommandBuffer(cmd, 0));
                VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                VK_CHECK(vkBeginCommandBuffer(cmd, &begin));

                // ...the engine's own passes could go here...
                renderer.recordFrame(cmd, frameAt(i, kExtent), {image.handle, image.view});
                // ...and here, reading the image (in finalLayout) straight away.
                if (i == kFrames - 1) recordCopy(cmd, image, readback, kExtent);

                VK_CHECK(vkEndCommandBuffer(cmd));
                VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
                submit.commandBufferCount = 1;
                submit.pCommandBuffers    = &cmd;
                VK_CHECK(vkQueueSubmit(engine.queue, 1, &submit, engine.fences[slot]));
            }
            VK_CHECK(vkWaitForFences(engine.device, static_cast<uint32_t>(engine.fences.size()),
                                     engine.fences.data(), VK_TRUE, UINT64_MAX));
            pixels = pixelsOf(readback);
        }
        device.destroyBuffer(readback);
        destroyImage(device, image);
    }
    return pixels;
}

// --------------------------------------------------------------------- checks

// A real frame has many colours; a cleared or black image has one or two.
size_t distinctColours(const std::vector<uint8_t>& rgba) {
    std::vector<uint32_t> colours(rgba.size() / 4);
    std::memcpy(colours.data(), rgba.data(), colours.size() * 4);
    std::sort(colours.begin(), colours.end());
    return static_cast<size_t>(std::unique(colours.begin(), colours.end()) - colours.begin());
}

bool writeBmp(const std::string& path, const std::vector<uint8_t>& rgba, VkExtent2D extent) {
    const uint32_t rowBytes = extent.width * 3;
    const uint32_t padding  = (4 - rowBytes % 4) % 4;
    const uint32_t dataSize = (rowBytes + padding) * extent.height;
    const uint32_t fileSize = 54 + dataSize;
    uint8_t header[54] = {'B', 'M'};
    auto put32 = [&](int at, uint32_t v) { std::memcpy(header + at, &v, 4); };
    put32(2, fileSize);
    put32(10, 54);
    put32(14, 40);
    put32(18, extent.width);
    put32(22, extent.height);  // positive: rows bottom-up
    header[26] = 1;
    header[28] = 24;
    put32(34, dataSize);

    std::ofstream out(path, std::ios::binary);
    if (!out) return false;
    out.write(reinterpret_cast<const char*>(header), sizeof header);
    const uint8_t zeros[3] = {};
    for (uint32_t y = extent.height; y-- > 0;) {
        for (uint32_t x = 0; x < extent.width; ++x) {
            const uint8_t* p = &rgba[(static_cast<size_t>(y) * extent.width + x) * 4];
            const uint8_t  bgr[3] = {p[2], p[1], p[0]};
            out.write(reinterpret_cast<const char*>(bgr), 3);
        }
        out.write(reinterpret_cast<const char*>(zeros), padding);
    }
    return static_cast<bool>(out);
}

}  // namespace

int main(int argc, char** argv) {
    bool        validation = false;
    bool        strict     = false;
    std::string outPath;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--validation") validation = true;
        else if (arg == "--strict-validation") validation = strict = true;
        else if (arg == "--out" && i + 1 < argc) outPath = argv[++i];
        else {
            std::cerr << "usage: " << argv[0]
                      << " [--out frame.bmp] [--validation | --strict-validation]\n";
            return 2;
        }
    }

    if (!haveGraphicsDevice()) {
        std::cout << "no Vulkan device with a graphics queue: skipped\n";
        return kSkip;
    }
    if (strict) {
        // Listed is not loadable: on macOS the layer's library is found only
        // through DYLD_LIBRARY_PATH, so try it before promising a checked run.
        VkInstance probe = hasLayer("VK_LAYER_KHRONOS_validation") ? createInstance(true)
                                                                   : VK_NULL_HANDLE;
        if (!probe) {
            std::cout << "the validation layer cannot be loaded: skipped\n";
            return kSkip;
        }
        vkDestroyInstance(probe, nullptr);
    }

    try {
        const Frames               image    = renderImageMode(validation);
        const std::vector<uint8_t> embedded = renderEmbeddedMode(validation);
        std::cout << "vsd::render offscreen on " << image.deviceName << ", " << kExtent.width
                  << "x" << kExtent.height << ", " << kFrames << " frames\n";

        if (!outPath.empty()) {
            if (!writeBmp(outPath, image.full, kExtent)) {
                std::cerr << "could not write " << outPath << "\n";
                return 1;
            }
            std::cout << "wrote " << outPath << "\n";
        }

        int failures = 0;
        const size_t colours = distinctColours(image.full);
        std::cout << "render():      " << colours << " distinct colours\n";
        if (colours < 256) {
            std::cerr << "FAIL: render() produced a near-blank image\n";
            ++failures;
        }
        if (embedded.size() != image.full.size() ||
            std::memcmp(embedded.data(), image.full.data(), embedded.size()) != 0) {
            size_t differing = 0;
            for (size_t i = 0; i < std::min(embedded.size(), image.full.size()); ++i) {
                differing += embedded[i] != image.full[i];
            }
            std::cerr << "FAIL: recordFrame() differs from render() in " << differing
                      << " bytes\n";
            ++failures;
        } else {
            std::cout << "recordFrame(): identical to render()\n";
        }
        const size_t smallColours = distinctColours(image.small);
        std::cout << "setTargetExtent(" << image.smallExtent.width << "x"
                  << image.smallExtent.height << "): " << smallColours << " distinct colours\n";
        if (smallColours < 256) {
            std::cerr << "FAIL: the frame after setTargetExtent() is near-blank\n";
            ++failures;
        }
        if (strict) {
            if (!image.validationActive) {
                std::cerr << "FAIL: vsd::Device did not load the validation layer\n";
                ++failures;
            }
            const uint32_t errors = image.validationErrors + engineValidationErrors.load();
            std::cout << "validation:    " << errors << " error" << (errors == 1 ? "" : "s")
                      << " (synchronization checks on)\n";
            if (errors > 0) {
                std::cerr << "FAIL: the validation layer reported " << errors << " error"
                          << (errors == 1 ? "" : "s") << "\n";
                ++failures;
            }
        }
        return failures == 0 ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << "error: " << error.what() << "\n";
        return 1;
    }
}
