// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// d3d12_device.cpp — the D3D12 backend (tier L, DR-0014).
//
// The floor: feature level 12_0, resource binding tier 3, Shader Model 6.6
// (ResourceDescriptorHeap) and Enhanced Barriers; the OS's D3D12 or the
// Agility SDK, whichever the application ships.
//
// One global root signature for every pipeline (design-api §4.8):
//   parameter 0: 18 root constants at b0 (16 the caller's, word 0 the draw ID;
//                words 16-17 are Vulkan's, unused here but declared by Slang);
//   flags: CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED | SAMPLER_HEAP_DIRECTLY_INDEXED.
// The shader-visible CBV_SRV_UAV heap's slot i IS resource index i; the
// sampler heap's slot i IS sampler index i. A buffer's slot holds a RAW UAV:
// one buffer is read as different structs by different shaders, and a
// structured view's stride must match the shader's (rhi_buffer, §4.6g).
//
// The draw ID: a command signature of {root constant 0, DrawIndexed} over the
// DrawIndexedIndirect record, whose drawId is first for exactly this.
//
// Validation: RHI_D3D12_VALIDATION=1 enables the debug layer, =gpu adds
// GPU-based validation; any warning or error aborts (RHI-002).
// RHI_D3D12_ADAPTER=warp selects WARP, Microsoft's software rasterizer (CI);
// it is never chosen on its own, which would be a silent downgrade.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#if defined(RHI_DIRECTX_HEADERS) && !defined(__REQUIRED_RPCNDR_H_VERSION__)
// The DirectX-Headers ask for MIDL 500's rpcndr.h; MinGW's is 475, and D3D12
// uses none of the difference.
#define __REQUIRED_RPCNDR_H_VERSION__ 475
#endif
#include <d3d12.h>
#include <dxgi1_6.h>
#if defined(RHI_DIRECTX_HEADERS)
#include <dxguids/dxguids.h>  // __uuidof for MinGW (DirectX-Headers)
#endif

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <utility>
#include <set>
#include <vector>

#include "../common/fatal.h"
#include "../common/probes.h"
#include "../common/handle_pool.h"
#include "../common/pipeline_cache_blob.h"
#include "../common/indirect_sets.h"
#include "../common/layouts.h"
#include "../common/aliasing.h"
#include "../common/inject.h"
#include "../common/memory_blocks.h"
#include "../common/memory_pool.h"
#include "../common/shader_reflect.h"
#include "core/formats.h"
#include "d3d12_device.h"

namespace rhi::core::detail {
namespace {

constexpr uint32_t kMaxResources = 1000000;  // resource binding tier 3's guaranteed heap
constexpr uint32_t kMaxSamplers = 2048;
constexpr uint32_t kRootWords = kRootBlockWords;  // as Slang declares the block (indirect.slang)
constexpr uint32_t kMaxRtvs = 4096, kMaxDsvs = 1024;
// The most bytes one raw view reaches: 2^27 32-bit elements.
constexpr uint64_t kMaxRawViewBytes = (1ull << 27) * 4;

Error err(ErrorCode c, Message m) { return Error{c, m}; }

UINT u32(size_t v) { return static_cast<UINT>(v); }

// An environment variable, or "" (MSVC deprecates getenv).
std::string env(const char* name) {
#if defined(_MSC_VER)
    char* v = nullptr;
    size_t n = 0;
    if (_dupenv_s(&v, &n, name) || !v) return {};
    std::string s(v);
    std::free(v);
    return s;
#else
    const char* v = std::getenv(name);
    return v ? v : "";
#endif
}

// Methods that return a struct: MSVC's ABI returns it, MinGW's headers pass
// a pointer to fill (DirectX-Headers, "RetVal").
#if defined(_MSC_VER)
D3D12_CPU_DESCRIPTOR_HANDLE heapStart(ID3D12DescriptorHeap* h) { return h->GetCPUDescriptorHandleForHeapStart(); }
D3D12_RESOURCE_DESC descOf(ID3D12Resource* r) { return r->GetDesc(); }
D3D12_HEAP_PROPERTIES customHeap(ID3D12Device* d, D3D12_HEAP_TYPE t) { return d->GetCustomHeapProperties(0, t); }
D3D12_RESOURCE_ALLOCATION_INFO allocationInfo(ID3D12Device8* d, const D3D12_RESOURCE_DESC1& rd) {
    return d->GetResourceAllocationInfo2(0, 1, &rd, nullptr);
}
#else
D3D12_CPU_DESCRIPTOR_HANDLE heapStart(ID3D12DescriptorHeap* h) {
    D3D12_CPU_DESCRIPTOR_HANDLE v;
    return *h->GetCPUDescriptorHandleForHeapStart(&v);
}
D3D12_RESOURCE_DESC descOf(ID3D12Resource* r) {
    D3D12_RESOURCE_DESC v;
    return *r->GetDesc(&v);
}
D3D12_HEAP_PROPERTIES customHeap(ID3D12Device* d, D3D12_HEAP_TYPE t) {
    D3D12_HEAP_PROPERTIES v;
    return *d->GetCustomHeapProperties(&v, 0, t);
}
D3D12_RESOURCE_ALLOCATION_INFO allocationInfo(ID3D12Device8* d, const D3D12_RESOURCE_DESC1& rd) {
    D3D12_RESOURCE_ALLOCATION_INFO v;
    return *d->GetResourceAllocationInfo2(&v, 0, 1, &rd, nullptr);
}
#endif

// The smallest COM pointer: Release on scope exit, copy adds a reference.
template <class T>
class Com {
public:
    Com() = default;
    Com(const Com& o) : m_p(o.m_p) {
        if (m_p) m_p->AddRef();
    }
    Com(Com&& o) noexcept : m_p(std::exchange(o.m_p, nullptr)) {}
    Com& operator=(Com o) noexcept {
        std::swap(m_p, o.m_p);
        return *this;
    }
    ~Com() {
        if (m_p) m_p->Release();
    }
    T* get() const { return m_p; }
    T* operator->() const { return m_p; }
    explicit operator bool() const { return m_p != nullptr; }
    T** put() {
        *this = Com();
        return &m_p;
    }
    void** putVoid() { return reinterpret_cast<void**>(put()); }
    template <class U>
    Com<U> as() const {
        Com<U> u;
        if (m_p) m_p->QueryInterface(__uuidof(U), u.putVoid());
        return u;
    }
    void reset() { *this = Com(); }

private:
    T* m_p = nullptr;
};

// ---- validation messages: fatal ---------------------------------------------------

void CALLBACK onD3D12Message(D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY severity, D3D12_MESSAGE_ID id,
                             LPCSTR description, void*) {
    // The layer's account of a device removal: the loss itself is reported
    // through results (RHI-032), so this is printed, not fatal.
    if (id == D3D12_MESSAGE_ID_DEVICE_REMOVAL_PROCESS_AT_FAULT ||
        id == D3D12_MESSAGE_ID_DEVICE_REMOVAL_PROCESS_POSSIBLY_AT_FAULT ||
        id == D3D12_MESSAGE_ID_DEVICE_REMOVAL_PROCESS_NOT_AT_FAULT) {
        std::fprintf(stderr, "rhi d3d12 debug layer (device removal, id %d): %s\n", int(id), description);
        return;
    }
    if (severity <= D3D12_MESSAGE_SEVERITY_WARNING) {
        std::fprintf(stderr, "rhi d3d12 debug layer %s (id %d): %s\n",
                     severity == D3D12_MESSAGE_SEVERITY_WARNING ? "WARNING" : "ERROR", int(id), description);
        std::fflush(stderr);
        rhi::detail::fatal();  // RHI-002: a warning is a failure
    }
}

// ---- formats ----------------------------------------------------------------------

struct DxgiFormats {
    DXGI_FORMAT resource = DXGI_FORMAT_UNKNOWN;  // typeless for a sampled depth texture
    DXGI_FORMAT view = DXGI_FORMAT_UNKNOWN;      // SRV, UAV, RTV
    DXGI_FORMAT depth = DXGI_FORMAT_UNKNOWN;     // DSV
};

// RHI-064 (DR-0026): the typeless family a texture with FORMAT_VIEWS is
// created in, so a view may use the format's sRGB or linear twin.
DXGI_FORMAT typelessOf(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_TYPELESS;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_TYPELESS;
        case DXGI_FORMAT_BC1_UNORM:
        case DXGI_FORMAT_BC1_UNORM_SRGB: return DXGI_FORMAT_BC1_TYPELESS;
        case DXGI_FORMAT_BC2_UNORM:
        case DXGI_FORMAT_BC2_UNORM_SRGB: return DXGI_FORMAT_BC2_TYPELESS;
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC3_UNORM_SRGB: return DXGI_FORMAT_BC3_TYPELESS;
        case DXGI_FORMAT_BC7_UNORM:
        case DXGI_FORMAT_BC7_UNORM_SRGB: return DXGI_FORMAT_BC7_TYPELESS;
        default: return f;
    }
}

DxgiFormats toDxgi(Format f) {
    switch (f) {
        case Format::RGBA8Unorm: return {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM};
        case Format::RGBA8Srgb: return {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB};
        case Format::BGRA8Unorm: return {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM};
        case Format::BGRA8Srgb: return {DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB};
        case Format::RGBA16Float: return {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT};
        case Format::RGBA32Float: return {DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT};
        case Format::R32Uint: return {DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT};
        case Format::R32Float: return {DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_FLOAT};
        case Format::RG32Uint: return {DXGI_FORMAT_R32G32_UINT, DXGI_FORMAT_R32G32_UINT};
        case Format::D32Float: return {DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_D32_FLOAT};
        case Format::BC7Unorm: return {DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC7_UNORM};
        case Format::BC7Srgb: return {DXGI_FORMAT_BC7_UNORM_SRGB, DXGI_FORMAT_BC7_UNORM_SRGB};
        case Format::BC1Unorm: return {DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC1_UNORM};
        case Format::BC1Srgb: return {DXGI_FORMAT_BC1_UNORM_SRGB, DXGI_FORMAT_BC1_UNORM_SRGB};
        case Format::BC2Unorm: return {DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_BC2_UNORM};
        case Format::BC2Srgb: return {DXGI_FORMAT_BC2_UNORM_SRGB, DXGI_FORMAT_BC2_UNORM_SRGB};
        case Format::BC3Unorm: return {DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_BC3_UNORM};
        case Format::BC3Srgb: return {DXGI_FORMAT_BC3_UNORM_SRGB, DXGI_FORMAT_BC3_UNORM_SRGB};
        case Format::BC4Unorm: return {DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC4_UNORM};
        case Format::BC4Snorm: return {DXGI_FORMAT_BC4_SNORM, DXGI_FORMAT_BC4_SNORM};
        case Format::BC5Unorm: return {DXGI_FORMAT_BC5_UNORM, DXGI_FORMAT_BC5_UNORM};
        case Format::BC5Snorm: return {DXGI_FORMAT_BC5_SNORM, DXGI_FORMAT_BC5_SNORM};
        case Format::R8Unorm: return {DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UNORM};
        case Format::RG8Unorm: return {DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8G8_UNORM};
        case Format::R16Float: return {DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16_FLOAT};
        case Format::RG16Float: return {DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_FLOAT};
        case Format::D24UnormS8Uint:
            return {DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_R24_UNORM_X8_TYPELESS, DXGI_FORMAT_D24_UNORM_S8_UINT};
        case Format::D32FloatS8Uint:
            return {DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS,
                    DXGI_FORMAT_D32_FLOAT_S8X24_UINT};
        // 64-bit typed atomics act on an R32G32_UINT view of a uint64 texture.
        case Format::R64Uint: return {DXGI_FORMAT_R32G32_UINT, DXGI_FORMAT_R32G32_UINT};
        case Format::R8Uint: return {DXGI_FORMAT_R8_UINT, DXGI_FORMAT_R8_UINT};
        case Format::R16Uint: return {DXGI_FORMAT_R16_UINT, DXGI_FORMAT_R16_UINT};
        case Format::R16Unorm: return {DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16_UNORM};
        case Format::RG16Unorm: return {DXGI_FORMAT_R16G16_UNORM, DXGI_FORMAT_R16G16_UNORM};
        case Format::RGBA16Unorm: return {DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R16G16B16A16_UNORM};
        case Format::RG32Float: return {DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32G32_FLOAT};
        case Format::RGB10A2Unorm: return {DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM};
        case Format::RG11B10Float: return {DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT};
        case Format::BC6HUfloat: return {DXGI_FORMAT_BC6H_UF16, DXGI_FORMAT_BC6H_UF16};
        case Format::BC6HSfloat: return {DXGI_FORMAT_BC6H_SF16, DXGI_FORMAT_BC6H_SF16};
        case Format::R8Snorm: return {DXGI_FORMAT_R8_SNORM, DXGI_FORMAT_R8_SNORM};
        case Format::RG8Snorm: return {DXGI_FORMAT_R8G8_SNORM, DXGI_FORMAT_R8G8_SNORM};
        case Format::RGBA8Snorm: return {DXGI_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_R8G8B8A8_SNORM};
        case Format::R16Snorm: return {DXGI_FORMAT_R16_SNORM, DXGI_FORMAT_R16_SNORM};
        case Format::RG16Snorm: return {DXGI_FORMAT_R16G16_SNORM, DXGI_FORMAT_R16G16_SNORM};
        case Format::RGBA16Snorm: return {DXGI_FORMAT_R16G16B16A16_SNORM, DXGI_FORMAT_R16G16B16A16_SNORM};
        case Format::R8Sint: return {DXGI_FORMAT_R8_SINT, DXGI_FORMAT_R8_SINT};
        case Format::RG8Uint: return {DXGI_FORMAT_R8G8_UINT, DXGI_FORMAT_R8G8_UINT};
        case Format::RG8Sint: return {DXGI_FORMAT_R8G8_SINT, DXGI_FORMAT_R8G8_SINT};
        case Format::RGBA8Uint: return {DXGI_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_R8G8B8A8_UINT};
        case Format::RGBA8Sint: return {DXGI_FORMAT_R8G8B8A8_SINT, DXGI_FORMAT_R8G8B8A8_SINT};
        case Format::R16Sint: return {DXGI_FORMAT_R16_SINT, DXGI_FORMAT_R16_SINT};
        case Format::RG16Uint: return {DXGI_FORMAT_R16G16_UINT, DXGI_FORMAT_R16G16_UINT};
        case Format::RG16Sint: return {DXGI_FORMAT_R16G16_SINT, DXGI_FORMAT_R16G16_SINT};
        case Format::RGBA16Uint: return {DXGI_FORMAT_R16G16B16A16_UINT, DXGI_FORMAT_R16G16B16A16_UINT};
        case Format::RGBA16Sint: return {DXGI_FORMAT_R16G16B16A16_SINT, DXGI_FORMAT_R16G16B16A16_SINT};
        case Format::R32Sint: return {DXGI_FORMAT_R32_SINT, DXGI_FORMAT_R32_SINT};
        case Format::RG32Sint: return {DXGI_FORMAT_R32G32_SINT, DXGI_FORMAT_R32G32_SINT};
        case Format::RGBA32Uint: return {DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_R32G32B32A32_UINT};
        case Format::RGBA32Sint: return {DXGI_FORMAT_R32G32B32A32_SINT, DXGI_FORMAT_R32G32B32A32_SINT};
        case Format::D16Unorm: return {DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_D16_UNORM};
        case Format::Unknown: break;
    }
    return {};
}

bool isDepth(Format f) { return (formatInfo(f).flags & FormatFlag_Depth) != 0; }

// ---- Enhanced Barriers mapping --------------------------------------------------------

D3D12_BARRIER_SYNC toSync(uint32_t s) {
    if (s == Stage_All) return D3D12_BARRIER_SYNC_ALL;
    uint32_t m = 0;
    if (s & Stage_Copy) m |= D3D12_BARRIER_SYNC_COPY;
    if (s & Stage_Compute) m |= D3D12_BARRIER_SYNC_COMPUTE_SHADING;
    if (s & Stage_Indirect) m |= D3D12_BARRIER_SYNC_EXECUTE_INDIRECT;
    if (s & Stage_Vertex) m |= D3D12_BARRIER_SYNC_VERTEX_SHADING | D3D12_BARRIER_SYNC_INDEX_INPUT;
    if (s & Stage_Fragment) m |= D3D12_BARRIER_SYNC_PIXEL_SHADING;
    if (s & Stage_DepthStencil) m |= D3D12_BARRIER_SYNC_DEPTH_STENCIL;
    if (s & Stage_ColorOutput) m |= D3D12_BARRIER_SYNC_RENDER_TARGET;
    if (s & Stage_AccelBuild) m |= D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE;
    return D3D12_BARRIER_SYNC(m);
}

// What a shader read is depends on the view: a buffer is a raw UAV, a texture
// in General is read through its per-mip UAV, otherwise through its SRV.
enum class Viewed { Buffer, Texture, StorageTexture, Global };

D3D12_BARRIER_ACCESS toAccess(uint32_t a, uint32_t stages, Viewed v) {
    uint32_t m = 0;
    if (a & Access_ShaderRead) {
        if (v == Viewed::Texture) m |= D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
        else if (v == Viewed::Global) m |= D3D12_BARRIER_ACCESS_SHADER_RESOURCE | D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
        else m |= D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
        // ShaderRead at the vertex stage also covers index reads (rhi.h).
        if ((stages & Stage_Vertex) && v != Viewed::Texture && v != Viewed::StorageTexture)
            m |= D3D12_BARRIER_ACCESS_INDEX_BUFFER;
    }
    if (a & Access_ShaderWrite) m |= D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
    if (a & Access_IndirectRead) m |= D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT;
    if (a & Access_CopyRead) m |= D3D12_BARRIER_ACCESS_COPY_SOURCE;
    if (a & Access_CopyWrite) m |= D3D12_BARRIER_ACCESS_COPY_DEST;
    if (a & Access_ColorWrite) m |= D3D12_BARRIER_ACCESS_RENDER_TARGET;
    if (a & Access_DepthRead) m |= D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ;
    if (a & Access_DepthWrite) m |= D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE;
    // RHI-022: a build reads its inputs as shader resources and BLASes as
    // structures; it writes its structure.
    if (a & Access_AccelRead)
        m |= D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ | D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
    if (a & Access_AccelWrite) m |= D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE;
    // Access_HostRead: nothing on the GPU side; the fence wait makes writes visible.
    return m ? D3D12_BARRIER_ACCESS(m) : D3D12_BARRIER_ACCESS_NO_ACCESS;
}

D3D12_BARRIER_LAYOUT toLayout(Layout l) {
    switch (l) {
        case Layout::Undefined: return D3D12_BARRIER_LAYOUT_UNDEFINED;
        case Layout::General: return D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS;
        case Layout::ShaderRead: return D3D12_BARRIER_LAYOUT_SHADER_RESOURCE;
        case Layout::ColorTarget: return D3D12_BARRIER_LAYOUT_RENDER_TARGET;
        case Layout::DepthTarget: return D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE;
        case Layout::CopySrc: return D3D12_BARRIER_LAYOUT_COPY_SOURCE;
        case Layout::CopyDst: return D3D12_BARRIER_LAYOUT_COPY_DEST;
        case Layout::Present: return D3D12_BARRIER_LAYOUT_PRESENT;
        case Layout::Common: return D3D12_BARRIER_LAYOUT_COMMON;  // the copy queue's only layout
    }
    return D3D12_BARRIER_LAYOUT_UNDEFINED;
}

// The rules the debug layer holds every barrier to: no sync means no access,
// and the side of a layout change that is Undefined has no access.
void normalize(D3D12_BARRIER_SYNC& sync, D3D12_BARRIER_ACCESS& access) {
    if (sync == D3D12_BARRIER_SYNC_NONE) access = D3D12_BARRIER_ACCESS_NO_ACCESS;
}

// Stage_Vertex is vertex shading plus index input, but the debug layer wants
// every sync bit to match one of the accesses: a vertex-stage write (UAV)
// with INDEX_INPUT is refused (id 1331, found by RHI-043's ID test on the GTX
// 1660). Index input stays only where an index read is among the accesses;
// NO_ACCESS and COMMON are compatible with every sync and keep it.
void fitIndexInput(D3D12_BARRIER_SYNC& sync, D3D12_BARRIER_ACCESS access) {
    if (!(sync & D3D12_BARRIER_SYNC_INDEX_INPUT) || sync == D3D12_BARRIER_SYNC_INDEX_INPUT ||
        access == D3D12_BARRIER_ACCESS_NO_ACCESS || access == D3D12_BARRIER_ACCESS_COMMON ||
        (access & D3D12_BARRIER_ACCESS_INDEX_BUFFER))
        return;
    sync = D3D12_BARRIER_SYNC(sync & ~D3D12_BARRIER_SYNC_INDEX_INPUT);
}

// A buffer or global barrier with stages but no access class after it (an
// execution dependency, as Vulkan reads it): NO_ACCESS after would make the
// resource INACCESSIBLE on D3D12, and buffers share one block
// resource (RHI-033), so its neighbours too. COMMON keeps them accessible
// (found by the threading test on the GTX 1660's debug layer).
// RHI-041 (study 009): the accesses those stages can make, not COMMON, which
// "may result in excessive cache flushing" (the enhanced barriers spec).
// SYNC_ALL keeps COMMON: every access is possible there.
void executionOnly(D3D12_BARRIER_SYNC sync, D3D12_BARRIER_ACCESS& access, bool buffer) {
    if (sync == D3D12_BARRIER_SYNC_NONE || access != D3D12_BARRIER_ACCESS_NO_ACCESS) return;
    if (sync & D3D12_BARRIER_SYNC_ALL) {
        access = D3D12_BARRIER_ACCESS_COMMON;
        return;
    }
    uint32_t a = 0;
    const uint32_t shaders = D3D12_BARRIER_SYNC_VERTEX_SHADING | D3D12_BARRIER_SYNC_PIXEL_SHADING |
                             D3D12_BARRIER_SYNC_COMPUTE_SHADING | D3D12_BARRIER_SYNC_ALL_SHADING |
                             D3D12_BARRIER_SYNC_NON_PIXEL_SHADING;
    if (sync & shaders)
        a |= D3D12_BARRIER_ACCESS_SHADER_RESOURCE | D3D12_BARRIER_ACCESS_UNORDERED_ACCESS |
             D3D12_BARRIER_ACCESS_CONSTANT_BUFFER;
    if (sync & D3D12_BARRIER_SYNC_INDEX_INPUT) a |= D3D12_BARRIER_ACCESS_INDEX_BUFFER;
    if (sync & D3D12_BARRIER_SYNC_VERTEX_SHADING) a |= D3D12_BARRIER_ACCESS_VERTEX_BUFFER;
    if (sync & D3D12_BARRIER_SYNC_EXECUTE_INDIRECT) a |= D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT;
    if (sync & D3D12_BARRIER_SYNC_COPY) a |= D3D12_BARRIER_ACCESS_COPY_SOURCE | D3D12_BARRIER_ACCESS_COPY_DEST;
    if (!buffer) {
        if (sync & D3D12_BARRIER_SYNC_RENDER_TARGET) a |= D3D12_BARRIER_ACCESS_RENDER_TARGET;
        if (sync & D3D12_BARRIER_SYNC_DEPTH_STENCIL)
            a |= D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ | D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE;
    }
    access = a ? D3D12_BARRIER_ACCESS(a) : D3D12_BARRIER_ACCESS_COMMON;
}

// The access a layout implies: a texture leaving a layout after work that
// only read it (the caller's srcAccess is None) must still name that read,
// or D3D12 does not wait for it ("SyncBefore must be NONE when AccessBefore
// is NO_ACCESS").
D3D12_BARRIER_ACCESS layoutAccess(D3D12_BARRIER_LAYOUT l) {
    switch (l) {
        case D3D12_BARRIER_LAYOUT_RENDER_TARGET: return D3D12_BARRIER_ACCESS_RENDER_TARGET;
        case D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS: return D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
        case D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE: return D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE;
        case D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_READ: return D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ;
        case D3D12_BARRIER_LAYOUT_SHADER_RESOURCE: return D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
        case D3D12_BARRIER_LAYOUT_COPY_SOURCE: return D3D12_BARRIER_ACCESS_COPY_SOURCE;
        case D3D12_BARRIER_LAYOUT_COPY_DEST: return D3D12_BARRIER_ACCESS_COPY_DEST;
        default: return D3D12_BARRIER_ACCESS_NO_ACCESS;
    }
}

// ---- resources --------------------------------------------------------------------

enum class ResourceKind : uint8_t { None, Buffer, Texture, StorageView, BufferView, Accel, TextureView };

// RHI-033: the blocks behind resources, all ID3D12Heaps. Every buffer and
// texture is its own placed resource in one: D3D12 tracks queues, states and
// barriers per resource, and two queues may not write one resource at once,
// so buffers that were ranges of one shared buffer (RHI-033's first version)
// made two queues writing two different buffers an error (found by the
// threading test on the GTX 1660, RHI-036). The cost: a placed buffer is 64 KB
// aligned; many tiny buffers belong in one buffer with views (RHI-034).
// Buffers, render targets and depth, and other textures use separate heaps
// (heap tier 1 needs that; tier 2 allows it).
struct DxBufferBlock {
    Com<ID3D12Heap> heap;
};
struct DxHeapBlock {
    Com<ID3D12Heap> heap;
};
using BufferPool = common::BlockPool<DxBufferBlock>;
using HeapPool = common::BlockPool<DxHeapBlock>;
// RHI-019a (DR-0025): a caller's block is an ID3D12Heap of its own. A placed
// resource does not keep its heap alive: whoever holds the resource holds
// this too, and lets go of the resource first.
using CallerHeapRef = common::CallerBlockRef<DxHeapBlock>;

// RHI-040 (DR-0017, amended): small buffers are ranges of an arena, a placed
// buffer of 4 MB, so they cost about their size instead of 64 KB. Arenas are
// per writing queue: D3D12 forbids two queues writing one resource at once,
// and allows other queues to read it meanwhile. Each arena is itself a range
// of a buffer heap (so the driver-allocation count stays low).
struct DxArena {
    Com<ID3D12Resource> resource;
    uint8_t* mapped = nullptr;      // CPU memory: mapped once, for every buffer in it
    BufferPool* heap = nullptr;     // where the arena itself lives
    BufferPool::Allocation range{};
};
using ArenaPool = common::BlockPool<DxArena>;
constexpr uint64_t kArenaBytes = 4ull << 20;
constexpr uint64_t kArenaMaxBuffer = 16ull << 10;  // larger buffers are placed alone
// Study 010 varies both: RHI_D3D12_ARENA_BYTES and RHI_D3D12_ARENA_MAX_BUFFER
// (0: no arenas) at device creation.
uint64_t envBytes(const char* name, uint64_t fallback) {
    const std::string v = env(name);
    return v.empty() ? fallback : std::strtoull(v.c_str(), nullptr, 10);
}
// RHI-040: D3D12 tight alignment (Agility SDK 1.618 or later). Numbers from
// DirectX-Headers' d3d12.h, so older Windows SDK headers compile too.
constexpr D3D12_FEATURE kFeatureTightAlignment = D3D12_FEATURE(54);  // D3D12_FEATURE_D3D12_TIGHT_ALIGNMENT
constexpr D3D12_RESOURCE_FLAGS kUseTightAlignment = D3D12_RESOURCE_FLAGS(0x400);  // ..._USE_TIGHT_ALIGNMENT
struct TightAlignmentData {
    UINT supportTier = 0;  // D3D12_TIGHT_ALIGNMENT_TIER: 1 is tier 1
};

struct Resource {
    ResourceKind kind = ResourceKind::None;
    Com<ID3D12Resource> resource;
    void* mapped = nullptr;
    uint64_t size = 0;
    bool shaderVisible = true;  // buffers: false when CPU memory refused a UAV
    // Textures.
    Format format = Format::Unknown;
    uint32_t width = 0, height = 0, mips = 0, layers = 0;
    uint32_t rtv = UINT32_MAX, dsv = UINT32_MAX;  // CPU descriptor slots
    std::vector<RawHandle> storage;               // per-mip UAV slots (RHI-005)
    bool exportable = false;                      // RHI-039: a committed resource in a shared heap
    Layout home = Layout::ShaderRead;             // RHI-041: between command lists
    uint32_t depth = 1;                           // ABI 0.36: a 3D texture's depth (1 otherwise)
    // RHI-033: where the memory is.
    BufferPool* bufferPool = nullptr;
    BufferPool::Allocation bufferRange{};
    // RHI-040: a buffer in an arena: `resource` is the arena, and the buffer
    // starts at `offset` in it. `placed`: the bytes its placement takes.
    ArenaPool* arenaPool = nullptr;
    ArenaPool::Allocation arenaRange{};
    uint64_t offset = 0;
    uint64_t placed = 0;
    uint8_t memory = 0;  // MemoryKind
    HeapPool* heapPool = nullptr;
    HeapPool::Allocation heapRange{};
    CallerHeapRef callerBlock{};  // RHI-019a: after `resource`, so it is cleared after it
    common::Placement placement{};  // RHI-019b: where in it
    ViewParent viewParent{};        // RHI-064: textures, what views of them may be
};

struct TextureInfo {
    ID3D12Resource* resource = nullptr;  // kept alive by deferred destruction
    Format format = Format::Unknown;
    uint32_t width = 0, height = 0, mips = 0, layers = 0;
    uint32_t rtv = UINT32_MAX, dsv = UINT32_MAX;
    Layout home = Layout::ShaderRead;  // RHI-041
    uint32_t depth = 1;                // ABI 0.36: a 3D texture's depth
};

struct BufferInfo {
    ID3D12Resource* resource = nullptr;  // the block: offsets below are relative to it
    uint64_t size = 0;
    uint64_t offset = 0;                 // where this buffer starts in the block
};

struct Pipeline {
    Com<ID3D12PipelineState> pso;
    bool graphics = false;
    // RHI-011: set on the command list whenever the pipeline is bound.
    D3D_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
};

struct TimestampPool {
    Com<ID3D12QueryHeap> heap;           // null without Feature::Timestamps
    // One uint64 per slot, resolved by each list. One buffer per queue that
    // writes timestamps (graphics, compute): the debug layer refuses a buffer
    // two queues write at once, even at different offsets, and a heap may
    // hold one frame's stamps from both queues (rhi::GpuTimer does).
    Com<ID3D12Resource> readback[2];
    const uint64_t* ticks[2] = {};       // persistently mapped
    // Which queue's buffer holds each slot's latest stamp (0 graphics, 1
    // compute), set when the slot is recorded; read once it completed.
    std::shared_ptr<uint8_t[]> writer;
    uint32_t count = 0;
};

// RHI-020: a query heap and, as for timestamps, a readback buffer per queue
// that ends queries (graphics, compute), each query resolved by the list that
// ended it into its queue's buffer; `writer` says which.
struct QueryPool {
    Com<ID3D12QueryHeap> heap;
    Com<ID3D12Resource> readback[2];
    const uint64_t* data[2] = {};
    std::shared_ptr<uint8_t[]> writer;
    uint32_t count = 0;
    QueryType type = QueryType::Occlusion;
};
// D3D12's statistics, of which RhiPipelineStatistics keeps six.
constexpr uint32_t kD3D12StatisticsWords = sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS) / 8;
D3D12_QUERY_TYPE d3dQueryType(QueryType t) {
    return t == QueryType::PipelineStatistics ? D3D12_QUERY_TYPE_PIPELINE_STATISTICS
           : t == QueryType::OcclusionBinary  ? D3D12_QUERY_TYPE_BINARY_OCCLUSION
                                              : D3D12_QUERY_TYPE_OCCLUSION;
}

