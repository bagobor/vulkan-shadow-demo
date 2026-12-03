#pragma once

// The browser build's stand-ins for Device and Swapchain: the same names and
// the parts of the same interface that App uses, over WebGPU instead of
// Vulkan. Only compiled by web/CMakeLists.txt.
//
// A WebGPU adapter and device can only be had asynchronously, and App's
// constructor is synchronous, so main() asks for them first (requestWebGpu)
// and constructs App from the callback. Device then just wraps what is
// already there.

#include "vsd/config.hpp"
#include "vsd/vk_common.hpp"

#include <webgpu/webgpu_cpp.h>

#include <functional>
#include <string>

namespace vsd {

struct WebGpuContext {
    wgpu::Instance instance;
    wgpu::Adapter  adapter;
    wgpu::Device   device;
    wgpu::Queue    queue;
    std::string    adapterName;
    // Lets an R32Float shadow cube be sampled with a linear filter, as the
    // Vulkan build does. Without it the cube drops to R16Float.
    bool           float32Filterable = false;
};

// Asks the browser for an adapter and a device and calls `done` once with an
// empty string, or with why there is no WebGPU.
void requestWebGpu(std::function<void(const std::string& error)> done);
WebGpuContext& webGpu();

class Device {
public:
    explicit Device(const Config& config);

    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;

    const wgpu::Device& handle() const { return context_.device; }
    const wgpu::Queue&  queue() const { return context_.queue; }
    const char*         deviceName() const { return context_.adapterName.c_str(); }
    bool                float32Filterable() const { return context_.float32Filterable; }
    // Queue writes are ordered with submissions, so there is nothing to wait for.
    void                waitIdle() const {}

private:
    WebGpuContext& context_;
};

// The canvas. The browser composites it, so there is no present mode and no
// image count to speak of; the canvas texture is 8-bit, rendered through an
// sRGB view so the tonemap's output is encoded the way an Srgb Vulkan
// swapchain encodes it.
class Swapchain {
public:
    Swapchain(const Device& device, VkExtent2D extent, bool vsync, bool hdrOutput);

    Swapchain(const Swapchain&) = delete;
    Swapchain& operator=(const Swapchain&) = delete;

    void recreate(VkExtent2D extent);

    VkExtent2D extent() const { return extent_; }
    float      aspectRatio() const {
        return static_cast<float>(extent_.width) / static_cast<float>(extent_.height);
    }
    uint32_t    imageCount() const { return 1; }
    const char* presentModeName() const { return "browser compositor"; }
    const char* colorModeName() const { return "8-bit sRGB canvas"; }

    // What render pipelines target: the sRGB twin of the canvas format.
    wgpu::TextureFormat viewFormat() const { return viewFormat_; }
    // This frame's canvas texture, viewed as viewFormat(); null if the canvas
    // has none to give (zero size, lost context).
    wgpu::TextureView   acquire();

private:
    const Device&       device_;
    wgpu::Surface       surface_;
    wgpu::TextureFormat format_     = wgpu::TextureFormat::BGRA8Unorm;
    wgpu::TextureFormat viewFormat_ = wgpu::TextureFormat::BGRA8UnormSrgb;
    VkExtent2D          extent_{};
};

}  // namespace vsd
