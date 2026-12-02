#pragma once

#include "config.hpp"
#include "vk_common.hpp"

#include <atomic>
#include <functional>
#include <vector>

namespace vsd {

// A device another engine already made, for Device(const ExternalDevice&).
// The renderer only reads these; it never destroys any of them. The device must
// support Vulkan 1.1 and its instance must have been created with apiVersion
// 1.1 or later.
struct ExternalDevice {
    VkInstance       instance       = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkDevice         device         = VK_NULL_HANDLE;
    // A family with graphics; the renderer makes its own command pool on it.
    uint32_t         queueFamily    = UINT32_MAX;
    // A queue of that family. Used at construction for uploads (with
    // vkQueueWaitIdle) and by Renderer::render(); never by recordFrame().
    // Vulkan requires the caller not to use it from another thread meanwhile.
    // Renderer::setTargetExtent() and ~Renderer() call vkDeviceWaitIdle, which
    // asks the same of every queue of the device, and also waits for the
    // engine's own work.
    VkQueue          queue          = VK_NULL_HANDLE;
    // What was enabled in vkCreateDevice. The renderer turns off what is
    // missing where it can (independentBlend, samplerAnisotropy) and needs
    // imageCubeArray. multiview is the Vulkan 1.1 feature; without it the
    // shadow pass renders one cube face at a time.
    VkPhysicalDeviceFeatures enabledFeatures{};
    bool             multiviewEnabled = false;
};

// Instance + physical/logical device + queues + a command pool, plus the small
// allocation helpers the rest of the demo needs.
class Device {
public:
    // `makeSurface` is supplied by the windowing layer so this class stays
    // independent of GLFW.
    using SurfaceFactory = std::function<VkSurfaceKHR(VkInstance)>;

    Device(const Config& config,
           const std::vector<const char*>& requiredInstanceExtensions,
           const SurfaceFactory& makeSurface);
    // Headless: no window, no surface, no swapchain extension. For a Renderer
    // that draws into images (Renderer(device, config, scene, RenderTarget)).
    explicit Device(const Config& config);
    // Wraps a device another engine owns, so the renderer can record into that
    // engine's command buffers and draw into its images. Only the command pool
    // made here is destroyed with this object.
    explicit Device(const ExternalDevice& external);
    ~Device();

    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;

    VkInstance       instance() const { return instance_; }
    // VK_NULL_HANDLE for a headless or adopted device.
    VkSurfaceKHR     surface() const { return surface_; }
    VkPhysicalDevice physicalDevice() const { return physicalDevice_; }
    VkDevice         handle() const { return device_; }
    VkQueue          graphicsQueue() const { return graphicsQueue_; }
    VkQueue          presentQueue() const { return presentQueue_; }
    uint32_t         graphicsFamily() const { return graphicsFamily_; }
    uint32_t         presentFamily() const { return presentFamily_; }
    VkCommandPool    commandPool() const { return commandPool_; }

    const VkPhysicalDeviceProperties& properties() const { return properties_; }
    const char* deviceName() const { return properties_.deviceName; }

    // VK_KHR_multiview (core since 1.1) lets the shadow pass render all six
    // cube faces in a single render pass instead of one pass per face.
    bool     multiviewSupported() const { return multiviewSupported_; }
    // Per-attachment blend state. Without it every colour attachment of a
    // pipeline must blend identically.
    bool     independentBlendSupported() const { return independentBlendSupported_; }
    // Cube array images and VK_IMAGE_VIEW_TYPE_CUBE_ARRAY views.
    bool     cubeArraySupported() const { return cubeArraySupported_; }
    // Whether samplers may ask for anisotropic filtering.
    bool     samplerAnisotropyEnabled() const { return samplerAnisotropyEnabled_; }
    // VK_EXT_swapchain_colorspace, which is what makes the surface report any
    // colour space beyond SRGB_NONLINEAR.
    bool     swapchainColorSpaceEnabled() const { return swapchainColorSpaceEnabled_; }
    uint32_t maxMultiviewViewCount() const { return maxMultiviewViewCount_; }

    // GPU timestamp queries, for measuring individual passes rather than
    // trying to infer their cost from wall-clock frame time.
    bool  timestampsSupported() const { return timestampValidBits_ > 0; }
    float timestampPeriodNs() const { return properties_.limits.timestampPeriod; }