// Objects the GPU may still use, released once every queue passes `after`.
struct Grave {
    std::vector<Com<IUnknown>> objects;
    QueueValues after{};
    // RHI-033: memory returned to its block once retired.
    BufferPool* bufferPool = nullptr;
    BufferPool::Allocation bufferRange{};
    HeapPool* heapPool = nullptr;
    HeapPool::Allocation heapRange{};
    ArenaPool* arenaPool = nullptr;  // RHI-040
    ArenaPool::Allocation arenaRange{};
    CallerHeapRef callerBlock{};  // RHI-019a: released after `objects` (collect)
    // RHI-042: freed only after the lists recording at the destroy ended
    // (then `after` is taken again, covering their submissions).
    uint64_t stamp = 0;
    bool armed = false;
};

// A free list of CPU-only descriptor slots (render targets, depth). Consumed
// when a command list records them, so a slot is reusable at once.
class CpuSlots {
public:
    void init(uint32_t n) {
        m_free.resize(n);
        for (uint32_t i = 0; i < n; ++i) m_free[i] = n - 1 - i;
    }
    uint32_t take() {
        if (m_free.empty()) return UINT32_MAX;
        uint32_t s = m_free.back();
        m_free.pop_back();
        return s;
    }
    void give(uint32_t s) {
        if (s != UINT32_MAX) m_free.push_back(s);
    }

private:
    std::vector<uint32_t> m_free;
};

class D3D12Device;

class D3D12CommandList final : public CommandList {
public:
    D3D12CommandList(D3D12Device& dev, QueueType queue);

    // RHI-058: false when resetting the allocator or the list was refused.
    bool begin();
    // `alone`: the only list in its ExecuteCommandLists call (RHI-043).
    // Null when closing the list was refused (RHI-058).
    ID3D12CommandList* finish(bool alone);
    // RHI-035: the layouts this list assumed and leaves; and, at submit, a
    // small list of fix-ups that brings the GPU's layouts to what it assumed.
    common::ListLayouts& layouts() { return m_layouts; }
    void initialise(std::span<const TextureHandle> textures);  // RHI-041: an internal list
    // RHI-043: closed without running (rhiDiscardCommandList).
    void abandon() {
        m_pendingGlobal.clear();
        m_pendingBuffers.clear();
        m_pendingTextures.clear();
        m_resolves.clear();
        m_list->Close();
    }
    QueueType queue() const { return m_queue; }
    QueueValues retireAfter{};
    bool ok() const { return m_alloc && m_list; }

    void barrier(std::span<const Barrier> barriers) override;
    void transition(std::span<const Transition> transitions) override;
    void setPipeline(PipelineHandle pipeline) override;
    void setRootConstants(uint32_t firstWord, std::span<const uint32_t> words) override;
    void setStencilReference(uint32_t reference) override { m_list->OMSetStencilRef(reference & 0xFF); }  // RHI-011
    void dispatch(uint32_t x, uint32_t y, uint32_t z) override;
    void dispatchIndirect(BufferHandle args, uint64_t offset) override;
    void beginRendering(const RenderingDesc& desc) override;
    void endRendering() override;
    void drawInstanced(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance,
                       uint32_t drawId) override;
    // RHI-012
    void drawIndexed(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset,
                     uint32_t firstInstance, uint32_t drawId) override;
    void drawIndirect(BufferHandle args, uint64_t argsOffset, uint32_t drawCount) override;
    void drawIndexedIndirect(BufferHandle args, uint64_t argsOffset, uint32_t drawCount) override;
    void setViewport(const Viewport& v) override {
        const D3D12_VIEWPORT vp{v.x, v.y, v.width, v.height, v.minDepth, v.maxDepth};
        m_list->RSSetViewports(1, &vp);
    }
    void setScissor(uint32_t x, uint32_t y, uint32_t w, uint32_t h) override {
        const D3D12_RECT r{LONG(x), LONG(y), LONG(x + w), LONG(y + h)};
        m_list->RSSetScissorRects(1, &r);
    }
    void setBlendConstants(const float rgba[4]) override { m_list->OMSetBlendFactor(rgba); }
    void setIndexBuffer(BufferHandle b, uint64_t offset, IndexType t) override {
        m_index = b;
        m_indexOffset = offset;
        m_indexType = t;
    }
    bool bindIndexBuffer();
    void directDrawRoot(uint32_t drawId, uint32_t baseVertex, uint32_t baseInstance);
    BufferHandle m_index{};
    uint64_t m_indexOffset = 0;
    IndexType m_indexType = IndexType::Uint32;
    void drawIndexedIndirectCount(BufferHandle indexBuffer, BufferHandle args, uint64_t argsOffset, BufferHandle count,
                                  uint64_t countOffset, uint32_t maxDraws) override;
    void drawMeshTasks(uint32_t x, uint32_t y, uint32_t z, uint32_t drawId) override;
    // ABI 0.35: a prepared Draw set; no count buffer: maxDraws records.
    void drawIndirectCount(BufferHandle args, uint64_t argsOffset, BufferHandle count, uint64_t countOffset,
                           uint32_t maxDraws);
    void drawMeshTasksIndirectCount(BufferHandle args, uint64_t argsOffset, BufferHandle count, uint64_t countOffset,
                                    uint32_t maxDraws) override;
    // RHI-038: nothing to translate here; execute is the count draw.
    IndirectSet prepareIndirect(const IndirectDesc& d) override { return m_sets.add(d); }
    void executeIndirect(IndirectSet s) override {
        const IndirectDesc* d = m_sets.find(s);
        if (!d) return;
        setPipeline(d->pipeline);
        if (d->kind == IndirectKind::DrawMesh)
            drawMeshTasksIndirectCount(d->args, d->argsOffset, d->count, d->countOffset, d->maxDraws);
        else if (d->kind == IndirectKind::Draw)  // ABI 0.35: non-indexed, the count optional
            drawIndirectCount(d->args, d->argsOffset, d->count, d->countOffset, d->maxDraws);
        else
            drawIndexedIndirectCount(d->indexBuffer, d->args, d->argsOffset, d->count, d->countOffset, d->maxDraws);
    }
    void copyBuffer(BufferHandle dst, uint64_t dstOffset, BufferHandle src, uint64_t srcOffset,
                    uint64_t size) override;
    void copyBufferToTexture(TextureHandle dst, const TextureRegion& region, BufferHandle src, uint64_t srcOffset,
                             uint32_t rowPitch) override;
    void copyTextureToBuffer(BufferHandle dst, uint64_t dstOffset, uint32_t rowPitch, TextureHandle src,
                             const TextureRegion& region) override;
    void copyTexture(TextureHandle dst, const TextureRegion& dstAt, TextureHandle src,
                     const TextureRegion& srcRegion) override;
    void clearBuffer(BufferHandle buffer, uint64_t offset, uint64_t size, uint32_t value) override;
    void resolveDepth();  // RHI-068
    void clearAttachment(uint32_t attachment, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                         const float color[4], float depth, uint8_t stencil) override;
    // RHI-065: the open pass's attachments, for clears inside it.
    D3D12_CPU_DESCRIPTOR_HANDLE m_passRtvs[8]{};
    Format m_passFormats[9]{};  // colours, then depth (Unknown: none)
    D3D12_CPU_DESCRIPTOR_HANDLE m_passDsv{};
    uint32_t m_passWidth = 0, m_passHeight = 0;
    void clearTexture(TextureHandle texture, uint32_t mip, uint32_t layer, const float color[4], float depth,
                      uint8_t stencil) override;
    void writeTimestamp(TimestampHeapHandle heap, uint32_t index) override;
    void buildAccelStruct(const AccelBuildDesc& d) override;  // RHI-022
    void beginQuery(QueryHeapHandle heap, uint32_t index) override;
    void endQuery(QueryHeapHandle heap, uint32_t index) override;
    void resolveQueries(QueryHeapHandle heap, uint32_t first, uint32_t count, BufferHandle dst,
                        uint64_t offset) override;
    void beginLabel(const char* name, const float* color) override;
    void endLabel() override;
    void insertLabel(const char* name, const float* color) override;

private:
    // RHI-025: root constants are sent lazily, only the words that changed,
    // and only to the root the next command uses: D3D12 keeps the compute and
    // graphics roots apart, and setting both on every change cost a second
    // driver call (+354 ns per change on the GTX 1660, perf_cpu).
    void markRoot(uint32_t lo, uint32_t hi) {
        m_computeLo = std::min(m_computeLo, lo), m_computeHi = std::max(m_computeHi, hi);
        if (m_queue == QueueType::Graphics) m_graphicsLo = std::min(m_graphicsLo, lo), m_graphicsHi = std::max(m_graphicsHi, hi);
    }
    void flushComputeRoot() {
        if (m_computeLo >= m_computeHi) return;
        m_list->SetComputeRoot32BitConstants(0, m_computeHi - m_computeLo, m_root + m_computeLo, m_computeLo);
        m_computeLo = kRootWords, m_computeHi = 0;
    }
    // The graphics root: the words changed since the last draw, or all of
    // them after an ExecuteIndirect, which leaves the ones it set undefined.
    void flushRoot();
    void graphicsRootUndefined() { m_graphicsLo = 0, m_graphicsHi = kRootWords; }
    // Barriers are held until the next command that does work, then recorded
    // as one batch. A list that records only barriers gets them with no sync
    // and no access, as the debug layer asks: ExecuteCommandLists boundaries
    // already order everything around it.
    void work();
    void flushBarriers();
    std::vector<D3D12_GLOBAL_BARRIER> m_pendingGlobal;
    std::vector<D3D12_BUFFER_BARRIER> m_pendingBuffers;
    // RHI-025: barrier()'s last buffer translation (see there).
    struct BufferSync {
        bool valid = false;  // nothing translated yet (no sentinel: every value is a legal barrier)
        uint32_t srcStages = 0, srcAccess = 0, dstStages = 0, dstAccess = 0;
        D3D12_BARRIER_SYNC syncBefore = D3D12_BARRIER_SYNC_NONE, syncAfter = D3D12_BARRIER_SYNC_NONE;
        D3D12_BARRIER_ACCESS accessBefore = D3D12_BARRIER_ACCESS_NO_ACCESS, accessAfter = D3D12_BARRIER_ACCESS_NO_ACCESS;
    };
    BufferSync m_lastBufferSync;
    std::vector<D3D12_TEXTURE_BARRIER> m_pendingTextures;
    bool m_hadWork = false;
    common::ListLayouts m_layouts;
    Com<ID3D12CommandAllocator> m_fixAlloc;  // made on the first fix-up
    Com<ID3D12GraphicsCommandList7> m_fixList;
    // One texture barrier over [mips] x [layers], from one layout to another.
    D3D12_TEXTURE_BARRIER textureBarrier(const TextureInfo& t, Layout from, Layout to, uint32_t srcStages,
                                         uint32_t srcAccess, uint32_t dstStages, uint32_t dstAccess, uint32_t baseMip,
                                         uint32_t mipCount, uint32_t baseLayer, uint32_t layerCount) const;

    D3D12Device& m_dev;
    QueueType m_queue;
    Com<ID3D12CommandAllocator> m_alloc;
    Com<ID3D12GraphicsCommandList7> m_list;
    uint32_t m_root[kRootWords] = {};
    uint32_t m_computeLo = kRootWords, m_computeHi = 0;    // words to send before the next dispatch
    uint32_t m_graphicsLo = kRootWords, m_graphicsHi = 0;  // and before the next draw
    bool m_inPass = false;
    // RHI-013: the open pass's resolves (multisampled source, single-sample
    // target, view format), done at endRendering: D3D12 has none in a pass.
    struct PassResolve {
        ID3D12Resource* src;
        ID3D12Resource* dst;
        DXGI_FORMAT format;
    };
    std::vector<PassResolve> m_passResolves;
    // RHI-068: the pass's depth resolve (src null: none), by MIN or MAX.
    struct DepthResolve {
        ID3D12Resource* src = nullptr;
        ID3D12Resource* dst = nullptr;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        D3D12_RESOLVE_MODE mode = D3D12_RESOLVE_MODE_MIN;
    } m_passDepthResolve;
    // RHI-015: upload chunks clearBuffer copies its word pattern from, kept
    // with the list and reused once it has run again (begin).
    static constexpr uint64_t kFillChunkBytes = 256 * 1024;
    struct FillChunk {
        Com<ID3D12Resource> resource;
        uint32_t* words = nullptr;
    };
    std::vector<FillChunk> m_fill;
    size_t m_fillChunk = 0;
    uint64_t m_fillOffset = 0;
    bool fillSpace(uint64_t bytes, uint32_t value, ID3D12Resource*& resource, uint64_t& offset);
    common::IndirectSets<IndirectDesc> m_sets;  // RHI-038: prepared, drawn at execute
    // Timestamp slots this list writes: resolved into the pool's readback
    // buffer at finish, after everything else in the list.
    std::vector<std::pair<TimestampPool, uint32_t>> m_resolves;
    std::vector<std::pair<QueryPool, uint32_t>> m_queryResolves;  // RHI-020: ended here, resolved at finish
public:
    uint64_t epoch = 0;  // RHI-042: its place among recording lists (device's lock)
};

// RHI-032: why the device was removed, as a literal.
Message removedReason(HRESULT hr) {
    switch (hr) {
        case DXGI_ERROR_DEVICE_HUNG: return "device lost: the GPU hung (DXGI_ERROR_DEVICE_HUNG)";
        case DXGI_ERROR_DEVICE_REMOVED: return "device lost: the GPU was removed (DXGI_ERROR_DEVICE_REMOVED)";
        case DXGI_ERROR_DEVICE_RESET: return "device lost: the GPU was reset by a bad command (DXGI_ERROR_DEVICE_RESET)";
        case DXGI_ERROR_DRIVER_INTERNAL_ERROR: return "device lost: driver internal error (DXGI_ERROR_DRIVER_INTERNAL_ERROR)";
        case DXGI_ERROR_INVALID_CALL: return "device lost: removed by the application (DXGI_ERROR_INVALID_CALL)";
        default: return "device lost: removed for an unknown reason";
    }
}

// RHI-018: a D3D12 pipeline library. Pipelines are stored and found by name:
// the hash of their D3D12 description with every pointer zeroed, and of the
// bytes of each shader. A miss compiles as usual and stores the result.
// Lookups and stores take the cache's lock; compiling does not, so threads
// still compile in parallel. `library` is null where the driver offers no
// pipeline library: the cache then only passes creation through.
// The cache knows the names its library holds (its blob lists them ahead of
// the library), and asks the library only for those: a miss is never a
// Load call, which the debug layer reports as a warning (id 971).
class D3D12PipelineCache final : public PipelineCache {
public:
    Com<ID3D12PipelineLibrary1> library;
    std::vector<std::byte> blob;  // D3D12 reads the library's blob for its whole life
    std::set<std::wstring> names;  // what the library holds
    std::mutex mutex;
    void setLoaded(bool v) { m_loaded = v; }
    // Under `mutex`: whether to ask the library for `key`.
    bool holds(const std::wstring& key) const { return names.count(key) != 0; }
    void stored(const std::wstring& key, ID3D12PipelineState* pso) {
        if (!names.count(key) && SUCCEEDED(library->StorePipeline(key.c_str(), pso))) names.insert(key);
    }
};

// The D3D12 payload: the names (a count, then each as a length and UTF-16
// units), then the library's serialized bytes.
std::vector<std::byte> packLibrary(const std::set<std::wstring>& names, std::span<const std::byte> library) {
    std::vector<std::byte> out;
    auto put = [&](const void* p, size_t n) {
        const size_t at = out.size();
        out.resize(at + n);
        std::memcpy(out.data() + at, p, n);
    };
    const uint32_t count = uint32_t(names.size());
    put(&count, 4);
    for (const std::wstring& n : names) {
        const uint32_t len = uint32_t(n.size());
        put(&len, 4);
        for (wchar_t c : n) {
            const uint16_t u = uint16_t(c);
            put(&u, 2);
        }
    }
    put(library.data(), library.size());
    return out;
}
bool unpackLibrary(std::span<const std::byte> p, std::set<std::wstring>& names, std::span<const std::byte>& library) {
    size_t at = 0;
    auto get = [&](void* dst, size_t n) {
        if (p.size() - at < n) return false;
        std::memcpy(dst, p.data() + at, n);
        at += n;
        return true;
    };
    uint32_t count = 0;
    if (!get(&count, 4)) return false;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t len = 0;
        if (!get(&len, 4) || len > 64) return false;
        std::wstring n;
        for (uint32_t k = 0; k < len; ++k) {
            uint16_t u = 0;
            if (!get(&u, 2)) return false;
            n.push_back(wchar_t(u));
        }
        names.insert(std::move(n));
    }
    library = p.subspan(at);
    return true;
}

// A pipeline's name in its library.
struct PipelineKey {
    uint64_t h = 1469598103934665603ull;
    PipelineKey& add(const void* p, size_t n) {
        const auto* b = static_cast<const uint8_t*>(p);
        for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ull;
        return *this;
    }
    PipelineKey& shader(const D3D12_SHADER_BYTECODE& c) {
        const uint64_t n = c.BytecodeLength;
        add(&n, sizeof n);
        return c.pShaderBytecode ? add(c.pShaderBytecode, c.BytecodeLength) : *this;
    }
    std::wstring name(wchar_t kind) const {
        wchar_t buf[24];
        std::swprintf(buf, 24, L"%lc%016llx", wint_t(kind), static_cast<unsigned long long>(h));
        return buf;
    }
};

class D3D12Device final : public Device {
public:
    Com<ID3D12Device10> device;
    Com<IDXGIFactory4> factory;
    Com<ID3D12RootSignature> rootSignature;
    Com<ID3D12CommandSignature> drawSignature, dispatchSignature, meshSignature;
    Com<ID3D12CommandSignature> plainDrawSignature;  // RHI-012: DrawIndirect records
    Com<ID3D12DescriptorHeap> resourceHeap, samplerHeap, rtvHeap, dsvHeap;

    static Result<std::unique_ptr<Device>> create(const BackendOptions& options) {
        auto dev = std::unique_ptr<D3D12Device>(new D3D12Device(options));
        if (auto e = dev->init()) return std::unexpected(*e);
        return std::unique_ptr<Device>(std::move(dev));
    }

    ~D3D12Device() override {
        if (!device) return;
        waitIdle();
        m_lists.clear();
        std::unique_lock lock(m_mutex);
        m_graves.clear();
        for (auto& kind : m_arenas)  // RHI-040: before the heaps they live in
            for (auto& p : kind) p.reset();
        for (auto& p : m_bufferPools) p.reset();  // the blocks back to the driver (RHI-033)
        m_targetHeaps.reset();
        m_textureHeaps.reset();
        m_msaaHeaps.reset();
        if (m_info1 && m_callbackCookie) m_info1->UnregisterMessageCallback(m_callbackCookie);
    }

    Backend backend() const override { return Backend::D3D12; }
    const Capabilities& capabilities() const override { return m_caps; }

