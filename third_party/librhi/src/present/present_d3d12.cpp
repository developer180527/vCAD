// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// present_d3d12.cpp — DXGI flip-model presentation on librhi's D3D12
// graphics queue, on rhi.h's public API. acquire waits for the frame slot
// (the graphics timeline value signalled after the present `framesInFlight`
// frames back) and imports the back buffer; present presents (under librhi's
// queue lock) and signals the queue. Headless is a composition swapchain: one
// bound to no window, which presents nowhere (tests, servers).
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#if defined(RHI_DIRECTX_HEADERS) && !defined(__REQUIRED_RPCNDR_H_VERSION__)
// The DirectX-Headers ask for MIDL 500's rpcndr.h; MinGW's is 475 (as librhi).
#define __REQUIRED_RPCNDR_H_VERSION__ 475
#endif
#include <d3d12.h>
#include <dxgi1_6.h>
#if defined(RHI_DIRECTX_HEADERS)
#include <dxguids/dxguids.h>  // __uuidof for MinGW (DirectX-Headers)
#endif

#include <algorithm>
#include <cstdio>
#include <utility>
#include <vector>

#include "present/present.h"

namespace rhi::present {
namespace {

// A COM reference, released with its owner.
template <class T>
class Com {
public:
    Com() = default;
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
    Com(Com&& o) noexcept : m_p(std::exchange(o.m_p, nullptr)) {}
    ~Com() { reset(); }
    T* get() const { return m_p; }
    T* operator->() const { return m_p; }
    explicit operator bool() const { return m_p != nullptr; }
    void** put() {
        reset();
        return reinterpret_cast<void**>(&m_p);
    }
    void reset() {
        if (m_p) m_p->Release();
        m_p = nullptr;
    }
    template <class U>
    Com<U> as() const {
        Com<U> u;
        if (m_p) m_p->QueryInterface(__uuidof(U), u.put());
        return u;
    }

private:
    T* m_p = nullptr;
};

// A failed present, its HRESULT named (messages are literals) and classified.
RhiResult presentFailure(HRESULT hr) {
    switch (hr) {
        case E_OUTOFMEMORY: return fail(RHI_ERROR_OUT_OF_MEMORY, "IDXGISwapChain::Present failed: E_OUTOFMEMORY");
        case DXGI_ERROR_INVALID_CALL:
            return fail(RHI_ERROR_INVALID_ARGUMENT, "IDXGISwapChain::Present failed: DXGI_ERROR_INVALID_CALL");
        case DXGI_ERROR_ACCESS_LOST:
            return fail(RHI_ERROR_SURFACE_LOST, "IDXGISwapChain::Present failed: DXGI_ERROR_ACCESS_LOST (output lost)");
        case E_INVALIDARG: return fail(RHI_ERROR_INVALID_ARGUMENT, "IDXGISwapChain::Present failed: E_INVALIDARG");
        default: return fail(RHI_ERROR_SURFACE_LOST, "IDXGISwapChain::Present failed with an unlisted HRESULT");
    }
}

DXGI_COLOR_SPACE_TYPE dxgiColorSpace(RhiColorSpace c) {
    return c == RHI_COLOR_SPACE_HDR10_ST2084   ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
           : c == RHI_COLOR_SPACE_SCRGB_LINEAR ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
                                               : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
}

class D3D12Swapchain final : public Swapchain {
public:
    D3D12Swapchain(RhiDevice* dev, Com<IDXGISwapChain3> sc, const Desc& d, uint32_t buffers, bool tearing)
        : Swapchain(dev), m_sc(std::move(sc)), m_format(d.format), m_width(d.width), m_height(d.height),
          m_wantWidth(d.width), m_wantHeight(d.height), m_vsync(d.vsync), m_tearing(tearing), m_buffers(buffers),
          m_colorSpace(d.colorSpace), m_slots(d.framesInFlight) {}

    // Whether this swapchain can present in its colour space now, and if so
    // sets it (again after a ResizeBuffers). sRGB needs nothing.
    bool applyColorSpace() {
        if (m_colorSpace == RHI_COLOR_SPACE_SRGB) return true;
        UINT support = 0;
        const DXGI_COLOR_SPACE_TYPE cs = dxgiColorSpace(m_colorSpace);
        if (FAILED(m_sc->CheckColorSpaceSupport(cs, &support)) ||
            !(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT))
            return false;
        return SUCCEEDED(m_sc->SetColorSpace1(cs));
    }

    ~D3D12Swapchain() override {
        rhiWaitIdle(m_device);
        dropImage();  // and its reference to the buffer, retired by the wait
    }