    uint32_t findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags properties) const;
    VkFormat findSupportedFormat(const std::vector<VkFormat>& candidates,
                                 VkImageTiling tiling,
                                 VkFormatFeatureFlags features) const;
    bool formatSupports(VkFormat format, VkImageTiling tiling,
                        VkFormatFeatureFlags features) const;
    VkSampleCountFlagBits maxUsableSampleCount() const;

    Buffer createBuffer(VkDeviceSize size, VkBufferUsageFlags usage,
                        VkMemoryPropertyFlags memoryProperties,
                        bool persistentlyMapped = false) const;
    // Uploads through a staging buffer into DEVICE_LOCAL memory.
    Buffer createDeviceLocalBuffer(const void* data, VkDeviceSize size,
                                   VkBufferUsageFlags usage) const;
    void destroyBuffer(Buffer& buffer) const;

    Image createImage(VkExtent2D extent, VkFormat format, VkImageTiling tiling,
                      VkImageUsageFlags usage, VkMemoryPropertyFlags memoryProperties,
                      uint32_t arrayLayers = 1,
                      VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT,
                      VkImageCreateFlags flags = 0,
                      uint32_t mipLevels = 1) const;
    VkImageView createImageView(VkImage image, VkFormat format,
                                VkImageAspectFlags aspect, VkImageViewType viewType,
                                uint32_t baseArrayLayer = 0,
                                uint32_t layerCount = 1,
                                uint32_t baseMipLevel = 0,
                                uint32_t mipLevels = 1) const;
    // How many mip levels a full chain down to 1x1 has for this extent.
    static uint32_t mipLevelsFor(VkExtent2D extent);
    void destroyImage(Image& image) const;

    VkCommandBuffer beginOneTimeCommands() const;
    void endOneTimeCommands(VkCommandBuffer commandBuffer) const;

    void waitIdle() const { vkDeviceWaitIdle(device_); }

    // Whether the Khronos validation layer is loaded for this device. Never
    // for an adopted device, whose instance (and messages) are its engine's.
    bool     validationActive() const { return validationEnabled_; }
    // Errors the validation layer has reported so far, warnings not counted.
    // A test run with Config::validation should end with this at zero.
    uint32_t validationErrorCount() const { return validationErrors_.load(); }

private:
    void createInstance(const Config& config,
                        const std::vector<const char*>& requiredInstanceExtensions);
    // Properties and multiview support and limits. The queue family's
    // timestamp bits are read by the caller, which knows the family.
    void readPhysicalDeviceProperties();
    void createDebugMessenger();
    void pickPhysicalDevice();
    void createLogicalDevice();
    void createCommandPool();
    // Destroys what this object made; the destructor, and constructors that throw.
    void release();

    bool validationEnabled_ = false;
    // Written from the layer's callback, which may run on any thread.
    std::atomic<uint32_t> validationErrors_{0};
    bool portabilityEnumeration_ = false;
    // False for an adopted device: its instance and device are not ours.
    bool ownsDevice_ = true;

    VkInstance               instance_       = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT debugMessenger_ = VK_NULL_HANDLE;
    VkSurfaceKHR             surface_        = VK_NULL_HANDLE;
    VkPhysicalDevice         physicalDevice_ = VK_NULL_HANDLE;
    VkDevice                 device_         = VK_NULL_HANDLE;
    VkQueue                  graphicsQueue_  = VK_NULL_HANDLE;
    VkQueue                  presentQueue_   = VK_NULL_HANDLE;
    VkCommandPool            commandPool_    = VK_NULL_HANDLE;

    uint32_t graphicsFamily_ = UINT32_MAX;
    uint32_t presentFamily_  = UINT32_MAX;

    VkPhysicalDeviceProperties properties_{};
    std::vector<const char*>   deviceExtensions_;

    bool     multiviewSupported_    = false;
    mutable bool independentBlendSupported_ = false;
    mutable bool cubeArraySupported_        = false;
    bool     samplerAnisotropyEnabled_      = false;
    bool     swapchainColorSpaceEnabled_    = false;
    uint32_t maxMultiviewViewCount_ = 0;
    uint32_t timestampValidBits_    = 0;
};

}  // namespace vsd