    D3D12_CPU_DESCRIPTOR_HANDLE cpu(ID3D12DescriptorHeap* heap, UINT inc, uint32_t i) const {
        D3D12_CPU_DESCRIPTOR_HANDLE h = heapStart(heap);
        h.ptr += SIZE_T(i) * inc;
        return h;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle(uint32_t i) const { return cpu(rtvHeap.get(), m_rtvInc, i); }
    D3D12_CPU_DESCRIPTOR_HANDLE dsvHandle(uint32_t i) const { return cpu(dsvHeap.get(), m_dsvInc, i); }

    // ---- buffers --------------------------------------------------------------

    // A buffer block: one committed buffer, persistently mapped when the CPU
    // can see it. CPU-visible memory comes from custom heaps with the upload
    // and readback heaps' properties: those types refuse a UAV, and a shader
    // may read an upload buffer through its heap index (as on Metal and Vulkan).
    // A heap for buffers of one memory kind. CPU-visible memory is a custom
    // heap with the upload or readback heap's properties where the adapter
    // allows a UAV there (a shader may read an upload buffer through its heap
    // index, as on Metal and Vulkan); otherwise the plain heap type, copies only.
    std::optional<DxBufferBlock> createBufferBlock(uint64_t bytes, MemoryKind kind) {
        D3D12_HEAP_DESC hd{};
        hd.SizeInBytes = common::alignUp(bytes, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);
        hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
        const D3D12_HEAP_TYPE cpuType = kind == MemoryKind::Upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_READBACK;
        if (kind == MemoryKind::DeviceLocal)
            hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        else if (m_cpuUav[size_t(kind)])
            hd.Properties = customHeap(device.get(), cpuType);
        else
            hd.Properties.Type = cpuType;
        DxBufferBlock b;
        if (FAILED(device->CreateHeap(&hd, __uuidof(ID3D12Heap), b.heap.putVoid()))) return std::nullopt;
        return b;
    }

    // RHI-040: an arena, a range of a buffer heap like any placed buffer.
    std::optional<DxArena> createArena(uint64_t bytes, MemoryKind kind) {
        DxArena a;
        a.heap = m_bufferPools[size_t(kind)].get();
        a.range = a.heap->allocate(bytes, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);
        if (!a.range) return std::nullopt;
        D3D12_RESOURCE_DESC1 rd = bufferDesc(bytes, kind);
        if (FAILED(device->CreatePlacedResource2(a.range.native->heap.get(), a.range.offset, &rd,
                                                 D3D12_BARRIER_LAYOUT_UNDEFINED, nullptr, 0, nullptr,
                                                 __uuidof(ID3D12Resource), a.resource.putVoid()))) {
            a.heap->free(a.range);
            return std::nullopt;
        }
        if (kind != MemoryKind::DeviceLocal) {
            D3D12_RANGE none{0, 0};
            void* p = nullptr;
            if (FAILED(a.resource->Map(0, kind == MemoryKind::Readback ? nullptr : &none, &p))) {  // RHI-058
                a.resource.reset();
                a.heap->free(a.range);
                return std::nullopt;
            }
            a.mapped = static_cast<uint8_t*>(p);
        }
        a.resource->SetName(L"rhi arena (RHI-040)");
        return a;
    }

    // A buffer placed alone, and what its placement takes.
    D3D12_RESOURCE_DESC1 aloneBufferDesc(const BufferDesc& d, uint64_t& align, uint64_t& bytes) const {
        D3D12_RESOURCE_DESC1 rd = bufferDesc(common::alignUp(d.size, m_tight ? 16 : 256), d.memory);
        align = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        bytes = common::alignUp(rd.Width, align);
        if (m_tight) {
            rd.Flags |= kUseTightAlignment;
            const D3D12_RESOURCE_ALLOCATION_INFO info = allocationInfo(device.get(), rd);
            align = std::max<uint64_t>(info.Alignment, 8);
            bytes = info.SizeInBytes;
        }
        return rd;
    }

    // ---- RHI-019a (DR-0025): the caller's memory blocks -----------------------

    Result<MemoryBlockHandle> createMemoryBlock(const MemoryBlockDesc& d) override {
        if (Message why = memoryBlockProblem(d)) return std::unexpected(err(ErrorCode::InvalidArgument, why));
        D3D12_FEATURE_DATA_D3D12_OPTIONS o{};
        device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof o);
        if (d.memory == MemoryKind::DeviceLocal && o.ResourceHeapTier < D3D12_RESOURCE_HEAP_TIER_2)
            return std::unexpected(err(ErrorCode::MissingCapability,
                                       "memory block: D3D12 resource heap tier 2 is needed for one heap of buffers and textures"));
        D3D12_HEAP_DESC hd{};
        const bool ms = d.flags & MemoryBlockFlag_Msaa;
        hd.Alignment = ms ? D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        hd.SizeInBytes = common::alignUp(d.size, hd.Alignment);
        const D3D12_HEAP_TYPE cpuType = d.memory == MemoryKind::Upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_READBACK;
        if (d.memory == MemoryKind::DeviceLocal) {
            hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
            hd.Flags = D3D12_HEAP_FLAG_ALLOW_ALL_BUFFERS_AND_TEXTURES;
        } else {
            hd.Properties = m_cpuUav[size_t(d.memory)] ? customHeap(device.get(), cpuType) : D3D12_HEAP_PROPERTIES{cpuType};
            hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
        }
        DxHeapBlock b;
        if (FAILED(device->CreateHeap(&hd, __uuidof(ID3D12Heap), b.heap.putVoid())))
            return std::unexpected(err(ErrorCode::OutOfMemory, "CreateHeap failed for a memory block"));
        name(b.heap.get(), d.debugName);
        auto block = std::make_shared<common::CallerBlock<DxHeapBlock>>(std::move(b), d, [](DxHeapBlock& h) { h.heap = {}; },
                                                                        &m_callerBlockStats);
        std::unique_lock lock(m_mutex);
        RawHandle h = m_blocks.acquire(std::move(block));
        if (h.index == kInvalidIndex) return std::unexpected(err(ErrorCode::OutOfMemory, "memory block table full"));
        return typed<MemoryBlockHandle>(h);
    }
    void destroy(MemoryBlockHandle h) override {
        std::unique_lock lock(m_mutex);
        if (const CallerHeapRef* b = m_blocks.get(raw(h))) {
            bury();
            m_graves.back().callerBlock = *b;  // what is placed in it may still be in use
            m_blocks.release(raw(h), m_submitted, m_epochs.stamp());
        }
    }
    Result<MemoryRequirements> bufferRequirements(const BufferDesc& d) override {
        if (d.size == 0) return std::unexpected(err(ErrorCode::InvalidArgument, "buffer size is zero"));
        uint64_t align = 0, bytes = 0;
        (void)aloneBufferDesc(d, align, bytes);
        return MemoryRequirements{bytes, align, 0};
    }
    Result<MemoryRequirements> textureRequirements(const TextureDesc& d) override {
        if (d.width == 0 || d.height == 0 || toDxgi(d.format).resource == DXGI_FORMAT_UNKNOWN)
            return std::unexpected(err(ErrorCode::InvalidArgument, "texture extent or format is empty"));
        D3D12_RESOURCE_ALLOCATION_INFO ai{};
        (void)textureResourceDesc(d, ai);
        if (ai.SizeInBytes == UINT64_MAX)
            return std::unexpected(err(ErrorCode::InvalidArgument, "D3D12 refused the texture description"));
        return MemoryRequirements{ai.SizeInBytes, ai.Alignment, d.sampleCount > 1 ? uint32_t(MemoryBlockFlag_Msaa) : 0u};
    }
    // The block a placement names, once the placement is checked.
    Result<CallerHeapRef> placedHeap(MemoryBlockHandle h, const MemoryRequirements& req, uint64_t offset,
                                     MemoryKind memory, bool texture) {
        CallerHeapRef block;
        {
            std::shared_lock lock(m_mutex);
            if (const CallerHeapRef* b = m_blocks.get(raw(h))) block = *b;
        }
        if (!block) return std::unexpected(err(ErrorCode::StaleHandle, "placement: not a live memory block"));
        if (Message why = placementProblem(block->desc, req, offset, memory, texture))
            return std::unexpected(err(ErrorCode::InvalidArgument, why));
        return block;
    }
    // A buffer in the caller's block: a placed resource of its own (no arena).
    Result<BufferHandle> createPlacedBuffer(const BufferDesc& d) {
        if (d.exportable)
            return std::unexpected(err(ErrorCode::InvalidArgument, "placement: an exportable buffer has its own allocation"));
        uint64_t align = 0, bytes = 0;
        D3D12_RESOURCE_DESC1 rd = aloneBufferDesc(d, align, bytes);
        auto placed = placedHeap(d.block, {bytes, align, 0}, d.blockOffset, d.memory, false);
        if (!placed) return std::unexpected(placed.error());
        Com<ID3D12Resource> res;
        if (common::injectFailure("buffer.native") ||  // RHI-058
            FAILED(device->CreatePlacedResource2((*placed)->native.heap.get(), d.blockOffset, &rd,
                                                 D3D12_BARRIER_LAYOUT_UNDEFINED, nullptr, 0, nullptr,
                                                 __uuidof(ID3D12Resource), res.putVoid())))
            return std::unexpected(err(ErrorCode::OutOfMemory, "CreatePlacedResource2 failed in the caller's block"));
        void* mapped = nullptr;
        if (d.memory != MemoryKind::DeviceLocal) {
            D3D12_RANGE none{0, 0};
            if (FAILED(res->Map(0, d.memory == MemoryKind::Readback ? nullptr : &none, &mapped)))  // RHI-058
                return std::unexpected(err(ErrorCode::OutOfMemory, "Map failed for a buffer in the caller's block"));
        }
        name(res.get(), d.debugName);
        const bool visible = d.memory == MemoryKind::DeviceLocal || m_cpuUav[size_t(d.memory)];
        std::unique_lock lock(m_mutex);
        Resource r{};
        r.kind = ResourceKind::Buffer;
        r.resource = res;
        r.mapped = mapped;
        r.size = d.size;
        r.shaderVisible = visible;
        r.memory = uint8_t(d.memory);
        r.callerBlock = *placed;
        r.placement = {placed->get(), d.blockOffset, d.blockOffset + bytes};  // RHI-019b
        RawHandle h = m_resources.acquire(std::move(r));
        if (h.index == kInvalidIndex) {
            bury(res);
            m_graves.back().callerBlock = std::move(*placed);
            return std::unexpected(err(ErrorCode::OutOfDescriptors, "resource heap full"));
        }
        if (visible) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.Format = DXGI_FORMAT_R32_TYPELESS;
            uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            uav.Buffer.NumElements = UINT(std::min<uint64_t>(d.size, kMaxRawViewBytes) / 4);
            uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            if (uav.Buffer.NumElements)
                device->CreateUnorderedAccessView(res.get(), nullptr, &uav, cpu(resourceHeap.get(), m_resInc, h.index));
        }
        return typed<BufferHandle>(h);
    }

    D3D12_RESOURCE_DESC1 bufferDesc(uint64_t width, MemoryKind kind) const {
        D3D12_RESOURCE_DESC1 rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = width;
        rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        const bool visible = kind == MemoryKind::DeviceLocal || m_cpuUav[size_t(kind)];
        rd.Flags = visible ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        return rd;
    }

    // RHI-040: three paths, chosen here and invisible to the caller.
    //  - tight alignment (the application ships Agility SDK 1.618+ and the
    //    driver reports tier 1): every buffer placed alone, 8 to 256 bytes apart;
    //  - otherwise, buffers up to 16 KB with one writing queue: a range of that
    //    queue's arena, 512 bytes apart (a texture copy's offset rule);
    //  - otherwise placed alone, 64 KB apart.
    Result<BufferHandle> createBuffer(const BufferDesc& d) override {
        if (d.size == 0) return std::unexpected(err(ErrorCode::InvalidArgument, "buffer size is zero"));
        if (Message p = shaderRangeProblem(d, m_caps.maxStorageBufferRange))
            return std::unexpected(err(ErrorCode::InvalidArgument, p));
        if (d.block.valid()) return createPlacedBuffer(d);
        if (placedOnly()) return std::unexpected(err(ErrorCode::InvalidArgument, kPlacedOnly));
        if (d.exportable) return createSharedBuffer(d);
        if (uint8_t(d.writer) > uint8_t(BufferWriter::Any))
            return std::unexpected(err(ErrorCode::InvalidArgument, "not a known BufferWriter"));
        const bool visible = d.memory == MemoryKind::DeviceLocal || m_cpuUav[size_t(d.memory)];
        Resource r{};
        r.kind = ResourceKind::Buffer;
        r.size = d.size;
        r.shaderVisible = visible;
        r.memory = uint8_t(d.memory);
        if (!m_tight && d.size <= m_arenaMaxBuffer && d.writer != BufferWriter::Any) {
            ArenaPool& pool = *m_arenas[size_t(d.memory)][size_t(d.writer)];
            const ArenaPool::Allocation range = pool.allocate(d.size, common::kBufferAlignment);
            if (!range) return std::unexpected(err(ErrorCode::OutOfMemory, "a D3D12 buffer arena could not be allocated"));
            r.resource = range.native->resource;
            r.mapped = range.native->mapped ? range.native->mapped + range.offset : nullptr;
            r.offset = range.offset;
            r.placed = range.size;
            r.arenaPool = &pool;
            r.arenaRange = range;
        } else {
            BufferPool& pool = *m_bufferPools[size_t(d.memory)];
            uint64_t align = 0, bytes = 0;
            D3D12_RESOURCE_DESC1 rd = aloneBufferDesc(d, align, bytes);
            const BufferPool::Allocation range = pool.allocate(bytes, align);
            if (!range) return std::unexpected(err(ErrorCode::OutOfMemory, "CreateHeap failed for a buffer heap"));
            Com<ID3D12Resource> res;
            if (common::injectFailure("buffer.native") ||  // RHI-058
                FAILED(device->CreatePlacedResource2(range.native->heap.get(), range.offset, &rd,
                                                     D3D12_BARRIER_LAYOUT_UNDEFINED, nullptr, 0, nullptr,
                                                     __uuidof(ID3D12Resource), res.putVoid()))) {
                pool.free(range);
                return std::unexpected(err(ErrorCode::OutOfMemory, "CreatePlacedResource2 failed for a buffer"));
            }
            void* mapped = nullptr;
            if (d.memory != MemoryKind::DeviceLocal) {
                D3D12_RANGE none{0, 0};
                if (FAILED(res->Map(0, d.memory == MemoryKind::Readback ? nullptr : &none, &mapped))) {  // RHI-058
                    res.reset();
                    pool.free(range);
                    return std::unexpected(err(ErrorCode::OutOfMemory, "Map failed for a buffer"));
                }
            }
            name(res.get(), d.debugName);  // an arena's buffers have no name of their own
            r.resource = res;
            r.mapped = mapped;
            r.placed = range.size;
            r.bufferPool = &pool;
            r.bufferRange = range;
        }
        ID3D12Resource* res = r.resource.get();
        const uint64_t first = r.offset, loss = r.placed - d.size;
        std::unique_lock lock(m_mutex);
        Resource kept = r;  // the ranges, if the heap is full
        RawHandle h = m_resources.acquire(std::move(r));
        if (h.index == kInvalidIndex) {  // nothing used it yet: its memory goes back once retired
            bury(kept.resource);
            m_graves.back().bufferPool = kept.bufferPool;
            m_graves.back().bufferRange = kept.bufferRange;
            m_graves.back().arenaPool = kept.arenaPool;
            m_graves.back().arenaRange = kept.arenaRange;
            return std::unexpected(err(ErrorCode::OutOfDescriptors, "resource heap full"));
        }
        m_alignmentLoss[size_t(d.memory)] += loss;
        if (visible) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.Format = DXGI_FORMAT_R32_TYPELESS;
            uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            uav.Buffer.FirstElement = first / 4;
            uav.Buffer.NumElements = UINT(std::min<uint64_t>(d.size, kMaxRawViewBytes) / 4);
            uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            if (uav.Buffer.NumElements)
                device->CreateUnorderedAccessView(res, nullptr, &uav, cpu(resourceHeap.get(), m_resInc, h.index));
        }
        return typed<BufferHandle>(h);
    }

    // ---- external memory and shared timelines (RHI-039, DR-0021) ------------

    // An exportable buffer: a committed resource in a shared heap (a placed
    // one would share its whole pooled heap).
    Result<BufferHandle> createSharedBuffer(const BufferDesc& d) {
        if (d.memory != MemoryKind::DeviceLocal)
            return std::unexpected(err(ErrorCode::InvalidArgument, "an exportable buffer must be DeviceLocal"));
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC1 rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = common::alignUp(d.size, 256);
        rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        Com<ID3D12Resource> res;
        if (FAILED(device->CreateCommittedResource3(&hp, D3D12_HEAP_FLAG_SHARED, &rd, D3D12_BARRIER_LAYOUT_UNDEFINED,
                                                    nullptr, nullptr, 0, nullptr, __uuidof(ID3D12Resource),
                                                    res.putVoid())))
            return std::unexpected(err(ErrorCode::OutOfMemory, "CreateCommittedResource3 failed (shared buffer)"));
        name(res.get(), d.debugName);
        return adoptBuffer(res, d.size, true);
    }

    // A whole resource as a buffer of its own (no pooled block).
    Result<BufferHandle> adoptBuffer(Com<ID3D12Resource> res, uint64_t size, bool exportable) {
        std::unique_lock lock(m_mutex);
        Resource r{};
        r.kind = ResourceKind::Buffer;
        r.resource = res;
        r.size = size;
        r.exportable = exportable;
        RawHandle h = m_resources.acquire(std::move(r));
        if (h.index == kInvalidIndex) {
            bury(res);
            return std::unexpected(err(ErrorCode::OutOfDescriptors, "resource heap full"));
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R32_TYPELESS;
        uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uav.Buffer.NumElements = UINT(std::min<uint64_t>(size, kMaxRawViewBytes) / 4);
        uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        if (uav.Buffer.NumElements)
            device->CreateUnorderedAccessView(res.get(), nullptr, &uav, cpu(resourceHeap.get(), m_resInc, h.index));
        return typed<BufferHandle>(h);
    }

    Result<ExternalHandle> exportBuffer(BufferHandle b) override {
        Com<ID3D12Resource> res;
        {
            std::shared_lock lock(m_mutex);
            const Resource* r = m_resources.get(raw(b));
            if (!r || r->kind != ResourceKind::Buffer || !r->exportable)
                return std::unexpected(err(ErrorCode::InvalidArgument, "exportBuffer: not a live buffer created exportable"));
            res = r->resource;
        }
        HANDLE handle = nullptr;
        if (FAILED(device->CreateSharedHandle(res.get(), nullptr, GENERIC_ALL, nullptr, &handle)))
            return std::unexpected(err(ErrorCode::OutOfMemory, "CreateSharedHandle failed (buffer)"));
        return ExternalHandle{ExternalHandleType::D3D12NtHandle, uint64_t(uintptr_t(handle)), descOf(res.get()).Width};
    }

    Result<BufferHandle> importBuffer(const ImportBufferDesc& d) override {
        if (d.handle.type != ExternalHandleType::D3D12NtHandle)
            return std::unexpected(err(ErrorCode::InvalidArgument, "importBuffer: D3D12 imports D3D12NtHandle only"));
        Com<ID3D12Resource> res;
        if (FAILED(device->OpenSharedHandle(reinterpret_cast<HANDLE>(uintptr_t(d.handle.value)), __uuidof(ID3D12Resource),
                                            res.putVoid())))
            return std::unexpected(err(ErrorCode::InvalidArgument, "OpenSharedHandle failed (buffer)"));
        const D3D12_RESOURCE_DESC rd = descOf(res.get());
        if (rd.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || d.size == 0 || d.size > rd.Width)
            return std::unexpected(err(ErrorCode::InvalidArgument, "importBuffer: not a buffer, or size past it"));
        name(res.get(), d.debugName);
        return adoptBuffer(res, d.size, false);
    }

    class D3D12SharedTimeline final : public SharedTimeline {
    public:
        D3D12SharedTimeline(ID3D12Device10* dev, Com<ID3D12Fence> f) : m_device(dev), fence(std::move(f)) {}
        uint64_t value() override { return fence->GetCompletedValue(); }
        // RHI-058 (review DX-05): a refused signal leaves the value short;
        // waits then return at once (false) instead of hanging on it.
        void signal(uint64_t v) override {
            if (v <= fence->GetCompletedValue()) {  // RHI-058: values only increase (SharedTimeline)
                std::fprintf(stderr, "rhi: shared timeline signal(%llu) is not above its value; ignored\n",
                             (unsigned long long)v);
                return;
            }
            if (FAILED(fence->Signal(v))) {
                m_failed = true;
                std::fprintf(stderr, "rhi d3d12: ID3D12Fence::Signal failed on a shared timeline\n");
            }
        }
        bool wait(uint64_t v, uint64_t timeoutNs) override {
            if (fence->GetCompletedValue() >= v) return true;
            if (m_failed) return false;
            HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!e) return false;
            fence->SetEventOnCompletion(v, e);
            // Rounded up without an addition that could wrap (RHI-043).
            const uint64_t up = timeoutNs / 1000000 + (timeoutNs % 1000000 != 0);
            const DWORD ms = timeoutNs == UINT64_MAX ? INFINITE : DWORD(std::min<uint64_t>(up, INFINITE - 1));
            const bool done = WaitForSingleObject(e, ms) == WAIT_OBJECT_0;
            CloseHandle(e);
            return done || fence->GetCompletedValue() >= v;
        }
        Result<ExternalHandle> exportHandle() override {
            HANDLE handle = nullptr;
            if (FAILED(m_device->CreateSharedHandle(fence.get(), nullptr, GENERIC_ALL, nullptr, &handle)))
                return std::unexpected(err(ErrorCode::OutOfMemory, "CreateSharedHandle failed (fence)"));
            return ExternalHandle{ExternalHandleType::D3D12NtHandle, uint64_t(uintptr_t(handle)), 0};
        }
        ID3D12Device10* m_device;
        Com<ID3D12Fence> fence;
        std::atomic<bool> m_failed{false};
    };

    Result<std::unique_ptr<SharedTimeline>> createSharedTimeline(uint64_t initial) override {
        Com<ID3D12Fence> f;
        if (FAILED(device->CreateFence(initial, D3D12_FENCE_FLAG_SHARED, __uuidof(ID3D12Fence), f.putVoid())))
            return std::unexpected(err(ErrorCode::OutOfMemory, "CreateFence failed (shared)"));
        return std::unique_ptr<SharedTimeline>(new D3D12SharedTimeline(device.get(), std::move(f)));
    }

    Result<std::unique_ptr<SharedTimeline>> importSharedTimeline(const ExternalHandle& h) override {
        if (h.type != ExternalHandleType::D3D12NtHandle)
            return std::unexpected(err(ErrorCode::InvalidArgument, "importSharedTimeline: D3D12 imports D3D12NtHandle only"));
        Com<ID3D12Fence> f;
        if (FAILED(device->OpenSharedHandle(reinterpret_cast<HANDLE>(uintptr_t(h.value)), __uuidof(ID3D12Fence), f.putVoid())))
            return std::unexpected(err(ErrorCode::InvalidArgument, "OpenSharedHandle failed (fence)"));
        return std::unique_ptr<SharedTimeline>(new D3D12SharedTimeline(device.get(), std::move(f)));
    }

    void destroy(BufferHandle h) override {
        std::unique_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(h));
        if (r && r->kind == ResourceKind::BufferView) {  // a view over its buffer's memory: nothing to free
            m_resources.release(raw(h), m_submitted, m_epochs.stamp());
            return;
        }
        if (!r || r->kind != ResourceKind::Buffer) return;
        if (r->placed) m_alignmentLoss[r->memory] -= r->placed - r->size;
        bury(r->resource);  // the resource (or a reference to its arena), then its range, once retired
        m_graves.back().bufferPool = r->bufferPool;
        m_graves.back().bufferRange = r->bufferRange;
        m_graves.back().arenaPool = r->arenaPool;
        m_graves.back().arenaRange = r->arenaRange;
        m_graves.back().callerBlock = r->callerBlock;  // RHI-019a
        m_resources.release(raw(h), m_submitted, m_epochs.stamp());
    }

    // RHI-034: a second raw view over part of a buffer (of its block).
    Result<BufferHandle> createBufferView(BufferHandle b, uint64_t offset, uint64_t size) override {
        std::unique_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(b));
        if (!r || r->kind != ResourceKind::Buffer)
            return std::unexpected(err(ErrorCode::StaleHandle, "createBufferView: not a live buffer"));
        if (Message p = bufferViewProblem(r->size, offset, size, m_caps.maxStorageBufferRange))
            return std::unexpected(err(ErrorCode::InvalidArgument, p));
        if (!r->shaderVisible)
            return std::unexpected(err(ErrorCode::MissingCapability, "this adapter allows no shader view of CPU memory"));
        Resource v{};
        v.kind = ResourceKind::BufferView;
        v.resource = r->resource;
        v.size = size;
        const uint64_t first = r->offset + offset;  // RHI-040: an arena's buffer starts inside it
        Com<ID3D12Resource> block = r->resource;
        RawHandle h = m_resources.acquire(std::move(v));
        if (h.index == kInvalidIndex) return std::unexpected(err(ErrorCode::OutOfDescriptors, "resource heap full"));
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R32_TYPELESS;
        uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uav.Buffer.FirstElement = first / 4;
        uav.Buffer.NumElements = UINT(size / 4);
        uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device->CreateUnorderedAccessView(block.get(), nullptr, &uav, cpu(resourceHeap.get(), m_resInc, h.index));
        return typed<BufferHandle>(h);
    }
    uint64_t bufferShaderRange(BufferHandle h) override {
        // RHI-043: a device-level lookup (not inside a list, so no epoch):
        // reclamation, which needs this lock exclusively, cannot clear the
        // payload while it is read.
        std::shared_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(h));
        if (!r || (r->kind != ResourceKind::Buffer && r->kind != ResourceKind::BufferView) || !r->shaderVisible) return 0;
        return r->kind == ResourceKind::BufferView ? r->size : std::min(r->size, m_caps.maxStorageBufferRange);
    }
    uint64_t bufferPlacementBytes(BufferHandle h) override {  // RHI-040
        std::shared_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(h));
        return r && r->kind == ResourceKind::Buffer ? r->placed : 0;
    }
    // DXIL has no pointers: no Feature::BufferPointers (RHI-034, DR-0018).
    uint64_t bufferAddress(BufferHandle) override { return 0; }

    void* mappedPointer(BufferHandle h) override {
        // RHI-043: a device-level lookup (not inside a list, so no epoch):
        // reclamation, which needs this lock exclusively, cannot clear the
        // payload while it is read.
        std::shared_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(h));
        return r && r->kind == ResourceKind::Buffer ? r->mapped : nullptr;
    }

    BufferInfo buffer(BufferHandle h) {
        const Resource* r = m_resources.get(raw(h));
        if (!r || r->kind != ResourceKind::Buffer) return {};
        return {r->resource.get(), r->size, r->offset};
    }

    // ---- acceleration structures (RHI-022) ---------------------------------------
    // Each is a committed buffer in RAYTRACING_ACCELERATION_STRUCTURE state
    // (it never leaves it, so it needs no barrier of its own); records are
    // D3D12_RAYTRACING_INSTANCE_DESC, naming each BLAS by its GPU address.
    bool rayQuery() const { return m_rayQuery; }
    D3D12_GPU_VIRTUAL_ADDRESS accelAddress(AccelStructHandle h) const {
        const Resource* r = m_resources.get(raw(h));
        return r && r->kind == ResourceKind::Accel ? r->resource->GetGPUVirtualAddress() : 0;
    }
    // The build inputs of `in` (into `geoms`); an error message for an input
    // outside its buffers.
    Message accelInputs(const AccelBuildInputs& in, std::vector<D3D12_RAYTRACING_GEOMETRY_DESC>& geoms,
                        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS& out) const {
        auto inside = [&](BufferHandle b, uint64_t offset, uint64_t bytes, D3D12_GPU_VIRTUAL_ADDRESS& at) {
            const Resource* r = m_resources.get(raw(b));
            if (!r || r->kind != ResourceKind::Buffer || offset > r->size || r->size - offset < bytes) return false;
            at = r->resource->GetGPUVirtualAddress() + r->offset + offset;
            return true;
        };
        out = {};
        out.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        if (in.type == AccelType::Bottom) {
            if (in.geometries.empty()) return "a bottom-level structure needs geometries";
            geoms.clear();
            for (const AccelTriangles& t : in.geometries) {
                D3D12_RAYTRACING_GEOMETRY_DESC g{};
                g.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
                g.Flags = t.opaque ? D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE : D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
                auto& tri = g.Triangles;
                tri.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
                tri.VertexCount = t.vertexCount;
                tri.VertexBuffer.StrideInBytes = t.vertexStride;
                if (t.vertexStride < 12 ||
                    !inside(t.vertices, t.vertexOffset, t.vertexCount ? uint64_t(t.vertexCount - 1) * t.vertexStride + 12 : 0,
                            tri.VertexBuffer.StartAddress))
                    return "a geometry's vertices are not inside a live buffer (stride at least 12)";
                if (t.indices.valid()) {
                    tri.IndexFormat = t.index16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
                    tri.IndexCount = t.indexCount;
                    if (!inside(t.indices, t.indexOffset, uint64_t(t.indexCount) * (t.index16 ? 2 : 4), tri.IndexBuffer))
                        return "a geometry's indices are not inside a live buffer";
                } else {
                    tri.IndexFormat = DXGI_FORMAT_UNKNOWN;
                }
                geoms.push_back(g);
            }
            out.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
            out.NumDescs = UINT(geoms.size());
            out.pGeometryDescs = geoms.data();
        } else {
            out.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
            out.NumDescs = in.instanceCount;
            D3D12_GPU_VIRTUAL_ADDRESS at = 0;
            if (!inside(in.instances, in.instanceOffset, uint64_t(in.instanceCount) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC), at))
                return "the instance records are not inside a live buffer";
            out.InstanceDescs = at;
        }
        uint32_t f = 0;
        if (in.flags & AccelBuild_PreferFastBuild) f |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
        else if (in.flags & AccelBuild_PreferFastTrace) f |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
        if (in.flags & AccelBuild_AllowUpdate) f |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
        if (in.flags & AccelBuild_AllowCompaction) f |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION;
        out.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS(f);
        return {};
    }
    static constexpr uint64_t kAccelAlign = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT;  // 256

    Result<AccelSizes> accelStructSizes(const AccelBuildInputs& in) override {
        if (!m_rayQuery) return std::unexpected(err(ErrorCode::MissingCapability, "no DXR tier 1.1 (ray queries) on this device"));
        std::shared_lock lock(m_mutex);
        std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geoms;
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs;
        if (Message why = accelInputs(in, geoms, inputs)) return std::unexpected(err(ErrorCode::InvalidArgument, why));
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
        device->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);
        // Scratch is placed at the caller's offset aligned up to 256: room for it is included.
        return AccelSizes{info.ResultDataMaxSizeInBytes, info.ScratchDataSizeInBytes + kAccelAlign,
                          info.UpdateScratchDataSizeInBytes + kAccelAlign};
    }
    Result<AccelStructHandle> createAccelStruct(const AccelStructDesc& d) override {
        if (!m_rayQuery) return std::unexpected(err(ErrorCode::MissingCapability, "no DXR tier 1.1 (ray queries) on this device"));
        if (d.size == 0) return std::unexpected(err(ErrorCode::InvalidArgument, "an acceleration structure needs a size (accelStructSizes)"));
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = (d.size + kAccelAlign - 1) / kAccelAlign * kAccelAlign;
        rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        Com<ID3D12Resource> res;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                   D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, nullptr,
                                                   __uuidof(ID3D12Resource), res.putVoid())))
            return std::unexpected(err(ErrorCode::OutOfMemory, "CreateCommittedResource failed (an acceleration structure)"));
        name(res.get(), d.debugName);
        std::unique_lock lock(m_mutex);
        Resource r{};
        r.kind = ResourceKind::Accel;
        r.resource = res;
        r.size = d.size;
        RawHandle h = m_resources.acquire(std::move(r));
        if (h.index == kInvalidIndex) {
            bury(res);
            return std::unexpected(err(ErrorCode::OutOfDescriptors, "resource heap full"));
        }
        if (d.type == AccelType::Top) {  // a TLAS is read by shaders through its heap slot
            D3D12_SHADER_RESOURCE_VIEW_DESC v{};
            v.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
            v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            v.RaytracingAccelerationStructure.Location = res->GetGPUVirtualAddress();
            device->CreateShaderResourceView(nullptr, &v, cpu(resourceHeap.get(), m_resInc, h.index));
        }
        return typed<AccelStructHandle>(h);
    }
    void destroy(AccelStructHandle h) override {
        std::unique_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(h));
        if (!r || r->kind != ResourceKind::Accel) return;
        bury(r->resource);
        m_resources.release(raw(h), m_submitted, m_epochs.stamp());
    }
    uint64_t accelStructReference(AccelStructHandle h) const override {
        std::shared_lock lock(m_mutex);
        return accelAddress(h);
    }
    uint32_t accelInstanceBytes() const override {
        return m_rayQuery ? uint32_t(sizeof(D3D12_RAYTRACING_INSTANCE_DESC)) : 0;
    }
    Result<void> writeAccelInstances(std::span<const AccelInstance> instances, void* dst) override {
        if (!m_rayQuery) return std::unexpected(err(ErrorCode::MissingCapability, "no DXR tier 1.1 (ray queries) on this device"));
        auto* out = static_cast<D3D12_RAYTRACING_INSTANCE_DESC*>(dst);
        for (size_t i = 0; i < instances.size(); ++i) {
            const AccelInstance& in = instances[i];
            const uint64_t ref = accelStructReference(in.blas);
            if (!ref) return std::unexpected(err(ErrorCode::StaleHandle, "an instance's blas is not a live acceleration structure"));
            D3D12_RAYTRACING_INSTANCE_DESC rec{};
            static_assert(sizeof rec.Transform == sizeof in.transform);
            std::memcpy(rec.Transform, in.transform, sizeof in.transform);  // row-major 3x4
            rec.InstanceID = in.id & 0xFFFFFF;
            rec.InstanceMask = in.mask & 0xFF;
            rec.InstanceContributionToHitGroupIndex = 0;
            rec.Flags = (in.opaque ? D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_OPAQUE : 0) |
                        (in.cullDisable ? D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE : 0);
            rec.AccelerationStructure = ref;
            std::memcpy(out + i, &rec, sizeof rec);
        }
        return {};
    }

    // ---- textures ------------------------------------------------------------------

    // D3D12's rule for 4 KB placement: the most detailed mip fits in 16 tiles
    // of 4 KB (64 KB). A tile's shape follows the element size (standard
    // swizzle). Only plain 2D textures are tried; the rest take 64 KB.
    static bool smallAligned(const TextureDesc& d, uint32_t layers) {
        if (d.dimension != TextureDimension::Tex2D || layers != 1) return false;
        const FormatInfo f = formatInfo(d.format);
        // Depth formats: D32S8 and D24S8 are planar, which may not take 4 KB
        // (debug layer id 721, found by RHI-014 on the GTX 1660); depth ones
        // are normally targets anyway.
        if (f.flags & FormatFlag_Depth) return false;
        uint32_t tw = 0, th = 0;
        switch (f.bytesPerBlock) {
            case 1: tw = 64, th = 64; break;
            case 2: tw = 64, th = 32; break;
            case 4: tw = 32, th = 32; break;
            case 8: tw = 32, th = 16; break;
            case 16: tw = 16, th = 16; break;
            default: return false;
        }
        const uint32_t w = (d.width + f.blockWidth - 1) / f.blockWidth, h = (d.height + f.blockHeight - 1) / f.blockHeight;
        return uint64_t((w + tw - 1) / tw) * ((h + th - 1) / th) <= 16;
    }

    static uint32_t textureLayers(const TextureDesc& d) {
        return d.dimension == TextureDimension::Cube    ? 6
               : d.dimension == TextureDimension::Tex3D ? 1
                                                        : std::max(1u, d.depthOrLayers);
    }
    // A texture's resource description and what its placement takes.
    D3D12_RESOURCE_DESC1 textureResourceDesc(const TextureDesc& d, D3D12_RESOURCE_ALLOCATION_INFO& ai) const {
        const DxgiFormats df = toDxgi(d.format);
        const bool depth = isDepth(d.format);
        const uint32_t layers = textureLayers(d);
        const uint32_t mips = std::max(1u, d.mipLevels);
        D3D12_RESOURCE_DESC1 rd{};
        rd.Dimension = d.dimension == TextureDimension::Tex3D ? D3D12_RESOURCE_DIMENSION_TEXTURE3D
                                                              : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = d.width;
        rd.Height = d.height;
        rd.DepthOrArraySize = UINT16(d.dimension == TextureDimension::Tex3D ? d.depthOrLayers : layers);
        rd.MipLevels = UINT16(mips);
        // A depth texture that is also sampled is typeless: DSV and SRV differ.
        rd.Format = depth && !(d.usage & TextureUsage_Sampled) ? df.depth : df.resource;
        if (d.usage & TextureUsage_FormatViews) rd.Format = typelessOf(rd.Format);  // RHI-064: every view names its format
        rd.SampleDesc.Count = d.sampleCount;
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        if (d.usage & TextureUsage_RenderTarget) rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (d.usage & TextureUsage_DepthStencil) rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        if (d.usage & TextureUsage_Storage) rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        // Placed in a heap (RHI-033). Small textures ask for 4 KB alignment,
        // which D3D12 grants when the texture is small enough, else 64 KB.
        const bool targets = rd.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
        // Asking for 4 KB when D3D12 would refuse it is a debug-layer
        // warning, so eligibility is decided here (smallAligned).
        if (!targets && smallAligned(d, layers)) rd.Alignment = D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;
        ai = allocationInfo(device.get(), rd);
        if (rd.Alignment && ai.Alignment != rd.Alignment) {
            rd.Alignment = 0;
            ai = allocationInfo(device.get(), rd);
        }
        return rd;
    }

    Result<TextureHandle> createTexture(const TextureDesc& d) override {
        const DxgiFormats df = toDxgi(d.format);
        if (d.width == 0 || d.height == 0 || df.resource == DXGI_FORMAT_UNKNOWN)
            return std::unexpected(err(ErrorCode::InvalidArgument, "texture extent or format is empty"));
        const uint32_t need = supportNeeded(d.usage);
        if ((formatSupport(d.format) & need) != need)
            return std::unexpected(err(ErrorCode::MissingCapability,
                                       "this device does not support the format for the requested usage"));
        if (Message why = textureHomeProblem(d)) return std::unexpected(err(ErrorCode::InvalidArgument, why));  // RHI-058
        if (Message why = textureSampleProblem(d, formatSupport(d.format)))  // RHI-013
            return std::unexpected(err(ErrorCode::MissingCapability, why));
        if (!d.block.valid() && placedOnly()) return std::unexpected(err(ErrorCode::InvalidArgument, kPlacedOnly));
        if (Message why = textureFormatViewsProblem(d)) return std::unexpected(err(ErrorCode::InvalidArgument, why));
        const bool ms = d.sampleCount > 1;
        const uint32_t layers = textureLayers(d);
        const uint32_t mips = std::max(1u, d.mipLevels);
        D3D12_RESOURCE_ALLOCATION_INFO ai{};
        D3D12_RESOURCE_DESC1 rd = textureResourceDesc(d, ai);
        const bool targets = rd.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
        if (ai.SizeInBytes == UINT64_MAX)
            return std::unexpected(err(ErrorCode::InvalidArgument, "D3D12 refused the texture description"));
        HeapPool* heapPool = nullptr;
        HeapPool::Allocation range{};
        CallerHeapRef placedIn;
        ID3D12Heap* heap = nullptr;
        uint64_t at = 0;
        if (d.block.valid()) {  // RHI-019a: in the caller's block
            auto placed = placedHeap(d.block, {ai.SizeInBytes, ai.Alignment, ms ? uint32_t(MemoryBlockFlag_Msaa) : 0u},
                                     d.blockOffset, MemoryKind::DeviceLocal, true);
            if (!placed) return std::unexpected(placed.error());
            placedIn = std::move(*placed);
            heap = placedIn->native.heap.get();
            at = d.blockOffset;
        } else {
            heapPool = ms ? m_msaaHeaps.get() : targets ? m_targetHeaps.get() : m_textureHeaps.get();
            range = heapPool->allocate(ai.SizeInBytes, ai.Alignment);
            if (!range) return std::unexpected(err(ErrorCode::OutOfMemory, "CreateHeap failed for a texture heap"));
            heap = range.native->heap.get();
            at = range.offset;
        }
        Com<ID3D12Resource> res;
        // Created in COMMON; the convention's first barrier comes from
        // Undefined (contents not needed), which D3D12 allows from any layout.
        if (common::injectFailure("texture.native") ||  // RHI-058
            FAILED(device->CreatePlacedResource2(heap, at, &rd, D3D12_BARRIER_LAYOUT_COMMON, nullptr, 0, nullptr,
                                                 __uuidof(ID3D12Resource), res.putVoid()))) {
            if (heapPool) heapPool->free(range);
            return std::unexpected(err(ErrorCode::OutOfMemory, "CreatePlacedResource2 failed for a texture"));
        }
        // A refusal below gives the range back: the GPU never saw the texture.
        struct GiveBack {
            HeapPool* pool;
            HeapPool::Allocation range;
            bool keep = false;
            ~GiveBack() {
                if (!keep && pool) pool->free(range);
            }
        } giveBack{heapPool, range};
        name(res.get(), d.debugName);

        std::unique_lock lock(m_mutex);
        Resource r{};
        r.kind = ResourceKind::Texture;
        r.resource = res;
        r.heapPool = heapPool;
        r.heapRange = range;
        r.callerBlock = placedIn;  // RHI-019a
        if (placedIn) r.placement = {placedIn.get(), d.blockOffset, d.blockOffset + ai.SizeInBytes};
        r.format = d.format;
        r.width = d.width;
        r.height = d.height;
        r.mips = mips;
        r.layers = layers;
        r.depth = d.dimension == TextureDimension::Tex3D ? std::max(d.depthOrLayers, 1u) : 1u;
        r.home = homeLayout(d.usage, d.homeLayout);
        r.viewParent = viewParent(d);  // RHI-064
        if (d.usage & TextureUsage_RenderTarget) {
            r.rtv = m_rtvSlots.take();
            if (r.rtv == UINT32_MAX) return std::unexpected(err(ErrorCode::OutOfDescriptors, "render target views full"));
            D3D12_RENDER_TARGET_VIEW_DESC v{};
            v.Format = df.view;
            v.ViewDimension = ms           ? D3D12_RTV_DIMENSION_TEXTURE2DMS
                              : layers > 1 ? D3D12_RTV_DIMENSION_TEXTURE2DARRAY
                                           : D3D12_RTV_DIMENSION_TEXTURE2D;
            if (layers > 1) v.Texture2DArray.ArraySize = 1;
            device->CreateRenderTargetView(res.get(), &v, rtvHandle(r.rtv));
        }
        if (d.usage & TextureUsage_DepthStencil) {
            r.dsv = m_dsvSlots.take();
            if (r.dsv == UINT32_MAX) {
                m_rtvSlots.give(r.rtv);
                return std::unexpected(err(ErrorCode::OutOfDescriptors, "depth views full"));
            }
            D3D12_DEPTH_STENCIL_VIEW_DESC v{};
            v.Format = df.depth;
            v.ViewDimension = ms           ? D3D12_DSV_DIMENSION_TEXTURE2DMS
                              : layers > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DARRAY
                                           : D3D12_DSV_DIMENSION_TEXTURE2D;
            if (layers > 1) v.Texture2DArray.ArraySize = 1;
            device->CreateDepthStencilView(res.get(), &v, dsvHandle(r.dsv));
        }
        if (d.usage & TextureUsage_Storage)
            for (uint32_t m = 0; m < mips; ++m) {
                Resource slotRes{};
                slotRes.kind = ResourceKind::StorageView;
                RawHandle slot = m_resources.acquire(std::move(slotRes));
                if (slot.index == kInvalidIndex) {
                    for (RawHandle s : r.storage) m_resources.release(s, m_submitted, m_epochs.stamp());
                    m_rtvSlots.give(r.rtv);
                    m_dsvSlots.give(r.dsv);
                    return std::unexpected(err(ErrorCode::OutOfDescriptors, "resource heap full (storage mips)"));
                }
                D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
                u.Format = df.view;
                if (d.dimension == TextureDimension::Tex3D) {
                    u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
                    u.Texture3D.MipSlice = m;
                    u.Texture3D.WSize = UINT(-1);
                } else if (layers > 1) {
                    u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
                    u.Texture2DArray.MipSlice = m;
                    u.Texture2DArray.ArraySize = layers;
                } else {
                    u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                    u.Texture2D.MipSlice = m;
                }
                device->CreateUnorderedAccessView(res.get(), nullptr, &u, cpu(resourceHeap.get(), m_resInc, slot.index));
                r.storage.push_back(slot);
            }
        const std::vector<RawHandle> storage = r.storage;
        const uint32_t rtv = r.rtv, dsv = r.dsv;
        RawHandle h = m_resources.acquire(std::move(r));
        if (h.index == kInvalidIndex) {
            for (RawHandle s : storage) m_resources.release(s, m_submitted, m_epochs.stamp());
            m_rtvSlots.give(rtv);
            m_dsvSlots.give(dsv);
            bury(res);
            return std::unexpected(err(ErrorCode::OutOfDescriptors, "resource heap full"));
        }
        if (d.usage & TextureUsage_Sampled) {
            D3D12_SHADER_RESOURCE_VIEW_DESC v{};
            v.Format = df.view;
            v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            if (d.dimension == TextureDimension::Cube) {
                v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
                v.TextureCube.MipLevels = mips;
            } else if (d.dimension == TextureDimension::Tex3D) {
                v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
                v.Texture3D.MipLevels = mips;
            } else if (ms) {  // RHI-013: Texture2DMS (rhi_textureMS)
                v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
            } else if (layers > 1) {
                v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                v.Texture2DArray.MipLevels = mips;
                v.Texture2DArray.ArraySize = layers;
            } else {
                v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                v.Texture2D.MipLevels = mips;
            }
            device->CreateShaderResourceView(res.get(), &v, cpu(resourceHeap.get(), m_resInc, h.index));
        }
        giveBack.keep = true;
        m_pendingInit.push_back(typed<TextureHandle>(h));  // RHI-041: home before its first use
        return typed<TextureHandle>(h);
    }

    void destroy(TextureHandle h) override {
        std::unique_lock lock(m_mutex);
        Resource* r = m_resources.get(raw(h));
        if (r && r->kind == ResourceKind::TextureView) {  // RHI-064: a descriptor, retired with its index
            m_rtvSlots.give(r->rtv);  // as a texture's: recorded passes copied the descriptor already
            m_dsvSlots.give(r->dsv);
            m_resources.release(raw(h), m_submitted, m_epochs.stamp());
            return;
        }
        if (!r || r->kind != ResourceKind::Texture) return;
        std::erase_if(m_pendingInit, [&](TextureHandle p) { return p.index == h.index; });
        bury(r->resource);
        if (r->heapPool) {  // the range goes back with the resource (RHI-033)
            m_graves.back().heapPool = r->heapPool;
            m_graves.back().heapRange = r->heapRange;
        }
        m_rtvSlots.give(r->rtv);
        m_dsvSlots.give(r->dsv);
        const std::vector<RawHandle> slots = r->storage;
        m_resources.release(raw(h), m_submitted, m_epochs.stamp());
        for (RawHandle s : slots) m_resources.release(s, m_submitted, m_epochs.stamp());
    }

    // RHI-019b: a live resource's place in a caller's block (empty if none).
    common::Placement placementOf(RawHandle h) {
        const Resource* r = m_resources.get(h);
        return r ? r->placement : common::Placement{};
    }
    bool texture(TextureHandle h, TextureInfo& out) {
        const Resource* r = m_resources.get(raw(h));
        if (!r || r->kind != ResourceKind::Texture) return false;
        out = {r->resource.get(), r->format, r->width, r->height, r->mips, r->layers, r->rtv, r->dsv, r->home, r->depth};
        return true;
    }
    // RHI-064 phase 2: a pass's colour or depth attachment, a texture or an
    // attachment view (its own render-target or depth view, its format).
    bool attachment(TextureHandle h, TextureInfo& out) {
        const Resource* r = m_resources.get(raw(h));
        if (r && r->kind == ResourceKind::TextureView && (r->rtv != UINT32_MAX || r->dsv != UINT32_MAX)) {
            out = {};
            out.format = r->format;
            out.rtv = r->rtv;
            out.dsv = r->dsv;
            return true;
        }
        return texture(h, out);
    }

    // RHI-064 (DR-0026): a shader-resource or unordered-access view of part
    // of a texture, in a resource-heap slot of its own. It holds no reference:
    // the texture outlives its views (rhi.h).
    Result<TextureHandle> createTextureView(const TextureViewDesc& d) override {
        std::unique_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(d.texture));
        if (!r || r->kind != ResourceKind::Texture)
            return std::unexpected(err(ErrorCode::StaleHandle, "createTextureView: not a live texture"));
        ResolvedView v;
        if (Message why = textureViewProblem(r->viewParent, d, v)) return std::unexpected(err(ErrorCode::InvalidArgument, why));
        ID3D12Resource* res = r->resource.get();
        const bool arrayed = r->layers > 1 || r->viewParent.dimension == TextureDimension::Cube;  // a cube's RTV names a slice
        Resource view{};
        view.kind = ResourceKind::TextureView;
        view.format = v.format;
        // Phase 2: an attachment view is a render-target or depth view of one
        // mip and layer, used by beginRendering as a texture's own is.
        if (v.usage == TextureUsage_RenderTarget) {
            view.rtv = m_rtvSlots.take();
            if (view.rtv == UINT32_MAX) return std::unexpected(err(ErrorCode::OutOfDescriptors, "render target views full"));
            D3D12_RENDER_TARGET_VIEW_DESC t{};
            t.Format = toDxgi(v.format).view;
            if (arrayed) {
                t.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
                t.Texture2DArray.MipSlice = v.baseMip;
                t.Texture2DArray.FirstArraySlice = v.baseLayer;
                t.Texture2DArray.ArraySize = 1;
            } else {
                t.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                t.Texture2D.MipSlice = v.baseMip;
            }
            device->CreateRenderTargetView(res, &t, rtvHandle(view.rtv));
        } else if (v.usage == TextureUsage_DepthStencil) {
            view.dsv = m_dsvSlots.take();
            if (view.dsv == UINT32_MAX) return std::unexpected(err(ErrorCode::OutOfDescriptors, "depth views full"));
            D3D12_DEPTH_STENCIL_VIEW_DESC t{};
            t.Format = toDxgi(v.format).depth;
            if (arrayed) {
                t.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
                t.Texture2DArray.MipSlice = v.baseMip;
                t.Texture2DArray.FirstArraySlice = v.baseLayer;
                t.Texture2DArray.ArraySize = 1;
            } else {
                t.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
                t.Texture2D.MipSlice = v.baseMip;
            }
            device->CreateDepthStencilView(res, &t, dsvHandle(view.dsv));
        }
        const uint32_t rtv = view.rtv, dsv = view.dsv;
        RawHandle h = m_resources.acquire(std::move(view));
        if (h.index == kInvalidIndex) {
            m_rtvSlots.give(rtv);
            m_dsvSlots.give(dsv);
            return std::unexpected(err(ErrorCode::OutOfDescriptors, "resource heap full"));
        }
        if (rtv != UINT32_MAX || dsv != UINT32_MAX) return typed<TextureHandle>(h);
        const DXGI_FORMAT f = toDxgi(v.format).view;
        if (v.usage == TextureUsage_Storage) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
            u.Format = f;
            if (v.type == TextureViewType::Tex3D) {
                u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
                u.Texture3D.MipSlice = v.baseMip;
                u.Texture3D.WSize = UINT(-1);
            } else if (v.type == TextureViewType::Tex2DArray) {
                u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
                u.Texture2DArray.MipSlice = v.baseMip;
                u.Texture2DArray.FirstArraySlice = v.baseLayer;
                u.Texture2DArray.ArraySize = v.layerCount;
            } else {
                u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                u.Texture2D.MipSlice = v.baseMip;
            }
            device->CreateUnorderedAccessView(res, nullptr, &u, cpu(resourceHeap.get(), m_resInc, h.index));
        } else {
            D3D12_SHADER_RESOURCE_VIEW_DESC s{};
            s.Format = f;
            s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            switch (v.type) {
                case TextureViewType::Cube:
                    s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
                    s.TextureCube.MostDetailedMip = v.baseMip;
                    s.TextureCube.MipLevels = v.mipCount;
                    break;
                case TextureViewType::Tex3D:
                    s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
                    s.Texture3D.MostDetailedMip = v.baseMip;
                    s.Texture3D.MipLevels = v.mipCount;
                    break;
                case TextureViewType::Tex2DArray:
                    s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                    s.Texture2DArray.MostDetailedMip = v.baseMip;
                    s.Texture2DArray.MipLevels = v.mipCount;
                    s.Texture2DArray.FirstArraySlice = v.baseLayer;
                    s.Texture2DArray.ArraySize = v.layerCount;
                    break;
                default:
                    s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    s.Texture2D.MostDetailedMip = v.baseMip;
                    s.Texture2D.MipLevels = v.mipCount;
                    break;
            }
            device->CreateShaderResourceView(res, &s, cpu(resourceHeap.get(), m_resInc, h.index));
        }
        return typed<TextureHandle>(h);
    }

    uint32_t storageIndex(TextureHandle t, uint32_t mip) override {
        // RHI-043: a device-level lookup (not inside a list, so no epoch):
        // reclamation, which needs this lock exclusively, cannot clear the
        // payload while it is read.
        std::shared_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(t));
        if (!r || r->kind != ResourceKind::Texture || mip >= r->storage.size()) return kInvalidIndex;
        return r->storage[mip].index;
    }

    // RHI-041: the textures created since the last submission, not yet home.
    std::vector<TextureHandle> m_pendingInit;
    std::atomic<TimelineValue> m_initValue{0};
    // texture() for the device's own use while it holds m_mutex (submit).
    bool textureHeld(TextureHandle h, TextureInfo& out) {
        const Resource* r = m_resources.get(raw(h));
        if (!r || r->kind != ResourceKind::Texture) return false;
        out = {r->resource.get(), r->format, r->width, r->height, r->mips, r->layers, r->rtv, r->dsv, r->home};
        return true;
    }

    // ---- native interop (RHI-063) -------------------------------------------------
    NativeHandles nativeHandles() const override {
        NativeHandles h;
        h.device = device.get();
        for (uint32_t q = 0; q < kQueueTypeCount; ++q) h.queues[q] = m_queues[q].get();
        return h;
    }
    // A 2D resource someone else made (a DXGI back buffer, a shared texture):
    // librhi holds a reference until the handle retires, and makes and frees
    // its views (render target, shader resource).
    Result<TextureHandle> importNativeTexture(const NativeTextureDesc& d) override {
        Com<ID3D12Resource> res;
        if (FAILED(static_cast<IUnknown*>(d.image)->QueryInterface(__uuidof(ID3D12Resource), res.putVoid())) || !res)
            return std::unexpected(err(ErrorCode::InvalidArgument, "importNativeTexture: on D3D12 the image is an ID3D12Resource*"));
        const D3D12_RESOURCE_DESC rd = descOf(res.get());
        if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.MipLevels != 1 || rd.DepthOrArraySize != 1 ||
            rd.SampleDesc.Count != 1)
            return std::unexpected(err(ErrorCode::InvalidArgument, "importNativeTexture: a 2D texture of one mip, layer and sample"));
        if (rd.Width != d.width || rd.Height != d.height)
            return std::unexpected(err(ErrorCode::InvalidArgument, "importNativeTexture: width and height are not the resource's"));
        if ((d.usage & TextureUsage_RenderTarget) && !(rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
            return std::unexpected(err(ErrorCode::InvalidArgument, "importNativeTexture: the resource does not allow render targets"));
        const DxgiFormats df = toDxgi(d.format);
        std::unique_lock lock(m_mutex);
        Resource r{};
        r.kind = ResourceKind::Texture;
        r.resource = res;
        r.format = d.format;
        r.width = d.width;
        r.height = d.height;
        r.mips = r.layers = 1;
        r.home = d.homeLayout;
        if (d.usage & TextureUsage_RenderTarget) {
            r.rtv = m_rtvSlots.take();
            if (r.rtv == UINT32_MAX) return std::unexpected(err(ErrorCode::OutOfDescriptors, "render target views full"));
            D3D12_RENDER_TARGET_VIEW_DESC v{};
            v.Format = df.view;  // an sRGB view of a UNORM buffer
            v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            device->CreateRenderTargetView(res.get(), &v, rtvHandle(r.rtv));
        }
        const uint32_t rtv = r.rtv;
        const RawHandle h = m_resources.acquire(std::move(r));
        if (h.index == kInvalidIndex) {
            m_rtvSlots.give(rtv);
            return std::unexpected(err(ErrorCode::OutOfDescriptors, "resource heap full"));
        }
        if (d.usage & TextureUsage_Sampled) {
            D3D12_SHADER_RESOURCE_VIEW_DESC v{};
            v.Format = df.view;
            v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            v.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(res.get(), &v, cpu(resourceHeap.get(), m_resInc, h.index));
        }
        if (d.undefinedNow) m_pendingInit.push_back(typed<TextureHandle>(h));  // RHI-041: home before its first use
        return typed<TextureHandle>(h);
    }
    // An empty submission, as rhiQueueSubmit with no lists: textures imported or
    // created undefined go home first, and the queue's fence is signalled.
    TimelineValue signalQueue(QueueType queue, void* semaphore) override {
        if (semaphore) return 0;  // Vulkan's only
        return submit(queue, {}, {}, {}, {});
    }
    // Every submission holds m_mutex exclusively while it executes.
    TimelineValue runQueueLocked(QueueType queue, void (*fn)(void*, void*), void* user) override {
        if (!validQueue(queue)) return 0;
        std::unique_lock lock(m_mutex);
        fn(m_queues[size_t(queue)].get(), user);
        return m_submitted[size_t(queue)];
    }
    uint32_t unretiredCount() const override {
        std::shared_lock lock(m_mutex);
        return uint32_t(m_graves.size());
    }
    TimelineValue submittedValue(QueueType queue) const override {
        if (!validQueue(queue)) return 0;
        std::shared_lock lock(m_mutex);
        return m_submitted[size_t(queue)];
    }
    // The device's own reason when it gives one (GetDeviceRemovedReason).
    uint32_t nativeFormat(Format f) const override { return uint32_t(toDxgi(f).resource); }
    // RHI-017: the removal's HRESULT and, with crash_evidence, DRED's
    // breadcrumbs and page fault. Read once (the device is gone; it does not
    // change).
    std::string lostReport() const override {
        if (!m_loss) return {};
        std::lock_guard lock(m_reportMutex);
        if (!m_report) m_report = dredReport();
        return *m_report;
    }
    std::string dredReport() const;
    void reportLost() override {
        checkRemoved();
        m_loss.mark("device lost (reported through rhiReportDeviceLost; the device gave no reason)");
    }

    // RHI-015: a render-target or depth view of one mip and layer, for a
    // clear. D3D12 reads a CPU descriptor when the command is recorded, so the
    // slot goes back at once (giveClearView).
    bool clearView(const TextureInfo& t, uint32_t mip, uint32_t layer, bool depth, uint32_t& slot,
                   D3D12_CPU_DESCRIPTOR_HANDLE& handle) {
        {
            std::unique_lock lock(m_mutex);
            slot = depth ? m_dsvSlots.take() : m_rtvSlots.take();
        }
        if (slot == UINT32_MAX) return false;
        const DxgiFormats df = toDxgi(t.format);
        const bool ms = descOf(t.resource).SampleDesc.Count > 1;
        if (depth) {
            D3D12_DEPTH_STENCIL_VIEW_DESC v{};
            v.Format = df.depth;
            if (ms) {
                v.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
                v.Texture2DMSArray = {layer, 1};
            } else {
                v.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
                v.Texture2DArray = {mip, layer, 1};
            }
            handle = dsvHandle(slot);
            device->CreateDepthStencilView(t.resource, &v, handle);
        } else {
            D3D12_RENDER_TARGET_VIEW_DESC v{};
            v.Format = df.view;
            if (ms) {
                v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
                v.Texture2DMSArray = {layer, 1};
            } else {
                v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
                v.Texture2DArray = {mip, layer, 1, 0};
            }
            handle = rtvHandle(slot);
            device->CreateRenderTargetView(t.resource, &v, handle);
        }
        return true;
    }
    void giveClearView(bool depth, uint32_t slot) {
        std::unique_lock lock(m_mutex);
        if (depth) m_dsvSlots.give(slot);
        else m_rtvSlots.give(slot);
    }
    void addInternal(MemoryKind k, uint64_t bytes) { m_internal[size_t(k)] += bytes; }  // RHI-057


    // From the driver: what it really supports.
    uint32_t formatSupport(Format f) const override {
        const DxgiFormats df = toDxgi(f);
        if (df.resource == DXGI_FORMAT_UNKNOWN) return 0;
        auto query = [&](DXGI_FORMAT x) {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT s{x, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE};
            if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &s, sizeof s))) s = {};
            return s;
        };
        // RHI-013: the counts with at least one quality level.
        auto msaa = [&](DXGI_FORMAT x) {
            uint32_t bits = 0;
            for (uint32_t n : {2u, 4u, 8u}) {
                D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS q{x, n, D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE, 0};
                if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &q, sizeof q)) &&
                    q.NumQualityLevels > 0)
                    bits |= msaaSupportBit(n);
            }
            return bits;
        };
        uint32_t out = 0;
        if (isDepth(f)) {
            if (query(df.depth).Support1 & D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL) out |= FormatSupport_DepthStencil | msaa(df.depth);
            if (query(df.view).Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE) out |= FormatSupport_Sampled;
            return out;
        }
        if (f == Format::R64Uint)  // atomics only
            return m_atomic64 ? uint32_t(FormatSupport_Storage | FormatSupport_StorageWrite) : 0u;
        const D3D12_FEATURE_DATA_FORMAT_SUPPORT s = query(df.view);
        // Sampled means read in shaders (as on Metal and Vulkan): integer
        // formats are loaded, never filtered, so D3D12 reports SHADER_LOAD
        // and not SHADER_SAMPLE for them (found by RHI-045's R32Uint ids).
        if (s.Support1 & (D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE | D3D12_FORMAT_SUPPORT1_SHADER_LOAD)) out |= FormatSupport_Sampled;
        if ((s.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) &&
            (s.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)) {
            out |= FormatSupport_StorageWrite;  // RHI-014: stores; loads need UAV_TYPED_LOAD too
            if (s.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) out |= FormatSupport_Storage;
        }
        if (s.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) out |= FormatSupport_RenderTarget;
        if (s.Support1 & D3D12_FORMAT_SUPPORT1_BLENDABLE) out |= FormatSupport_Blend;
        if ((s.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) && (s.Support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE))
            out |= msaa(df.view);  // RHI-013: a colour target only where it also resolves
        return out;
    }

    // ---- samplers ---------------------------------------------------------------

    Result<SamplerHandle> createSampler(const SamplerDesc& d) override {
        if (Message why = samplerProblem(d, m_caps.has(Feature::SamplerReduction)))  // RHI-066
            return std::unexpected(err(d.reduction != SamplerReduction::Average && !m_caps.has(Feature::SamplerReduction)
                                           ? ErrorCode::MissingCapability
                                           : ErrorCode::InvalidArgument,
                                       why));
        D3D12_SAMPLER_DESC s{};
        const bool lin = d.minMag == Filter::Linear, mipLin = d.mip == Filter::Linear;
        const bool aniso = d.maxAnisotropy > 1.0f, compare = d.compare != CompareOp::Default;
        const D3D12_FILTER_REDUCTION_TYPE reduction = compare ? D3D12_FILTER_REDUCTION_TYPE_COMPARISON
                                                      : d.reduction == SamplerReduction::Min ? D3D12_FILTER_REDUCTION_TYPE_MINIMUM
                                                      : d.reduction == SamplerReduction::Max ? D3D12_FILTER_REDUCTION_TYPE_MAXIMUM
                                                                                             : D3D12_FILTER_REDUCTION_TYPE_STANDARD;
        if (aniso)
            s.Filter = D3D12_ENCODE_ANISOTROPIC_FILTER(reduction);
        else
            s.Filter = D3D12_ENCODE_BASIC_FILTER(lin ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
                                                 lin ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
                                                 mipLin ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT, reduction);
        auto am = [](AddressMode a) {
            return a == AddressMode::Repeat          ? D3D12_TEXTURE_ADDRESS_MODE_WRAP
                   : a == AddressMode::Mirror        ? D3D12_TEXTURE_ADDRESS_MODE_MIRROR
                   : a == AddressMode::ClampToBorder ? D3D12_TEXTURE_ADDRESS_MODE_BORDER
                                                     : D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        };
        s.AddressU = am(d.address);
        s.AddressV = am(d.addressV);
        s.AddressW = am(d.addressW);
        const float alpha = d.border == BorderColor::TransparentBlack ? 0.0f : 1.0f;
        const float rgb = d.border == BorderColor::OpaqueWhite ? 1.0f : 0.0f;
        s.BorderColor[0] = s.BorderColor[1] = s.BorderColor[2] = rgb;
        s.BorderColor[3] = alpha;
        s.MaxAnisotropy = aniso ? UINT(std::min(d.maxAnisotropy, 16.0f)) : 1;
        static constexpr D3D12_COMPARISON_FUNC kCompare[] = {
            D3D12_COMPARISON_FUNC_NEVER,         D3D12_COMPARISON_FUNC_NEVER,     D3D12_COMPARISON_FUNC_LESS,
            D3D12_COMPARISON_FUNC_EQUAL,         D3D12_COMPARISON_FUNC_LESS_EQUAL, D3D12_COMPARISON_FUNC_GREATER,
            D3D12_COMPARISON_FUNC_NOT_EQUAL,     D3D12_COMPARISON_FUNC_GREATER_EQUAL, D3D12_COMPARISON_FUNC_ALWAYS};
        s.ComparisonFunc = kCompare[size_t(d.compare)];
        s.MipLODBias = d.lodBias;
        s.MinLOD = d.minLod;
        s.MaxLOD = d.maxLod >= 1000.0f ? D3D12_FLOAT32_MAX : d.maxLod;
        std::unique_lock lock(m_mutex);
        RawHandle h = m_samplers.acquire(true);
        if (h.index == kInvalidIndex) return std::unexpected(err(ErrorCode::OutOfDescriptors, "sampler heap full"));
        device->CreateSampler(&s, cpu(samplerHeap.get(), m_samplerInc, h.index));
        return typed<SamplerHandle>(h);
    }

    void destroy(SamplerHandle h) override {
        std::unique_lock lock(m_mutex);
        if (m_samplers.get(raw(h))) m_samplers.release(raw(h), m_submitted, m_epochs.stamp());
    }

    // ---- pipelines -----------------------------------------------------------------

    Result<PipelineHandle> createComputePipeline(const ComputePipelineDesc& d) override {
        if (d.compute.code.empty()) return std::unexpected(err(ErrorCode::InvalidArgument, "no DXIL"));
        if (Message why = common::float64Problem(common::dxilUsesFloat64(d.compute.code), m_caps.features))  // RHI-070
            return std::unexpected(err(ErrorCode::MissingCapability, why));
        // RHI-037: the size comes from the shader's PSV0; a desc that names one must agree.
        const auto shaderSize = common::dxilThreadGroup(d.compute.code);
        if (Message why = common::threadGroupProblem(d.threadsPerGroup, shaderSize))
            return std::unexpected(err(ErrorCode::InvalidArgument, why));
        if (!d.specialization.empty())
            return std::unexpected(err(ErrorCode::MissingCapability,
                                       "D3D12 has no specialisation constants (DXIL has none): compile a variant with "
                                       "the values instead (RHI_FEATURE_SPECIALIZATION_CONSTANTS)"));
        // RHI-039: a required wave size is guaranteed by a fixed hardware
        // width, or by the shader's own [WaveSize(N)].
        if (d.requiredSubgroupSize) {
            const auto stated = common::dxilWaveSize(d.compute.code);
            const bool fixed = m_caps.minSubgroupSize == m_caps.maxSubgroupSize &&
                               m_caps.minSubgroupSize == d.requiredSubgroupSize;
            if (!m_caps.has(Feature::SubgroupSizeControl) || !(fixed || stated == d.requiredSubgroupSize))
                return std::unexpected(err(ErrorCode::InvalidArgument,
                                           "required_subgroup_size: D3D12 guarantees a wave size only when the "
                                           "hardware's is fixed at it or the shader states it ([WaveSize(N)], SM "
                                           "6.6)"));
        }
        if (d.fullSubgroups) {
            const uint32_t width = d.requiredSubgroupSize ? d.requiredSubgroupSize : m_caps.maxSubgroupSize;
            const uint32_t x = d.threadsPerGroup[0] ? d.threadsPerGroup[0] : shaderSize ? (*shaderSize)[0] : 0;
            if (!x || !width || x % width)
                return std::unexpected(err(ErrorCode::InvalidArgument,
                                           "full_subgroups: the group's x size must be a multiple of the subgroup "
                                           "size (the required one, else max_subgroup_size)"));
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = rootSignature.get();
        pd.CS = {d.compute.code.data(), d.compute.code.size()};
        Com<ID3D12PipelineState> pso;
        auto* cache = static_cast<D3D12PipelineCache*>(d.cache);  // RHI-018
        std::wstring key;
        if (cache && cache->library) {
            key = PipelineKey().add("c", 1).shader(pd.CS).name(L'c');
            std::lock_guard lock(cache->mutex);
            if (cache->holds(key) &&
                FAILED(cache->library->LoadComputePipeline(key.c_str(), &pd, __uuidof(ID3D12PipelineState), pso.putVoid())))
                pso.reset();
        }
        if (!pso) {
            if (FAILED(device->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), pso.putVoid())))
                return std::unexpected(err(ErrorCode::InvalidArgument, "CreateComputePipelineState failed"));
            if (!key.empty()) {
                std::lock_guard lock(cache->mutex);
                cache->stored(key, pso.get());  // another thread may have stored it first
            }
        }
        name(pso.get(), d.debugName);
        return addPipeline({pso, false});
    }

    Result<PipelineHandle> createGraphicsPipeline(const GraphicsPipelineDesc& d) override;

    // ---- pipeline caches (RHI-018) -------------------------------------------------
    // A blob's identity: the adapter (vendor, device, subsystem, revision) and
    // its user-mode driver version.
    common::CacheIdentity cacheIdentity() const {
        DXGI_ADAPTER_DESC1 a{};
        LARGE_INTEGER umd{};
        if (m_adapter) {
            m_adapter->GetDesc1(&a);
            m_adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd);
        }
        return common::CacheIdentityBuilder()
            .value(a.VendorId)
            .value(a.DeviceId)
            .value(a.SubSysId)
            .value(a.Revision)
            .value(umd.QuadPart)
            .done();
    }
    Result<std::unique_ptr<PipelineCache>> createPipelineCache(std::span<const std::byte> blob) override {
        auto cache = std::make_unique<D3D12PipelineCache>();
        const auto payload = blob.empty() ? std::nullopt : common::unwrapCache(Backend::D3D12, cacheIdentity(), blob);
        std::span<const std::byte> library;
        if (payload && unpackLibrary(*payload, cache->names, library)) {
            cache->blob.assign(library.begin(), library.end());
            if (SUCCEEDED(device->CreatePipelineLibrary(cache->blob.data(), cache->blob.size(),
                                                        __uuidof(ID3D12PipelineLibrary1), cache->library.putVoid())))
                cache->setLoaded(true);
            else {  // refused by the driver (another driver, a damaged library): start empty
                cache->blob.clear();
                cache->names.clear();
            }
        } else {
            cache->names.clear();
        }
        if (!cache->library &&
            FAILED(device->CreatePipelineLibrary(nullptr, 0, __uuidof(ID3D12PipelineLibrary1), cache->library.putVoid())))
            cache->library.reset();  // no pipeline libraries on this driver: creation passes through
        return std::unique_ptr<PipelineCache>(std::move(cache));
    }
    Result<std::vector<std::byte>> pipelineCacheData(PipelineCache& base) override {
        auto& cache = static_cast<D3D12PipelineCache&>(base);
        std::vector<std::byte> library;
        std::set<std::wstring> names;
        if (cache.library) {
            std::lock_guard lock(cache.mutex);
            library.resize(cache.library->GetSerializedSize());
            if (!library.empty() && FAILED(cache.library->Serialize(library.data(), library.size())))
                return std::unexpected(err(ErrorCode::OutOfMemory, "ID3D12PipelineLibrary::Serialize failed"));
            names = cache.names;
        }
        return common::wrapCache(Backend::D3D12, cacheIdentity(), packLibrary(names, library));
    }

    Result<PipelineHandle> addPipeline(Pipeline p) {
        std::unique_lock lock(m_mutex);
        RawHandle h = m_pipelines.acquire(p);
        if (h.index == kInvalidIndex) {
            bury(p.pso);
            return std::unexpected(err(ErrorCode::OutOfMemory, "pipeline table full"));
        }
        return typed<PipelineHandle>(h);
    }

    void destroy(PipelineHandle h) override {
        std::unique_lock lock(m_mutex);
        if (const Pipeline* p = m_pipelines.get(raw(h))) {
            bury(p->pso);
            m_pipelines.release(raw(h), m_submitted, m_epochs.stamp());
        }
    }

    bool pipeline(PipelineHandle h, Pipeline& out) {
        const Pipeline* p = m_pipelines.get(raw(h));
        if (p) out = *p;
        return p != nullptr;
    }
    // RHI-025: the pipeline in place, with no COM reference taken: copying a
    // Pipeline is an AddRef and a Release per bind. Safe while a list records:
    // the slot is not cleared until every list recording at its destroy has
    // ended (DR-0023), and slots never move (handle_pool.h).
    const Pipeline* pipelineRef(PipelineHandle h) const { return m_pipelines.get(raw(h)); }

    // ---- timestamps --------------------------------------------------------------------

    Result<TimestampHeapHandle> createTimestampHeap(uint32_t count) override {
        if (count == 0) return std::unexpected(err(ErrorCode::InvalidArgument, "a timestamp heap needs slots"));
        TimestampPool t{};
        t.count = count;
        if (m_timestampFrequency) {
            D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, count, 0};
            if (FAILED(device->CreateQueryHeap(&qd, __uuidof(ID3D12QueryHeap), t.heap.putVoid())))
                return std::unexpected(err(ErrorCode::OutOfMemory, "CreateQueryHeap failed"));
            D3D12_RESOURCE_DESC1 rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            rd.Width = uint64_t(count) * 8;
            rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
            rd.SampleDesc.Count = 1;
            rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_READBACK;
            for (int q = 0; q < 2; ++q) {
                if (FAILED(device->CreateCommittedResource3(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                            D3D12_BARRIER_LAYOUT_UNDEFINED, nullptr, nullptr, 0, nullptr,
                                                            __uuidof(ID3D12Resource), t.readback[q].putVoid())))
                    return std::unexpected(err(ErrorCode::OutOfMemory, "timestamp readback buffer refused"));
                void* p = nullptr;
                if (FAILED(t.readback[q]->Map(0, nullptr, &p)))  // RHI-058
                    return std::unexpected(err(ErrorCode::OutOfMemory, "Map failed for a timestamp readback buffer"));
                t.ticks[q] = static_cast<const uint64_t*>(p);
            }
            t.writer = std::make_shared<uint8_t[]>(count);
            m_internal[2] += 2 * common::alignUp(uint64_t(count) * 8, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);  // RHI-057
        }
        std::unique_lock lock(m_mutex);
        RawHandle h = m_timestampPools.acquire(t);
        if (h.index == kInvalidIndex) return std::unexpected(err(ErrorCode::OutOfMemory, "timestamp heap table full"));
        return typed<TimestampHeapHandle>(h);
    }
    void destroy(TimestampHeapHandle h) override {
        std::unique_lock lock(m_mutex);
        if (const TimestampPool* t = m_timestampPools.get(raw(h))) {
            if (t->readback[0])
                m_internal[2] -= 2 * common::alignUp(uint64_t(t->count) * 8, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);
            bury(t->heap, t->readback[0], t->readback[1]);
            m_timestampPools.release(raw(h), m_submitted, m_epochs.stamp());
        }
    }
    // ---- queries (RHI-020) ----------------------------------------------------------
    Result<QueryHeapHandle> createQueryHeap(QueryType type, uint32_t count) override {
        if (count == 0) return std::unexpected(err(ErrorCode::InvalidArgument, "a query heap needs queries"));
        QueryPool q{};
        q.count = count;
        q.type = type;
        const bool stats = type == QueryType::PipelineStatistics;
        D3D12_QUERY_HEAP_DESC qd{stats ? D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS : D3D12_QUERY_HEAP_TYPE_OCCLUSION, count, 0};
        if (FAILED(device->CreateQueryHeap(&qd, __uuidof(ID3D12QueryHeap), q.heap.putVoid())))
            return std::unexpected(err(ErrorCode::OutOfMemory, "CreateQueryHeap failed"));
        const uint64_t bytes = uint64_t(count) * 8 * (stats ? kD3D12StatisticsWords : 1);
        D3D12_RESOURCE_DESC1 rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = bytes;
        rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        for (int k = 0; k < 2; ++k) {
            void* p = nullptr;
            if (FAILED(device->CreateCommittedResource3(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_BARRIER_LAYOUT_UNDEFINED,
                                                        nullptr, nullptr, 0, nullptr, __uuidof(ID3D12Resource),
                                                        q.readback[k].putVoid())) ||
                FAILED(q.readback[k]->Map(0, nullptr, &p)))
                return std::unexpected(err(ErrorCode::OutOfMemory, "query readback buffer refused"));
            q.data[k] = static_cast<const uint64_t*>(p);
        }
        q.writer = std::make_shared<uint8_t[]>(count);
        std::unique_lock lock(m_mutex);
        RawHandle h = m_queryPools.acquire(q);
        if (h.index == kInvalidIndex) {
            bury(q.heap, q.readback[0], q.readback[1]);
            return std::unexpected(err(ErrorCode::OutOfMemory, "query heap table full"));
        }
        m_internal[2] += 2 * common::alignUp(bytes, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);  // RHI-057
        return typed<QueryHeapHandle>(h);
    }
    void destroy(QueryHeapHandle h) override {
        std::unique_lock lock(m_mutex);
        if (const QueryPool* q = m_queryPools.get(raw(h))) {
            const uint64_t bytes = uint64_t(q->count) * 8 * (q->type == QueryType::PipelineStatistics ? kD3D12StatisticsWords : 1);
            m_internal[2] -= 2 * common::alignUp(bytes, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);
            bury(q->heap, q->readback[0], q->readback[1]);
            m_queryPools.release(raw(h), m_submitted, m_epochs.stamp());
        }
    }
    QueryPool queryPool(QueryHeapHandle h) {
        const QueryPool* q = m_queryPools.get(raw(h));
        return q ? *q : QueryPool{};
    }
    bool readQueries(QueryHeapHandle h, uint32_t first, uint32_t count, uint64_t* results) override {
        std::shared_lock lock(m_mutex);
        const QueryPool q = queryPool(h);
        if (!q.count || !rangeInside(first, count, q.count)) return false;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t n = first + i;
            const uint64_t* src = q.data[q.writer[n]];
            if (q.type != QueryType::PipelineStatistics) {
                results[i] = src[n];
                continue;
            }
            D3D12_QUERY_DATA_PIPELINE_STATISTICS d;
            std::memcpy(&d, src + size_t(n) * kD3D12StatisticsWords, sizeof d);
            uint64_t* out = results + size_t(i) * kStatisticsWords;
            out[0] = d.IAVertices;
            out[1] = d.IAPrimitives;
            out[2] = d.VSInvocations;
            out[3] = d.CPrimitives;
            out[4] = d.PSInvocations;
            out[5] = d.CSInvocations;
        }
        return true;
    }

    TimestampPool timestampPool(TimestampHeapHandle h) {
        const TimestampPool* t = m_timestampPools.get(raw(h));
        return t ? *t : TimestampPool{};
    }
    // Resolved by the writing list on the GPU; valid once it completed.
    bool readTimestamps(TimestampHeapHandle h, uint32_t first, uint32_t count, uint64_t* ticks) override {
        // RHI-043: a device-level lookup (not inside a list, so no epoch):
        // reclamation, which needs this lock exclusively, cannot clear the
        // payload while it is read.
        std::shared_lock lock(m_mutex);
        const TimestampPool t = timestampPool(h);
        if (!t.count || !rangeInside(first, count, t.count)) return false;
        if (count == 0) return true;  // RHI-058: nothing to read (ticks may be null)
        if (!t.ticks[0])
            std::fill(ticks, ticks + count, 0);
        else
            for (uint32_t i = 0; i < count; ++i) ticks[i] = t.ticks[t.writer[first + i]][first + i];
        return true;
    }
    uint64_t timestampFrequency() const override { return m_timestampFrequency; }


    // ---- submission -------------------------------------------------------------------

    CommandList* beginCommandList(QueueType queue) override {
        if (!validQueue(queue)) return nullptr;  // RHI-061
        std::unique_lock lock(m_mutex);
        return beginLocked(queue);
    }
    // RHI-043: back to the pool unrun. Closed first: Reset (at the next begin)
    // takes a closed list.
    void discard(CommandList* l) override {
        std::unique_lock lock(m_mutex);
        auto* cl = static_cast<D3D12CommandList*>(l);
        cl->abandon();
        cl->retireAfter = {};
        m_epochs.end(cl->epoch);
        m_freeLists.push_back(cl);
    }
    // beginCommandList with m_mutex held exclusively.
    D3D12CommandList* beginLocked(QueueType queue) {
        collect();
        D3D12CommandList* cl = nullptr;
        for (size_t i = 0; i < m_freeLists.size(); ++i) {
            D3D12CommandList* c = m_freeLists[i];
            if (c->queue() != queue) continue;
            bool done = true;
            for (uint32_t q = 0; q < kQueueTypeCount; ++q) done = done && c->retireAfter[q] <= completed(QueueType(q));
            if (done) {
                cl = c;
                m_freeLists.erase(m_freeLists.begin() + ptrdiff_t(i));
                break;
            }
        }
        if (!cl) {
            m_lists.push_back(std::make_unique<D3D12CommandList>(*this, queue));
            cl = m_lists.back().get();
            if (!cl->ok()) {  // RHI-058: refused, not fatal; nothing of it kept
                m_lists.pop_back();
                return nullptr;
            }
        }
        if (!cl->begin()) {  // RHI-058: back to the pool, unbegun
            m_freeLists.push_back(cl);
            return nullptr;
        }
        cl->epoch = m_epochs.begin();
        return cl;
    }

    TimelineValue submit(QueueType queue, std::span<CommandList* const> lists, std::span<const QueueWait> waits,
                         std::span<const TimelinePoint> sharedWaits, std::span<const TimelinePoint> sharedSignals) override {
        if (!validQueue(queue)) return 0;  // RHI-061
        for (const QueueWait& w : waits)
            if (!validQueue(w.queue)) return 0;
        std::unique_lock lock(m_mutex);
        // RHI-041: new textures go home first, on the graphics queue, in the
        // same hold of the lock (so none is destroyed in between); other
        // queues wait for that on the GPU while it is unfinished.
        if (!m_pendingInit.empty() && !m_loss) {
            // RHI-058: no list to make now: tried again at the next submission.
            if (D3D12CommandList* init = beginLocked(QueueType::Graphics)) {
                init->initialise(m_pendingInit);
                m_pendingInit.clear();
                CommandList* l[] = {init};
                m_initValue = submitLocked(QueueType::Graphics, l, {}, {}, {});
            }
        }
        if (queue == QueueType::Graphics || m_initValue <= completed(QueueType::Graphics))
            return submitLocked(queue, lists, waits, sharedWaits, sharedSignals);
        // The caller's waits plus the initialisation's, on the stack when few
        // (RHI-025: a submit allocates nothing in the common case).
        QueueWait local[8];
        std::vector<QueueWait> many;
        std::span<const QueueWait> all;
        if (waits.size() < std::size(local)) {
            std::copy(waits.begin(), waits.end(), local);
            local[waits.size()] = {QueueType::Graphics, m_initValue};
            all = {local, waits.size() + 1};
        } else {
            many.assign(waits.begin(), waits.end());
            many.push_back({QueueType::Graphics, m_initValue});
            all = many;
        }
        return submitLocked(queue, lists, all, sharedWaits, sharedSignals);
    }

    // submit with m_mutex held exclusively.
    TimelineValue submitLocked(QueueType queue, std::span<CommandList* const> lists, std::span<const QueueWait> waits,
                               std::span<const TimelinePoint> sharedWaits, std::span<const TimelinePoint> sharedSignals) {
        collect();
        const size_t q = size_t(queue);
        std::vector<ID3D12CommandList*>& native = m_submitNative;  // RHI-025: reused under m_mutex
        native.clear();
        for (CommandList* l : lists) {
            ID3D12CommandList* n = static_cast<D3D12CommandList*>(l)->finish(lists.size() == 1);
            if (!n) m_loss.mark("device lost: ID3D12GraphicsCommandList::Close failed (out of memory while recording)");
            native.push_back(n);
        }
        if (m_loss) {  // RHI-032: nothing is submitted to a lost device
            for (CommandList* l : lists) {
                static_cast<D3D12CommandList*>(l)->retireAfter = {};
                m_epochs.end(static_cast<D3D12CommandList*>(l)->epoch);  // RHI-042: never runs
                m_freeLists.push_back(static_cast<D3D12CommandList*>(l));
            }
            return 0;
        }
        // GPU-side waits (RHI-004). Work on one queue is already ordered: an
        // ExecuteCommandLists completes before the next starts.
        // RHI-058: a refused wait or signal would leave the timeline short of
        // its value, and every CPU wait on it hanging: the device is lost.
        // RHI-059 (review 2026-10-17): and a list whose dependency was not
        // queued must not run without it. Every wait is attempted; if any
        // was refused, nothing executes and the submission is a lost one.
        bool waited = true;
        for (const QueueWait& w : waits)
            if (w.value && FAILED(m_queues[q]->Wait(m_fences[size_t(w.queue)].get(), w.value))) waited = false;
        for (const TimelinePoint& p : sharedWaits)  // RHI-039: other devices and processes
            if (FAILED(m_queues[q]->Wait(static_cast<D3D12SharedTimeline*>(p.timeline)->fence.get(), p.value)))
                waited = false;
        if (!waited) {
            m_loss.mark("device lost: ID3D12CommandQueue::Wait failed; the lists that depended on it did not run");
            for (CommandList* l : lists) {
                static_cast<D3D12CommandList*>(l)->retireAfter = {};
                m_epochs.end(static_cast<D3D12CommandList*>(l)->epoch);  // RHI-042: never runs
                m_freeLists.push_back(static_cast<D3D12CommandList*>(l));
            }
            return 0;
        }
        if (!native.empty()) m_queues[q]->ExecuteCommandLists(u32(native.size()), native.data());
        const TimelineValue value = ++m_submitted[q];
        if (FAILED(m_queues[q]->Signal(m_fences[q].get(), value)))
            m_loss.mark("device lost: ID3D12CommandQueue::Signal failed");
        for (const TimelinePoint& p : sharedSignals)
            m_queues[q]->Signal(static_cast<D3D12SharedTimeline*>(p.timeline)->fence.get(), p.value);
        checkRemoved();
        for (CommandList* l : lists) {
            auto* cl = static_cast<D3D12CommandList*>(l);
            cl->retireAfter = {};
            cl->retireAfter[q] = value;
            // RHI-042: it stops recording now that its submission is counted,
            // so what was destroyed while it recorded retires after `value`.
            m_epochs.end(cl->epoch);
            m_freeLists.push_back(cl);
        }
        drainMessages();
        return value;
    }

    TimelineValue completedValue(QueueType queue) const override { return validQueue(queue) ? completed(queue) : 0; }

    // Blocking waits hold no lock (RHI-007): a null event blocks until done.
    // A removed device's fences read UINT64_MAX, so no wait hangs (RHI-032).
    void wait(QueueType queue, TimelineValue value) override {
        if (!validQueue(queue)) return;  // RHI-061
        if (m_loss) return;
        if (completed(queue) < value) {
            const HRESULT hr = m_fences[size_t(queue)]->SetEventOnCompletion(value, nullptr);
            if (FAILED(hr) || completed(queue) == UINT64_MAX) checkRemoved();
            if (m_loss) return;
        }
        std::unique_lock lock(m_mutex);
        collect();
        drainMessages();
    }

    void waitIdle() override {
        QueueValues target;
        {
            std::shared_lock lock(m_mutex);
            target = m_submitted;
        }
        for (uint32_t q = 0; q < kQueueTypeCount; ++q) wait(QueueType(q), target[q]);
    }

    std::optional<Error> lost() const override { return m_loss.get(); }
    // RHI-019c: DXGI's segments (local: VRAM, non-local: system memory).
    Result<MemoryBudget> memoryBudget() const override {
        if (!m_adapter) return std::unexpected(err(ErrorCode::MissingCapability, "no IDXGIAdapter3 for a memory budget"));
        DXGI_QUERY_VIDEO_MEMORY_INFO local{}, nonlocal{};
        if (FAILED(m_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)) ||
            FAILED(m_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonlocal)))
            return std::unexpected(err(ErrorCode::MissingCapability, "QueryVideoMemoryInfo failed"));
        D3D12_FEATURE_DATA_ARCHITECTURE a{};
        device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &a, sizeof a);
        MemoryBudget b;
        b.unified = a.UMA;
        b.localBudget = local.Budget;
        b.localUsage = local.CurrentUsage;
        b.nonlocalBudget = nonlocal.Budget;
        b.nonlocalUsage = nonlocal.CurrentUsage;
        return b;
    }
    MemoryStats memoryStats() const override {
        MemoryStats out;
        auto add = [&](MemoryStats::Kind& k, const common::PoolStats& p) {
            k.blockBytes += p.blockBytes;
            k.usedBytes += p.usedBytes;
            k.blocks += p.blocks;
            k.resources += p.allocations;
        };
        for (size_t k = 0; k < 3; ++k) add(out.kinds[k], m_bufferPools[k]->stats());
        add(out.kinds[0], m_targetHeaps->stats());
        add(out.kinds[0], m_textureHeaps->stats());
        add(out.kinds[0], m_msaaHeaps->stats());
        // RHI-040: an arena is one range of a heap; count its buffers instead.
        for (size_t k = 0; k < 3; ++k) {
            for (const auto& a : m_arenas[k]) {
                const common::PoolStats p = a->stats();
                out.kinds[k].usedBytes = out.kinds[k].usedBytes - p.blockBytes + p.usedBytes;
                out.kinds[k].resources = out.kinds[k].resources - p.blocks + p.allocations;
            }
            out.kinds[k].alignmentLossBytes = m_alignmentLoss[k].load();
            out.kinds[k].internalBytes = m_internal[k].load();  // RHI-057
            out.kinds[k].blockBytes += m_callerBlockStats.bytes[k].load();  // RHI-019a
            out.kinds[k].blocks += m_callerBlockStats.blocks[k].load();
        }
        return out;
    }
    // The real thing: the device is removed, and every API after it behaves
    // as after a GPU fault.
    void simulateLoss() override {
        m_loss.mark("device lost (simulated by rhiSimulateDeviceLoss: ID3D12Device5::RemoveDevice)");
        device->RemoveDevice();
    }
    // Records the removal reason once the device reports one.
    void checkRemoved() {
        if (const HRESULT hr = device->GetDeviceRemovedReason(); FAILED(hr)) m_loss.mark(removedReason(hr));
    }
    void markLost(HRESULT hr) { m_loss.mark(removedReason(hr)); }

    ID3D12CommandQueue* queue(QueueType q) const { return m_queues[size_t(q)].get(); }

