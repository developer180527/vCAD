// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// present_vulkan.cpp — Vulkan presentation (VK_KHR_surface, VK_KHR_swapchain)
// on rhi.h's public API. Every Vulkan function comes from librhi's own
// instance (rhiGetNativeHandles' vkGetInstanceProcAddr), so the module links
// no loader of its own.
//
// Shaped like Metal's: acquire waits for the frame slot (the graphics
// timeline value of the present `framesInFlight` frames back), then for an
// image, whose semaphore librhi's next graphics submission waits on
// (rhiQueueAddNextSubmitWait). present signals the image's own semaphore
// after everything submitted so far (rhiQueueSignal), then presents under
// librhi's queue lock. Each acquire imports the image under a fresh handle,
// valid until the next acquire; an image acquired for the first time is
// imported UNDEFINED, and librhi brings it home (Present) first.
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <vulkan/vulkan_win32.h>
#endif
// Window-system surfaces without the window systems' headers: their create
// infos only carry handles, so opaque declarations are enough, and the module
// neither needs X11 or Wayland headers to build nor links either.
typedef struct _XDisplay Display;
typedef unsigned long Window;
typedef unsigned long VisualID;
#include <vulkan/vulkan_xlib.h>
typedef struct xcb_connection_t xcb_connection_t;
typedef uint32_t xcb_window_t;
typedef uint32_t xcb_visualid_t;
#include <vulkan/vulkan_xcb.h>
struct wl_display;
struct wl_surface;
#include <vulkan/vulkan_wayland.h>

#include <algorithm>
#include <cstring>
#include <optional>
#include <vector>

#include "present/present.h"

namespace rhi::present {
namespace {

// The Vulkan functions the module calls, from librhi's instance and device.
struct Vk {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    uint32_t graphicsFamily = 0;
    PFN_vkGetInstanceProcAddr getInstanceProc = nullptr;
    PFN_vkDestroySurfaceKHR destroySurface = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR surfaceSupport = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR surfaceCaps = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR surfaceFormats = nullptr;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR presentModes = nullptr;
    PFN_vkCreateSwapchainKHR createSwapchain = nullptr;
    PFN_vkDestroySwapchainKHR destroySwapchain = nullptr;
    PFN_vkGetSwapchainImagesKHR swapchainImages = nullptr;
    PFN_vkAcquireNextImageKHR acquireNextImage = nullptr;
    PFN_vkQueuePresentKHR queuePresent = nullptr;
    PFN_vkQueueWaitIdle queueWaitIdle = nullptr;
    PFN_vkCreateSemaphore createSemaphore = nullptr;
    PFN_vkDestroySemaphore destroySemaphore = nullptr;

