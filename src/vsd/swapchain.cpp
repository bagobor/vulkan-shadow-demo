#include "swapchain.hpp"

#include <algorithm>
#include <iostream>
#include <limits>

namespace vsd {

Swapchain::Swapchain(const Device& device, VkExtent2D windowExtent, bool vsync, bool hdr)
    : device_(device), vsync_(vsync), hdr_(hdr) {
    create(windowExtent);
}

const char* Swapchain::colorModeName() const {
    switch (colorMode_) {
        case ColorMode::Srgb:           return "sRGB";
        case ColorMode::ExtendedLinear: return "scRGB (extended linear)";
        case ColorMode::Hdr10:          return "HDR10 (Rec.2020 + ST.2084 PQ)";
    }
    return "unknown";
}

Swapchain::~Swapchain() { destroy(); }

void Swapchain::recreate(VkExtent2D windowExtent) {
    destroy();
    create(windowExtent);
}

void Swapchain::create(VkExtent2D windowExtent) {
    VkSurfaceCapabilitiesKHR caps{};
    VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(device_.physicalDevice(),
                                                       device_.surface(), &caps));

    uint32_t formatCount = 0;
    VK_CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(device_.physicalDevice(), device_.surface(),
                                                  &formatCount, nullptr));
    std::vector<VkSurfaceFormatKHR> formats(formatCount);
    VK_CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(device_.physicalDevice(), device_.surface(),
                                                  &formatCount, formats.data()));

    auto offers = [&formats](VkFormat format, VkColorSpaceKHR space) {
        return std::any_of(formats.begin(), formats.end(),
                           [&](const VkSurfaceFormatKHR& candidate) {
                               return candidate.format == format &&
                                      candidate.colorSpace == space;
                           });
    };

    // Default: an sRGB format, so the hardware does the gamma encode and the
    // tonemap pass can hand it plain linear [0,1].
    VkSurfaceFormatKHR chosen = formats[0];
    colorMode_ = ColorMode::Srgb;
    for (const auto& format : formats) {
        if ((format.format == VK_FORMAT_B8G8R8A8_SRGB ||
             format.format == VK_FORMAT_R8G8B8A8_SRGB) &&
            format.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            chosen = format;
            break;
        }
    }

    // HDR10 first: it is the actual broadcast-style HDR signal, ten bits per
    // channel with the PQ curve. scRGB is the fallback - simpler, and half
    // float leaves plenty of headroom - but it costs twice the bandwidth.
    if (hdr_ && device_.swapchainColorSpaceEnabled()) {
        struct Candidate {
            VkFormat        format;
            VkColorSpaceKHR space;
            ColorMode       mode;
        };
        const Candidate wanted[] = {
            {VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT,
             ColorMode::Hdr10},
            {VK_FORMAT_A2R10G10B10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT,
             ColorMode::Hdr10},
            {VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT,
             ColorMode::ExtendedLinear},
        };
        for (const Candidate& candidate : wanted) {
            if (!offers(candidate.format, candidate.space)) continue;
            chosen     = {candidate.format, candidate.space};
            colorMode_ = candidate.mode;
            break;
        }
        if (colorMode_ == ColorMode::Srgb) {
            std::cerr << "note: no HDR colour space offered by this surface, "
                         "presenting in sRGB\n";
        }
    }

    imageFormat_ = chosen.format;
    colorSpace_  = chosen.colorSpace;

    uint32_t presentModeCount = 0;
    VK_CHECK(vkGetPhysicalDeviceSurfacePresentModesKHR(device_.physicalDevice(),
                                                       device_.surface(),
                                                       &presentModeCount, nullptr));
    std::vector<VkPresentModeKHR> presentModes(presentModeCount);
    VK_CHECK(vkGetPhysicalDeviceSurfacePresentModesKHR(device_.physicalDevice(),
                                                       device_.surface(), &presentModeCount,
                                                       presentModes.data()));

    // FIFO is always available; MAILBOX gives low latency without tearing.
    VkPresentModeKHR presentMode = VK_PRESENT_MODE_FIFO_KHR;
    const VkPresentModeKHR wanted =
        vsync_ ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_IMMEDIATE_KHR;
    for (VkPresentModeKHR mode : presentModes) {
        if (mode == wanted) {
            presentMode = mode;
            break;
        }
    }

    if (caps.currentExtent.width != std::numeric_limits<uint32_t>::max()) {
        extent_ = caps.currentExtent;
    } else {
        extent_.width  = std::clamp(windowExtent.width, caps.minImageExtent.width,
                                    caps.maxImageExtent.width);
        extent_.height = std::clamp(windowExtent.height, caps.minImageExtent.height,
                                    caps.maxImageExtent.height);
    }

    uint32_t desiredImages = caps.minImageCount + 1;
    if (caps.maxImageCount > 0 && desiredImages > caps.maxImageCount) {
        desiredImages = caps.maxImageCount;
    }

    VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    supportsReadback_ = (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    if (supportsReadback_) usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

    VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    info.surface          = device_.surface();
    info.minImageCount    = desiredImages;
    info.imageFormat      = chosen.format;
    info.imageColorSpace  = chosen.colorSpace;
    info.imageExtent      = extent_;
    info.imageArrayLayers = 1;
    info.imageUsage       = usage;
    info.preTransform     = caps.currentTransform;
    info.compositeAlpha   = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    info.presentMode      = presentMode;
    presentMode_          = presentMode;
    info.clipped          = VK_TRUE;
    info.oldSwapchain     = VK_NULL_HANDLE;

    const uint32_t families[] = {device_.graphicsFamily(), device_.presentFamily()};
    if (families[0] != families[1]) {
        info.imageSharingMode      = VK_SHARING_MODE_CONCURRENT;
        info.queueFamilyIndexCount = 2;
        info.pQueueFamilyIndices   = families;
    } else {
        info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    }

    VK_CHECK(vkCreateSwapchainKHR(device_.handle(), &info, nullptr, &swapchain_));

    uint32_t imageCount = 0;
    VK_CHECK(vkGetSwapchainImagesKHR(device_.handle(), swapchain_, &imageCount, nullptr));
    images_.resize(imageCount);
    VK_CHECK(vkGetSwapchainImagesKHR(device_.handle(), swapchain_, &imageCount, images_.data()));

    imageViews_.resize(imageCount);
    for (uint32_t i = 0; i < imageCount; ++i) {
        imageViews_[i] = device_.createImageView(images_[i], imageFormat_,
                                                 VK_IMAGE_ASPECT_COLOR_BIT,
                                                 VK_IMAGE_VIEW_TYPE_2D);
    }
}

const char* Swapchain::presentModeName() const {
    switch (presentMode_) {
        case VK_PRESENT_MODE_IMMEDIATE_KHR: return "IMMEDIATE (uncapped)";
        case VK_PRESENT_MODE_MAILBOX_KHR: return "MAILBOX (vsync, low latency)";
        case VK_PRESENT_MODE_FIFO_KHR: return "FIFO (vsync)";
        case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "FIFO_RELAXED (vsync)";
        default: return "unknown";
    }
}

void Swapchain::destroy() {
    for (VkImageView view : imageViews_) {
        vkDestroyImageView(device_.handle(), view, nullptr);
    }
    imageViews_.clear();
    images_.clear();
    if (swapchain_) {
        vkDestroySwapchainKHR(device_.handle(), swapchain_, nullptr);
        swapchain_ = VK_NULL_HANDLE;
    }
}

}  // namespace vsd