private:
    explicit D3D12Device(const BackendOptions& options) : m_options(options) {
        // RHI-057: before init() makes the descriptor heaps.
        m_resourceSlots = m_options.resources(kMaxResources);
        m_resources.setCapacity(m_resourceSlots);
        m_resources.setAllocator(&m_options.cpu);  // RHI-019c
        m_pipelines.setAllocator(&m_options.cpu);
        m_samplers.setAllocator(&m_options.cpu);
        m_timestampPools.setAllocator(&m_options.cpu);
        m_queryPools.setAllocator(&m_options.cpu);
        m_blocks.setAllocator(&m_options.cpu);
    }

    std::optional<Error> init() {
        const std::string v = env("RHI_D3D12_VALIDATION");
        const bool validate = !v.empty() && v != "0";
        const bool gpuBased = v == "gpu";
        if (validate) {
            Com<ID3D12Debug1> debug;
            if (FAILED(D3D12GetDebugInterface(__uuidof(ID3D12Debug1), debug.putVoid())))
                return err(ErrorCode::MissingCapability, "the D3D12 debug layer is not installed (Graphics Tools)");
            debug->EnableDebugLayer();
            if (gpuBased) debug->SetEnableGPUBasedValidation(TRUE);
        }
        // RHI-017: DRED records what the GPU was doing, for a loss's report.
        // Process-wide settings, taken by the devices created after them.
        if (m_options.crashEvidence && !s_dredOn.load()) {
            Com<ID3D12DeviceRemovedExtendedDataSettings1> dred;
            if (SUCCEEDED(D3D12GetDebugInterface(__uuidof(ID3D12DeviceRemovedExtendedDataSettings1), dred.putVoid()))) {
                dred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                dred->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                s_dredOn = true;  // for the rest of the process (rhi.h: crash_evidence)
            }
        }
        m_dred = s_dredOn.load();  // on for every device after the first that asked
        if (FAILED(CreateDXGIFactory2(validate ? DXGI_CREATE_FACTORY_DEBUG : 0, __uuidof(IDXGIFactory4),
                                      factory.putVoid())))
            return err(ErrorCode::MissingCapability, "CreateDXGIFactory2 failed");

        Com<ID3D12Device> base;
        if (env("RHI_D3D12_ADAPTER") == "warp") {
            Com<IDXGIAdapter> warp;
            if (FAILED(factory->EnumWarpAdapter(__uuidof(IDXGIAdapter), warp.putVoid())) ||
                FAILED(D3D12CreateDevice(warp.get(), D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), base.putVoid())) ||
                !meetsFloor(base.get()))
                return err(ErrorCode::MissingCapability, "WARP (RHI_D3D12_ADAPTER=warp) is below the tier-2 floor");
            m_adapter = warp.as<IDXGIAdapter3>();  // RHI-019c
        } else {
            // The first hardware adapter at the floor, high-performance first.
            Com<IDXGIFactory6> f6 = factory.as<IDXGIFactory6>();
            for (UINT i = 0;; ++i) {
                Com<IDXGIAdapter1> ad;
                HRESULT hr = f6 ? f6->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                                  __uuidof(IDXGIAdapter1), ad.putVoid())
                                : factory->EnumAdapters1(i, ad.put());
                if (hr == DXGI_ERROR_NOT_FOUND) break;
                if (FAILED(hr)) continue;
                DXGI_ADAPTER_DESC1 desc{};
                ad->GetDesc1(&desc);
                if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;  // never a silent software fallback
                Com<ID3D12Device> d;
                if (SUCCEEDED(D3D12CreateDevice(ad.get(), D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), d.putVoid())) &&
                    meetsFloor(d.get())) {
                    base = d;
                    m_adapter = ad.as<IDXGIAdapter3>();  // RHI-019c: its memory budget
                    break;
                }
            }
            if (!base)
                return err(ErrorCode::MissingCapability,
                           "no D3D12 GPU with feature level 12_0, resource binding tier 3, Shader Model 6.6 and "
                           "Enhanced Barriers (DR-0014); RHI_D3D12_ADAPTER=warp selects WARP");
        }
        device = base.as<ID3D12Device10>();
        if (!device) return err(ErrorCode::MissingCapability, "ID3D12Device10 is missing (Enhanced Barriers' API)");

        if (validate) {
            Com<ID3D12InfoQueue> info = device.as<ID3D12InfoQueue>();
            m_info = info;
            if (info) {
                info->SetMessageCountLimit(4096);
                // Messages muted: a performance hint the library cannot
                // act on: no clear value was given at creation (the clear
                // colour is the caller's, per pass, and only known then).
                // And id 1356, "command lists that have recorded only Barrier
                // commands ... should use ... SYNC_NONE", by its own words "an
                // optimization hint": followed where it is legal (a
                // barrier-only list submitted alone), but in a batch the
                // barriers must keep their sync (RHI-043).
                D3D12_MESSAGE_ID muted[] = {D3D12_MESSAGE_ID_CLEARRENDERTARGETVIEW_MISMATCHINGCLEARVALUE,
                                            D3D12_MESSAGE_ID_CLEARDEPTHSTENCILVIEW_MISMATCHINGCLEARVALUE,
                                            D3D12_MESSAGE_ID(1356)};
                D3D12_INFO_QUEUE_FILTER filter{};
                filter.DenyList.NumIDs = UINT(std::size(muted));
                filter.DenyList.pIDList = muted;
                info->AddStorageFilterEntries(&filter);
                info->AddRetrievalFilterEntries(&filter);
            }
            m_info1 = device.as<ID3D12InfoQueue1>();
            if (m_info1)
                m_info1->RegisterMessageCallback(onD3D12Message, D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr,
                                                 &m_callbackCookie);
        }

        static const D3D12_COMMAND_LIST_TYPE types[kQueueTypeCount] = {
            D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_TYPE_COMPUTE, D3D12_COMMAND_LIST_TYPE_COPY};
        for (uint32_t q = 0; q < kQueueTypeCount; ++q) {
            D3D12_COMMAND_QUEUE_DESC qd{};
            qd.Type = types[q];
            if (FAILED(device->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), m_queues[q].putVoid())) ||
                FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), m_fences[q].putVoid())))
                return err(ErrorCode::MissingCapability, "creating the D3D12 queues failed");
            static const char* const queueNames[] = {"librhi graphics queue", "librhi compute queue", "librhi copy queue"};
            name(m_queues[q].get(), queueNames[q]);  // RHI-017: what DRED's breadcrumbs call it
        }
        if (auto e = createHeaps()) return e;
        if (auto e = createRootSignature()) return e;

        D3D12_FEATURE_DATA_ARCHITECTURE1 arch{};
        device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE1, &arch, sizeof arch);
        D3D12_FEATURE_DATA_D3D12_OPTIONS1 o1{};
        device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &o1, sizeof o1);
        // Whether this adapter allows a UAV in CPU-visible memory (a custom
        // heap with the upload or readback heap's properties): probed once.
        for (MemoryKind kind : {MemoryKind::Upload, MemoryKind::Readback}) {
            D3D12_RESOURCE_DESC1 rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            rd.Width = 256;
            rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
            rd.SampleDesc.Count = 1;
            rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            D3D12_HEAP_PROPERTIES hp = customHeap(
                device.get(), kind == MemoryKind::Upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_READBACK);
            Com<ID3D12Resource> probe;
            m_cpuUav[size_t(kind)] = SUCCEEDED(device->CreateCommittedResource3(
                &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_BARRIER_LAYOUT_UNDEFINED, nullptr, nullptr, 0, nullptr,
                __uuidof(ID3D12Resource), probe.putVoid()));
        }
        // RHI-033: the blocks behind buffers and textures, made on demand.
        for (size_t k = 0; k < 3; ++k) {
            const MemoryKind kind = MemoryKind(k);
            m_bufferPools[k] = std::make_unique<BufferPool>(
                kind == MemoryKind::DeviceLocal ? m_options.deviceBlockBytes : m_options.hostBlockBytes,
                [this, kind](uint64_t bytes) { return createBufferBlock(bytes, kind); }, [](DxBufferBlock&) {});
            m_arenaBytes = envBytes("RHI_D3D12_ARENA_BYTES", kArenaBytes);
            m_arenaMaxBuffer = std::min(envBytes("RHI_D3D12_ARENA_MAX_BUFFER", kArenaMaxBuffer), m_arenaBytes / 2);
            for (size_t w = 0; w < 3; ++w)  // RHI-040: one per writing queue
                m_arenas[k][w] = std::make_unique<ArenaPool>(
                    m_arenaBytes, [this, kind](uint64_t bytes) { return createArena(bytes, kind); },
                    [](DxArena& a) {
                        a.resource = {};
                        a.heap->free(a.range);
                    });
        }
        // RHI-040: tight alignment where the application ships a runtime that
        // has it; RHI_D3D12_TIGHT_ALIGNMENT=0 forces arenas (to test both).
        {
            TightAlignmentData t{};
            m_tight = SUCCEEDED(device->CheckFeatureSupport(kFeatureTightAlignment, &t, sizeof t)) &&
                      t.supportTier >= 1 && env("RHI_D3D12_TIGHT_ALIGNMENT") != "0";
            m_caps.minBufferGranularity = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
            if (m_tight) {
                D3D12_RESOURCE_DESC1 rd = bufferDesc(16, MemoryKind::DeviceLocal);
                rd.Flags |= kUseTightAlignment;
                m_caps.minBufferGranularity =
                    std::max<uint64_t>(allocationInfo(device.get(), rd).Alignment, 8);
            }
        }
        auto heaps = [this](D3D12_HEAP_FLAGS flags, uint64_t alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT) {
            return std::make_unique<HeapPool>(
                m_options.deviceBlockBytes,
                [this, flags, alignment](uint64_t bytes) -> std::optional<DxHeapBlock> {
                    D3D12_HEAP_DESC hd{};
                    hd.SizeInBytes = common::alignUp(bytes, alignment);
                    hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
                    hd.Alignment = alignment;
                    hd.Flags = flags;
                    DxHeapBlock b;
                    if (FAILED(device->CreateHeap(&hd, __uuidof(ID3D12Heap), b.heap.putVoid()))) return std::nullopt;
                    return b;
                },
                [](DxHeapBlock&) {});
        };
        m_targetHeaps = heaps(D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES);
        m_textureHeaps = heaps(D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES);
        // RHI-013: multisampled targets need heaps aligned to 4 MB.
        m_msaaHeaps = heaps(D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES, D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT);
        m_caps.maxResourceDescriptors = m_resourceSlots;  // RHI-057: set in the constructor
        m_caps.maxSamplerDescriptors = kMaxSamplers;
        m_caps.maxStorageBufferRange = kMaxRawViewBytes;
        m_caps.unifiedMemory = arch.UMA;
        if (o1.WaveOps) m_caps.features |= uint32_t(Feature::WaveOps);
        // RHI-039 (DR-0021). No specialisation constants: DXIL has none (Slang
        // lowers them to a constant buffer the RHI does not bind), so the
        // feature is not claimed and pipelines with them are refused. Waves:
        // a required size is guaranteed where the hardware's width is fixed,
        // or where the shader states it ([WaveSize(N)], SM 6.6, read from its
        // PSV0). Upload and readback heaps are coherent.
        m_caps.minSubgroupSize = o1.WaveLaneCountMin;
        m_caps.maxSubgroupSize = o1.WaveLaneCountMax;
        {
            D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_6};
            const bool sm66 = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof sm)) &&
                              sm.HighestShaderModel >= D3D_SHADER_MODEL_6_6;
            if (o1.WaveOps && (o1.WaveLaneCountMin == o1.WaveLaneCountMax || sm66))
                m_caps.features |= uint32_t(Feature::SubgroupSizeControl);
        }
        m_caps.maxSharedMemoryBytes = D3D12_CS_TGSM_REGISTER_COUNT * 4;  // 32 KB, every D3D12 device
        {  // RHI-011: wireframe and depth clamping (no depth clip) on every D3D12 device;
           // conservative rasterisation from tier 1.
            m_caps.features |= uint32_t(Feature::Wireframe) | uint32_t(Feature::DepthClamp) |
                               uint32_t(Feature::SampleMask) |       // RHI-013
                               uint32_t(Feature::PipelineStatistics);  // RHI-020: core D3D12
            D3D12_FEATURE_DATA_D3D12_OPTIONS o0{};
            if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o0, sizeof o0)) &&
                o0.ConservativeRasterizationTier != D3D12_CONSERVATIVE_RASTERIZATION_TIER_NOT_SUPPORTED)
                m_caps.features |= uint32_t(Feature::ConservativeRaster);
            m_caps.features |= uint32_t(Feature::DepthResolve);  // RHI-068: ResolveSubresourceRegion, MIN and MAX
            m_caps.features |= uint32_t(Feature::DualSourceBlend);  // RHI-069: core since D3D11
            if (o0.DoublePrecisionFloatShaderOps) m_caps.features |= uint32_t(Feature::ShaderFloat64);  // RHI-070
            // RHI-066: min/max filtering comes with tiled resources tier 2.
            if (o0.TiledResourcesTier >= D3D12_TILED_RESOURCES_TIER_2) m_caps.features |= uint32_t(Feature::SamplerReduction);
        }
        m_caps.hostCoherent = true;
        m_caps.features |= uint32_t(Feature::ExternalMemory) | uint32_t(Feature::ExternalTimeline);
        // Feature::Atomic64: 64-bit integers, 64-bit atomics on typed textures
        // (R32G32_UINT) and on resources reached through the descriptor heap.
        D3D12_FEATURE_DATA_D3D12_OPTIONS9 o9{};
        D3D12_FEATURE_DATA_D3D12_OPTIONS11 o11{};
        device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS9, &o9, sizeof o9);
        device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS11, &o11, sizeof o11);
        m_atomic64 = o1.Int64ShaderOps && o9.AtomicInt64OnTypedResourceSupported &&
                     o11.AtomicInt64OnDescriptorHeapResourceSupported;
        if (m_atomic64) m_caps.features |= uint32_t(Feature::Atomic64);
        if (m_meshShaders) m_caps.features |= uint32_t(Feature::MeshShaders);
        // RHI-022: inline ray queries are DXR tier 1.1.
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5{};
        m_rayQuery = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof o5)) &&
                     o5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1;
        if (m_rayQuery) m_caps.features |= uint32_t(Feature::RayQuery);
        UINT64 freq = 0;
        if (SUCCEEDED(m_queues[0]->GetTimestampFrequency(&freq)) && freq) {
            m_timestampFrequency = freq;
            m_caps.features |= uint32_t(Feature::Timestamps);
        }
        if (m_dred) m_caps.features |= uint32_t(Feature::CrashEvidence);  // RHI-017
        return std::nullopt;
    }

    static bool meetsFloor(ID3D12Device* d) {
        D3D12_FEATURE_DATA_D3D12_OPTIONS o{};
        D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_6};
        D3D12_FEATURE_DATA_D3D12_OPTIONS12 o12{};
        if (FAILED(d->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof o)) ||
            FAILED(d->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof sm)) ||
            FAILED(d->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &o12, sizeof o12)))
            return false;
        return o.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_3 && sm.HighestShaderModel >= D3D_SHADER_MODEL_6_6 &&
               o12.EnhancedBarriersSupported;
    }

    std::optional<Error> createHeaps() {
        auto heap = [&](D3D12_DESCRIPTOR_HEAP_TYPE type, uint32_t n, bool visible, Com<ID3D12DescriptorHeap>& out) {
            D3D12_DESCRIPTOR_HEAP_DESC hd{type, n,
                                          visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
                                                  : D3D12_DESCRIPTOR_HEAP_FLAG_NONE,
                                          0};
            return SUCCEEDED(device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), out.putVoid()));
        };
        if (common::injectFailure("device.native") ||  // RHI-058
            !heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, m_resourceSlots, true, resourceHeap) ||
            !heap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, kMaxSamplers, true, samplerHeap) ||
            !heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kMaxRtvs, false, rtvHeap) ||
            !heap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, kMaxDsvs, false, dsvHeap))
            return err(ErrorCode::OutOfMemory, "the D3D12 descriptor heaps were refused");
        m_resInc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        m_samplerInc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        // RHI-057: the shader-visible heaps, in GPU-visible memory (the
        // render-target and depth heaps are CPU-only and not counted).
        m_internal[0] += uint64_t(m_resourceSlots) * m_resInc + uint64_t(kMaxSamplers) * m_samplerInc;
        m_rtvInc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        m_dsvInc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
        m_rtvSlots.init(kMaxRtvs);
        m_dsvSlots.init(kMaxDsvs);
        return std::nullopt;
    }

    std::optional<Error> createRootSignature() {
        D3D12_ROOT_PARAMETER1 p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p.Constants = {0, 0, kRootWords};
        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs{};
        rs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        rs.Desc_1_1.NumParameters = 1;
        rs.Desc_1_1.pParameters = &p;
        rs.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
                            D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;
        Com<ID3DBlob> blob, errors;
        if (FAILED(D3D12SerializeVersionedRootSignature(&rs, blob.put(), errors.put())) ||
            FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                               __uuidof(ID3D12RootSignature), rootSignature.putVoid())))
            return err(ErrorCode::MissingCapability, "the global root signature was refused");

        // Indirect draws: root word 0 = the record's drawId, words 16-17 its
        // vertexOffset and firstInstance (DR-0024: SV_VertexID and
        // SV_InstanceID leave the bases out, so rhi_vertexIndex() adds them),
        // then the draw, whose own bases are the record's reserved words.
        D3D12_INDIRECT_ARGUMENT_DESC draw[3]{};
        draw[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
        draw[0].Constant = {0, kDrawIdRootWord, 1};
        draw[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
        draw[1].Constant = {0, kBackendRootWord, 2};
        draw[2].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
        static_assert(offsetof(DrawIndexedIndirect, vertexOffset) == 4 &&
                      offsetof(DrawIndexedIndirect, firstInstance) == 8);
        static_assert(sizeof(DrawIndexedIndirect) == 12 + sizeof(D3D12_DRAW_INDEXED_ARGUMENTS));
        D3D12_COMMAND_SIGNATURE_DESC cs{u32(sizeof(DrawIndexedIndirect)), 3, draw, 0};
        // RHI-012: the same prefix, then a non-indexed draw (28 bytes of a
        // 32-byte record: the stride may exceed the arguments).
        D3D12_INDIRECT_ARGUMENT_DESC plain[3] = {draw[0], draw[1], {}};
        plain[2].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
        static_assert(offsetof(DrawIndirect, vertexCount) == 12 && sizeof(D3D12_DRAW_ARGUMENTS) == 16);
        D3D12_COMMAND_SIGNATURE_DESC ps{u32(sizeof(DrawIndirect)), 3, plain, 0};
        D3D12_INDIRECT_ARGUMENT_DESC dispatch{};
        dispatch.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        D3D12_COMMAND_SIGNATURE_DESC ds{u32(sizeof(DispatchIndirect)), 1, &dispatch, 0};
        // Mesh draws (Feature::MeshShaders): root constant 0, then DispatchMesh.
        D3D12_FEATURE_DATA_D3D12_OPTIONS7 o7{};
        device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &o7, sizeof o7);
        m_meshShaders = o7.MeshShaderTier >= D3D12_MESH_SHADER_TIER_1;
        if (m_meshShaders) {
            D3D12_INDIRECT_ARGUMENT_DESC meshArgs[2]{};
            meshArgs[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
            meshArgs[0].Constant = {0, kDrawIdRootWord, 1};
            meshArgs[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
            static_assert(sizeof(DispatchMeshIndirect) == 4 + sizeof(D3D12_DISPATCH_MESH_ARGUMENTS));
            D3D12_COMMAND_SIGNATURE_DESC ms{u32(sizeof(DispatchMeshIndirect)), 2, meshArgs, 0};
            if (FAILED(device->CreateCommandSignature(&ms, rootSignature.get(), __uuidof(ID3D12CommandSignature),
                                                      meshSignature.putVoid())))
                m_meshShaders = false;
        }
        if (FAILED(device->CreateCommandSignature(&cs, rootSignature.get(), __uuidof(ID3D12CommandSignature),
                                                  drawSignature.putVoid())) ||
            FAILED(device->CreateCommandSignature(&ps, rootSignature.get(), __uuidof(ID3D12CommandSignature),
                                                  plainDrawSignature.putVoid())) ||
            FAILED(device->CreateCommandSignature(&ds, nullptr, __uuidof(ID3D12CommandSignature),
                                                  dispatchSignature.putVoid())))
            return err(ErrorCode::MissingCapability, "the indirect command signatures were refused");
        return std::nullopt;
    }

    void name(ID3D12Object* o, const char* label) {
        if (!label || !o) return;
        wchar_t w[128];
        size_t i = 0;
        for (; label[i] && i + 1 < std::size(w); ++i) w[i] = wchar_t(label[i]);
        w[i] = 0;
        o->SetName(w);
    }

    // Debug-layer messages when no callback could be registered (older OS).
    void drainMessages() {
        if (!m_info || m_info1) return;
        const UINT64 n = m_info->GetNumStoredMessages();
        for (UINT64 i = 0; i < n; ++i) {
            SIZE_T size = 0;
            m_info->GetMessage(i, nullptr, &size);
            std::vector<char> buf(size);
            auto* m = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
            if (SUCCEEDED(m_info->GetMessage(i, m, &size)))
                onD3D12Message(m->Category, m->Severity, m->ID, m->pDescription, nullptr);
        }
        m_info->ClearStoredMessages();
    }

    TimelineValue completed(QueueType q) const { return m_fences[size_t(q)]->GetCompletedValue(); }

    // Released once every queue has completed what was submitted until now.
    template <class... T>
    void bury(const Com<T>&... objects) {  // m_mutex held exclusively
        Grave g;
        (g.objects.push_back(objects.template as<IUnknown>()), ...);
        g.after = m_submitted;
        g.stamp = m_epochs.stamp();
        m_graves.push_back(std::move(g));
    }

    void collect() {  // m_mutex held exclusively
        QueueValues done{};
        for (uint32_t q = 0; q < kQueueTypeCount; ++q) done[q] = completed(QueueType(q));
        m_resources.collect(done, &m_epochs, &m_submitted);
        m_pipelines.collect(done, &m_epochs, &m_submitted);
        m_samplers.collect(done, &m_epochs, &m_submitted);
        m_timestampPools.collect(done, &m_epochs, &m_submitted);
        m_queryPools.collect(done, &m_epochs, &m_submitted);
        m_blocks.collect(done, &m_epochs, &m_submitted);
        std::erase_if(m_graves, [&](Grave& g) {
            if (!g.armed) {  // RHI-042: the lists recording at the destroy first
                if (!m_epochs.settled(g.stamp)) return false;
                g.after = m_submitted;
                g.armed = true;
            }
            for (uint32_t q = 0; q < kQueueTypeCount; ++q)
                if (g.after[q] > done[q]) return false;
            if (g.bufferPool) g.bufferPool->free(g.bufferRange);
            if (g.heapPool) g.heapPool->free(g.heapRange);
            if (g.arenaPool) g.arenaPool->free(g.arenaRange);
            g.objects.clear();  // RHI-019a: placed resources before their caller's heap
            g.callerBlock.reset();
            return true;
        });
    }

    Com<ID3D12InfoQueue> m_info;
    Com<ID3D12InfoQueue1> m_info1;
    DWORD m_callbackCookie = 0;
    Com<ID3D12CommandQueue> m_queues[kQueueTypeCount];
    Com<ID3D12Fence> m_fences[kQueueTypeCount];
    UINT m_resInc = 0, m_samplerInc = 0, m_rtvInc = 0, m_dsvInc = 0;
    CpuSlots m_rtvSlots, m_dsvSlots;
    uint64_t m_timestampFrequency = 0;
    bool m_atomic64 = false;  // Feature::Atomic64
    bool m_meshShaders = false;  // Feature::MeshShaders
    bool m_rayQuery = false;     // RHI-022: Feature::RayQuery (DXR tier 1.1: inline ray queries)

    // Same scheme as Metal and Vulkan (RHI-007).
    mutable std::shared_mutex m_mutex;
    Capabilities m_caps;
    common::CallerBlockStats m_callerBlockStats;  // RHI-019a: before every table holding blocks
    BackendOptions m_options;  // RHI-019c: before the pools, which use its allocator
    bool m_dred = false;  // RHI-017: DRED on when this device was created
    // RHI-017: DRED's settings are the process's: on once, on for every
    // D3D12 device created after.
    static inline std::atomic<bool> s_dredOn{false};
    mutable std::mutex m_reportMutex;
    mutable std::optional<std::string> m_report;
    Com<IDXGIAdapter3> m_adapter;  // RHI-019c: the device's adapter, for its memory budget
    uint32_t m_resourceSlots = kMaxResources;  // RHI-057: the shader-visible heap's entries
    std::atomic<uint64_t> m_internal[3] = {};  // RHI-057: librhi's own memory, by MemoryKind
    HandlePool<Resource> m_resources{kMaxResources};
    std::unique_ptr<BufferPool> m_bufferPools[3];  // by MemoryKind (RHI-033)
    std::unique_ptr<ArenaPool> m_arenas[3][3];     // RHI-040: by MemoryKind, then writing queue
    bool m_tight = false;                          // RHI-040: tight alignment, every buffer placed alone
    uint64_t m_arenaBytes = kArenaBytes, m_arenaMaxBuffer = kArenaMaxBuffer;  // study 010
    std::atomic<uint64_t> m_alignmentLoss[3] = {};  // RHI-040: per MemoryKind
    bool m_cpuUav[3] = {true, false, false};       // a UAV allowed in that memory kind
    std::unique_ptr<HeapPool> m_targetHeaps, m_textureHeaps, m_msaaHeaps;
    HandlePool<Pipeline> m_pipelines{1u << 16};
    std::vector<ID3D12CommandList*> m_submitNative;  // RHI-025: submitLocked's, under m_mutex
    HandlePool<bool> m_samplers{kMaxSamplers};
    HandlePool<TimestampPool> m_timestampPools{1u << 12};
    HandlePool<QueryPool> m_queryPools{1u << 12};  // RHI-020
    HandlePool<CallerHeapRef> m_blocks{1u << 12};  // RHI-019a
    std::vector<Grave> m_graves;
    common::RecordingEpochs m_epochs;  // RHI-042: the lists recording now
    QueueValues m_submitted{};
    LossState m_loss;
    std::vector<std::unique_ptr<D3D12CommandList>> m_lists;
    std::vector<D3D12CommandList*> m_freeLists;
};

// ---- graphics pipelines -------------------------------------------------------------

// A mesh pipeline is built from a pipeline state stream: typed sub-objects,
// each pointer-aligned (d3dx12's layout, without d3dx12).
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)  // padded for the alignment the stream requires
#endif
template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE T, class D>
struct alignas(void*) StreamSub {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = T;
    D data{};
};
struct MeshStream {
    StreamSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*> root;
    StreamSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS, D3D12_SHADER_BYTECODE> as;
    StreamSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE> ms;
    StreamSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
    StreamSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, D3D12_BLEND_DESC> blend;
    StreamSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, UINT> sampleMask;
    StreamSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> raster;
    StreamSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC> depth;
    StreamSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> targets;
    StreamSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> depthFormat;
    StreamSub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC> sample;
};
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