    template <class F>
    void instanceFn(F& f, const char* name) {
        f = reinterpret_cast<F>(getInstanceProc(instance, name));
    }
    // Every function, or false.
    bool load(const RhiNativeHandles& h) {
        instance = VkInstance(h.vulkan_instance);
        gpu = VkPhysicalDevice(h.vulkan_physical_device);
        device = VkDevice(h.device);
        graphicsFamily = h.vulkan_queue_families[RHI_QUEUE_GRAPHICS];
        getInstanceProc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(h.vulkan_get_instance_proc);
        if (!getInstanceProc) return false;
        PFN_vkGetDeviceProcAddr getDeviceProc = nullptr;
        instanceFn(getDeviceProc, "vkGetDeviceProcAddr");
        instanceFn(destroySurface, "vkDestroySurfaceKHR");
        instanceFn(surfaceSupport, "vkGetPhysicalDeviceSurfaceSupportKHR");
        instanceFn(surfaceCaps, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
        instanceFn(surfaceFormats, "vkGetPhysicalDeviceSurfaceFormatsKHR");
        instanceFn(presentModes, "vkGetPhysicalDeviceSurfacePresentModesKHR");
        if (!getDeviceProc) return false;
        auto deviceFn = [&](auto& f, const char* name) { f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(getDeviceProc(device, name)); };
        deviceFn(createSwapchain, "vkCreateSwapchainKHR");
        deviceFn(destroySwapchain, "vkDestroySwapchainKHR");
        deviceFn(swapchainImages, "vkGetSwapchainImagesKHR");
        deviceFn(acquireNextImage, "vkAcquireNextImageKHR");
        deviceFn(queuePresent, "vkQueuePresentKHR");
        deviceFn(queueWaitIdle, "vkQueueWaitIdle");
        deviceFn(createSemaphore, "vkCreateSemaphore");
        deviceFn(destroySemaphore, "vkDestroySemaphore");
        return destroySurface && surfaceSupport && surfaceCaps && surfaceFormats && presentModes && createSwapchain &&
               destroySwapchain && swapchainImages && acquireNextImage && queuePresent && queueWaitIdle &&
               createSemaphore && destroySemaphore;
    }
};

bool enabled(const char* const* list, uint32_t n, const char* name) {
    for (uint32_t i = 0; i < n; ++i)
        if (list[i] && std::strcmp(list[i], name) == 0) return true;
    return false;
}

VkColorSpaceKHR vkColorSpace(RhiColorSpace c) {
    return c == RHI_COLOR_SPACE_HDR10_ST2084   ? VK_COLOR_SPACE_HDR10_ST2084_EXT
           : c == RHI_COLOR_SPACE_SCRGB_LINEAR ? VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT
                                               : VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
}

// A failed present, with its VkResult named (messages are literals).
RhiResult presentFailure(VkResult r) {
    switch (r) {
        case VK_ERROR_OUT_OF_HOST_MEMORY:
            return fail(RHI_ERROR_OUT_OF_MEMORY, "vkQueuePresentKHR failed: VK_ERROR_OUT_OF_HOST_MEMORY");
        case VK_ERROR_OUT_OF_DEVICE_MEMORY:
            return fail(RHI_ERROR_OUT_OF_MEMORY, "vkQueuePresentKHR failed: VK_ERROR_OUT_OF_DEVICE_MEMORY");
        case VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT:
            return fail(RHI_ERROR_SURFACE_LOST, "vkQueuePresentKHR failed: VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT");
        default: return fail(RHI_ERROR_SURFACE_LOST, "vkQueuePresentKHR failed with an unlisted VkResult");
    }
}

class VulkanSwapchain final : public Swapchain {
public:
    VulkanSwapchain(RhiDevice* dev, const Vk& vk, VkSurfaceKHR surface, const Desc& d)
        : Swapchain(dev), m_vk(vk), m_surface(surface), m_format(d.format), m_wantWidth(d.width), m_wantHeight(d.height),
          m_framesInFlight(d.framesInFlight), m_vsync(d.vsync), m_colorSpace(d.colorSpace), m_slots(d.framesInFlight) {}

    ~VulkanSwapchain() override {
        if (m_holding) (void)present();  // or the device would wait on a dead acquire semaphore
        idle();
        dropImage();
        destroyImages();
        if (m_swapchain) m_vk.destroySwapchain(m_vk.device, m_swapchain, nullptr);
        for (VkSemaphore s : m_acquireSems) m_vk.destroySemaphore(m_vk.device, s, nullptr);
        m_vk.destroySurface(m_vk.instance, m_surface, nullptr);
    }

