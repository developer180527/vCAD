// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// rhi_present.hpp — the C++ wrapper over librhi_present (rhi_present.h).
//
// Header-only and built only on rhi_present.h and rhi.hpp, as rhi.hpp is on
// rhi.h. A program that presents includes this and links rhi_present.
#pragma once

#include <cstdint>
#include <memory>

#include "rhi/rhi.hpp"
#include "rhi/rhi_present.h"

namespace rhi {

struct SwapchainDesc {
    void* nativeSurface = nullptr;
    uint32_t width = 0, height = 0;
    Format format = Format::Unknown;  // Unknown: BGRA8Unorm
    uint32_t framesInFlight = 0;      // 0: 2
    bool immediate = false;           // false: vsync
    RhiWindowSystem windowSystem = RHI_WINDOW_SYSTEM_DEFAULT;
    void* nativeDisplay = nullptr;    // X11, Wayland
    RhiColorSpace colorSpace = RHI_COLOR_SPACE_SRGB;  // HDR10 with RGB10A2Unorm, scRGB with RGBA16Float
    uint32_t flags = 0;  // RHI_SWAPCHAIN_* (0: the window system's own behaviour)
    RhiSwapchainDesc c() const {
        return {sizeof(RhiSwapchainDesc), nativeSurface, width, height, RhiFormat(format), framesInFlight,
                immediate ? RHI_PRESENT_IMMEDIATE : RHI_PRESENT_VSYNC, windowSystem, nativeDisplay, colorSpace, flags};
    }
};

// The C object, owned (RHI-062).
class Swapchain {
public:
    explicit Swapchain(RhiSwapchain* c) : m_c(c) {}
    ~Swapchain() { rhiDestroySwapchain(m_c); }
    Swapchain(const Swapchain&) = delete;
    Swapchain& operator=(const Swapchain&) = delete;
    Result<TextureHandle> acquire() {
        RhiTexture t{};
        if (RhiResult r = rhiSwapchainAcquire(c(), &t); r != RHI_SUCCESS) return lastError(r);
        return TextureHandle::from(t);
    }
    // DeviceLost or SurfaceLost; a resized window is not an error.
    Result<void> present() {
        if (RhiResult r = rhiSwapchainPresent(c()); r != RHI_SUCCESS) return lastError(r);
        return {};
    }
    void resize(uint32_t w, uint32_t h) { rhiSwapchainResize(c(), w, h); }
    Format format() const { return Format(rhiSwapchainGetFormat(c())); }
    uint32_t width() const {
        uint32_t w = 0;
        rhiSwapchainGetSize(c(), &w, nullptr);
        return w;
    }
    uint32_t height() const {
        uint32_t h = 0;
        rhiSwapchainGetSize(c(), nullptr, &h);
        return h;
    }
    // What it presents in, and the display as far as it is known.
    RhiColorSpace colorSpace() const { return rhiSwapchainGetColorSpace(m_c); }
    Result<RhiDisplayInfo> displayInfo() const {
        RhiDisplayInfo i{};
        i.struct_size = sizeof i;
        if (RhiResult r = rhiSwapchainGetDisplayInfo(m_c, &i); r != RHI_SUCCESS) return lastError(r);
        return i;
    }
    RhiSwapchain* c() const { return m_c; }

private:
    RhiSwapchain* m_c;
};
using SwapchainPtr = std::unique_ptr<Swapchain>;

// A device desc that can present: on Vulkan, the window-system extensions
// (rhiPresentPrepareDeviceDesc). createDevice(presentable({...})).
inline DeviceDesc presentable(DeviceDesc d) {
    RhiDeviceDesc c{};
    c.struct_size = sizeof c;
    rhiPresentPrepareDeviceDesc(&c);
    d.vulkanInstanceExtensions = {c.vulkan_instance_extensions, c.vulkan_instance_extension_count};
    d.vulkanDeviceExtensions = {c.vulkan_device_extensions, c.vulkan_device_extension_count};
    return d;
}

inline Result<SwapchainPtr> createSwapchain(Device& dev, const SwapchainDesc& d) {
    RhiSwapchainDesc s = d.c();
    RhiSwapchain* out = nullptr;
    if (RhiResult r = rhiCreateSwapchain(dev.c(), &s, &out); r != RHI_SUCCESS) return lastError(r);
    return own<Swapchain>(out, rhiDestroySwapchain);
}

}  // namespace rhi