// RHI-011: core state to D3D12's.
static D3D12_COMPARISON_FUNC dxCompare(CompareOp c, D3D12_COMPARISON_FUNC fallback) {
    static constexpr D3D12_COMPARISON_FUNC k[] = {
        D3D12_COMPARISON_FUNC_NEVER, D3D12_COMPARISON_FUNC_NEVER, D3D12_COMPARISON_FUNC_LESS,
        D3D12_COMPARISON_FUNC_EQUAL, D3D12_COMPARISON_FUNC_LESS_EQUAL, D3D12_COMPARISON_FUNC_GREATER,
        D3D12_COMPARISON_FUNC_NOT_EQUAL, D3D12_COMPARISON_FUNC_GREATER_EQUAL, D3D12_COMPARISON_FUNC_ALWAYS};
    return c == CompareOp::Default ? fallback : k[size_t(c)];
}
static D3D12_STENCIL_OP dxStencil(StencilOp o) {
    static constexpr D3D12_STENCIL_OP k[] = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_ZERO, D3D12_STENCIL_OP_REPLACE,
                                             D3D12_STENCIL_OP_INCR_SAT, D3D12_STENCIL_OP_DECR_SAT, D3D12_STENCIL_OP_INVERT,
                                             D3D12_STENCIL_OP_INCR, D3D12_STENCIL_OP_DECR};
    return k[size_t(o)];
}
// Alpha factors refuse the colour ones (D3D12's rule): SRC_COLOR there is SRC_ALPHA, and so on.
static D3D12_BLEND dxFactor(BlendFactor f, bool source, bool alpha) {
    switch (f) {
        case BlendFactor::Default: return source ? D3D12_BLEND_ONE : D3D12_BLEND_ZERO;
        case BlendFactor::Zero: return D3D12_BLEND_ZERO;
        case BlendFactor::One: return D3D12_BLEND_ONE;
        case BlendFactor::SrcColor: return alpha ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_SRC_COLOR;
        case BlendFactor::OneMinusSrcColor: return alpha ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_INV_SRC_COLOR;
        case BlendFactor::SrcAlpha: return D3D12_BLEND_SRC_ALPHA;
        case BlendFactor::OneMinusSrcAlpha: return D3D12_BLEND_INV_SRC_ALPHA;
        case BlendFactor::DstColor: return alpha ? D3D12_BLEND_DEST_ALPHA : D3D12_BLEND_DEST_COLOR;
        case BlendFactor::OneMinusDstColor: return alpha ? D3D12_BLEND_INV_DEST_ALPHA : D3D12_BLEND_INV_DEST_COLOR;
        case BlendFactor::DstAlpha: return D3D12_BLEND_DEST_ALPHA;
        case BlendFactor::OneMinusDstAlpha: return D3D12_BLEND_INV_DEST_ALPHA;
        case BlendFactor::SrcAlphaSaturate: return D3D12_BLEND_SRC_ALPHA_SAT;
        case BlendFactor::Constant: return D3D12_BLEND_BLEND_FACTOR;  // RHI-012
        case BlendFactor::OneMinusConstant: return D3D12_BLEND_INV_BLEND_FACTOR;
        case BlendFactor::Src1Color: return alpha ? D3D12_BLEND_SRC1_ALPHA : D3D12_BLEND_SRC1_COLOR;  // RHI-069
        case BlendFactor::OneMinusSrc1Color: return alpha ? D3D12_BLEND_INV_SRC1_ALPHA : D3D12_BLEND_INV_SRC1_COLOR;
        case BlendFactor::Src1Alpha: return D3D12_BLEND_SRC1_ALPHA;
        case BlendFactor::OneMinusSrc1Alpha: return D3D12_BLEND_INV_SRC1_ALPHA;
    }
    return D3D12_BLEND_ZERO;
}
static D3D12_BLEND_OP dxBlendOp(BlendOp o) {
    static constexpr D3D12_BLEND_OP k[] = {D3D12_BLEND_OP_ADD, D3D12_BLEND_OP_SUBTRACT, D3D12_BLEND_OP_REV_SUBTRACT,
                                           D3D12_BLEND_OP_MIN, D3D12_BLEND_OP_MAX};
    return k[size_t(o)];
}