    // (Re)creates the swapchain at the requested size, or the window's.
    RhiResult build() {
        idle();  // nothing may still use the old images
        dropImage();
        // The old images' views are librhi's until the command lists that were
        // recording when they were destroyed end: with one still open
        // (another thread's), the old swapchain stays (review 2026-10-21).
        if (m_swapchain && rhiGetUnretiredCount(m_device) != 0) {
            m_stale = true;
            return fail(RHI_ERROR_NOT_READY,
                        "swapchain rebuild: a command list still recording holds the old images' views (librhi "
                        "releases them when it is submitted or discarded); acquire again then");
        }
        VkSurfaceCapabilitiesKHR caps;
        if (m_vk.surfaceCaps(m_vk.gpu, m_surface, &caps) != VK_SUCCESS)
            return fail(RHI_ERROR_INVALID_ARGUMENT, "the surface is gone");
        VkExtent2D extent = caps.currentExtent;
        if (extent.width == UINT32_MAX)  // the window takes the swapchain's size
            extent = {std::clamp(m_wantWidth, caps.minImageExtent.width, caps.maxImageExtent.width),
                      std::clamp(m_wantHeight, caps.minImageExtent.height, caps.maxImageExtent.height)};
        if (extent.width == 0 || extent.height == 0)
            return fail(RHI_ERROR_INVALID_ARGUMENT, "the window has no area (minimized?)");

        uint32_t n = 0;
        m_vk.surfaceFormats(m_vk.gpu, m_surface, &n, nullptr);
        std::vector<VkSurfaceFormatKHR> formats(n);
        m_vk.surfaceFormats(m_vk.gpu, m_surface, &n, formats.data());
        const VkFormat want = VkFormat(rhiGetNativeFormat(m_device, m_format));
        const VkColorSpaceKHR space = vkColorSpace(m_colorSpace);
        const VkSurfaceFormatKHR* format = nullptr;
        m_offersHdr = false;
        for (const VkSurfaceFormatKHR& f : formats) {
            if (f.format == want && f.colorSpace == space) format = &f;
            if (f.colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT || f.colorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT)
                m_offersHdr = true;
        }
        if (!format && m_colorSpace == RHI_COLOR_SPACE_SRGB)
            return fail(RHI_ERROR_MISSING_CAPABILITY, "the surface does not offer the swapchain's format");
        if (!format)
            return fail(RHI_ERROR_MISSING_CAPABILITY, "the surface does not offer the swapchain's format in its HDR colour space");

        m_vk.presentModes(m_vk.gpu, m_surface, &n, nullptr);
        std::vector<VkPresentModeKHR> modes(n);
        m_vk.presentModes(m_vk.gpu, m_surface, &n, modes.data());
        auto offered = [&](VkPresentModeKHR m) { return std::find(modes.begin(), modes.end(), m) != modes.end(); };
        VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;  // vsync; always offered
        if (!m_vsync)
            mode = offered(VK_PRESENT_MODE_IMMEDIATE_KHR) ? VK_PRESENT_MODE_IMMEDIATE_KHR
                   : offered(VK_PRESENT_MODE_MAILBOX_KHR) ? VK_PRESENT_MODE_MAILBOX_KHR
                                                          : VK_PRESENT_MODE_FIFO_KHR;

        VkSwapchainCreateInfoKHR sci{};
        sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
        sci.surface = m_surface;
        sci.minImageCount = std::max(caps.minImageCount, m_framesInFlight + 1);
        if (caps.maxImageCount) sci.minImageCount = std::min(sci.minImageCount, caps.maxImageCount);
        sci.imageFormat = format->format;
        sci.imageColorSpace = format->colorSpace;
        sci.imageExtent = extent;
        sci.imageArrayLayers = 1;
        // Copies too, where offered: screenshots and the tests' readback.
        sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                         (caps.supportedUsageFlags & (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT));
        sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;  // the graphics queue's
        sci.preTransform = caps.currentTransform;
        sci.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
                                 ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                                 : VkCompositeAlphaFlagBitsKHR(caps.supportedCompositeAlpha &
                                                               (~caps.supportedCompositeAlpha + 1u));  // the lowest offered
        sci.presentMode = mode;
        sci.clipped = VK_TRUE;
        sci.oldSwapchain = m_swapchain;
        VkSwapchainKHR made;
        if (m_vk.createSwapchain(m_vk.device, &sci, nullptr, &made) != VK_SUCCESS)
            return fail(RHI_ERROR_OUT_OF_MEMORY, "vkCreateSwapchainKHR failed");
        destroyImages();
        if (m_swapchain) m_vk.destroySwapchain(m_vk.device, m_swapchain, nullptr);
        m_swapchain = made;
        m_width = extent.width;
        m_height = extent.height;

        // Every image and semaphore made, or none kept: a failure leaves no
        // images and the swapchain stale, so the next acquire builds again.
        auto failed = [&](const char* why) {
            destroyImages();
            m_stale = true;
            return fail(RHI_ERROR_OUT_OF_MEMORY, why);
        };
        if (m_vk.swapchainImages(m_vk.device, m_swapchain, &n, nullptr) != VK_SUCCESS)
            return failed("vkGetSwapchainImagesKHR failed");
        m_images.resize(n);
        if (m_vk.swapchainImages(m_vk.device, m_swapchain, &n, m_images.data()) != VK_SUCCESS)
            return failed("vkGetSwapchainImagesKHR failed");
        m_initialised.assign(n, false);
        VkSemaphoreCreateInfo semInfo{};
        semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        for (size_t i = 0; i < m_images.size(); ++i) {
            // One per image, not per frame: an image is acquired again only
            // after the presentation engine is done with its last present.
            VkSemaphore ready = VK_NULL_HANDLE;
            if (m_vk.createSemaphore(m_vk.device, &semInfo, nullptr, &ready) != VK_SUCCESS)
                return failed("vkCreateSemaphore failed (swapchain)");
            m_readySems.push_back(ready);
        }
        while (m_acquireSems.size() < m_framesInFlight) {
            VkSemaphore a = VK_NULL_HANDLE;
            if (m_vk.createSemaphore(m_vk.device, &semInfo, nullptr, &a) != VK_SUCCESS)
                return failed("vkCreateSemaphore failed (swapchain)");
            m_acquireSems.push_back(a);
        }
        m_stale = false;
        return RHI_SUCCESS;
    }

