// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
/* rhi_present.h — librhi_present: showing librhi's images in a window.
 *
 * A separate library on top of librhi (RHI-063): librhi is the GPU API and
 * has no window-system code; this module owns swapchains, surfaces, present
 * modes and HDR colour spaces, and the per-platform code for them
 * (CAMetalLayer, DXGI, VK_KHR_surface and the window-system extensions). It
 * is built only on rhi.h's public API (its native-interop block). A program
 * that never presents never links it.
 *
 * The window is the caller's. It hands over the native presentation surface:
 *   Apple    a CAMetalLayer* (attached to a view, or not: it still renders)
 *   Windows  an HWND (D3D12, Vulkan)
 *   Linux    an X11 (Xlib or XCB) window or a Wayland surface, with its
 *            display connection (Vulkan)
 *   none     RHI_WINDOW_SYSTEM_HEADLESS: images nobody sees, for tests and
 *            servers (Vulkan, where the driver has VK_EXT_headless_surface)
 *
 * Vulkan: the window-system extensions are the instance's, so they must be
 * asked for when the device is created: pass the device desc through
 * rhiPresentPrepareDeviceDesc first (harmless on the other backends).
 *
 * Frame pacing: acquire is the "wait for the next frame slot" a frame pacer
 * brakes on. It blocks until at most frames_in_flight frames are queued on
 * the GPU and the display has an image free.
 *
 * Threading: one thread at a time per swapchain (acquire, present, resize);
 * rhiDestroySwapchain alone, like rhiWaitIdle. The ABI rules are rhi.h's;
 * this module has its own version. */
#ifndef RHI_PRESENT_H
#define RHI_PRESENT_H

#include "rhi/rhi.h"

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32)
#  if defined(RHI_PRESENT_BUILDING_SHARED)
#    define RHI_PRESENT_API __declspec(dllexport)
#  elif defined(RHI_PRESENT_USING_SHARED)
#    define RHI_PRESENT_API __declspec(dllimport)
#  else
#    define RHI_PRESENT_API
#  endif
#else
#  define RHI_PRESENT_API __attribute__((visibility("default")))
#endif

#define RHI_PRESENT_ABI_VERSION_MAJOR 0
#define RHI_PRESENT_ABI_VERSION_MINOR 1
#define RHI_PRESENT_ABI_VERSION ((RHI_PRESENT_ABI_VERSION_MAJOR << 16) | RHI_PRESENT_ABI_VERSION_MINOR)
RHI_PRESENT_API uint32_t rhiPresentGetAbiVersion(void);

typedef struct RhiSwapchain RhiSwapchain;

typedef enum RhiPresentMode { RHI_PRESENT_VSYNC = 0, RHI_PRESENT_IMMEDIATE = 1, RHI_PRESENT_MAX_ENUM = 0x7FFFFFFF } RhiPresentMode;
/* How a swapchain's values reach the display. Each HDR space has its one
 * format; any other pairing is RHI_ERROR_INVALID_ARGUMENT, and a display path
 * that cannot present the space is RHI_ERROR_MISSING_CAPABILITY (never a
 * silent fall back to sRGB). */
typedef enum RhiColorSpace {
    RHI_COLOR_SPACE_SRGB = 0,          /* sRGB primaries and transfer: any swapchain format */
    RHI_COLOR_SPACE_HDR10_ST2084 = 1,  /* BT.2020 primaries, PQ (SMPTE ST 2084) encoded: RGB10A2_UNORM */
    RHI_COLOR_SPACE_SCRGB_LINEAR = 2,  /* sRGB primaries, linear, 1.0 = 80 nits, beyond [0, 1] allowed: RGBA16_FLOAT */
    RHI_COLOR_SPACE_MAX_ENUM = 0x7FFFFFFF
} RhiColorSpace;
/* What RhiSwapchainDesc's native_surface and native_display are. */
typedef enum RhiWindowSystem {
    RHI_WINDOW_SYSTEM_DEFAULT = 0, /* Apple: surface = CAMetalLayer*. Windows: surface = HWND. */
    RHI_WINDOW_SYSTEM_XLIB = 1,    /* display = Display*, surface = the Window (an XID, cast) */
    RHI_WINDOW_SYSTEM_XCB = 2,     /* display = xcb_connection_t*, surface = the xcb_window_t (cast) */
    RHI_WINDOW_SYSTEM_WAYLAND = 3, /* display = wl_display*, surface = wl_surface* */
    RHI_WINDOW_SYSTEM_HEADLESS = 4, /* no window (tests, servers): Vulkan with VK_EXT_headless_surface */
    RHI_WINDOW_SYSTEM_MAX_ENUM = 0x7FFFFFFF
} RhiWindowSystem;