Result<PipelineHandle> D3D12Device::createGraphicsPipeline(const GraphicsPipelineDesc& d) {
    const bool mesh = !d.mesh.code.empty();
    if (Message why = pipelineStateProblem(d, m_caps.features))  // RHI-011: never ignored
        return std::unexpected(err(ErrorCode::MissingCapability, why));
    if (mesh && !m_meshShaders)
        return std::unexpected(err(ErrorCode::MissingCapability, "mesh shaders need mesh shader tier 1"));
    if (!mesh && d.vertex.code.empty()) return std::unexpected(err(ErrorCode::InvalidArgument, "no vertex DXIL"));
    for (const ShaderBytes* s : {&d.vertex, &d.fragment, &d.mesh, &d.task})  // RHI-070
        if (Message why = common::float64Problem(common::dxilUsesFloat64(s->code), m_caps.features))
            return std::unexpected(err(ErrorCode::MissingCapability, why));
    if (!d.specialization.empty())
        return std::unexpected(err(ErrorCode::MissingCapability,
                                   "D3D12 has no specialisation constants (DXIL has none): compile a variant with the "
                                   "values instead (RHI_FEATURE_SPECIALIZATION_CONSTANTS)"));
    if (mesh) {  // RHI-037: as compute, for the mesh and amplification stages
        Message why = common::threadGroupProblem(d.threadsPerMeshGroup, common::dxilThreadGroup(d.mesh.code));
        if (!why && !d.task.code.empty())
            why = common::threadGroupProblem(d.threadsPerTaskGroup, common::dxilThreadGroup(d.task.code));
        if (why) return std::unexpected(err(ErrorCode::InvalidArgument, why));
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = rootSignature.get();
    if (!mesh) pd.VS = {d.vertex.code.data(), d.vertex.code.size()};
    if (!d.fragment.code.empty()) pd.PS = {d.fragment.code.data(), d.fragment.code.size()};
    pd.SampleMask = d.sampleMask;                          // RHI-013
    pd.BlendState.AlphaToCoverageEnable = d.alphaToCoverage;
    pd.RasterizerState.FillMode = d.fill == FillMode::Wireframe ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = d.cull == CullMode::Back    ? D3D12_CULL_MODE_BACK
                                  : d.cull == CullMode::Front ? D3D12_CULL_MODE_FRONT
                                                              : D3D12_CULL_MODE_NONE;
    // Clockwise is front by default, as on Metal and Vulkan here.
    pd.RasterizerState.FrontCounterClockwise = d.frontFace == FrontFace::CounterClockwise;
    pd.RasterizerState.DepthClipEnable = !d.depthClamp;
    // The constant bias is an integer in units of the format's smallest
    // step, which is D3D12's own meaning for DepthBias.
    pd.RasterizerState.DepthBias = d.depthBias;
    pd.RasterizerState.SlopeScaledDepthBias = d.depthBiasSlope;
    pd.RasterizerState.DepthBiasClamp = d.depthBiasClamp;
    pd.RasterizerState.ConservativeRaster =
        d.conservative ? D3D12_CONSERVATIVE_RASTERIZATION_MODE_ON : D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
    pd.BlendState.IndependentBlendEnable = d.perTargetBlend;
    const uint32_t colorCount = std::min<uint32_t>(d.colorCount, 8);
    for (uint32_t i = 0; i < colorCount; ++i) {
        D3D12_RENDER_TARGET_BLEND_DESC& b = pd.BlendState.RenderTarget[i];
        b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        b.SrcBlend = b.SrcBlendAlpha = D3D12_BLEND_ONE;
        b.DestBlend = b.DestBlendAlpha = D3D12_BLEND_ZERO;
        b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        b.LogicOp = D3D12_LOGIC_OP_NOOP;
        if (d.perTargetBlend) {  // RHI-011
            const ColorTargetBlend& t = d.targets[i];
            b.BlendEnable = t.enable;
            b.SrcBlend = dxFactor(t.srcColor, true, false);
            b.DestBlend = dxFactor(t.dstColor, false, false);
            b.BlendOp = dxBlendOp(t.colorOp);
            b.SrcBlendAlpha = dxFactor(t.srcAlpha, true, true);
            b.DestBlendAlpha = dxFactor(t.dstAlpha, false, true);
            b.BlendOpAlpha = dxBlendOp(t.alphaOp);
            uint32_t m = D3D12_COLOR_WRITE_ENABLE_ALL;
            if (t.writeOff & ColorWriteOff_R) m &= ~uint32_t(D3D12_COLOR_WRITE_ENABLE_RED);
            if (t.writeOff & ColorWriteOff_G) m &= ~uint32_t(D3D12_COLOR_WRITE_ENABLE_GREEN);
            if (t.writeOff & ColorWriteOff_B) m &= ~uint32_t(D3D12_COLOR_WRITE_ENABLE_BLUE);
            if (t.writeOff & ColorWriteOff_A) m &= ~uint32_t(D3D12_COLOR_WRITE_ENABLE_ALPHA);
            b.RenderTargetWriteMask = UINT8(m);
        } else if (d.blend != BlendMode::Opaque) {
            b.BlendEnable = TRUE;
            b.SrcBlend = D3D12_BLEND_SRC_ALPHA;
            b.DestBlend = d.blend == BlendMode::Additive ? D3D12_BLEND_ONE : D3D12_BLEND_INV_SRC_ALPHA;
            b.SrcBlendAlpha = D3D12_BLEND_ONE;
            b.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
        }
        pd.RTVFormats[i] = toDxgi(d.colorFormats[i]).view;
    }
    pd.NumRenderTargets = colorCount;
    if (isDepth(d.depthFormat)) {
        pd.DSVFormat = toDxgi(d.depthFormat).depth;
        pd.DepthStencilState.DepthEnable = d.depthTest;
        pd.DepthStencilState.DepthWriteMask =
            d.depthTest && d.depthWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
        pd.DepthStencilState.DepthFunc = dxCompare(d.depthCompare, D3D12_COMPARISON_FUNC_GREATER_EQUAL);  // reversed-Z
        if (d.stencil && (formatInfo(d.depthFormat).flags & FormatFlag_Stencil)) {  // RHI-011
            pd.DepthStencilState.StencilEnable = TRUE;
            pd.DepthStencilState.StencilReadMask = d.stencilReadMask;
            pd.DepthStencilState.StencilWriteMask = d.stencilWriteMask;
            for (int f = 0; f < 2; ++f) {
                const StencilFace& in = f ? d.stencilBack : d.stencilFront;
                D3D12_DEPTH_STENCILOP_DESC& o = f ? pd.DepthStencilState.BackFace : pd.DepthStencilState.FrontFace;
                o.StencilFailOp = dxStencil(in.fail);
                o.StencilDepthFailOp = dxStencil(in.depthFail);
                o.StencilPassOp = dxStencil(in.pass);
                o.StencilFunc = dxCompare(in.compare, D3D12_COMPARISON_FUNC_ALWAYS);
            }
        }
    }
    static constexpr D3D12_PRIMITIVE_TOPOLOGY_TYPE kType[] = {  // RHI-011, by core::Topology
        D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE, D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE,
        D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE, D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT};
    static constexpr D3D_PRIMITIVE_TOPOLOGY kTopology[] = {
        D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP, D3D_PRIMITIVE_TOPOLOGY_LINELIST,
        D3D_PRIMITIVE_TOPOLOGY_LINESTRIP, D3D_PRIMITIVE_TOPOLOGY_POINTLIST};
    pd.PrimitiveTopologyType = kType[size_t(d.topology)];
    pd.SampleDesc.Count = d.sampleCount;  // RHI-013
    Com<ID3D12PipelineState> pso;
    // RHI-018: the key is the description with its pointers zeroed, and the
    // shaders' bytes (mesh pipelines: the task and mesh shaders).
    auto* cache = static_cast<D3D12PipelineCache*>(d.cache);
    std::wstring key;
    if (cache && cache->library) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC bare = pd;
        bare.pRootSignature = nullptr;
        bare.VS = bare.PS = bare.DS = bare.HS = bare.GS = {};
        bare.StreamOutput = {};
        bare.InputLayout = {};
        bare.CachedPSO = {};
        PipelineKey k;
        k.add(mesh ? "m" : "g", 1).add(&bare, sizeof bare).shader(pd.VS).shader(pd.PS);
        if (mesh) k.shader({d.mesh.code.data(), d.mesh.code.size()}).shader({d.task.code.data(), d.task.code.size()});
        key = k.name(mesh ? L'm' : L'g');
    }
    auto stored = [&]() {
        if (key.empty()) return;
        std::lock_guard lock(cache->mutex);
        cache->stored(key, pso.get());  // another thread may have stored it first
    };
    if (mesh) {  // the same state, through a stream with AS / MS for VS
        MeshStream st;
        st.root.data = rootSignature.get();
        if (!d.task.code.empty()) st.as.data = {d.task.code.data(), d.task.code.size()};
        st.ms.data = {d.mesh.code.data(), d.mesh.code.size()};
        st.ps.data = pd.PS;
        st.blend.data = pd.BlendState;
        st.sampleMask.data = pd.SampleMask;
        st.raster.data = pd.RasterizerState;
        st.depth.data = pd.DepthStencilState;
        st.targets.data.NumRenderTargets = pd.NumRenderTargets;
        for (uint32_t i = 0; i < 8; ++i) st.targets.data.RTFormats[i] = pd.RTVFormats[i];
        st.depthFormat.data = pd.DSVFormat;
        st.sample.data = pd.SampleDesc;
        D3D12_PIPELINE_STATE_STREAM_DESC sd{sizeof st, &st};
        if (!key.empty()) {
            std::lock_guard lock(cache->mutex);
            if (cache->holds(key) &&
                FAILED(cache->library->LoadPipeline(key.c_str(), &sd, __uuidof(ID3D12PipelineState), pso.putVoid())))
                pso.reset();
        }
        if (!pso) {
            if (FAILED(device->CreatePipelineState(&sd, __uuidof(ID3D12PipelineState), pso.putVoid())))
                return std::unexpected(err(ErrorCode::InvalidArgument, "CreatePipelineState (mesh) failed"));
            stored();
        }
    } else {
        if (!key.empty()) {
            std::lock_guard lock(cache->mutex);
            if (cache->holds(key) &&
                FAILED(cache->library->LoadGraphicsPipeline(key.c_str(), &pd, __uuidof(ID3D12PipelineState), pso.putVoid())))
                pso.reset();
        }
        if (!pso) {
            if (FAILED(device->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState), pso.putVoid())))
                return std::unexpected(err(ErrorCode::InvalidArgument, "CreateGraphicsPipelineState failed"));
            stored();
        }
    }
    name(pso.get(), d.debugName);
    return addPipeline({pso, true, kTopology[size_t(d.topology)]});
}