    RhiResult acquire(RhiTexture* out) override {
        if (RhiResult lost = rhiGetDeviceStatus(m_device); lost != RHI_SUCCESS) return lost;
        if (m_holding) return rehandle(out);  // validation reports the missing present
        if (RhiResult r = m_slots.waitForSlot(m_device); r != RHI_SUCCESS) return r;
        if (m_stale) {
            dropImage();
            // ResizeBuffers needs every reference to the buffers released.
            // librhi releases the old back buffer's only once the command
            // lists that were recording when it was destroyed end, so with
            // one still open (another thread's) the resize waits: not ready,
            // still stale, tried again at the next acquire (review 2026-10-21).
            if (rhiGetUnretiredCount(m_device) != 0)
                return fail(RHI_ERROR_NOT_READY,
                            "swapchain resize: a command list still recording holds the old back buffers (librhi "
                            "releases them when it is submitted or discarded); acquire again then");
            const UINT flags = m_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
            if (FAILED(m_sc->ResizeBuffers(m_buffers, m_wantWidth, m_wantHeight, DXGI_FORMAT_UNKNOWN, flags)))
                return fail(RHI_ERROR_INVALID_ARGUMENT, "ResizeBuffers failed");
            m_width = m_wantWidth;
            m_height = m_wantHeight;
            applyColorSpace();  // kept across the resize
            m_stale = false;
        }
        m_index = m_sc->GetCurrentBackBufferIndex();
        m_holding = true;
        return rehandle(out);
    }

    RhiResult present() override {
        if (!m_holding) return RHI_SUCCESS;  // validation has reported it
        m_holding = false;
        if (RhiResult lost = rhiGetDeviceStatus(m_device); lost != RHI_SUCCESS) return lost;
        const UINT flags = !m_vsync && m_tearing ? DXGI_PRESENT_ALLOW_TEARING : 0;
        HRESULT hr = S_OK;
        onGraphicsQueue(m_device, [&](void*) { hr = m_sc->Present(m_vsync ? 1 : 0, flags); });
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG) {
            rhiReportDeviceLost(m_device);  // librhi asks the device for its reason
            return rhiGetDeviceStatus(m_device);
        }
        if (FAILED(hr)) return presentFailure(hr);
        const RhiTimelineValue v = rhiQueueSignal(m_device, RHI_QUEUE_GRAPHICS, nullptr);
        if (!v) return rhiGetDeviceStatus(m_device);
        m_slots.presented(v);
        return RHI_SUCCESS;
    }

    void resize(uint32_t w, uint32_t h) override {
        m_wantWidth = w;
        m_wantHeight = h;
        m_stale = true;
    }

    RhiFormat format() const override { return m_format; }
    RhiColorSpace colorSpace() const override { return m_colorSpace; }
    // The output the window is on (DXGI_OUTPUT_DESC1): HDR when its colour
    // space is HDR10, and its luminances. A composition (headless) swapchain
    // has no output; then nothing is known.
    void displayInfo(RhiDisplayInfo& i) const override {
        Com<IDXGIOutput> out;
        if (FAILED(m_sc->GetContainingOutput(reinterpret_cast<IDXGIOutput**>(out.put()))) || !out) return;
        Com<IDXGIOutput6> out6 = out.as<IDXGIOutput6>();
        DXGI_OUTPUT_DESC1 d{};
        if (!out6 || FAILED(out6->GetDesc1(&d))) return;
        i.hdr = d.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
        i.min_luminance = d.MinLuminance;
        i.max_luminance = d.MaxLuminance;
        i.max_full_frame_luminance = d.MaxFullFrameLuminance;
    }
    uint32_t width() const override { return m_width; }
    uint32_t height() const override { return m_height; }

private:
    void dropImage() {
        if (m_image.generation) rhiDestroyTexture(m_device, m_image);
        m_image = {};
        rhiWaitIdle(m_device);  // the handle retired, its reference released
    }
    // A fresh handle for the current back buffer (librhi makes its
    // render-target view: an sRGB view of a UNORM buffer for an sRGB format).
    RhiResult rehandle(RhiTexture* out) {
        if (m_image.generation) rhiDestroyTexture(m_device, m_image);
        m_image = {};
        Com<ID3D12Resource> b;
        if (FAILED(m_sc->GetBuffer(m_index, __uuidof(ID3D12Resource), b.put())))
            return fail(RHI_ERROR_OUT_OF_MEMORY, "IDXGISwapChain::GetBuffer failed");
        RhiNativeTextureDesc nd{};
        nd.struct_size = sizeof nd;
        nd.image = b.get();
        nd.format = m_format;
        nd.width = m_width;
        nd.height = m_height;
        nd.usage = RHI_TEXTURE_USAGE_RENDER_TARGET;
        nd.home_layout = RHI_LAYOUT_PRESENT;  // back buffers start and stay in PRESENT (COMMON) between frames
        nd.current_layout = RHI_LAYOUT_PRESENT;
        nd.debug_name = "swapchain back buffer";
        if (RhiResult r = rhiImportNativeTexture(m_device, &nd, &m_image); r != RHI_SUCCESS) return r;
        *out = m_image;
        return RHI_SUCCESS;
    }

