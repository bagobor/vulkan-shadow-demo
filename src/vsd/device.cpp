#include "device.hpp"

#include <algorithm>
#include <cstring>
#include <iostream>
#include <set>
#include <stdexcept>

namespace vsd {

const char* vkResultToString(VkResult result) {
    switch (result) {
        case VK_SUCCESS: return "VK_SUCCESS";
        case VK_NOT_READY: return "VK_NOT_READY";
        case VK_TIMEOUT: return "VK_TIMEOUT";
        case VK_INCOMPLETE: return "VK_INCOMPLETE";
        case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
        case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
        case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
        case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
        case VK_ERROR_LAYER_NOT_PRESENT: return "VK_ERROR_LAYER_NOT_PRESENT";
        case VK_ERROR_EXTENSION_NOT_PRESENT: return "VK_ERROR_EXTENSION_NOT_PRESENT";
        case VK_ERROR_FEATURE_NOT_PRESENT: return "VK_ERROR_FEATURE_NOT_PRESENT";
        case VK_ERROR_INCOMPATIBLE_DRIVER: return "VK_ERROR_INCOMPATIBLE_DRIVER";
        case VK_ERROR_FORMAT_NOT_SUPPORTED: return "VK_ERROR_FORMAT_NOT_SUPPORTED";
        case VK_ERROR_SURFACE_LOST_KHR: return "VK_ERROR_SURFACE_LOST_KHR";
        case VK_ERROR_OUT_OF_DATE_KHR: return "VK_ERROR_OUT_OF_DATE_KHR";
        case VK_SUBOPTIMAL_KHR: return "VK_SUBOPTIMAL_KHR";
        default: return "VK_ERROR_<unknown>";
    }
}

void throwVkError(VkResult result, const char* expr, const char* file, int line) {
    throw std::runtime_error(std::string(file) + ":" + std::to_string(line) + ": " + expr +
                             " failed with " + vkResultToString(result));
}

namespace {

constexpr const char* kValidationLayer = "VK_LAYER_KHRONOS_validation";

VKAPI_ATTR VkBool32 VKAPI_CALL debugCallback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT /*types*/,
    const VkDebugUtilsMessengerCallbackDataEXT* data,
    void* userData) {
    if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT && userData) {
        ++*static_cast<std::atomic<uint32_t>*>(userData);
    }
    if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
        std::cerr << "[validation] " << data->pMessage << "\n";
    }
    return VK_FALSE;
}

bool hasInstanceExtension(const char* name) {
    uint32_t count = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> props(count);
    vkEnumerateInstanceExtensionProperties(nullptr, &count, props.data());
    for (const auto& p : props) {
        if (std::strcmp(p.extensionName, name) == 0) return true;
    }
    return false;
}

bool hasValidationLayer() {
    uint32_t count = 0;
    vkEnumerateInstanceLayerProperties(&count, nullptr);
    std::vector<VkLayerProperties> layers(count);
    vkEnumerateInstanceLayerProperties(&count, layers.data());
    for (const auto& l : layers) {
        if (std::strcmp(l.layerName, kValidationLayer) == 0) return true;
    }
    return false;
}

std::vector<VkExtensionProperties> deviceExtensionProperties(VkPhysicalDevice device) {
    uint32_t count = 0;
    vkEnumerateDeviceExtensionProperties(device, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> props(count);
    vkEnumerateDeviceExtensionProperties(device, nullptr, &count, props.data());
    return props;
}

bool deviceHasExtension(VkPhysicalDevice device, const char* name) {
    for (const auto& p : deviceExtensionProperties(device)) {
        if (std::strcmp(p.extensionName, name) == 0) return true;
    }
    return false;
}

}  // namespace

Device::Device(const Config& config,
               const std::vector<const char*>& requiredInstanceExtensions,
               const SurfaceFactory& makeSurface) {
    // A constructor that throws never runs ~Device, so undo what was made.
    try {
        createInstance(config, requiredInstanceExtensions);
        if (validationEnabled_) createDebugMessenger();

        surface_ = makeSurface(instance_);
        if (surface_ == VK_NULL_HANDLE) {
            throw std::runtime_error("failed to create a window surface");
        }

        pickPhysicalDevice();
        createLogicalDevice();
        createCommandPool();
    } catch (...) {
        release();
        throw;
    }
}