// ---- command list -------------------------------------------------------------------

D3D12CommandList::D3D12CommandList(D3D12Device& dev, QueueType queue) : m_dev(dev), m_queue(queue) {
    const D3D12_COMMAND_LIST_TYPE type = queue == QueueType::Graphics  ? D3D12_COMMAND_LIST_TYPE_DIRECT
                                         : queue == QueueType::Compute ? D3D12_COMMAND_LIST_TYPE_COMPUTE
                                                                       : D3D12_COMMAND_LIST_TYPE_COPY;
    if (common::injectFailure("list.native") ||  // RHI-058
        FAILED(dev.device->CreateCommandAllocator(type, __uuidof(ID3D12CommandAllocator), m_alloc.putVoid()))) {
        m_alloc.reset();
        return;
    }
    // Created closed (CreateCommandList1); begin() resets it.
    if (FAILED(dev.device->CreateCommandList1(0, type, D3D12_COMMAND_LIST_FLAG_NONE, __uuidof(ID3D12GraphicsCommandList7),
                                              m_list.putVoid())))
        m_list.reset();
    else  // RHI-017: what DRED's breadcrumbs call it
        m_list->SetName(type == D3D12_COMMAND_LIST_TYPE_DIRECT    ? L"librhi command list (graphics)"
                        : type == D3D12_COMMAND_LIST_TYPE_COMPUTE ? L"librhi command list (compute)"
                                                                  : L"librhi command list (copy)");
}

bool D3D12CommandList::begin() {
    m_layouts.clear();
    if (common::injectFailure("list.native") || FAILED(m_alloc->Reset()) || FAILED(m_list->Reset(m_alloc.get(), nullptr)))
        return false;  // RHI-058
    m_resolves.clear();
    m_queryResolves.clear();
    m_pendingGlobal.clear();
    m_pendingBuffers.clear();
    m_pendingTextures.clear();
    m_fillChunk = 0;
    m_fillOffset = 0;
    m_inPass = m_hadWork = false;
    m_computeLo = m_graphicsLo = kRootWords, m_computeHi = m_graphicsHi = 0;
    m_sets.reset();
    std::fill(std::begin(m_root), std::end(m_root), 0u);
    if (m_queue == QueueType::Copy) return true;  // no heaps, no root signature
    ID3D12DescriptorHeap* heaps[2] = {m_dev.resourceHeap.get(), m_dev.samplerHeap.get()};
    m_list->SetDescriptorHeaps(2, heaps);
    m_list->SetComputeRootSignature(m_dev.rootSignature.get());
    m_list->SetComputeRoot32BitConstants(0, kRootWords, m_root, 0);
    if (m_queue == QueueType::Graphics) {
        m_list->SetGraphicsRootSignature(m_dev.rootSignature.get());
        m_list->SetGraphicsRoot32BitConstants(0, kRootWords, m_root, 0);
        m_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_list->OMSetStencilRef(0);  // RHI-011: zero when a list begins
        const float zero[4] = {0, 0, 0, 0};  // RHI-012: zero, as on the other backends (D3D12's default is 1)
        m_list->OMSetBlendFactor(zero);
        m_index = {};
    }
    return true;
}

ID3D12CommandList* D3D12CommandList::finish(bool alone) {
    // RHI-041 (DR-0022): every texture this list left away from home goes
    // back, in one batch, unless it was kept. The copy queue never moves a
    // texture (validation reports any attempt), so it has none.
    if (m_queue != QueueType::Copy)
        for (const common::ListLayouts::Return& r : m_layouts.returns()) {
            TextureInfo t;
            if (!m_dev.texture(TextureHandle{r.index, r.generation}, t)) continue;
            m_pendingTextures.push_back(textureBarrier(t, r.from, r.to, layoutSync(r.from).stages,
                                                       layoutSync(r.from).access, layoutSync(r.to).stages,
                                                       layoutSync(r.to).access, r.mip, 1, r.layer, 1));
        }
    if (!m_hadWork && alone) {
        // Nothing in this list for a global or buffer barrier to order, and
        // D3D12 warns about a list of barriers alone even with no sync: drop
        // them. A texture's layout change is work in itself (a hand-over to
        // the copy queue's Common), kept with no sync and no access.
        //
        // Only when the list runs ALONE in its ExecuteCommandLists call: the
        // spec scopes SYNC_NONE to that call ("not accessed before the
        // barrier in the same ExecuteCommandLists scope"), and between calls
        // "there must be no pending commands or cache flush operations". In a
        // batch, an earlier list of the same call may have used the texture,
        // so the barriers keep their sync (RHI-043, review 2026-10-16).
        m_pendingGlobal.clear();
        m_pendingBuffers.clear();
        for (auto& b : m_pendingTextures)
            b.SyncBefore = b.SyncAfter = D3D12_BARRIER_SYNC_NONE, b.AccessBefore = b.AccessAfter = D3D12_BARRIER_ACCESS_NO_ACCESS;
    }
    flushBarriers();
    const int q = m_queue == QueueType::Compute ? 1 : 0;
    for (const auto& [pool, n] : m_queryResolves) {  // RHI-020
        const bool stats = pool.type == QueryType::PipelineStatistics;
        m_list->ResolveQueryData(pool.heap.get(), d3dQueryType(pool.type), n, 1, pool.readback[q].get(),
                                 uint64_t(n) * 8 * (stats ? kD3D12StatisticsWords : 1));
    }
    for (const auto& [pool, slot] : m_resolves)
        m_list->ResolveQueryData(pool.heap.get(), D3D12_QUERY_TYPE_TIMESTAMP, slot, 1, pool.readback[q].get(),
                                 uint64_t(slot) * 8);
    if (FAILED(m_list->Close())) return nullptr;  // RHI-058: out of memory while recording
    return m_list.get();
}

D3D12_TEXTURE_BARRIER D3D12CommandList::textureBarrier(const TextureInfo& t, Layout from, Layout to,
                                                       uint32_t srcStages, uint32_t srcAccess, uint32_t dstStages,
                                                       uint32_t dstAccess, uint32_t baseMip, uint32_t mipCount,
                                                       uint32_t baseLayer, uint32_t layerCount) const {
    D3D12_TEXTURE_BARRIER tb{};
    // Index input reads only buffers; with storage access on a texture D3D12
    // refuses it (found on the GTX 1660 by a General layout's shader stages).
    auto texSync = [](uint32_t stages) {
        D3D12_BARRIER_SYNC s = toSync(stages);
        return s == D3D12_BARRIER_SYNC_ALL ? s : D3D12_BARRIER_SYNC(s & ~D3D12_BARRIER_SYNC_INDEX_INPUT);
    };
    tb.SyncBefore = texSync(srcStages);
    tb.SyncAfter = texSync(dstStages);
    tb.LayoutBefore = toLayout(from);
    tb.LayoutAfter = toLayout(to);
    tb.AccessBefore = toAccess(srcAccess, srcStages, from == Layout::General ? Viewed::StorageTexture : Viewed::Texture);
    tb.AccessAfter = toAccess(dstAccess, dstStages, to == Layout::General ? Viewed::StorageTexture : Viewed::Texture);
    // From Undefined the old contents are irrelevant: nothing to wait for.
    if (from == Layout::Undefined) tb.AccessBefore = D3D12_BARRIER_ACCESS_NO_ACCESS;
    // A placed render target or depth texture must be initialised before use
    // (RHI-033): from Undefined into a target layout, the barrier discards,
    // which is that initialisation.
    if (from == Layout::Undefined && (t.rtv != UINT32_MAX || t.dsv != UINT32_MAX) &&
        (tb.LayoutAfter == D3D12_BARRIER_LAYOUT_RENDER_TARGET ||
         tb.LayoutAfter == D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE))
        tb.Flags = D3D12_TEXTURE_BARRIER_FLAG_DISCARD;
    if (to == Layout::Present) tb.AccessAfter = D3D12_BARRIER_ACCESS_NO_ACCESS;
    if (tb.AccessBefore == D3D12_BARRIER_ACCESS_NO_ACCESS && tb.LayoutBefore != D3D12_BARRIER_LAYOUT_UNDEFINED)
        tb.AccessBefore = layoutAccess(tb.LayoutBefore);
    // In the depth-write layout, writing implies reading: D3D12 takes the
    // write access alone there.
    auto depthWrite = [](D3D12_BARRIER_LAYOUT l, D3D12_BARRIER_ACCESS& a) {
        if (l == D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE && (a & D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ))
            a = D3D12_BARRIER_ACCESS((a & ~D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ) |
                                     D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE);
    };
    depthWrite(tb.LayoutBefore, tb.AccessBefore);
    depthWrite(tb.LayoutAfter, tb.AccessAfter);
    // Undefined discards the contents but still waits for earlier work on
    // the texture (SyncBefore stays).
    if (tb.AccessBefore == D3D12_BARRIER_ACCESS_NO_ACCESS && tb.LayoutBefore != D3D12_BARRIER_LAYOUT_UNDEFINED)
        tb.SyncBefore = D3D12_BARRIER_SYNC_NONE;
    if (tb.AccessAfter == D3D12_BARRIER_ACCESS_NO_ACCESS) tb.SyncAfter = D3D12_BARRIER_SYNC_NONE;
    normalize(tb.SyncBefore, tb.AccessBefore);
    normalize(tb.SyncAfter, tb.AccessAfter);
    tb.pResource = t.resource;
    tb.Subresources.IndexOrFirstMipLevel = baseMip;
    tb.Subresources.NumMipLevels = mipCount;
    tb.Subresources.FirstArraySlice = baseLayer;
    tb.Subresources.NumArraySlices = layerCount;
    tb.Subresources.FirstPlane = 0;
    tb.Subresources.NumPlanes = (formatInfo(t.format).flags & FormatFlag_Stencil) ? 2 : 1;
    return tb;
}

void D3D12CommandList::barrier(std::span<const Barrier> barriers) {
    RHI_PROBE(1);
    for (const Barrier& b : barriers) {
        if (b.aliasing) {  // RHI-019b
            const RawHandle taker = b.buffer.valid() ? raw(b.buffer) : raw(b.texture);
            const common::Placement p = m_dev.placementOf(taker);
            if (p.block) common::takeOver(m_layouts, taker, p, [&](RawHandle h) { return m_dev.placementOf(h); });
            if (b.buffer.valid()) {
                // The earlier owners' work by sync (D3D12's sync is not per
                // resource); their contents are gone: no access before.
                const BufferInfo info = m_dev.buffer(b.buffer);
                if (!info.resource) continue;
                D3D12_BUFFER_BARRIER bb{};
                bb.SyncBefore = toSync(b.srcStages);
                bb.SyncAfter = toSync(b.dstStages);
                bb.AccessBefore = D3D12_BARRIER_ACCESS_NO_ACCESS;
                bb.AccessAfter = toAccess(b.dstAccess, b.dstStages, Viewed::Buffer);
                executionOnly(bb.SyncAfter, bb.AccessAfter, true);
                normalize(bb.SyncAfter, bb.AccessAfter);
                fitIndexInput(bb.SyncBefore, bb.AccessBefore);
                fitIndexInput(bb.SyncAfter, bb.AccessAfter);
                bb.pResource = info.resource;
                bb.Size = UINT64_MAX;
                m_pendingBuffers.push_back(bb);
                continue;
            }
            TextureInfo t;
            if (!p.block || !m_dev.texture(b.texture, t)) continue;
            m_layouts.activate(b.texture.index, {b.texture.generation, t.mips, t.layers, t.home});
            // From Undefined to home. A render target or depth texture is
            // initialised on the way by a discard into its target layout
            // (DR-0017), whatever its home.
            const bool rt = t.rtv != UINT32_MAX, ds = t.dsv != UINT32_MAX;
            const Layout target = rt ? Layout::ColorTarget : Layout::DepthTarget;
            if ((rt || ds) && t.home != target) {
                const LayoutSync at = layoutSync(target);
                m_pendingTextures.push_back(textureBarrier(t, Layout::Undefined, target, b.srcStages, b.srcAccess,
                                                           at.stages, at.access, 0, t.mips, 0, t.layers));
                flushBarriers();  // the barriers of one batch are unordered: the second waits for the first
                m_pendingTextures.push_back(textureBarrier(t, target, t.home, at.stages, at.access, b.dstStages,
                                                           b.dstAccess, 0, t.mips, 0, t.layers));
            } else {
                m_pendingTextures.push_back(textureBarrier(t, Layout::Undefined, t.home, b.srcStages, b.srcAccess,
                                                           b.dstStages, b.dstAccess, 0, t.mips, 0, t.layers));
            }
            continue;
        }
        if (b.buffer.valid()) {
            BufferInfo info;
            {
                RHI_PROBE(14);
                info = m_dev.buffer(b.buffer);
            }
            if (!info.resource) continue;
            D3D12_BUFFER_BARRIER bb{};
            // RHI-025: the translation of the last pair of sides, reused:
            // programs repeat their barriers, and the translation (eight
            // calls of bit tests) was most of a barrier's cost in perf_cpu.
            // The functions are pure, so the cache never goes stale.
            BufferSync& c = m_lastBufferSync;
            if (!c.valid || c.srcStages != b.srcStages || c.srcAccess != b.srcAccess || c.dstStages != b.dstStages ||
                c.dstAccess != b.dstAccess) {
                c.valid = true;
                c.srcStages = b.srcStages, c.srcAccess = b.srcAccess, c.dstStages = b.dstStages, c.dstAccess = b.dstAccess;
                c.syncBefore = toSync(b.srcStages);
                c.syncAfter = toSync(b.dstStages);
                c.accessBefore = toAccess(b.srcAccess, b.srcStages, Viewed::Buffer);
                c.accessAfter = toAccess(b.dstAccess, b.dstStages, Viewed::Buffer);
                executionOnly(c.syncAfter, c.accessAfter, true);  // before: NO_ACCESS is legal (nothing to wait for)
                normalize(c.syncBefore, c.accessBefore);
                normalize(c.syncAfter, c.accessAfter);
                fitIndexInput(c.syncBefore, c.accessBefore);
                fitIndexInput(c.syncAfter, c.accessAfter);
            }
            bb.SyncBefore = c.syncBefore;
            bb.SyncAfter = c.syncAfter;
            bb.AccessBefore = c.accessBefore;
            bb.AccessAfter = c.accessAfter;
            bb.pResource = info.resource;
            bb.Offset = 0;
            bb.Size = UINT64_MAX;
            m_pendingBuffers.push_back(bb);
        } else if (b.texture.valid()) {
            // Scoped to a texture: in the layouts it has here, unchanged.
            TextureInfo t;
            if (!m_dev.texture(b.texture, t)) continue;
            for (const common::LayoutRun& r :
                 m_layouts.change(b.texture.index, {b.texture.generation, t.mips, t.layers, t.home}, b.baseMip,
                                  b.mipCount, b.baseLayer, b.layerCount, std::nullopt))
                m_pendingTextures.push_back(textureBarrier(t, r.from, r.from, b.srcStages, b.srcAccess, b.dstStages,
                                                           b.dstAccess, r.baseMip, r.mipCount, r.layer, 1));
        } else {
            D3D12_GLOBAL_BARRIER gb{};
            gb.SyncBefore = toSync(b.srcStages);
            gb.SyncAfter = toSync(b.dstStages);
            gb.AccessBefore = toAccess(b.srcAccess, b.srcStages, Viewed::Global);
            gb.AccessAfter = toAccess(b.dstAccess, b.dstStages, Viewed::Global);
            // RHI-022: a ray query reads its TLAS as a shader read (rhi.h); on
            // D3D12 that is the structure's own read access.
            if (m_dev.rayQuery() && (b.dstAccess & Access_ShaderRead))
                gb.AccessAfter = D3D12_BARRIER_ACCESS(gb.AccessAfter | D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ);
            executionOnly(gb.SyncAfter, gb.AccessAfter, false);  // before: NO_ACCESS is legal (nothing to wait for)
            normalize(gb.SyncBefore, gb.AccessBefore);
            normalize(gb.SyncAfter, gb.AccessAfter);
            fitIndexInput(gb.SyncBefore, gb.AccessBefore);
            fitIndexInput(gb.SyncAfter, gb.AccessAfter);
            m_pendingGlobal.push_back(gb);
        }
    }
}

// RHI-035: the old layout is tracked; the stages come from the two layouts.
void D3D12CommandList::transition(std::span<const Transition> transitions) {
    for (const Transition& tr : transitions) {
        if (!validLayout(tr.layout) || !validLayout(tr.from)) continue;  // RHI-061
        TextureInfo t;
        if (!m_dev.texture(tr.texture, t)) continue;
        const LayoutSync to = layoutSync(tr.layout);
        for (const common::LayoutRun& r :
             m_layouts.change(tr.texture.index, {tr.texture.generation, t.mips, t.layers, t.home}, tr.baseMip,
                              tr.mipCount, tr.baseLayer, tr.layerCount, tr.layout, tr.from, tr.keep)) {
            const LayoutSync from = layoutSync(r.from);  // still wait for the old layout's work
            m_pendingTextures.push_back(textureBarrier(t, tr.discard ? Layout::Undefined : r.from, tr.layout,
                                                       from.stages, from.access, to.stages, to.access, r.baseMip,
                                                       r.mipCount, r.layer, 1));
        }
    }
}

// RHI-041: new textures from Undefined to their homes. A placed render
// target or depth texture must be initialised by a discard into its target
// layout (DR-0017), so one whose home is elsewhere goes there first.
// The list holds barriers only: D3D12 asks such a list for layout changes
// with no sync and no access (its debug layer warns otherwise; found by the
// Nanite example on the GTX 1660). One barrier per texture, from Undefined
// straight to its home: two in a row would make the second wait for the
// first, which a barrier without sync cannot. A placed render target or depth
// texture is initialised by the discard on leaving Undefined (DR-0017),
// whatever its home.
void D3D12CommandList::initialise(std::span<const TextureHandle> textures) {
    for (TextureHandle h : textures) {
        TextureInfo t;
        if (!m_dev.textureHeld(h, t)) continue;
        D3D12_TEXTURE_BARRIER tb = textureBarrier(t, Layout::Undefined, t.home, Stage_None, Access_None, Stage_None,
                                                  Access_None, 0, std::max(1u, t.mips), 0, std::max(1u, t.layers));
        tb.SyncBefore = tb.SyncAfter = D3D12_BARRIER_SYNC_NONE;
        tb.AccessBefore = tb.AccessAfter = D3D12_BARRIER_ACCESS_NO_ACCESS;
        if (t.rtv != UINT32_MAX || t.dsv != UINT32_MAX) tb.Flags = D3D12_TEXTURE_BARRIER_FLAG_DISCARD;
        m_pendingTextures.push_back(tb);
    }
    flushBarriers();
}

void D3D12CommandList::work() {
    flushBarriers();
    m_hadWork = true;
}

void D3D12CommandList::flushBarriers() {
    RHI_PROBE(5);
    std::vector<D3D12_GLOBAL_BARRIER>& global = m_pendingGlobal;
    std::vector<D3D12_BUFFER_BARRIER>& buffers = m_pendingBuffers;
    std::vector<D3D12_TEXTURE_BARRIER>& textures = m_pendingTextures;
    if (global.empty() && buffers.empty() && textures.empty()) return;  // most commands: nothing pending
    D3D12_BARRIER_GROUP groups[3];
    UINT n = 0;
    if (!global.empty()) {
        groups[n].Type = D3D12_BARRIER_TYPE_GLOBAL;
        groups[n].NumBarriers = u32(global.size());
        groups[n++].pGlobalBarriers = global.data();
    }
    if (!buffers.empty()) {
        groups[n].Type = D3D12_BARRIER_TYPE_BUFFER;
        groups[n].NumBarriers = u32(buffers.size());
        groups[n++].pBufferBarriers = buffers.data();
    }
    if (!textures.empty()) {
        groups[n].Type = D3D12_BARRIER_TYPE_TEXTURE;
        groups[n].NumBarriers = u32(textures.size());
        groups[n++].pTextureBarriers = textures.data();
    }
    if (n) {
        RHI_PROBE(4);
        m_list->Barrier(n, groups);
    }
    global.clear();
    buffers.clear();
    textures.clear();
}

void D3D12CommandList::setPipeline(PipelineHandle h) {
    const Pipeline* p = m_dev.pipelineRef(h);
    if (!p) return;
    m_list->SetPipelineState(p->pso.get());
    if (p->graphics) m_list->IASetPrimitiveTopology(p->topology);  // RHI-011
}

void D3D12CommandList::setRootConstants(uint32_t firstWord, std::span<const uint32_t> words) {
    if (words.empty() || firstWord >= kRootConstantWords) return;
    const uint32_t n = std::min<uint32_t>(u32(words.size()), kRootConstantWords - firstWord);
    std::copy_n(words.data(), n, m_root + firstWord);
    markRoot(firstWord, firstWord + n);
}

void D3D12CommandList::flushRoot() {
    if (m_graphicsLo >= m_graphicsHi) return;
    m_list->SetGraphicsRoot32BitConstants(0, m_graphicsHi - m_graphicsLo, m_root + m_graphicsLo, m_graphicsLo);
    m_graphicsLo = kRootWords, m_graphicsHi = 0;
}

void D3D12CommandList::dispatch(uint32_t x, uint32_t y, uint32_t z) {
    RHI_PROBE(3);
    work();
    flushComputeRoot();
    m_list->Dispatch(x, y, z);
}

void D3D12CommandList::dispatchIndirect(BufferHandle args, uint64_t offset) {
    work();
    flushComputeRoot();
    const BufferInfo b = m_dev.buffer(args);
    if (b.resource) m_list->ExecuteIndirect(m_dev.dispatchSignature.get(), 1, b.resource, b.offset + offset, nullptr, 0);
}

void D3D12CommandList::beginRendering(const RenderingDesc& d) {
    work();
    D3D12_CPU_DESCRIPTOR_HANDLE rtvs[8];
    const uint32_t count = std::min<uint32_t>(d.colorCount, 8);
    for (uint32_t i = 0; i < count; ++i) {
        TextureInfo t;
        if (!m_dev.attachment(d.colors[i].texture, t) || t.rtv == UINT32_MAX) return;  // validation has said why
        rtvs[i] = m_dev.rtvHandle(t.rtv);
    }
    m_passResolves.clear();
    for (uint32_t i = 0; i < count; ++i) {  // RHI-013
        TextureInfo src, dst;
        if (d.colors[i].resolve.valid() && m_dev.texture(d.colors[i].texture, src) && m_dev.texture(d.colors[i].resolve, dst))
            m_passResolves.push_back({src.resource, dst.resource, toDxgi(src.format).view});
    }
    TextureInfo dt;
    const bool hasDepth = d.depth.valid() && m_dev.attachment(d.depth, dt) && dt.dsv != UINT32_MAX;
    D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
    if (hasDepth) dsv = m_dev.dsvHandle(dt.dsv);
    m_list->OMSetRenderTargets(count, rtvs, FALSE, hasDepth ? &dsv : nullptr);
    for (Format& f : m_passFormats) f = Format::Unknown;  // RHI-065
    for (uint32_t i = 0; i < count; ++i) {
        TextureInfo t;
        m_dev.attachment(d.colors[i].texture, t);
        m_passRtvs[i] = rtvs[i];
        m_passFormats[i] = t.format;
    }
    if (hasDepth) m_passFormats[8] = dt.format, m_passDsv = dsv;
    m_passDepthResolve = {};  // RHI-068
    TextureInfo dr;
    if (hasDepth && dt.resource && d.depthResolveMode != RenderingDesc::DepthResolve::None &&
        m_dev.capabilities().has(Feature::DepthResolve) && m_dev.texture(d.depthResolve, dr))
        m_passDepthResolve = {dt.resource, dr.resource, toDxgi(dt.format).depth,
                              d.depthResolveMode == RenderingDesc::DepthResolve::Min ? D3D12_RESOLVE_MODE_MIN
                                                                                      : D3D12_RESOLVE_MODE_MAX};
    m_passWidth = d.width;
    m_passHeight = d.height;
    for (uint32_t i = 0; i < count; ++i)
        if (d.colors[i].clear) m_list->ClearRenderTargetView(rtvs[i], d.colors[i].clearColor, 0, nullptr);
    if (hasDepth && d.clearDepth) {
        D3D12_CLEAR_FLAGS flags = D3D12_CLEAR_FLAG_DEPTH;
        if (formatInfo(dt.format).flags & FormatFlag_Stencil) flags |= D3D12_CLEAR_FLAG_STENCIL;
        m_list->ClearDepthStencilView(dsv, flags, d.clearDepthValue, 0, 0, nullptr);
    }
    // D3D12's NDC is y up with the origin at the top-left: no flip needed.
    D3D12_VIEWPORT vp{0, 0, float(d.width), float(d.height), 0, 1};
    D3D12_RECT scissor{0, 0, LONG(d.width), LONG(d.height)};
    m_list->RSSetViewports(1, &vp);
    m_list->RSSetScissorRects(1, &scissor);
    m_inPass = true;
}

// RHI-065: D3D12 clears a rectangle of a bound view natively; the scissor
// and viewport do not apply to it.
void D3D12CommandList::clearAttachment(uint32_t attachment, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                                       const float color[4], float depth, uint8_t stencil) {
    const Format f = attachment <= 8 ? m_passFormats[attachment] : Format::Unknown;
    if (clearAttachmentProblem(m_inPass, attachment, f, x, y, width, height, m_passWidth, m_passHeight) || !width ||
        !height)
        return;  // validation has said why
    work();
    const D3D12_RECT r{LONG(x), LONG(y), LONG(x + width), LONG(y + height)};
    if (attachment < 8) {
        m_list->ClearRenderTargetView(m_passRtvs[attachment], color, 1, &r);
        return;
    }
    D3D12_CLEAR_FLAGS flags = D3D12_CLEAR_FLAG_DEPTH;
    if (formatInfo(f).flags & FormatFlag_Stencil) flags |= D3D12_CLEAR_FLAG_STENCIL;
    m_list->ClearDepthStencilView(m_passDsv, flags, depth, stencil, 1, &r);
}

// RHI-068: the depth attachment resolved by MIN or MAX into a single-sample
// texture (ResolveSubresourceRegion; ResolveSubresource has no depth). Both
// leave DEPTH_STENCIL_WRITE for the resolve and come back, so the list's
// layout tracking (DepthTarget) stays true, as the colour resolve's does.
void D3D12CommandList::resolveDepth() {
    const DepthResolve r = m_passDepthResolve;
    m_passDepthResolve = {};
    if (!r.src) return;
    flushBarriers();
    auto barrier = [](ID3D12Resource* res, D3D12_BARRIER_LAYOUT from, D3D12_BARRIER_LAYOUT to, D3D12_BARRIER_SYNC sb,
                      D3D12_BARRIER_ACCESS ab, D3D12_BARRIER_SYNC sa, D3D12_BARRIER_ACCESS aa) {
        D3D12_TEXTURE_BARRIER tb{};
        tb.SyncBefore = sb;
        tb.SyncAfter = sa;
        tb.AccessBefore = ab;
        tb.AccessAfter = aa;
        tb.LayoutBefore = from;
        tb.LayoutAfter = to;
        tb.pResource = res;
        tb.Subresources.IndexOrFirstMipLevel = 0xFFFFFFFF;  // all
        return tb;
    };
    const D3D12_TEXTURE_BARRIER in[2] = {
        barrier(r.src, D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE, D3D12_BARRIER_LAYOUT_RESOLVE_SOURCE,
                D3D12_BARRIER_SYNC_DEPTH_STENCIL, D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE, D3D12_BARRIER_SYNC_RESOLVE,
                D3D12_BARRIER_ACCESS_RESOLVE_SOURCE),
        barrier(r.dst, D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE, D3D12_BARRIER_LAYOUT_RESOLVE_DEST,
                D3D12_BARRIER_SYNC_DEPTH_STENCIL, D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE, D3D12_BARRIER_SYNC_RESOLVE,
                D3D12_BARRIER_ACCESS_RESOLVE_DEST)};
    const D3D12_TEXTURE_BARRIER out[2] = {
        barrier(r.src, D3D12_BARRIER_LAYOUT_RESOLVE_SOURCE, D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE,
                D3D12_BARRIER_SYNC_RESOLVE, D3D12_BARRIER_ACCESS_RESOLVE_SOURCE, D3D12_BARRIER_SYNC_DEPTH_STENCIL,
                D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE),
        barrier(r.dst, D3D12_BARRIER_LAYOUT_RESOLVE_DEST, D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE,
                D3D12_BARRIER_SYNC_RESOLVE, D3D12_BARRIER_ACCESS_RESOLVE_DEST, D3D12_BARRIER_SYNC_DEPTH_STENCIL,
                D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE)};
    D3D12_BARRIER_GROUP g{D3D12_BARRIER_TYPE_TEXTURE, 2, {}};
    g.pTextureBarriers = in;
    m_list->Barrier(1, &g);
    m_list->ResolveSubresourceRegion(r.dst, 0, 0, 0, r.src, 0, nullptr, r.format, r.mode);
    g.pTextureBarriers = out;
    m_list->Barrier(1, &g);
}

