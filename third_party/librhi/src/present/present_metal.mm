// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// present_metal.mm — presenting through a CAMetalLayer (Metal 4), on rhi.h's
// public API: the graphics queue waits for the drawable before the frame's
// work and signals it after (under librhi's queue lock, so neither races a
// submission); the drawable's texture is imported for the frame.
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <CoreGraphics/CoreGraphics.h>

#include "present/present.h"

// Metal 4 (macOS 26 / iOS 26); createMetal checks the OS before any of it runs.
#pragma clang attribute push(__attribute__((availability(macos, introduced = 26.0))), apply_to = any(function, record, objc_method))
#pragma clang attribute push(__attribute__((availability(ios, introduced = 26.0))), apply_to = any(function, record, objc_method))

namespace rhi::present {
namespace {

class MetalSwapchain final : public Swapchain {
public:
    MetalSwapchain(RhiDevice* dev, CAMetalLayer* layer, const Desc& d)
        : Swapchain(dev), m_layer(layer), m_format(d.format), m_width(d.width), m_height(d.height),
          m_framesInFlight(d.framesInFlight), m_slots(d.framesInFlight) {
        const RhiNativeHandles h = nativeHandles(dev);
        m_queue = (__bridge id<MTL4CommandQueue>)h.queues[RHI_QUEUE_GRAPHICS];
        m_layer.device = (__bridge id<MTLDevice>)h.device;
        m_layer.pixelFormat = MTLPixelFormat(rhiGetNativeFormat(dev, d.format));
        applyColorSpace(d.colorSpace);
        m_layer.framebufferOnly = NO;  // allows copies out of the image (tests, screenshots)
        m_layer.drawableSize = CGSizeMake(d.width, d.height);
        m_layer.maximumDrawableCount = m_framesInFlight + 1 < 2 ? 2 : m_framesInFlight + 1 > 3 ? 3 : m_framesInFlight + 1;
#if TARGET_OS_OSX
        m_layer.displaySyncEnabled = d.vsync;
#endif
        // The drawables' residency is the layer's own set, on the queue.
        id<MTLResidencySet> set = m_layer.residencySet;
        id<MTL4CommandQueue> queue = m_queue;
        onGraphicsQueue(dev, [&](void*) { [queue addResidencySet:set]; });
    }

    ~MetalSwapchain() override {
        rhiWaitIdle(m_device);
        if (m_image.generation) rhiDestroyTexture(m_device, m_image);
        m_drawable = nil;
        id<MTLResidencySet> set = m_layer.residencySet;
        id<MTL4CommandQueue> queue = m_queue;
        onGraphicsQueue(m_device, [&](void*) { [queue removeResidencySet:set]; });
    }

    RhiResult acquire(RhiTexture* out) override {
        if (RhiResult lost = rhiGetDeviceStatus(m_device); lost != RHI_SUCCESS) return lost;
        if (RhiResult r = m_slots.waitForSlot(m_device); r != RHI_SUCCESS) return r;
        if (m_resized) {
            m_layer.drawableSize = CGSizeMake(m_width, m_height);
            m_resized = false;
        }
        @autoreleasepool {
            m_drawable = [m_layer nextDrawable];
        }
        // No drawable now (hidden, minimized, all in use) is not out of
        // memory, and the swapchain is fine.
        if (!m_drawable)
            return fail(RHI_ERROR_NOT_READY, "CAMetalLayer nextDrawable returned nil: no drawable now; acquire again");
        if (m_image.generation) rhiDestroyTexture(m_device, m_image);
        m_image = {};
        id<MTLTexture> t = m_drawable.texture;
        RhiNativeTextureDesc nd{};
        nd.struct_size = sizeof nd;
        nd.image = (__bridge void*)t;
        nd.format = m_format;
        nd.width = uint32_t(t.width);
        nd.height = uint32_t(t.height);
        nd.usage = RHI_TEXTURE_USAGE_RENDER_TARGET;
        nd.home_layout = RHI_LAYOUT_PRESENT;
        nd.flags = RHI_NATIVE_TEXTURE_RESIDENT_ELSEWHERE;  // the layer's residency set
        nd.debug_name = "swapchain drawable";
        if (RhiResult r = rhiImportNativeTexture(m_device, &nd, &m_image); r != RHI_SUCCESS) {
            m_drawable = nil;
            return r;
        }
        id<CAMetalDrawable> drawable = m_drawable;
        id<MTL4CommandQueue> queue = m_queue;
        onGraphicsQueue(m_device, [&](void*) { [queue waitForDrawable:drawable]; });
        *out = m_image;
        return RHI_SUCCESS;
    }

