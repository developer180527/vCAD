// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// present.cpp — librhi_present's C ABI (rhi_present.h): arguments checked
// (rhi.h's rule: malformed input is refused, never a crash), each swapchain's
// use checked through the device's validation (rhiReportValidationError),
// and the backend's swapchain behind it.
#include <atomic>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <new>
#include <string>

#include "present/present.h"

using namespace rhi::present;

namespace {

// What the C handle points at: the backend's swapchain, and the checks the
// validation device made of it before presentation left librhi.
struct Checked {
    Swapchain* inner;
    RhiTexture image{};
    bool acquired = false;
    std::atomic<bool> busy{false};
};
Checked* checked(RhiSwapchain* s) { return reinterpret_cast<Checked*>(s); }
const Checked* checked(const RhiSwapchain* s) { return reinterpret_cast<const Checked*>(s); }

void report(RhiDevice* d, const std::string& message) { rhiReportValidationError(d, message.c_str()); }

// One thread at a time per swapchain (rhi_present.h). A second thread is
// reported and turned away (`owner` false): it never reaches the backend,
// whose swapchain state and native presentation calls are not thread-safe.
struct Inside {
    Inside(Checked& s, const char* what) : sc(s) {
        if (sc.busy.exchange(true))
            report(sc.inner->device(), std::string("swapchain ") + what + ": another thread is inside this swapchain");
        else
            owner = true;
    }
    ~Inside() {
        if (owner) sc.busy.store(false);
    }
    Checked& sc;
    bool owner = false;
};

// rhi.h's rule for a library call: nothing escapes, out of memory included.
template <class R, class F>
R guard(R onFailure, F&& f) noexcept {
    try {
        return f();
    } catch (const std::bad_alloc&) {
        rhiSetLastErrorMessage("out of memory (std::bad_alloc inside librhi_present)");
    } catch (...) {
        rhiSetLastErrorMessage("an internal error inside librhi_present");
    }
    return onFailure;
}

template <class T>
T read(const T* in) {
    T out{};
    if (in) std::memcpy(&out, in, in->struct_size < sizeof out ? in->struct_size : sizeof out);
    out.struct_size = sizeof out;
    return out;
}

// Every window system's extensions; librhi enables each one offered.
const char* const kInstanceExtensions[] = {
    "VK_KHR_surface",         "VK_KHR_xlib_surface",     "VK_KHR_xcb_surface",
    "VK_KHR_wayland_surface", "VK_EXT_headless_surface", "VK_KHR_win32_surface",
    "VK_EXT_swapchain_colorspace",  // HDR colour spaces
};
const char* const kDeviceExtensions[] = {"VK_KHR_swapchain"};

}  // namespace