// D3D12 has no pass object: a discarded attachment is simply stored (its
// contents may be anything afterwards, which "discard" allows).
void D3D12CommandList::endRendering() {
    m_inPass = false;
    resolveDepth();  // RHI-068
    if (m_passResolves.empty()) return;
    // RHI-013: both textures leave RENDER_TARGET for the resolve and come
    // back, so the list's layout tracking (ColorTarget) stays true. The
    // return barriers end on RENDER_TARGET sync, so a later barrier from the
    // ColorTarget layout chains after the resolve.
    flushBarriers();
    auto barrier = [](ID3D12Resource* r, D3D12_BARRIER_LAYOUT from, D3D12_BARRIER_LAYOUT to, D3D12_BARRIER_SYNC sb,
                      D3D12_BARRIER_ACCESS ab, D3D12_BARRIER_SYNC sa, D3D12_BARRIER_ACCESS aa) {
        D3D12_TEXTURE_BARRIER tb{};
        tb.SyncBefore = sb;
        tb.SyncAfter = sa;
        tb.AccessBefore = ab;
        tb.AccessAfter = aa;
        tb.LayoutBefore = from;
        tb.LayoutAfter = to;
        tb.pResource = r;
        tb.Subresources.IndexOrFirstMipLevel = 0xFFFFFFFF;  // all
        return tb;
    };
    std::vector<D3D12_TEXTURE_BARRIER> in, out;
    for (const PassResolve& r : m_passResolves) {
        in.push_back(barrier(r.src, D3D12_BARRIER_LAYOUT_RENDER_TARGET, D3D12_BARRIER_LAYOUT_RESOLVE_SOURCE,
                             D3D12_BARRIER_SYNC_RENDER_TARGET, D3D12_BARRIER_ACCESS_RENDER_TARGET,
                             D3D12_BARRIER_SYNC_RESOLVE, D3D12_BARRIER_ACCESS_RESOLVE_SOURCE));
        // The target was not written in the pass, but the transition that put
        // it in RENDER_TARGET was: SyncBefore NONE is refused after any access
        // (debug layer, GTX 1660), so it waits on render-target work.
        in.push_back(barrier(r.dst, D3D12_BARRIER_LAYOUT_RENDER_TARGET, D3D12_BARRIER_LAYOUT_RESOLVE_DEST,
                             D3D12_BARRIER_SYNC_RENDER_TARGET, D3D12_BARRIER_ACCESS_RENDER_TARGET,
                             D3D12_BARRIER_SYNC_RESOLVE, D3D12_BARRIER_ACCESS_RESOLVE_DEST));
        out.push_back(barrier(r.src, D3D12_BARRIER_LAYOUT_RESOLVE_SOURCE, D3D12_BARRIER_LAYOUT_RENDER_TARGET,
                              D3D12_BARRIER_SYNC_RESOLVE, D3D12_BARRIER_ACCESS_RESOLVE_SOURCE,
                              D3D12_BARRIER_SYNC_RENDER_TARGET, D3D12_BARRIER_ACCESS_RENDER_TARGET));
        out.push_back(barrier(r.dst, D3D12_BARRIER_LAYOUT_RESOLVE_DEST, D3D12_BARRIER_LAYOUT_RENDER_TARGET,
                              D3D12_BARRIER_SYNC_RESOLVE, D3D12_BARRIER_ACCESS_RESOLVE_DEST,
                              D3D12_BARRIER_SYNC_RENDER_TARGET, D3D12_BARRIER_ACCESS_RENDER_TARGET));
    }
    D3D12_BARRIER_GROUP g{D3D12_BARRIER_TYPE_TEXTURE, UINT32(in.size()), {}};
    g.pTextureBarriers = in.data();
    m_list->Barrier(1, &g);
    for (const PassResolve& r : m_passResolves) m_list->ResolveSubresource(r.dst, 0, r.src, 0, r.format);
    g.pTextureBarriers = out.data();
    m_list->Barrier(1, &g);
    m_passResolves.clear();
}

// The bases go to the shader (DR-0024): SV_VertexID leaves
// StartVertexLocation out (measured on the GTX 1660), and drawing from 0
// keeps it local whatever the driver does.
void D3D12CommandList::directDrawRoot(uint32_t drawId, uint32_t baseVertex, uint32_t baseInstance) {
    flushRoot();
    m_root[kDrawIdRootWord] = drawId;
    m_list->SetGraphicsRoot32BitConstant(0, drawId, kDrawIdRootWord);
    const uint32_t bases[2] = {baseVertex, baseInstance};
    if (m_root[kBackendRootWord] != bases[0] || m_root[kBackendRootWord + 1] != bases[1]) {
        m_root[kBackendRootWord] = bases[0], m_root[kBackendRootWord + 1] = bases[1];
        m_list->SetGraphicsRoot32BitConstants(0, 2, bases, kBackendRootWord);
    }
}

void D3D12CommandList::drawInstanced(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex,
                                     uint32_t firstInstance, uint32_t drawId) {
    work();
    if (!m_inPass) return;
    directDrawRoot(drawId, firstVertex, firstInstance);
    m_list->DrawInstanced(vertexCount, instanceCount, 0, 0);
}

// RHI-012: the list's index buffer, bound before each indexed draw (the
// count call binds its own).
bool D3D12CommandList::bindIndexBuffer() {
    const BufferInfo ib = m_dev.buffer(m_index);
    if (!ib.resource || m_indexOffset >= ib.size) return false;
    D3D12_INDEX_BUFFER_VIEW view{ib.resource->GetGPUVirtualAddress() + ib.offset + m_indexOffset,
                                 UINT(std::min<uint64_t>(ib.size - m_indexOffset, UINT_MAX)),
                                 m_indexType == IndexType::Uint16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT};
    m_list->IASetIndexBuffer(&view);
    return true;
}

void D3D12CommandList::drawIndexed(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex,
                                   int32_t vertexOffset, uint32_t firstInstance, uint32_t drawId) {
    work();
    if (!m_inPass || !bindIndexBuffer()) return;
    directDrawRoot(drawId, uint32_t(vertexOffset), firstInstance);
    m_list->DrawIndexedInstanced(indexCount, instanceCount, firstIndex, 0, 0);
}

void D3D12CommandList::drawIndirect(BufferHandle args, uint64_t argsOffset, uint32_t drawCount) {
    work();
    const BufferInfo ab = m_dev.buffer(args);
    if (!m_inPass || !ab.resource || !drawCount) return;
    flushRoot();
    m_list->ExecuteIndirect(m_dev.plainDrawSignature.get(), drawCount, ab.resource, ab.offset + argsOffset, nullptr, 0);
    graphicsRootUndefined();
}

void D3D12CommandList::drawIndexedIndirect(BufferHandle args, uint64_t argsOffset, uint32_t drawCount) {
    work();
    const BufferInfo ab = m_dev.buffer(args);
    if (!m_inPass || !ab.resource || !drawCount || !bindIndexBuffer()) return;
    flushRoot();
    m_list->ExecuteIndirect(m_dev.drawSignature.get(), drawCount, ab.resource, ab.offset + argsOffset, nullptr, 0);
    graphicsRootUndefined();
}

// The command signature writes each record's drawId into root constant 0 and
// draws; the count stays on the GPU. Afterwards the root constants the
// signature touched are undefined, so they are set again before the next draw.
void D3D12CommandList::drawIndirectCount(BufferHandle args, uint64_t argsOffset, BufferHandle count,
                                         uint64_t countOffset, uint32_t maxDraws) {
    work();
    const BufferInfo ab = m_dev.buffer(args), cb = m_dev.buffer(count);
    if (!m_inPass || !ab.resource || (count.valid() && !cb.resource) || maxDraws == 0) return;
    flushRoot();
    m_list->ExecuteIndirect(m_dev.plainDrawSignature.get(), maxDraws, ab.resource, ab.offset + argsOffset,
                            cb.resource, cb.resource ? cb.offset + countOffset : 0);
    graphicsRootUndefined();
}
void D3D12CommandList::drawIndexedIndirectCount(BufferHandle indexBuffer, BufferHandle args, uint64_t argsOffset,
                                                BufferHandle count, uint64_t countOffset, uint32_t maxDraws) {
    work();
    const BufferInfo ib = m_dev.buffer(indexBuffer), ab = m_dev.buffer(args), cb = m_dev.buffer(count);
    if (!m_inPass || !ib.resource || !ab.resource || !cb.resource || maxDraws == 0) return;
    flushRoot();
    D3D12_INDEX_BUFFER_VIEW view{ib.resource->GetGPUVirtualAddress() + ib.offset,
                                 UINT(std::min<uint64_t>(ib.size, UINT_MAX)), DXGI_FORMAT_R32_UINT};
    m_list->IASetIndexBuffer(&view);
    m_list->ExecuteIndirect(m_dev.drawSignature.get(), maxDraws, ab.resource, ab.offset + argsOffset, cb.resource,
                            cb.offset + countOffset);
    graphicsRootUndefined();
}

void D3D12CommandList::drawMeshTasks(uint32_t x, uint32_t y, uint32_t z, uint32_t drawId) {
    work();
    if (!m_inPass) return;
    flushRoot();
    m_root[kDrawIdRootWord] = drawId;
    m_list->SetGraphicsRoot32BitConstant(0, drawId, kDrawIdRootWord);
    m_list->DispatchMesh(x, y, z);
}

// As drawIndexedIndirectCount, with the mesh command signature.
void D3D12CommandList::drawMeshTasksIndirectCount(BufferHandle args, uint64_t argsOffset, BufferHandle count,
                                                  uint64_t countOffset, uint32_t maxDraws) {
    work();
    const BufferInfo ab = m_dev.buffer(args), cb = m_dev.buffer(count);
    if (!m_inPass || !ab.resource || !cb.resource || maxDraws == 0 || !m_dev.meshSignature) return;
    flushRoot();
    m_list->ExecuteIndirect(m_dev.meshSignature.get(), maxDraws, ab.resource, ab.offset + argsOffset, cb.resource,
                            cb.offset + countOffset);
    graphicsRootUndefined();
}

void D3D12CommandList::copyBuffer(BufferHandle dst, uint64_t dstOffset, BufferHandle src, uint64_t srcOffset,
                                  uint64_t size) {
    work();
    const BufferInfo d = m_dev.buffer(dst), s = m_dev.buffer(src);
    if (bufferRangeProblem(d.size, dstOffset, size) || bufferRangeProblem(s.size, srcOffset, size)) return;  // RHI-059
    if (d.resource && s.resource)
        m_list->CopyBufferRegion(d.resource, d.offset + dstOffset, s.resource, s.offset + srcOffset, size);
}

// One subresource's footprint at `offset` in `buffer`, `r`'s size, with the
// caller's row pitch (a multiple of 256, validation's rule) instead of the
// tight one. Plane 0: depth, for a depth format.
static D3D12_TEXTURE_COPY_LOCATION footprint(ID3D12Device* device, const TextureInfo& t, const TextureRegion& r,
                                             ID3D12Resource* buffer, uint64_t offset, uint32_t rowPitch,
                                             uint32_t layer) {
    D3D12_RESOURCE_DESC desc = descOf(t.resource);
    D3D12_TEXTURE_COPY_LOCATION loc{};
    loc.pResource = buffer;
    loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    const UINT sub = r.mip + layer * t.mips;
    device->GetCopyableFootprints(&desc, sub, 1, offset, &loc.PlacedFootprint, nullptr, nullptr, nullptr);
    loc.PlacedFootprint.Offset = offset;
    loc.PlacedFootprint.Footprint.Width = r.width;
    loc.PlacedFootprint.Footprint.Height = r.height;
    loc.PlacedFootprint.Footprint.Depth = r.depth;  // ABI 0.36: slices of a 3D texture
    loc.PlacedFootprint.Footprint.RowPitch = rowPitch;
    return loc;
}

static D3D12_TEXTURE_COPY_LOCATION subresource(const TextureInfo& t, const TextureRegion& r, uint32_t layer) {
    D3D12_TEXTURE_COPY_LOCATION loc{};
    loc.pResource = t.resource;
    loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    loc.SubresourceIndex = r.mip + layer * t.mips;
    return loc;
}

static bool resolved(const TextureInfo& t, const TextureRegion& r, TextureRegion& out) {
    return !regionProblem(t.format, t.width, t.height, t.mips, t.layers, r, out, t.depth);
}

// ABI 0.36: a layer's bytes in the buffer (its images, rowPitch * rows each).
static uint64_t layerBytes(const TextureInfo& t, const TextureRegion& r, uint32_t rowPitch) {
    const uint32_t bh = std::max<uint32_t>(formatInfo(t.format).blockHeight, 1);
    return uint64_t(rowPitch) * ((r.height + bh - 1) / bh) * r.depth;
}

void D3D12CommandList::copyBufferToTexture(TextureHandle dst, const TextureRegion& wanted, BufferHandle src,
                                           uint64_t srcOffset, uint32_t rowPitch) {
    work();
    TextureInfo t;
    TextureRegion r;
    const BufferInfo b = m_dev.buffer(src);
    if (!b.resource || !m_dev.texture(dst, t) || !resolved(t, wanted, r)) return;
    if (textureCopyProblem(t.format, r.width, r.height, rowPitch, srcOffset, b.size, r.depth, r.layerCount))
        return;  // RHI-059
    for (uint32_t l = 0; l < r.layerCount; ++l) {  // one subresource a layer
        const uint64_t at = b.offset + srcOffset + l * layerBytes(t, r, rowPitch);
        D3D12_TEXTURE_COPY_LOCATION from = footprint(m_dev.device.get(), t, r, b.resource, at, rowPitch, r.layer + l);
        D3D12_TEXTURE_COPY_LOCATION to = subresource(t, r, r.layer + l);
        m_list->CopyTextureRegion(&to, r.x, r.y, r.z, &from, nullptr);
    }
}

void D3D12CommandList::copyTextureToBuffer(BufferHandle dst, uint64_t dstOffset, uint32_t rowPitch,
                                           TextureHandle src, const TextureRegion& wanted) {
    work();
    TextureInfo t;
    TextureRegion r;
    const BufferInfo b = m_dev.buffer(dst);
    if (!b.resource || !m_dev.texture(src, t) || !resolved(t, wanted, r)) return;
    if (textureCopyProblem(t.format, r.width, r.height, rowPitch, dstOffset, b.size, r.depth, r.layerCount))
        return;  // RHI-059
    const D3D12_BOX box{r.x, r.y, r.z, r.x + r.width, r.y + r.height, r.z + r.depth};
    for (uint32_t l = 0; l < r.layerCount; ++l) {
        const uint64_t at = b.offset + dstOffset + l * layerBytes(t, r, rowPitch);
        D3D12_TEXTURE_COPY_LOCATION to = footprint(m_dev.device.get(), t, r, b.resource, at, rowPitch, r.layer + l);
        D3D12_TEXTURE_COPY_LOCATION from = subresource(t, r, r.layer + l);
        m_list->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
    }
}

void D3D12CommandList::copyTexture(TextureHandle dst, const TextureRegion& dstAt, TextureHandle src,
                                   const TextureRegion& srcRegion) {
    work();
    TextureInfo d, s;
    TextureRegion sr, dr;
    if (!m_dev.texture(dst, d) || !m_dev.texture(src, s) || d.format != s.format || !resolved(s, srcRegion, sr)) return;
    TextureRegion at = dstAt;
    at.width = sr.width;
    at.height = sr.height;
    at.depth = sr.depth;
    at.layerCount = sr.layerCount;
    if (!resolved(d, at, dr)) return;
    const D3D12_BOX box{sr.x, sr.y, sr.z, sr.x + sr.width, sr.y + sr.height, sr.z + sr.depth};
    for (uint32_t l = 0; l < sr.layerCount; ++l) {
        D3D12_TEXTURE_COPY_LOCATION to = subresource(d, dr, dr.layer + l), from = subresource(s, sr, sr.layer + l);
        m_list->CopyTextureRegion(&to, dr.x, dr.y, dr.z, &from, &box);
    }
}

// RHI-015: room in this list's upload chunks, filled with `value`.
bool D3D12CommandList::fillSpace(uint64_t bytes, uint32_t value, ID3D12Resource*& resource, uint64_t& offset) {
    if (m_fillChunk < m_fill.size() && m_fillOffset + bytes > kFillChunkBytes) {
        ++m_fillChunk;
        m_fillOffset = 0;
    }
    if (m_fillChunk == m_fill.size()) {
        FillChunk c;
        D3D12_RESOURCE_DESC1 rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = kFillChunkBytes;
        rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        void* p = nullptr;
        if (FAILED(m_dev.device->CreateCommittedResource3(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_BARRIER_LAYOUT_UNDEFINED,
                                                          nullptr, nullptr, 0, nullptr, __uuidof(ID3D12Resource),
                                                          c.resource.putVoid())) ||
            FAILED(c.resource->Map(0, nullptr, &p)))
            return false;  // out of memory: the clear is not recorded
        c.words = static_cast<uint32_t*>(p);
        m_dev.addInternal(MemoryKind::Upload, kFillChunkBytes);  // RHI-057: kept with the list
        m_fill.push_back(std::move(c));
    }
    FillChunk& c = m_fill[m_fillChunk];
    std::fill(c.words + m_fillOffset / 4, c.words + (m_fillOffset + bytes) / 4, value);
    resource = c.resource.get();
    offset = m_fillOffset;
    m_fillOffset += bytes;
    return true;
}

// D3D12 has no buffer fill: one chunk of the pattern, copied across the range.
void D3D12CommandList::clearBuffer(BufferHandle buffer, uint64_t offset, uint64_t size, uint32_t value) {
    work();
    const BufferInfo b = m_dev.buffer(buffer);
    if (!b.resource || offset % 4 || size % 4 || !size || bufferRangeProblem(b.size, offset, size)) return;
    const uint64_t chunk = std::min(size, kFillChunkBytes);
    ID3D12Resource* src = nullptr;
    uint64_t at = 0;
    if (!fillSpace(chunk, value, src, at)) return;
    for (uint64_t done = 0; done < size; done += chunk)
        m_list->CopyBufferRegion(b.resource, b.offset + offset + done, src, at, std::min(chunk, size - done));
}

// RHI-015: in ColorTarget (RENDER_TARGET) or DepthTarget (DEPTH_STENCIL_WRITE)
// layout, as a pass that clears it has: D3D12 clears it there directly.
void D3D12CommandList::clearTexture(TextureHandle texture, uint32_t mip, uint32_t layer, const float color[4],
                                    float depth, uint8_t stencil) {
    work();
    TextureInfo t;
    TextureRegion r;
    if (!m_dev.texture(texture, t) || !resolved(t, TextureRegion{.mip = mip, .layer = layer}, r)) return;
    const FormatInfo fi = formatInfo(t.format);
    const bool isDepth = (fi.flags & FormatFlag_Depth) != 0;
    uint32_t slot = UINT32_MAX;
    D3D12_CPU_DESCRIPTOR_HANDLE h{};
    if (!m_dev.clearView(t, mip, layer, isDepth, slot, h)) return;  // out of descriptors: not recorded
    if (isDepth) {
        const D3D12_CLEAR_FLAGS flags =
            D3D12_CLEAR_FLAG_DEPTH | ((fi.flags & FormatFlag_Stencil) ? D3D12_CLEAR_FLAG_STENCIL : D3D12_CLEAR_FLAGS(0));
        m_list->ClearDepthStencilView(h, flags, depth, stencil, 0, nullptr);
    } else {
        m_list->ClearRenderTargetView(h, color, 0, nullptr);
    }
    m_dev.giveClearView(isDepth, slot);
}

// ---- queries (RHI-020) ----------------------------------------------------------
void D3D12CommandList::beginQuery(QueryHeapHandle heap, uint32_t index) {
    work();
    const QueryPool q = m_dev.queryPool(heap);
    if (!q.heap || index >= q.count) return;
    m_list->BeginQuery(q.heap.get(), d3dQueryType(q.type), index);
}
void D3D12CommandList::endQuery(QueryHeapHandle heap, uint32_t index) {
    work();
    const QueryPool q = m_dev.queryPool(heap);
    if (!q.heap || index >= q.count) return;
    m_list->EndQuery(q.heap.get(), d3dQueryType(q.type), index);
    q.writer[index] = m_queue == QueueType::Compute ? 1 : 0;
    m_queryResolves.emplace_back(q, index);
}
void D3D12CommandList::resolveQueries(QueryHeapHandle heap, uint32_t first, uint32_t count, BufferHandle dst,
                                      uint64_t offset) {
    work();
    const QueryPool q = m_dev.queryPool(heap);
    const BufferInfo b = m_dev.buffer(dst);
    if (!q.heap || !b.resource || q.type == QueryType::PipelineStatistics || !rangeInside(first, count, q.count) ||
        !count || bufferRangeProblem(b.size, offset, uint64_t(count) * 8))
        return;
    m_list->ResolveQueryData(q.heap.get(), d3dQueryType(q.type), first, count, b.resource, b.offset + offset);
}

// ---- debug labels (RHI-016) --------------------------------------------------
// PIX's ANSI event encoding (metadata 1: a NUL-terminated string), which PIX
// and RenderDoc read without WinPixEventRuntime. The colour is not carried:
// PIX's coloured events need its runtime's encoding.
constexpr UINT kPixEventAnsi = 1;
void D3D12CommandList::beginLabel(const char* name, const float*) {
    const char* s = name ? name : "";
    m_list->BeginEvent(kPixEventAnsi, s, UINT(std::strlen(s) + 1));
}
void D3D12CommandList::endLabel() { m_list->EndEvent(); }
void D3D12CommandList::insertLabel(const char* name, const float*) {
    const char* s = name ? name : "";
    m_list->SetMarker(kPixEventAnsi, s, UINT(std::strlen(s) + 1));
}

// RHI-022: one build, or an update (PERFORM_UPDATE from src), at the
// acceleration-structure build sync.
void D3D12CommandList::buildAccelStruct(const AccelBuildDesc& d) {
    if (!m_dev.rayQuery()) return;
    work();
    const D3D12_GPU_VIRTUAL_ADDRESS dst = m_dev.accelAddress(d.dst);
    const D3D12_GPU_VIRTUAL_ADDRESS src = d.src.valid() ? m_dev.accelAddress(d.src) : 0;
    const BufferInfo scratch = m_dev.buffer(d.scratch);
    if (!dst || (d.src.valid() && !src) || !scratch.resource || d.scratchOffset > scratch.size) return;  // validation reports
    std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geoms;
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC desc{};
    if (m_dev.accelInputs(d.inputs, geoms, desc.Inputs)) return;
    if (src) {
        desc.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
        desc.SourceAccelerationStructureData = src;
    }
    desc.DestAccelerationStructureData = dst;
    const uint64_t at = scratch.resource->GetGPUVirtualAddress() + scratch.offset + d.scratchOffset;
    desc.ScratchAccelerationStructureData = (at + D3D12Device::kAccelAlign - 1) / D3D12Device::kAccelAlign * D3D12Device::kAccelAlign;
    m_list->BuildRaytracingAccelerationStructure(&desc, 0, nullptr);
}

void D3D12CommandList::writeTimestamp(TimestampHeapHandle heap, uint32_t index) {
    work();
    if (!m_dev.timestampFrequency() || m_queue == QueueType::Copy) return;  // validation reports the copy queue
    const TimestampPool t = m_dev.timestampPool(heap);
    if (!t.heap || index >= t.count) return;
    m_list->EndQuery(t.heap.get(), D3D12_QUERY_TYPE_TIMESTAMP, index);
    t.writer[index] = m_queue == QueueType::Compute ? 1 : 0;
    m_resolves.emplace_back(t, index);
}

}  // namespace

// ---- device-loss evidence (RHI-017) -------------------------------------------------

const char* breadcrumbOp(D3D12_AUTO_BREADCRUMB_OP op) {
    static const char* const names[] = {
        "SetMarker", "BeginEvent", "EndEvent", "DrawInstanced", "DrawIndexedInstanced", "ExecuteIndirect", "Dispatch",
        "CopyBufferRegion", "CopyTextureRegion", "CopyResource", "CopyTiles", "ResolveSubresource",
        "ClearRenderTargetView", "ClearUnorderedAccessView", "ClearDepthStencilView", "ResourceBarrier",
        "ExecuteBundle", "Present", "ResolveQueryData", "BeginSubmission", "EndSubmission", "DecodeFrame",
        "ProcessFrames", "AtomicCopyBufferUint", "AtomicCopyBufferUint64", "ResolveSubresourceRegion",
        "WriteBufferImmediate", "DecodeFrame1", "SetProtectedResourceSession", "DecodeFrame2", "ProcessFrames1",
        "BuildRaytracingAccelerationStructure", "EmitRaytracingAccelerationStructurePostbuildInfo",
        "CopyRaytracingAccelerationStructure", "DispatchRays", "InitializeMetaCommand", "ExecuteMetaCommand",
        "EstimateMotion", "ResolveMotionVectorHeap", "SetPipelineState1", "InitializeExtensionCommand",
        "ExecuteExtensionCommand", "DispatchMesh", "EncodeFrame", "ResolveEncoderOutputMetadata", "Barrier",
        // DirectX-Headers' order after Barrier (d3d12.h, D3D12_AUTO_BREADCRUMB_OP).
        "BeginCommandList", "DispatchGraph", "SetProgram", "EncodeFrame1", "ResolveEncoderOutputMetadata1",
        "ResolveInputParamLayout", "ProcessFrames2", "SetWorkGraphMaximumGpuInputRecords"};
    return size_t(op) < std::size(names) ? names[op] : "(a newer operation)";
}

// DRED's lists and strings are the driver's: on a crash path nothing in them
// is trusted (review 2026-10-21). Every walk is capped, a list that comes
// back to a node already seen stops, and no string is read past 256
// characters.
constexpr size_t kDredMaxNodes = 4096, kDredMaxContexts = 4096, kDredMaxChars = 256;

std::string narrow(const wchar_t* w) {
    std::string s;
    if (w)
        for (size_t i = 0; i < kDredMaxChars && w[i]; ++i) s += w[i] < 128 ? char(w[i]) : '?';
    return s;
}
std::string bounded(const char* a, const wchar_t* w) {
    if (!a) return narrow(w);
    size_t n = 0;
    while (n < kDredMaxChars && a[n]) ++n;
    return std::string(a, n);
}

std::string D3D12Device::dredReport() const {
    char line[192];
    std::snprintf(line, sizeof line, "d3d12: GetDeviceRemovedReason 0x%08lx", (unsigned long)device->GetDeviceRemovedReason());
    std::string out = line;
    if (!m_dred) return out + "\nd3d12: no DRED breadcrumbs (create the device with crash_evidence)";
    Com<ID3D12DeviceRemovedExtendedData1> dred;
    if (FAILED(device->QueryInterface(__uuidof(ID3D12DeviceRemovedExtendedData1), dred.putVoid())) || !dred)
        return out + "\nd3d12: DRED is not available on this system";
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 crumbs{};
    if (FAILED(dred->GetAutoBreadcrumbsOutput1(&crumbs))) {
        out += "\nd3d12: DRED has no breadcrumbs (the device was removed without a GPU fault, or by the application)";
    } else {
        // Each command list that did not finish: its queue, and the operations
        // around the one in flight. A count of 0 is a list that had not
        // started, or one stuck at its first operation (DRED cannot tell
        // them apart: a hang in a list's first dispatch reads 0, measured on
        // the GTX 1660), so those are shown too.
        int unfinished = 0;
        size_t walked = 0;
        std::set<const void*> seen;
        for (const D3D12_AUTO_BREADCRUMB_NODE1* n = crumbs.pHeadAutoBreadcrumbNode; n; n = n->pNext) {
            if (++walked > kDredMaxNodes || !seen.insert(n).second) {
                out += "\nd3d12 DRED: (the breadcrumb list goes on past what is read, or loops; stopped)";
                break;
            }
            const UINT done = n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0;
            if (done >= n->BreadcrumbCount || !n->pCommandHistory) continue;  // finished
            ++unfinished;
            const std::string list = bounded(n->pCommandListDebugNameA, n->pCommandListDebugNameW);
            const std::string queue = bounded(n->pCommandQueueDebugNameA, n->pCommandQueueDebugNameW);
            std::snprintf(line, sizeof line, "\nd3d12 DRED: %s on %s stopped after %u of %u operations%s:",
                          list.empty() ? "a command list" : list.c_str(), queue.empty() ? "a queue" : queue.c_str(), done,
                          n->BreadcrumbCount, done == 0 ? " (not started, or stuck at its first)" : "");
            out += line;
            const UINT first = done > 4 ? done - 4 : 0, last = std::min(n->BreadcrumbCount, done + 3);
            const UINT contexts = n->pBreadcrumbContexts ? std::min<UINT>(n->BreadcrumbContextsCount, UINT(kDredMaxContexts)) : 0;
            for (UINT i = first; i < last; ++i) {
                std::string context;
                for (UINT c = 0; c < contexts; ++c)
                    if (n->pBreadcrumbContexts[c].BreadcrumbIndex == i)
                        context = " \"" + narrow(n->pBreadcrumbContexts[c].pContextString) + "\"";
                std::snprintf(line, sizeof line, "\n  %s %u %s", i == done ? "->" : i < done ? "  " : "  ?", i,
                              breadcrumbOp(n->pCommandHistory[i]));
                out += line + context;
            }
            if (unfinished >= 8) {
                out += "\nd3d12 DRED: (more command lists not shown)";
                break;
            }
        }
        if (!unfinished) {
            std::snprintf(line, sizeof line,
                          "\nd3d12 DRED: no command list stopped part-way (DRED marks an operation done once the GPU "
                          "issues it, so a shader that never ends, a hang, still reads done); the %zu it recorded:",
                          walked);
            out += line;
            // Each one with its operations: the lists the GPU had when it was
            // removed (measured on the GTX 1660: a hung dispatch's list, 4 of
            // 4 done).
            size_t k = 0;
            std::set<const void*> again;
            for (const D3D12_AUTO_BREADCRUMB_NODE1* n = crumbs.pHeadAutoBreadcrumbNode; n && k < 8 && again.insert(n).second;
                 n = n->pNext, ++k) {
                const UINT done = n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0;
                const std::string list = bounded(n->pCommandListDebugNameA, n->pCommandListDebugNameW);
                const std::string queue = bounded(n->pCommandQueueDebugNameA, n->pCommandQueueDebugNameW);
                std::snprintf(line, sizeof line, "\n  %s on %s: %u of %u done:", list.empty() ? "a list" : list.c_str(),
                              queue.empty() ? "a queue" : queue.c_str(), done, n->BreadcrumbCount);
                out += line;
                const UINT shown = n->pCommandHistory ? std::min<UINT>(n->BreadcrumbCount, 16) : 0;
                for (UINT i = 0; i < shown; ++i) out += std::string(i ? ", " : " ") + breadcrumbOp(n->pCommandHistory[i]);
                if (n->BreadcrumbCount > shown) out += ", ...";
            }
        }
    }
    D3D12_DRED_PAGE_FAULT_OUTPUT1 fault{};
    if (SUCCEEDED(dred->GetPageFaultAllocationOutput1(&fault)) && fault.PageFaultVA) {
        std::snprintf(line, sizeof line, "\nd3d12 DRED: page fault at GPU address 0x%llx", (unsigned long long)fault.PageFaultVA);
        out += line;
        auto list = [&](const D3D12_DRED_ALLOCATION_NODE1* n, const char* what) {
            std::set<const void*> seenHere;
            for (int k = 0; n && k < 8 && seenHere.insert(n).second; n = n->pNext, ++k) {
                const std::string nm = bounded(n->ObjectNameA, n->ObjectNameW);
                out += std::string("\n  ") + what + ": " + (nm.empty() ? "(unnamed)" : nm);
            }
        };
        list(fault.pHeadExistingAllocationNode, "allocated there");
        list(fault.pHeadRecentFreedAllocationNode, "freed there recently");
    }
    return out;
}

Result<std::unique_ptr<Device>> createD3D12Device(const BackendOptions& options) { return D3D12Device::create(options); }

}  // namespace rhi::core::detail
