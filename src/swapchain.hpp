#pragma once

#include "device.hpp"

#include <vector>

namespace vsd {

// How the presented image must be encoded. The scene is always rendered and
// composited in linear floating point; this only decides what the tonemap pass
// writes at the very end.
enum class ColorMode : uint32_t {
    // 8-bit sRGB: tonemap to [0,1], the hardware does the gamma encode.
    Srgb = 0,
    // scRGB - linear, Rec.709 primaries, values above 1 carry the highlights.
    ExtendedLinear = 1,
    // HDR10: Rec.2020 primaries and the ST.2084 PQ curve, absolute nits.
    Hdr10 = 2,
};

class Swapchain {
public:
    Swapchain(const Device& device, VkExtent2D windowExtent, bool vsync, bool hdr);
    ~Swapchain();

    Swapchain(const Swapchain&) = delete;
    Swapchain& operator=(const Swapchain&) = delete;

    void recreate(VkExtent2D windowExtent);

    VkSwapchainKHR handle() const { return swapchain_; }
    VkFormat       imageFormat() const { return imageFormat_; }
    VkExtent2D     extent() const { return extent_; }
    uint32_t       imageCount() const { return static_cast<uint32_t>(images_.size()); }
    VkImage        image(uint32_t i) const { return images_[i]; }
    VkImageView    imageView(uint32_t i) const { return imageViews_[i]; }
    // True when swapchain images can be used as a transfer source (screenshots).
    bool           supportsReadback() const { return supportsReadback_; }
    VkPresentModeKHR presentMode() const { return presentMode_; }
    const char*      presentModeName() const;
    VkColorSpaceKHR  colorSpace() const { return colorSpace_; }
    ColorMode        colorMode() const { return colorMode_; }
    const char*      colorModeName() const;

    float aspectRatio() const {
        return static_cast<float>(extent_.width) / static_cast<float>(extent_.height);
    }

private:
    void create(VkExtent2D windowExtent);
    void destroy();

    const Device& device_;
    bool          vsync_;
    bool          hdr_ = false;
    VkColorSpaceKHR colorSpace_ = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    ColorMode       colorMode_  = ColorMode::Srgb;

    VkSwapchainKHR           swapchain_  = VK_NULL_HANDLE;
    VkFormat                 imageFormat_ = VK_FORMAT_UNDEFINED;
    VkExtent2D               extent_{0, 0};
    VkPresentModeKHR         presentMode_ = VK_PRESENT_MODE_FIFO_KHR;
    bool                     supportsReadback_ = false;
    std::vector<VkImage>     images_;
    std::vector<VkImageView> imageViews_;
};

}  // namespace vsd
