// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// present.h — librhi_present's inside (RHI-063). Each backend's swapchain is
// built on rhi.h's public API alone: the native-interop block for the native
// device, queues, images and synchronization, and the ordinary API for the
// rest. Nothing here reaches into librhi's internals.
#pragma once

#include <cstdint>
#include <type_traits>

#include "rhi/rhi_layer.h"  // DR-0027: rhiSetLastErrorMessage, rhiReportValidationError
#include "rhi/rhi_present.h"

namespace rhi::present {

// A swapchain's description, defaults applied and checked (present.cpp).
struct Desc {
    void* surface = nullptr;
    void* display = nullptr;
    RhiWindowSystem windowSystem = RHI_WINDOW_SYSTEM_DEFAULT;
    uint32_t width = 0, height = 0;
    RhiFormat format = RHI_FORMAT_BGRA8_UNORM;
    uint32_t framesInFlight = 2;  // 1..3
    bool vsync = true;
    RhiColorSpace colorSpace = RHI_COLOR_SPACE_SRGB;
    bool noSystemFullscreenKey = false;
};

// One backend's swapchain. Every failure sets rhi.h's last-error message
// (rhiSetLastErrorMessage, a literal) and returns its result.
class Swapchain {
public:
    explicit Swapchain(RhiDevice* device) : m_device(device) {}
    virtual ~Swapchain() = default;
    virtual RhiResult acquire(RhiTexture* out) = 0;
    virtual RhiResult present() = 0;
    virtual void resize(uint32_t width, uint32_t height) = 0;
    virtual RhiFormat format() const = 0;
    virtual uint32_t width() const = 0;
    virtual uint32_t height() const = 0;
    virtual RhiColorSpace colorSpace() const = 0;
    virtual void displayInfo(RhiDisplayInfo& out) const { (void)out; }
    RhiDevice* device() const { return m_device; }

protected:
    RhiDevice* m_device;
};

// Each returns RHI_SUCCESS and the swapchain, or a failure (message set).
RhiResult createMetal(RhiDevice* device, const Desc& desc, Swapchain** out);
RhiResult createD3D12(RhiDevice* device, const Desc& desc, Swapchain** out);
RhiResult createVulkan(RhiDevice* device, const Desc& desc, Swapchain** out);

// A failure with its message (a literal: rhi.h's last-error rule).
inline RhiResult fail(RhiResult r, const char* message) {
    rhiSetLastErrorMessage(message);
    return r;
}

// The device's native objects (rhiGetNativeHandles).
inline RhiNativeHandles nativeHandles(RhiDevice* device) {
    RhiNativeHandles h{};
    h.struct_size = sizeof h;
    rhiGetNativeHandles(device, &h);
    return h;
}

// f(nativeQueue) under librhi's lock for the graphics queue (native calls
// only); returns the queue's submitted value read under that lock.
template <class F>
RhiTimelineValue onGraphicsQueue(RhiDevice* device, F&& f) {
    using Fn = std::remove_reference_t<F>;
    return rhiQueueRunLocked(device, RHI_QUEUE_GRAPHICS, [](void* queue, void* user) { (*static_cast<Fn*>(user))(queue); }, &f);
}

// Holds back at most framesInFlight frames: each present's graphics
// timeline value, waited for `framesInFlight` presents later.
class FrameSlots {
public:
    explicit FrameSlots(uint32_t framesInFlight) : m_n(framesInFlight) {}
    // RHI_SUCCESS, or the device's loss.
    RhiResult waitForSlot(RhiDevice* device) const {
        const RhiTimelineValue v = m_values[m_frame % m_n];
        return v ? rhiWait(device, RHI_QUEUE_GRAPHICS, v) : RHI_SUCCESS;
    }
    void presented(RhiTimelineValue v) { m_values[m_frame++ % m_n] = v; }

private:
    uint32_t m_n;
    uint64_t m_frame = 0;
    RhiTimelineValue m_values[3] = {};
};

}  // namespace rhi::present