    RhiResult present() override {
        if (RhiResult lost = rhiGetDeviceStatus(m_device); lost != RHI_SUCCESS) {
            m_drawable = nil;
            return lost;
        }
        if (!m_drawable) return RHI_SUCCESS;
        id<CAMetalDrawable> drawable = m_drawable;
        id<MTL4CommandQueue> queue = m_queue;
        // The frame's slot is the value submitted when the drawable was
        // signalled, read under the same lock: no later, unrelated submission
        // from another thread can be counted in (review 2026-10-21).
        const RhiTimelineValue frame = onGraphicsQueue(m_device, [&](void*) {
            [queue signalDrawable:drawable];
            [drawable present];
        });
        m_slots.presented(frame);
        m_drawable = nil;
        return RHI_SUCCESS;
    }

    void resize(uint32_t w, uint32_t h) override {
        m_width = w;
        m_height = h;
        m_resized = true;
    }

    RhiFormat format() const override { return m_format; }
    RhiColorSpace colorSpace() const override { return m_colorSpace; }
    uint32_t width() const override { return m_width; }
    uint32_t height() const override { return m_height; }

private:
    // HDR content asks for extended dynamic range; sRGB leaves the layer as
    // it was (the system default).
    void applyColorSpace(RhiColorSpace c) {
        m_colorSpace = c;
        if (c == RHI_COLOR_SPACE_SRGB) return;
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(c == RHI_COLOR_SPACE_HDR10_ST2084 ? kCGColorSpaceITUR_2100_PQ
                                                                                         : kCGColorSpaceExtendedLinearSRGB);
        m_layer.colorspace = cs;
        CGColorSpaceRelease(cs);
        m_layer.wantsExtendedDynamicRangeContent = YES;
    }

    CAMetalLayer* m_layer;
    id<MTL4CommandQueue> m_queue = nil;
    RhiColorSpace m_colorSpace = RHI_COLOR_SPACE_SRGB;
    id<CAMetalDrawable> m_drawable = nil;
    RhiTexture m_image{};
    RhiFormat m_format;
    uint32_t m_width, m_height, m_framesInFlight;
    bool m_resized = false;
    FrameSlots m_slots;
};

}  // namespace
}  // namespace rhi::present

#pragma clang attribute pop
#pragma clang attribute pop

namespace rhi::present {

RhiResult createMetal(RhiDevice* dev, const Desc& d, Swapchain** out) {
    if (@available(macOS 26.0, iOS 26.0, *)) {
        if (d.windowSystem != RHI_WINDOW_SYSTEM_DEFAULT)
            return fail(RHI_ERROR_MISSING_CAPABILITY, "Metal presents to a CAMetalLayer (RHI_WINDOW_SYSTEM_DEFAULT)");
        if (!d.surface) return fail(RHI_ERROR_INVALID_ARGUMENT, "no native surface");
        id obj = (__bridge id)d.surface;
        if (![obj isKindOfClass:[CAMetalLayer class]])
            return fail(RHI_ERROR_INVALID_ARGUMENT, "on Metal the native surface must be a CAMetalLayer*");
        *out = new MetalSwapchain(dev, (CAMetalLayer*)obj, d);
        return RHI_SUCCESS;
    }
    return fail(RHI_ERROR_MISSING_CAPABILITY, "Metal 4 needs macOS 26 / iOS 26 or later");
}

}  // namespace rhi::present