    RhiResult acquire(RhiTexture* out) override {
        // Acquired and never presented (validation reports it): the same
        // image again, under a fresh handle; Vulkan would not hand out more.
        if (RhiResult lost = rhiGetDeviceStatus(m_device); lost != RHI_SUCCESS) return lost;
        if (m_holding) return rehandle(out);
        if (RhiResult r = m_slots.waitForSlot(m_device); r != RHI_SUCCESS) return r;
        if (m_stale)
            if (RhiResult r = build(); r != RHI_SUCCESS) return r;
        VkSemaphore sem = m_acquireSems[m_frame % m_framesInFlight];
        for (int attempt = 0;; ++attempt) {
            VkResult r = m_vk.acquireNextImage(m_vk.device, m_swapchain, UINT64_MAX, sem, VK_NULL_HANDLE, &m_index);
            if (r == VK_SUBOPTIMAL_KHR) m_stale = true;  // usable; rebuilt at the next acquire
            if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) break;
            if (r == VK_ERROR_OUT_OF_DATE_KHR && attempt == 0) {  // the window changed under us
                if (RhiResult b = build(); b != RHI_SUCCESS) return b;
                continue;
            }
            if (r == VK_ERROR_DEVICE_LOST) {
                rhiReportDeviceLost(m_device);
                return rhiGetDeviceStatus(m_device);
            }
            if (r == VK_ERROR_SURFACE_LOST_KHR)
                return fail(RHI_ERROR_SURFACE_LOST, "the window's surface is gone (VK_ERROR_SURFACE_LOST_KHR)");
            return fail(RHI_ERROR_INVALID_ARGUMENT, "vkAcquireNextImageKHR failed");
        }
        // Every stage of the next graphics submission waits, so a layout
        // transition at the start of the frame is covered too.
        if (RhiResult r = rhiQueueAddNextSubmitWait(m_device, RHI_QUEUE_GRAPHICS, sem, RHI_STAGE_ALL); r != RHI_SUCCESS)
            return r;
        m_holding = true;
        return rehandle(out);
    }

    RhiResult present() override {
        if (!m_holding) return RHI_SUCCESS;  // validation has reported it
        m_holding = false;
        if (RhiResult lost = rhiGetDeviceStatus(m_device); lost != RHI_SUCCESS) return lost;
        VkSemaphore ready = m_readySems[m_index];
        // The signal is a submission: an image still undefined (no frame was
        // submitted since the acquire) is brought to Present before it.
        const RhiTimelineValue v = rhiQueueSignal(m_device, RHI_QUEUE_GRAPHICS, ready);
        m_slots.presented(v);
        ++m_frame;
        if (!v) return rhiGetDeviceStatus(m_device);  // the submit failed: nothing to present
        m_initialised[m_index] = true;
        VkPresentInfoKHR pi{};
        pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &ready;
        pi.swapchainCount = 1;
        pi.pSwapchains = &m_swapchain;
        pi.pImageIndices = &m_index;
        VkResult r = VK_SUCCESS;
        onGraphicsQueue(m_device, [&](void* queue) { r = m_vk.queuePresent(VkQueue(queue), &pi); });
        if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) m_stale = true;
        if (r == VK_ERROR_DEVICE_LOST) {
            rhiReportDeviceLost(m_device);
            return rhiGetDeviceStatus(m_device);
        }
        if (r == VK_ERROR_SURFACE_LOST_KHR)
            return fail(RHI_ERROR_SURFACE_LOST, "the window's surface is gone (VK_ERROR_SURFACE_LOST_KHR)");
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR && r != VK_ERROR_OUT_OF_DATE_KHR) return presentFailure(r);
        return RHI_SUCCESS;
    }

    // The images keep their size until the rebuild at the next acquire; a
    // window's surface may also insist on its own size (currentExtent).
    void resize(uint32_t w, uint32_t h) override {
        m_wantWidth = w;
        m_wantHeight = h;
        m_stale = true;
    }