typedef struct RhiSwapchainDesc {
    uint32_t struct_size;
    void* native_surface; /* see RhiWindowSystem */
    uint32_t width, height;
    RhiFormat format;            /* 0 means BGRA8_UNORM */
    uint32_t frames_in_flight;   /* 0 means 2; at most 3 */
    RhiPresentMode present_mode;
    RhiWindowSystem window_system; /* 0: the platform's own (Apple, Windows) */
    void* native_display;          /* X11 and Wayland: the connection */
    RhiColorSpace color_space;     /* 0: sRGB */
    /* RHI_SWAPCHAIN_* bits. 0 leaves the window system's own behaviour
     * alone: the module makes no window policy of its own. */
    uint32_t flags;
} RhiSwapchainDesc;
/* D3D12: Alt+Enter does not toggle DXGI fullscreen (MakeWindowAssociation
 * with DXGI_MWA_NO_ALT_ENTER, which DXGI honours only on the factory that
 * made the swapchain, so the application cannot do it itself). Ignored by
 * the other backends, which have no such key. */
#define RHI_SWAPCHAIN_NO_SYSTEM_FULLSCREEN_KEY (1u << 0)

/* The display a swapchain presents to, as far as the platform says; 0 means
 * not known. D3D12: the output's DXGI_OUTPUT_DESC1. Metal: nothing (the
 * application asks the NSScreen its window is on). Vulkan: only whether the
 * surface offers an HDR colour space (no luminances). */
typedef struct RhiDisplayInfo {
    uint32_t struct_size;
    RhiBool hdr;                    /* the display path can present HDR10 or scRGB now */
    float min_luminance;            /* nits */
    float max_luminance;            /* nits, a small area */
    float max_full_frame_luminance; /* nits, the whole screen */
    float max_edr;                  /* Apple: the brightest value over 1.0 (SDR white) the screen shows now */
} RhiDisplayInfo;

/* Adds the Vulkan instance and device extensions presentation needs to a
 * device desc (every window system's, each enabled where offered), before
 * rhiCreateDevice. Replaces the desc's vulkan_*_extensions; the lists are
 * static. A desc whose struct_size stops before those fields (older than
 * rhi.h ABI 0.40) is left as it was, and rhiGetLastErrorMessage says so. */
RHI_PRESENT_API void rhiPresentPrepareDeviceDesc(RhiDeviceDesc* desc);

/* Destroy every swapchain before its device. The device must not be the
 * Null backend (RHI_ERROR_MISSING_CAPABILITY). */
RHI_PRESENT_API RhiResult rhiCreateSwapchain(RhiDevice* device, const RhiSwapchainDesc* desc, RhiSwapchain** out);
RHI_PRESENT_API void rhiDestroySwapchain(RhiSwapchain* swapchain);
/* Blocks for the next frame slot; the image (a render target whose home is
 * RHI_LAYOUT_PRESENT) is valid until the next acquire.
 * RHI_ERROR_NOT_READY: no image now; acquire again later. After a resize
 * (or a window change) on D3D12 and Vulkan, also while a command list is
 * still recording somewhere on the device: the old images are released only
 * when it is submitted or discarded (rhiGetUnretiredCount). */
RHI_PRESENT_API RhiResult rhiSwapchainAcquire(RhiSwapchain* swapchain, RhiTexture* out_image);
/* Presents the acquired image after everything submitted to the graphics
 * queue so far. RHI_ERROR_DEVICE_LOST or RHI_ERROR_SURFACE_LOST; a window
 * that only changed size is not an error (the next acquire rebuilds). */
RHI_PRESENT_API RhiResult rhiSwapchainPresent(RhiSwapchain* swapchain);
RHI_PRESENT_API void rhiSwapchainResize(RhiSwapchain* swapchain, uint32_t width, uint32_t height);
RHI_PRESENT_API void rhiSwapchainGetSize(const RhiSwapchain* swapchain, uint32_t* width, uint32_t* height);
RHI_PRESENT_API RhiColorSpace rhiSwapchainGetColorSpace(const RhiSwapchain* swapchain);
RHI_PRESENT_API RhiResult rhiSwapchainGetDisplayInfo(const RhiSwapchain* swapchain, RhiDisplayInfo* out);
RHI_PRESENT_API RhiFormat rhiSwapchainGetFormat(const RhiSwapchain* swapchain);

#ifdef __cplusplus
}
#endif
#endif /* RHI_PRESENT_H */