extern "C" {

uint32_t rhiPresentGetAbiVersion(void) { return RHI_PRESENT_ABI_VERSION; }

void rhiPresentPrepareDeviceDesc(RhiDeviceDesc* desc) {
    if (!desc) {
        rhiSetLastErrorMessage("desc is NULL");
        return;
    }
    // Only a desc that has the fields (ABI 0.40 or later): an older caller's
    // smaller struct is never written past its end.
    if (desc->struct_size < offsetof(RhiDeviceDesc, vulkan_device_extension_count) + sizeof(uint32_t)) {
        rhiSetLastErrorMessage("desc: struct_size is older than ABI 0.40, which has no Vulkan extension lists; left as it was");
        return;
    }
    desc->vulkan_instance_extensions = kInstanceExtensions;
    desc->vulkan_instance_extension_count = uint32_t(std::size(kInstanceExtensions));
    desc->vulkan_device_extensions = kDeviceExtensions;
    desc->vulkan_device_extension_count = uint32_t(std::size(kDeviceExtensions));
}

RhiResult rhiCreateSwapchain(RhiDevice* d, const RhiSwapchainDesc* in, RhiSwapchain** out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out is NULL");
        *out = nullptr;
        const RhiSwapchainDesc s = read(in);
        if (uint32_t(s.present_mode) > RHI_PRESENT_IMMEDIATE)
            return fail(RHI_ERROR_INVALID_ARGUMENT, "present_mode is not a known RhiPresentMode");
        if (uint32_t(s.window_system) > RHI_WINDOW_SYSTEM_HEADLESS)
            return fail(RHI_ERROR_INVALID_ARGUMENT, "window_system is not a known RhiWindowSystem");
        if (uint32_t(s.color_space) > RHI_COLOR_SPACE_SCRGB_LINEAR)
            return fail(RHI_ERROR_INVALID_ARGUMENT, "color_space is not a known RhiColorSpace");
        Desc desc{.surface = s.native_surface,
                  .display = s.native_display,
                  .windowSystem = s.window_system,
                  .width = s.width,
                  .height = s.height,
                  .format = s.format ? s.format : RHI_FORMAT_BGRA8_UNORM,
                  .framesInFlight = s.frames_in_flight ? s.frames_in_flight : 2,
                  .vsync = s.present_mode == RHI_PRESENT_VSYNC,
                  .colorSpace = s.color_space,
                  .noSystemFullscreenKey = (s.flags & RHI_SWAPCHAIN_NO_SYSTEM_FULLSCREEN_KEY) != 0};
        if ((desc.colorSpace == RHI_COLOR_SPACE_HDR10_ST2084 && desc.format != RHI_FORMAT_RGB10A2_UNORM) ||
            (desc.colorSpace == RHI_COLOR_SPACE_SCRGB_LINEAR && desc.format != RHI_FORMAT_RGBA16_FLOAT))
            return fail(RHI_ERROR_INVALID_ARGUMENT,
                        "color_space: HDR10_ST2084 takes RGB10A2_UNORM and SCRGB_LINEAR takes RGBA16_FLOAT");
        // The validation device's checks, as before the module.
        if (!desc.surface && desc.windowSystem != RHI_WINDOW_SYSTEM_HEADLESS) report(d, "createSwapchain: no native surface");
        if (!desc.display && (desc.windowSystem == RHI_WINDOW_SYSTEM_XLIB || desc.windowSystem == RHI_WINDOW_SYSTEM_XCB ||
                              desc.windowSystem == RHI_WINDOW_SYSTEM_WAYLAND))
            report(d, "createSwapchain: an X11 or Wayland window needs its display connection (nativeDisplay)");
        if (desc.framesInFlight > 3) report(d, "createSwapchain: framesInFlight must be 1..3");
        if (desc.framesInFlight > 3) desc.framesInFlight = 3;
        const RhiBackend backend = rhiGetBackend(d);
        if (backend == RHI_BACKEND_NULL || backend == RHI_BACKEND_AUTO)
            return fail(RHI_ERROR_MISSING_CAPABILITY, "this device has no display (the Null backend)");
        if (rhiGetNativeFormat(d, desc.format) == 0 ||
            !(rhiGetFormatSupport(d, desc.format) & RHI_FORMAT_SUPPORT_RENDER_TARGET))
            return fail(RHI_ERROR_INVALID_ARGUMENT, "format is not a known RhiFormat, or this device has none for it");
        if (desc.width == 0 || desc.height == 0) return fail(RHI_ERROR_INVALID_ARGUMENT, "swapchain extent or format is empty");

        Swapchain* made = nullptr;
        RhiResult r = RHI_ERROR_MISSING_CAPABILITY;
        switch (backend) {
            case RHI_BACKEND_METAL: r = createMetal(d, desc, &made); break;
            case RHI_BACKEND_D3D12: r = createD3D12(d, desc, &made); break;
            case RHI_BACKEND_VULKAN: r = createVulkan(d, desc, &made); break;
            default: return fail(RHI_ERROR_MISSING_CAPABILITY, "this device has no display (the Null backend)");
        }
        if (r != RHI_SUCCESS) return r;
        Checked* c = new (std::nothrow) Checked{made};
        if (!c) {
            delete made;
            return fail(RHI_ERROR_OUT_OF_MEMORY, "out of memory: a swapchain");
        }
        *out = reinterpret_cast<RhiSwapchain*>(c);
        return RHI_SUCCESS;
    });
}

void rhiDestroySwapchain(RhiSwapchain* s) {
    guard<int>(0, [&] {
        if (!s) {
            rhiSetLastErrorMessage("swapchain is NULL");
            return 0;
        }
        delete checked(s)->inner;
        delete checked(s);
        return 0;
    });
}