    Com<IDXGISwapChain3> m_sc;
    RhiTexture m_image{};
    RhiFormat m_format;
    uint32_t m_width, m_height, m_wantWidth, m_wantHeight;
    bool m_vsync, m_tearing, m_stale = false, m_holding = false;
    UINT m_buffers;
    uint32_t m_index = 0;
    RhiColorSpace m_colorSpace;
    FrameSlots m_slots;
};

}  // namespace

RhiResult createD3D12(RhiDevice* dev, const Desc& d, Swapchain** out) {
    const RhiNativeHandles h = nativeHandles(dev);
    auto* queue = static_cast<ID3D12CommandQueue*>(h.queues[RHI_QUEUE_GRAPHICS]);
    // Flip model buffers are never sRGB; an sRGB swapchain renders through
    // an sRGB view of the UNORM buffer.
    DXGI_FORMAT bufferFormat = DXGI_FORMAT(rhiGetNativeFormat(dev, d.format));
    if (bufferFormat == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) bufferFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
    if (bufferFormat == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) bufferFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    if (bufferFormat == DXGI_FORMAT_UNKNOWN)
        return fail(RHI_ERROR_INVALID_ARGUMENT, "swapchain extent or format is empty");
    Com<IDXGIFactory2> factory;
    if (FAILED(CreateDXGIFactory2(0, __uuidof(IDXGIFactory2), factory.put())))
        return fail(RHI_ERROR_MISSING_CAPABILITY, "CreateDXGIFactory2 failed");
    BOOL tearing = FALSE;
    if (Com<IDXGIFactory5> f5 = factory.as<IDXGIFactory5>();
        !f5 || FAILED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof tearing)))
        tearing = FALSE;
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = d.width;
    sd.Height = d.height;
    sd.Format = bufferFormat;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = std::max(2u, d.framesInFlight + 1);
    sd.Scaling = DXGI_SCALING_STRETCH;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    sd.Flags = tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    Com<IDXGISwapChain1> sc1;
    HRESULT hr = E_FAIL;
    if (d.windowSystem == RHI_WINDOW_SYSTEM_DEFAULT) {
        if (!d.surface) return fail(RHI_ERROR_INVALID_ARGUMENT, "no HWND");
        hr = factory->CreateSwapChainForHwnd(queue, static_cast<HWND>(d.surface), &sd, nullptr, nullptr,
                                             reinterpret_cast<IDXGISwapChain1**>(sc1.put()));
        // Only when the application asks: Alt+Enter is window policy, not the module's.
        if (SUCCEEDED(hr) && d.noSystemFullscreenKey)
            factory->MakeWindowAssociation(static_cast<HWND>(d.surface), DXGI_MWA_NO_ALT_ENTER);
    } else if (d.windowSystem == RHI_WINDOW_SYSTEM_HEADLESS) {
        hr = factory->CreateSwapChainForComposition(queue, &sd, nullptr, reinterpret_cast<IDXGISwapChain1**>(sc1.put()));
    } else {
        return fail(RHI_ERROR_MISSING_CAPABILITY, "D3D12 presents to an HWND or headless");
    }
    if (FAILED(hr)) {
        std::fprintf(stderr, "rhi_present d3d12: creating the DXGI swapchain failed: HRESULT 0x%08lx\n", (unsigned long)hr);
        return fail(RHI_ERROR_INVALID_ARGUMENT, "creating the DXGI swapchain failed");
    }
    Com<IDXGISwapChain3> sc = sc1.as<IDXGISwapChain3>();
    if (!sc) return fail(RHI_ERROR_MISSING_CAPABILITY, "IDXGISwapChain3 is missing");
    auto* made = new D3D12Swapchain(dev, std::move(sc), d, sd.BufferCount, tearing != FALSE);
    if (!made->applyColorSpace()) {  // refused, never presented as sRGB instead
        delete made;
        return fail(RHI_ERROR_MISSING_CAPABILITY,
                    "the swapchain cannot present in its colour space on this output (CheckColorSpaceSupport)");
    }
    *out = made;
    return RHI_SUCCESS;
}

}  // namespace rhi::present