    RhiFormat format() const override { return m_format; }
    RhiColorSpace colorSpace() const override { return m_colorSpace; }
    // Vulkan reports no luminances; only whether the surface offers HDR.
    void displayInfo(RhiDisplayInfo& i) const override { i.hdr = m_offersHdr; }
    // The images' real size, which acquire hands out.
    uint32_t width() const override { return m_width; }
    uint32_t height() const override { return m_height; }

private:
    // Everything on the graphics queue done, presentation included: queue
    // presents carry no fence, so a swapchain is rebuilt only after this.
    void idle() {
        rhiWaitIdle(m_device);
        onGraphicsQueue(m_device, [&](void* queue) { m_vk.queueWaitIdle(VkQueue(queue)); });
    }
    void dropImage() {
        if (m_image.generation) rhiDestroyTexture(m_device, m_image);
        m_image = {};
        rhiWaitIdle(m_device);  // the handle's views retired before their image goes
    }
    RhiResult rehandle(RhiTexture* out) {
        if (m_image.generation) rhiDestroyTexture(m_device, m_image);
        m_image = {};
        RhiNativeTextureDesc nd{};
        nd.struct_size = sizeof nd;
        nd.image = m_images[m_index];
        nd.format = m_format;
        nd.width = m_width;
        nd.height = m_height;
        nd.usage = RHI_TEXTURE_USAGE_RENDER_TARGET;
        nd.home_layout = RHI_LAYOUT_PRESENT;
        // At home (Present) between frames. Until it has been presented once
        // it may still be Undefined: imported so, librhi brings it home first
        // (at the next submission, or the present's own signal). Marked at
        // the present, not here: an image acquired again before any
        // submission had its first import destroyed, and its queued
        // initialisation with it (review 2026-10-21).
        nd.current_layout = m_initialised[m_index] ? RHI_LAYOUT_PRESENT : RHI_LAYOUT_UNDEFINED;
        nd.debug_name = "swapchain image";
        if (RhiResult r = rhiImportNativeTexture(m_device, &nd, &m_image); r != RHI_SUCCESS) return r;
        *out = m_image;
        return RHI_SUCCESS;
    }
    void destroyImages() {  // the GPU and the presentation engine are idle
        for (VkSemaphore s : m_readySems) m_vk.destroySemaphore(m_vk.device, s, nullptr);
        m_readySems.clear();
        m_images.clear();
    }

    Vk m_vk;
    VkSurfaceKHR m_surface;
    VkSwapchainKHR m_swapchain = VK_NULL_HANDLE;
    std::vector<VkImage> m_images;
    std::vector<bool> m_initialised;          // brought from Undefined to Present once
    std::vector<VkSemaphore> m_readySems;    // per image: rendering done, present may start
    std::vector<VkSemaphore> m_acquireSems;  // per frame slot: the image is free to draw into
    RhiTexture m_image{};
    RhiFormat m_format;
    uint32_t m_wantWidth, m_wantHeight;  // asked for (create, resize)
    uint32_t m_width = 0, m_height = 0;  // the images'
    uint32_t m_framesInFlight;
    bool m_vsync;
    bool m_stale = false, m_holding = false;
    uint32_t m_index = 0;
    uint64_t m_frame = 0;
    RhiColorSpace m_colorSpace;
    bool m_offersHdr = false;
    FrameSlots m_slots;
};

}  // namespace