RhiResult rhiSwapchainAcquire(RhiSwapchain* s, RhiTexture* out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {
        if (!s) return fail(RHI_ERROR_INVALID_ARGUMENT, "swapchain is NULL");
        if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out_image is NULL");
        Checked& c = *checked(s);
        Inside in(c, "acquire");
        if (!in.owner) return fail(RHI_ERROR_INVALID_ARGUMENT, "swapchain acquire: another thread is inside this swapchain");
        if (c.acquired) report(c.inner->device(), "swapchain acquire: the previous image was never presented");
        const RhiResult r = c.inner->acquire(out);
        c.acquired = r == RHI_SUCCESS;
        c.image = c.acquired ? *out : RhiTexture{};
        return r;
    });
}

RhiResult rhiSwapchainPresent(RhiSwapchain* s) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {
        if (!s) return fail(RHI_ERROR_INVALID_ARGUMENT, "swapchain is NULL");
        Checked& c = *checked(s);
        Inside in(c, "present");
        if (!in.owner) return fail(RHI_ERROR_INVALID_ARGUMENT, "swapchain present: another thread is inside this swapchain");
        if (!c.acquired) {
            report(c.inner->device(), "swapchain present: nothing acquired");
            return RHI_SUCCESS;
        }
        c.acquired = false;
        return c.inner->present();
    });
}

void rhiSwapchainResize(RhiSwapchain* s, uint32_t w, uint32_t h) {
    guard<int>(0, [&] {
        if (!s) {
            rhiSetLastErrorMessage("swapchain is NULL");
            return 0;
        }
        Checked& c = *checked(s);
        Inside in(c, "resize");
        if (!in.owner) {
            rhiSetLastErrorMessage("swapchain resize: another thread is inside this swapchain; not resized");
            return 0;
        }
        if (w == 0 || h == 0) report(c.inner->device(), "swapchain resize: zero extent");
        c.inner->resize(w, h);
        return 0;
    });
}

void rhiSwapchainGetSize(const RhiSwapchain* s, uint32_t* w, uint32_t* h) {
    if (!s) {
        rhiSetLastErrorMessage("swapchain is NULL");
        return;
    }
    if (w) *w = checked(s)->inner->width();
    if (h) *h = checked(s)->inner->height();
}

RhiFormat rhiSwapchainGetFormat(const RhiSwapchain* s) {
    if (!s) {
        rhiSetLastErrorMessage("swapchain is NULL");
        return RHI_FORMAT_UNKNOWN;
    }
    return checked(s)->inner->format();
}

RhiColorSpace rhiSwapchainGetColorSpace(const RhiSwapchain* s) {
    if (!s) {
        rhiSetLastErrorMessage("swapchain is NULL");
        return RHI_COLOR_SPACE_SRGB;
    }
    return checked(s)->inner->colorSpace();
}

RhiResult rhiSwapchainGetDisplayInfo(const RhiSwapchain* s, RhiDisplayInfo* out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {
        if (!s) return fail(RHI_ERROR_INVALID_ARGUMENT, "swapchain is NULL");
        if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out is NULL");
        RhiDisplayInfo full{};
        full.struct_size = out->struct_size;
        checked(s)->inner->displayInfo(full);
        std::memcpy(out, &full, out->struct_size < sizeof full ? out->struct_size : sizeof full);
        return RHI_SUCCESS;
    });
}

}  // extern "C"

#if !defined(RHI_PRESENT_METAL)
RhiResult rhi::present::createMetal(RhiDevice*, const Desc&, Swapchain**) {
    return fail(RHI_ERROR_MISSING_CAPABILITY, "Metal presents on Apple platforms only");
}
#endif
#if !defined(RHI_PRESENT_D3D12)
RhiResult rhi::present::createD3D12(RhiDevice*, const Desc&, Swapchain**) {
    return fail(RHI_ERROR_MISSING_CAPABILITY, "D3D12 presents on Windows only");
}
#endif
#if !defined(RHI_PRESENT_VULKAN)
RhiResult rhi::present::createVulkan(RhiDevice*, const Desc&, Swapchain**) {
    return fail(RHI_ERROR_MISSING_CAPABILITY, "librhi_present was built without Vulkan");
}
#endif