Device::Device(const Config& config) {
    try {
        createInstance(config, {});
        if (validationEnabled_) createDebugMessenger();
        // surface_ stays null, which is what tells the steps below not to ask
        // for presentation or the swapchain extension.
        pickPhysicalDevice();
        createLogicalDevice();
        createCommandPool();
    } catch (...) {
        release();
        throw;
    }
}

Device::Device(const ExternalDevice& external) : ownsDevice_(false) {
    if (!external.instance || !external.physicalDevice || !external.device ||
        !external.queue || external.queueFamily == UINT32_MAX) {
        throw std::invalid_argument(
            "ExternalDevice needs an instance, physical device, device, queue and its family");
    }
    if (!external.enabledFeatures.imageCubeArray) {
        throw std::invalid_argument(
            "ExternalDevice: the renderer needs the imageCubeArray feature enabled");
    }
    instance_       = external.instance;
    physicalDevice_ = external.physicalDevice;
    device_         = external.device;
    graphicsQueue_  = presentQueue_  = external.queue;
    graphicsFamily_ = presentFamily_ = external.queueFamily;

    // The renderer calls Vulkan 1.1 entry points (vkGetPhysicalDeviceFeatures2
    // and friends) on this device, which a 1.0 device does not have.
    VkPhysicalDeviceProperties baseProperties{};
    vkGetPhysicalDeviceProperties(physicalDevice_, &baseProperties);
    if (baseProperties.apiVersion < VK_API_VERSION_1_1) {
        throw std::invalid_argument("ExternalDevice: the renderer needs a Vulkan 1.1 device");
    }

    readPhysicalDeviceProperties();
    // What the device can do is not what its owner turned on.
    multiviewSupported_        = multiviewSupported_ && external.multiviewEnabled;
    independentBlendSupported_ = external.enabledFeatures.independentBlend == VK_TRUE;
    cubeArraySupported_        = true;
    samplerAnisotropyEnabled_  = external.enabledFeatures.samplerAnisotropy == VK_TRUE;

    uint32_t familyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice_, &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice_, &familyCount, families.data());
    if (graphicsFamily_ >= familyCount ||
        !(families[graphicsFamily_].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
        throw std::invalid_argument("ExternalDevice: queueFamily has no graphics");
    }
    timestampValidBits_ = families[graphicsFamily_].timestampValidBits;

    createCommandPool();
}

Device::~Device() { release(); }

void Device::release() {
    if (commandPool_) vkDestroyCommandPool(device_, commandPool_, nullptr);
    commandPool_ = VK_NULL_HANDLE;
    if (!ownsDevice_) return;
    if (device_) vkDestroyDevice(device_, nullptr);
    if (surface_) vkDestroySurfaceKHR(instance_, surface_, nullptr);
    if (debugMessenger_) {
        auto destroy = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
            vkGetInstanceProcAddr(instance_, "vkDestroyDebugUtilsMessengerEXT"));
        if (destroy) destroy(instance_, debugMessenger_, nullptr);
    }
    if (instance_) vkDestroyInstance(instance_, nullptr);
}