RhiResult createVulkan(RhiDevice* dev, const Desc& d, Swapchain** out) {
#if !defined(_WIN32)
    if (d.windowSystem == RHI_WINDOW_SYSTEM_DEFAULT)
        return fail(RHI_ERROR_MISSING_CAPABILITY,
                    "Vulkan presents to an Xlib, XCB or Wayland window, or headless: set window_system");
#endif
    const RhiNativeHandles h = nativeHandles(dev);
    // What librhi enabled at device creation (rhiPresentPrepareDeviceDesc
    // asks for every window system's extensions; each is enabled where offered).
    const char* surfaceExt = d.windowSystem == RHI_WINDOW_SYSTEM_XLIB      ? "VK_KHR_xlib_surface"
                             : d.windowSystem == RHI_WINDOW_SYSTEM_XCB     ? "VK_KHR_xcb_surface"
                             : d.windowSystem == RHI_WINDOW_SYSTEM_WAYLAND ? "VK_KHR_wayland_surface"
                             : d.windowSystem == RHI_WINDOW_SYSTEM_HEADLESS ? "VK_EXT_headless_surface"
                                                                            : "VK_KHR_win32_surface";
    if (!enabled(h.vulkan_instance_extensions, h.vulkan_instance_extension_count, "VK_KHR_surface") ||
        !enabled(h.vulkan_instance_extensions, h.vulkan_instance_extension_count, surfaceExt) ||
        !enabled(h.vulkan_device_extensions, h.vulkan_device_extension_count, "VK_KHR_swapchain"))
        return fail(RHI_ERROR_MISSING_CAPABILITY,
                    "this Vulkan device cannot present to that window system (was it created through "
                    "rhiPresentPrepareDeviceDesc? the driver may not offer it)");
    if (d.windowSystem == RHI_WINDOW_SYSTEM_DEFAULT && !d.surface)
        return fail(RHI_ERROR_INVALID_ARGUMENT, "a Win32 swapchain needs an HWND");
    if (d.windowSystem != RHI_WINDOW_SYSTEM_HEADLESS && d.windowSystem != RHI_WINDOW_SYSTEM_DEFAULT &&
        (!d.display || !d.surface))
        return fail(RHI_ERROR_INVALID_ARGUMENT, "an X11 or Wayland swapchain needs a display and a window");
    Vk vk;
    if (!vk.load(h)) return fail(RHI_ERROR_MISSING_CAPABILITY, "a Vulkan presentation function is missing");

    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkResult r = VK_ERROR_INITIALIZATION_FAILED;
    switch (d.windowSystem) {
        case RHI_WINDOW_SYSTEM_XLIB: {
            VkXlibSurfaceCreateInfoKHR ci{};
            ci.sType = VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR;
            ci.dpy = static_cast<Display*>(d.display);
            ci.window = Window(reinterpret_cast<uintptr_t>(d.surface));
            PFN_vkCreateXlibSurfaceKHR f = nullptr;
            vk.instanceFn(f, "vkCreateXlibSurfaceKHR");
            if (f) r = f(vk.instance, &ci, nullptr, &surface);
            break;
        }
        case RHI_WINDOW_SYSTEM_XCB: {
            VkXcbSurfaceCreateInfoKHR ci{};
            ci.sType = VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR;
            ci.connection = static_cast<xcb_connection_t*>(d.display);
            ci.window = xcb_window_t(reinterpret_cast<uintptr_t>(d.surface));
            PFN_vkCreateXcbSurfaceKHR f = nullptr;
            vk.instanceFn(f, "vkCreateXcbSurfaceKHR");
            if (f) r = f(vk.instance, &ci, nullptr, &surface);
            break;
        }
        case RHI_WINDOW_SYSTEM_WAYLAND: {
            VkWaylandSurfaceCreateInfoKHR ci{};
            ci.sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR;
            ci.display = static_cast<wl_display*>(d.display);
            ci.surface = static_cast<wl_surface*>(d.surface);
            PFN_vkCreateWaylandSurfaceKHR f = nullptr;
            vk.instanceFn(f, "vkCreateWaylandSurfaceKHR");
            if (f) r = f(vk.instance, &ci, nullptr, &surface);
            break;
        }
        case RHI_WINDOW_SYSTEM_HEADLESS: {
            VkHeadlessSurfaceCreateInfoEXT ci{};
            ci.sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT;
            PFN_vkCreateHeadlessSurfaceEXT f = nullptr;
            vk.instanceFn(f, "vkCreateHeadlessSurfaceEXT");
            if (f) r = f(vk.instance, &ci, nullptr, &surface);
            break;
        }
        default: {
#if defined(_WIN32)
            VkWin32SurfaceCreateInfoKHR ci{};
            ci.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
            ci.hinstance = GetModuleHandleW(nullptr);
            ci.hwnd = static_cast<HWND>(d.surface);
            PFN_vkCreateWin32SurfaceKHR f = nullptr;
            vk.instanceFn(f, "vkCreateWin32SurfaceKHR");
            if (f) r = f(vk.instance, &ci, nullptr, &surface);
#endif
            break;
        }
    }
    if (r != VK_SUCCESS) return fail(RHI_ERROR_INVALID_ARGUMENT, "creating the Vulkan surface failed");
    VkBool32 supported = VK_FALSE;
    vk.surfaceSupport(vk.gpu, vk.graphicsFamily, surface, &supported);
    if (!supported) {
        vk.destroySurface(vk.instance, surface, nullptr);
        return fail(RHI_ERROR_MISSING_CAPABILITY, "the graphics queue cannot present to this surface");
    }
    auto* sc = new VulkanSwapchain(dev, vk, surface, d);
    if (RhiResult b = sc->build(); b != RHI_SUCCESS) {
        delete sc;
        return b;
    }
    *out = sc;
    return RHI_SUCCESS;
}

}  // namespace rhi::present
