#include "web_gpu.hpp"

#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace vsd {
namespace {

WebGpuContext gContext;

std::string toString(wgpu::StringView view) {
    if (!view.data) return {};
    return view.length == WGPU_STRLEN ? std::string(view.data)
                                      : std::string(view.data, view.length);
}

}  // namespace

WebGpuContext& webGpu() { return gContext; }

void requestWebGpu(std::function<void(const std::string& error)> done) {
    // Kept alive across the two callbacks; each fires exactly once.
    auto finish = std::make_shared<std::function<void(const std::string&)>>(std::move(done));

    gContext.instance = wgpu::CreateInstance(nullptr);
    if (!gContext.instance) {
        (*finish)("this browser has no WebGPU");
        return;
    }

    wgpu::RequestAdapterOptions adapterOptions{};
    adapterOptions.powerPreference = wgpu::PowerPreference::HighPerformance;
    gContext.instance.RequestAdapter(
        &adapterOptions, wgpu::CallbackMode::AllowSpontaneous,
        [finish](wgpu::RequestAdapterStatus status, wgpu::Adapter adapter,
                 wgpu::StringView message) {
            if (status != wgpu::RequestAdapterStatus::Success || !adapter) {
                (*finish)("no WebGPU adapter: " + toString(message));
                return;
            }
            gContext.adapter = adapter;

            wgpu::AdapterInfo info;
            adapter.GetInfo(&info);
            std::string name = toString(info.description);
            if (name.empty()) name = toString(info.vendor) + " " + toString(info.architecture);
            if (name == " ") name = "WebGPU adapter";
            gContext.adapterName = name;

            std::vector<wgpu::FeatureName> features;
            if (adapter.HasFeature(wgpu::FeatureName::Float32Filterable)) {
                features.push_back(wgpu::FeatureName::Float32Filterable);
                gContext.float32Filterable = true;
            }

            wgpu::DeviceDescriptor deviceDesc{};
            deviceDesc.label                = "vulkan-shadow-demo";
            deviceDesc.requiredFeatureCount = features.size();
            deviceDesc.requiredFeatures     = features.data();
            deviceDesc.SetUncapturedErrorCallback(
                [](const wgpu::Device&, wgpu::ErrorType type, wgpu::StringView message) {
                    std::cerr << "WebGPU error (" << static_cast<int>(type)
                              << "): " << toString(message) << "\n";
                });
            deviceDesc.SetDeviceLostCallback(
                wgpu::CallbackMode::AllowSpontaneous,
                [](const wgpu::Device&, wgpu::DeviceLostReason reason, wgpu::StringView message) {
                    if (reason == wgpu::DeviceLostReason::Destroyed) return;
                    std::cerr << "WebGPU device lost: " << toString(message) << "\n";
                });
            adapter.RequestDevice(
                &deviceDesc, wgpu::CallbackMode::AllowSpontaneous,
                [finish](wgpu::RequestDeviceStatus status, wgpu::Device device,
                         wgpu::StringView message) {
                    if (status != wgpu::RequestDeviceStatus::Success || !device) {
                        (*finish)("no WebGPU device: " + toString(message));
                        return;
                    }
                    gContext.device = device;
                    gContext.queue  = device.GetQueue();
                    (*finish)({});
                });
        });
}

Device::Device(const Config& /*config*/) : context_(gContext) {
    if (!context_.device) throw std::runtime_error("WebGPU device requested before it exists");
}

Swapchain::Swapchain(const Device& device, VkExtent2D extent, bool /*vsync*/,
                     bool hdrOutput)
    : device_(device) {
    if (hdrOutput) std::cerr << "note: --hdr is not available in the browser build\n";

    wgpu::EmscriptenSurfaceSourceCanvasHTMLSelector canvas{};
    canvas.selector = "#canvas";
    wgpu::SurfaceDescriptor surfaceDesc{};
    surfaceDesc.nextInChain = &canvas;
    surface_ = webGpu().instance.CreateSurface(&surfaceDesc);
    if (!surface_) throw std::runtime_error("could not create a WebGPU surface on #canvas");

    wgpu::SurfaceCapabilities caps;
    surface_.GetCapabilities(webGpu().adapter, &caps);
    if (caps.formatCount > 0) format_ = caps.formats[0];
    switch (format_) {
        case wgpu::TextureFormat::RGBA8Unorm:
            viewFormat_ = wgpu::TextureFormat::RGBA8UnormSrgb;
            break;
        default:
            format_     = wgpu::TextureFormat::BGRA8Unorm;
            viewFormat_ = wgpu::TextureFormat::BGRA8UnormSrgb;
            break;
    }
    recreate(extent);
}

void Swapchain::recreate(VkExtent2D extent) {
    extent_ = {std::max(1u, extent.width), std::max(1u, extent.height)};
    wgpu::SurfaceConfiguration config{};
    config.device          = device_.handle();
    config.format          = format_;
    config.usage           = wgpu::TextureUsage::RenderAttachment;
    config.width           = extent_.width;
    config.height          = extent_.height;
    config.viewFormatCount = 1;
    config.viewFormats     = &viewFormat_;
    config.alphaMode       = wgpu::CompositeAlphaMode::Opaque;
    config.presentMode     = wgpu::PresentMode::Fifo;
    surface_.Configure(&config);
}

wgpu::TextureView Swapchain::acquire() {
    wgpu::SurfaceTexture surfaceTexture;
    surface_.GetCurrentTexture(&surfaceTexture);
    if (surfaceTexture.status != wgpu::SurfaceGetCurrentTextureStatus::SuccessOptimal &&
        surfaceTexture.status != wgpu::SurfaceGetCurrentTextureStatus::SuccessSuboptimal) {
        return nullptr;
    }
    wgpu::TextureViewDescriptor viewDesc{};
    viewDesc.format = viewFormat_;
    return surfaceTexture.texture.CreateView(&viewDesc);
}

}  // namespace vsd
