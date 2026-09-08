#pragma once

#define GLM_FORCE_RADIANS
#define GLM_FORCE_DEPTH_ZERO_TO_ONE

#include <vulkan/vulkan.h>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <cstdint>
#include <stdexcept>
#include <string>

namespace vsd {

const char* vkResultToString(VkResult result);

[[noreturn]] void throwVkError(VkResult result, const char* expr, const char* file, int line);

#define VK_CHECK(expr)                                                        \
    do {                                                                      \
        VkResult vk_check_result_ = (expr);                                   \
        if (vk_check_result_ != VK_SUCCESS) {                                 \
            ::vsd::throwVkError(vk_check_result_, #expr, __FILE__, __LINE__); \
        }                                                                     \
    } while (0)

// A buffer plus the memory it owns. Not a general-purpose allocator: this demo
// makes a handful of allocations up front, so one VkDeviceMemory per buffer is
// perfectly adequate (a real engine would sub-allocate, e.g. with VMA).
struct Buffer {
    VkBuffer       handle = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize   size   = 0;
    void*          mapped = nullptr;
};

struct Image {
    VkImage        handle    = VK_NULL_HANDLE;
    VkDeviceMemory memory    = VK_NULL_HANDLE;
    VkImageView    view      = VK_NULL_HANDLE;
    VkFormat       format    = VK_FORMAT_UNDEFINED;
    VkExtent2D     extent    = {0, 0};
    uint32_t       mipLevels = 1;
};

}  // namespace vsd