void Device::createInstance(const Config& config,
                            const std::vector<const char*>& requiredInstanceExtensions) {
    validationEnabled_ = config.validation && hasValidationLayer();
    if (config.validation && !validationEnabled_) {
        std::cerr << "warning: validation requested but " << kValidationLayer
                  << " is not installed - continuing without it\n";
    }

    std::vector<const char*> extensions = requiredInstanceExtensions;
    if (validationEnabled_) extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);

    // Adds the HDR colour-space enum values to what the surface may advertise.
    // Enabling it costs nothing when no HDR space is offered or asked for. It
    // needs VK_KHR_surface, so a headless instance (no extensions asked for by
    // a windowing layer) goes without.
    if (!requiredInstanceExtensions.empty() &&
        hasInstanceExtension(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME)) {
        extensions.push_back(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
        swapchainColorSpaceEnabled_ = true;
    }

    // MoltenVK is a "portability" driver; without this it is not enumerated.
    VkInstanceCreateFlags flags = 0;
    if (hasInstanceExtension(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
        portabilityEnumeration_ = true;
        extensions.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
        extensions.push_back(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
        flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }

    VkApplicationInfo appInfo{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    appInfo.pApplicationName   = "vulkan-shadow-demo";
    appInfo.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.pEngineName        = "none";
    appInfo.engineVersion      = VK_MAKE_VERSION(1, 0, 0);
    appInfo.apiVersion         = VK_API_VERSION_1_1;

    VkDebugUtilsMessengerCreateInfoEXT debugInfo{
        VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    debugInfo.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                                VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    debugInfo.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                            VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                            VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    debugInfo.pfnUserCallback = debugCallback;
    debugInfo.pUserData       = &validationErrors_;

    // The layer's own default leaves synchronization validation OFF, and it is
    // the half that catches missing memory dependencies between frames in
    // flight - the core layer says nothing about them. Config::syncValidation
    // turns it on with the layer; GPU-assisted validation is the slow extra.
    std::vector<VkValidationFeatureEnableEXT> enables;
    if (config.syncValidation) {
        enables.push_back(VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT);
    }
#ifdef __APPLE__
    // MoltenVK turns SPIR-V into Metal shaders, and it cannot translate the
    // layer's instrumented shaders: every pipeline would fail to build.
    if (config.gpuValidation && validationEnabled_) {
        std::cerr << "warning: GPU-assisted validation does not work through MoltenVK - "
                     "continuing without it\n";
    }
#else
    if (config.gpuValidation) {
        enables.push_back(VK_VALIDATION_FEATURE_ENABLE_GPU_ASSISTED_EXT);
        // Leaves the layer a descriptor set slot of its own for the checks.
        enables.push_back(VK_VALIDATION_FEATURE_ENABLE_GPU_ASSISTED_RESERVE_BINDING_SLOT_EXT);
    }
#endif
    VkValidationFeaturesEXT validationFeatures{VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT};
    validationFeatures.enabledValidationFeatureCount = static_cast<uint32_t>(enables.size());
    validationFeatures.pEnabledValidationFeatures    = enables.data();

    VkInstanceCreateInfo createInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    createInfo.flags                   = flags;
    createInfo.pApplicationInfo        = &appInfo;
    createInfo.enabledExtensionCount   = static_cast<uint32_t>(extensions.size());
    createInfo.ppEnabledExtensionNames = extensions.data();
    if (validationEnabled_) {
        createInfo.enabledLayerCount   = 1;
        createInfo.ppEnabledLayerNames = &kValidationLayer;
        // Also catches problems during instance creation/destruction itself.
        debugInfo.pNext  = &validationFeatures;
        createInfo.pNext = &debugInfo;
    }

    VkResult result = vkCreateInstance(&createInfo, nullptr, &instance_);
    if (result == VK_ERROR_INCOMPATIBLE_DRIVER) {
        throw std::runtime_error(
            "vkCreateInstance: no compatible Vulkan driver found.\n"
            "On macOS install MoltenVK (brew install molten-vk vulkan-loader) or the "
            "LunarG Vulkan SDK, and make sure VK_ICD_FILENAMES points at MoltenVK_icd.json.");
    }
    VK_CHECK(result);
}

void Device::createDebugMessenger() {
    auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
        vkGetInstanceProcAddr(instance_, "vkCreateDebugUtilsMessengerEXT"));
    if (!create) return;

    VkDebugUtilsMessengerCreateInfoEXT info{
        VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    info.pfnUserCallback = debugCallback;
    info.pUserData       = &validationErrors_;
    VK_CHECK(create(instance_, &info, nullptr, &debugMessenger_));
}

void Device::pickPhysicalDevice() {
    uint32_t count = 0;
    VK_CHECK(vkEnumeratePhysicalDevices(instance_, &count, nullptr));
    if (count == 0) throw std::runtime_error("no Vulkan-capable GPU found");

    std::vector<VkPhysicalDevice> devices(count);
    VK_CHECK(vkEnumeratePhysicalDevices(instance_, &count, devices.data()));

    // Headless, nothing is presented: any device with a graphics queue will do.
    const bool presenting = surface_ != VK_NULL_HANDLE;
    auto scoreOf = [&](VkPhysicalDevice candidate) -> int {
        if (presenting && !deviceHasExtension(candidate, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
            return -1;
        }

        uint32_t familyCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(candidate, &familyCount, nullptr);
        std::vector<VkQueueFamilyProperties> families(familyCount);
        vkGetPhysicalDeviceQueueFamilyProperties(candidate, &familyCount, families.data());

        bool graphics = false, present = false;
        for (uint32_t i = 0; i < familyCount; ++i) {
            if (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) graphics = true;
            VkBool32 supported = presenting ? VK_FALSE : VK_TRUE;
            if (presenting) vkGetPhysicalDeviceSurfaceSupportKHR(candidate, i, surface_, &supported);
            if (supported) present = true;
        }
        if (!graphics || !present) return -1;

        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(candidate, &props);
        return props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 1000 : 100;
    };

    int best = -1;
    for (VkPhysicalDevice candidate : devices) {
        int score = scoreOf(candidate);
        if (score > best) {
            best            = score;
            physicalDevice_ = candidate;
        }
    }
    if (best < 0) {
        throw std::runtime_error(presenting ? "no GPU supports both presentation and swapchains"
                                            : "no GPU has a graphics queue");
    }

    readPhysicalDeviceProperties();

    uint32_t familyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice_, &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice_, &familyCount, families.data());
    for (uint32_t i = 0; i < familyCount; ++i) {
        VkBool32 canPresent = VK_FALSE;
        const bool canDraw = (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
        // Headless, the "present" queue is just the graphics queue.
        if (presenting) {
            vkGetPhysicalDeviceSurfaceSupportKHR(physicalDevice_, i, surface_, &canPresent);
        } else {
            canPresent = canDraw ? VK_TRUE : VK_FALSE;
        }
        // Prefer a single family that can do both.
        if (canDraw && canPresent) {
            graphicsFamily_ = presentFamily_ = i;
            timestampValidBits_ = families[i].timestampValidBits;
            break;
        }
        if (canDraw && graphicsFamily_ == UINT32_MAX) {
            graphicsFamily_     = i;
            timestampValidBits_ = families[i].timestampValidBits;
        }
        if (canPresent && presentFamily_ == UINT32_MAX) presentFamily_ = i;
    }
}

void Device::readPhysicalDeviceProperties() {
    vkGetPhysicalDeviceProperties(physicalDevice_, &properties_);

    VkPhysicalDeviceMultiviewFeatures multiviewFeatures{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES};
    VkPhysicalDeviceFeatures2 features2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    features2.pNext = &multiviewFeatures;
    vkGetPhysicalDeviceFeatures2(physicalDevice_, &features2);

    VkPhysicalDeviceMultiviewProperties multiviewProperties{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_PROPERTIES};
    VkPhysicalDeviceProperties2 properties2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    properties2.pNext = &multiviewProperties;
    vkGetPhysicalDeviceProperties2(physicalDevice_, &properties2);

    multiviewSupported_    = multiviewFeatures.multiview == VK_TRUE;
    maxMultiviewViewCount_ = multiviewProperties.maxMultiviewViewCount;
}

void Device::createLogicalDevice() {
    deviceExtensions_.clear();
    if (surface_) deviceExtensions_.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    // Required by spec whenever the driver advertises it (i.e. MoltenVK).
    if (deviceHasExtension(physicalDevice_, "VK_KHR_portability_subset")) {
        deviceExtensions_.push_back("VK_KHR_portability_subset");
    }

    const float priority = 1.0f;
    std::set<uint32_t> uniqueFamilies{graphicsFamily_, presentFamily_};
    std::vector<VkDeviceQueueCreateInfo> queueInfos;
    for (uint32_t family : uniqueFamilies) {
        VkDeviceQueueCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        info.queueFamilyIndex = family;
        info.queueCount       = 1;
        info.pQueuePriorities = &priority;
        queueInfos.push_back(info);
    }

    VkPhysicalDeviceFeatures available{};
    vkGetPhysicalDeviceFeatures(physicalDevice_, &available);

    VkPhysicalDeviceFeatures enabled{};
    enabled.samplerAnisotropy = available.samplerAnisotropy;
    samplerAnisotropyEnabled_ = available.samplerAnisotropy == VK_TRUE;
    // Needed to give the shadow pass's two colour attachments different blend
    // state: the transmittance cube multiplies, the scatter cube takes MAX.
    // Without it Vulkan requires every attachment's blend state to be identical.
    enabled.independentBlend  = available.independentBlend;
    independentBlendSupported_ = available.independentBlend == VK_TRUE;
    // One cube array holds every light's shadow cube, so the scene pass samples
    // all of them through a single descriptor.
    enabled.imageCubeArray     = available.imageCubeArray;
    cubeArraySupported_        = available.imageCubeArray == VK_TRUE;
    enabled.sampleRateShading = available.sampleRateShading;
    enabled.fillModeNonSolid  = available.fillModeNonSolid;

    // Enabled through pNext; pEnabledFeatures still carries the 1.0 features.
    VkPhysicalDeviceMultiviewFeatures multiviewFeatures{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES};
    multiviewFeatures.multiview = multiviewSupported_ ? VK_TRUE : VK_FALSE;

    VkDeviceCreateInfo createInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    if (multiviewSupported_) createInfo.pNext = &multiviewFeatures;
    createInfo.queueCreateInfoCount    = static_cast<uint32_t>(queueInfos.size());
    createInfo.pQueueCreateInfos       = queueInfos.data();
    createInfo.pEnabledFeatures        = &enabled;
    createInfo.enabledExtensionCount   = static_cast<uint32_t>(deviceExtensions_.size());
    createInfo.ppEnabledExtensionNames = deviceExtensions_.data();
    // Deliberately no enabledLayerCount here: device layers are deprecated and
    // the instance layers already cover device calls.

    VK_CHECK(vkCreateDevice(physicalDevice_, &createInfo, nullptr, &device_));
    vkGetDeviceQueue(device_, graphicsFamily_, 0, &graphicsQueue_);
    vkGetDeviceQueue(device_, presentFamily_, 0, &presentQueue_);
}

void Device::createCommandPool() {
    VkCommandPoolCreateInfo info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    info.flags            = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    info.queueFamilyIndex = graphicsFamily_;
    VK_CHECK(vkCreateCommandPool(device_, &info, nullptr, &commandPool_));
}

uint32_t Device::findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags properties) const {
    VkPhysicalDeviceMemoryProperties memory;
    vkGetPhysicalDeviceMemoryProperties(physicalDevice_, &memory);
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
        const bool typeAllowed = (typeBits & (1u << i)) != 0;
        const bool hasProps = (memory.memoryTypes[i].propertyFlags & properties) == properties;
        if (typeAllowed && hasProps) return i;
    }
    throw std::runtime_error("no memory type satisfies the requested properties");
}

bool Device::formatSupports(VkFormat format, VkImageTiling tiling,
                            VkFormatFeatureFlags features) const {
    VkFormatProperties props;
    vkGetPhysicalDeviceFormatProperties(physicalDevice_, format, &props);
    const VkFormatFeatureFlags available = (tiling == VK_IMAGE_TILING_LINEAR)
                                               ? props.linearTilingFeatures
                                               : props.optimalTilingFeatures;
    return (available & features) == features;
}

VkFormat Device::findSupportedFormat(const std::vector<VkFormat>& candidates,
                                     VkImageTiling tiling,
                                     VkFormatFeatureFlags features) const {
    for (VkFormat format : candidates) {
        if (formatSupports(format, tiling, features)) return format;
    }
    throw std::runtime_error("no candidate format supports the requested features");
}

VkSampleCountFlagBits Device::maxUsableSampleCount() const {
    const VkSampleCountFlags counts = properties_.limits.framebufferColorSampleCounts &
                                      properties_.limits.framebufferDepthSampleCounts;
    if (counts & VK_SAMPLE_COUNT_8_BIT) return VK_SAMPLE_COUNT_8_BIT;
    if (counts & VK_SAMPLE_COUNT_4_BIT) return VK_SAMPLE_COUNT_4_BIT;
    if (counts & VK_SAMPLE_COUNT_2_BIT) return VK_SAMPLE_COUNT_2_BIT;
    return VK_SAMPLE_COUNT_1_BIT;
}

Buffer Device::createBuffer(VkDeviceSize size, VkBufferUsageFlags usage,
                            VkMemoryPropertyFlags memoryProperties,
                            bool persistentlyMapped) const {
    Buffer buffer;
    buffer.size = size;

    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size        = size;
    info.usage       = usage;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VK_CHECK(vkCreateBuffer(device_, &info, nullptr, &buffer.handle));

    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(device_, buffer.handle, &requirements);

    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize  = requirements.size;
    alloc.memoryTypeIndex = findMemoryType(requirements.memoryTypeBits, memoryProperties);
    VK_CHECK(vkAllocateMemory(device_, &alloc, nullptr, &buffer.memory));
    VK_CHECK(vkBindBufferMemory(device_, buffer.handle, buffer.memory, 0));

    if (persistentlyMapped) {
        VK_CHECK(vkMapMemory(device_, buffer.memory, 0, size, 0, &buffer.mapped));
    }
    return buffer;
}

Buffer Device::createDeviceLocalBuffer(const void* data, VkDeviceSize size,
                                       VkBufferUsageFlags usage) const {
    Buffer staging = createBuffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                  true);
    std::memcpy(staging.mapped, data, static_cast<size_t>(size));

    Buffer result = createBuffer(size, usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

    VkCommandBuffer cmd = beginOneTimeCommands();
    VkBufferCopy region{};
    region.size = size;
    vkCmdCopyBuffer(cmd, staging.handle, result.handle, 1, &region);
    endOneTimeCommands(cmd);

    destroyBuffer(staging);
    return result;
}

void Device::destroyBuffer(Buffer& buffer) const {
    if (buffer.mapped) {
        vkUnmapMemory(device_, buffer.memory);
        buffer.mapped = nullptr;
    }
    if (buffer.handle) vkDestroyBuffer(device_, buffer.handle, nullptr);
    if (buffer.memory) vkFreeMemory(device_, buffer.memory, nullptr);
    buffer.handle = VK_NULL_HANDLE;
    buffer.memory = VK_NULL_HANDLE;
}

uint32_t Device::mipLevelsFor(VkExtent2D extent) {
    uint32_t levels = 1;
    uint32_t size   = std::max(extent.width, extent.height);
    while (size > 1) { size /= 2; ++levels; }
    return levels;
}

Image Device::createImage(VkExtent2D extent, VkFormat format, VkImageTiling tiling,
                          VkImageUsageFlags usage, VkMemoryPropertyFlags memoryProperties,
                          uint32_t arrayLayers, VkSampleCountFlagBits samples,
                          VkImageCreateFlags flags, uint32_t mipLevels) const {
    Image image;
    image.format    = format;
    image.extent    = extent;
    image.mipLevels = mipLevels;

    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.flags         = flags;
    info.imageType     = VK_IMAGE_TYPE_2D;
    info.format        = format;
    info.extent        = {extent.width, extent.height, 1};
    info.mipLevels     = mipLevels;
    info.arrayLayers   = arrayLayers;
    info.samples       = samples;
    info.tiling        = tiling;
    info.usage         = usage;
    info.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VK_CHECK(vkCreateImage(device_, &info, nullptr, &image.handle));

    VkMemoryRequirements requirements;
    vkGetImageMemoryRequirements(device_, image.handle, &requirements);

    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize  = requirements.size;
    alloc.memoryTypeIndex = findMemoryType(requirements.memoryTypeBits, memoryProperties);
    VK_CHECK(vkAllocateMemory(device_, &alloc, nullptr, &image.memory));
    VK_CHECK(vkBindImageMemory(device_, image.handle, image.memory, 0));

    return image;
}

VkImageView Device::createImageView(VkImage image, VkFormat format, VkImageAspectFlags aspect,
                                    VkImageViewType viewType, uint32_t baseArrayLayer,
                                    uint32_t layerCount, uint32_t baseMipLevel,
                                    uint32_t mipLevels) const {
    VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    info.image                           = image;
    info.viewType                        = viewType;
    info.format                          = format;
    info.subresourceRange.aspectMask     = aspect;
    info.subresourceRange.baseMipLevel   = baseMipLevel;
    info.subresourceRange.levelCount     = mipLevels;
    info.subresourceRange.baseArrayLayer = baseArrayLayer;
    info.subresourceRange.layerCount     = layerCount;

    VkImageView view = VK_NULL_HANDLE;
    VK_CHECK(vkCreateImageView(device_, &info, nullptr, &view));
    return view;
}

void Device::destroyImage(Image& image) const {
    if (image.view) vkDestroyImageView(device_, image.view, nullptr);
    if (image.handle) vkDestroyImage(device_, image.handle, nullptr);
    if (image.memory) vkFreeMemory(device_, image.memory, nullptr);
    image = Image{};
}

VkCommandBuffer Device::beginOneTimeCommands() const {
    VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    alloc.level              = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc.commandPool        = commandPool_;
    alloc.commandBufferCount = 1;

    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VK_CHECK(vkAllocateCommandBuffers(device_, &alloc, &cmd));

    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(cmd, &begin));
    return cmd;
}

void Device::endOneTimeCommands(VkCommandBuffer commandBuffer) const {
    VK_CHECK(vkEndCommandBuffer(commandBuffer));

    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers    = &commandBuffer;
    VK_CHECK(vkQueueSubmit(graphicsQueue_, 1, &submit, VK_NULL_HANDLE));
    VK_CHECK(vkQueueWaitIdle(graphicsQueue_));

    vkFreeCommandBuffers(device_, commandPool_, 1, &commandBuffer);
}

}  // namespace vsd
