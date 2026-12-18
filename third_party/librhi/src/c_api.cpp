// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// c_api.cpp — include/rhi/rhi.h implemented over the internal C++ core.
//
// Nothing here decides anything: it reads `struct_size` bytes of each
// descriptor (the rest is zero), maps zero to each field's default, converts
// to the core types, and records the message of any failure for
// rhiGetLastErrorMessage(). The only state it owns is RhiDevice, which keeps
// the caller's C validation callback alive for the device's lifetime.
#include "rhi/rhi.h"
#include "rhi/rhi_layer.h"

#include <algorithm>
#include <cstddef>
#include <new>
#include <string>
#include <type_traits>
#include <stdexcept>
#include <cstring>
#include <memory>
#include <vector>

#include "common/probes.h"  // RHI-025 (nothing unless RHI_PERF_PROBES)
#include "core/device.h"
#include "core/formats.h"

namespace core = rhi::core;

struct RhiDevice {
    RhiValidationCallback callback = nullptr;
    void* user = nullptr;
    RhiAllocationCallbacks cpu{};  // RHI-019c: the caller's, copied; outlives `device`
    std::unique_ptr<core::Device> device;
};

namespace {
// RHI-019c: the core allocator's calls, into the caller's C callbacks.
void* cpuAlloc(void* user, size_t size, size_t align, uint32_t tag) {
    auto* c = static_cast<const RhiAllocationCallbacks*>(user);
    return c->alloc(c->user, size, align, RhiAllocationTag(tag));
}
void cpuFree(void* user, void* p, size_t size, size_t align, uint32_t tag) {
    auto* c = static_cast<const RhiAllocationCallbacks*>(user);
    c->free(c->user, p, size, align, RhiAllocationTag(tag));
}
}  // namespace

namespace {

// Only a core::Message is stored (RHI-044): static, NUL-terminated, built at
// compile time, so the pointer handed to the caller never dangles.
thread_local const char* t_lastError = "";
void setLastError(core::Message m) noexcept { t_lastError = m.c_str(); }

RhiResult fail(RhiResult r, core::Message message) {
    setLastError(message);
    return r;
}

RhiResult toResult(core::ErrorCode c) {
    switch (c) {
        case core::ErrorCode::BackendNotBuilt: return RHI_ERROR_BACKEND_NOT_BUILT;
        case core::ErrorCode::MissingCapability: return RHI_ERROR_MISSING_CAPABILITY;
        case core::ErrorCode::OutOfDescriptors: return RHI_ERROR_OUT_OF_DESCRIPTORS;
        case core::ErrorCode::OutOfMemory: return RHI_ERROR_OUT_OF_MEMORY;
        case core::ErrorCode::InvalidArgument: return RHI_ERROR_INVALID_ARGUMENT;
        case core::ErrorCode::StaleHandle: return RHI_ERROR_STALE_HANDLE;
        case core::ErrorCode::DeviceLost: return RHI_ERROR_DEVICE_LOST;
        case core::ErrorCode::SurfaceLost: return RHI_ERROR_SURFACE_LOST;
        case core::ErrorCode::NotReady: return RHI_ERROR_NOT_READY;
    }
    return RHI_ERROR_INVALID_ARGUMENT;
}

RhiResult fail(const core::Error& e) { return fail(toResult(e.code), e.message); }

// No exception may cross the C boundary: through extern "C" it terminates the
// program, and from Rust or Zig it is undefined behaviour. Every entry point
// runs inside one of these. An allocation failure becomes
// RHI_ERROR_OUT_OF_MEMORY; anything else is reported the same way with its own
// message, since the caller can do nothing more specific with it.
// RHI-063 (review 2026-10-21): inside rhiQueueRunLocked's callback this
// thread holds librhi's lock for a queue (on Metal and D3D12 the device's),
// so almost any librhi call from there would deadlock. Every entry point
// refuses instead: the callback may make native calls only.
thread_local int t_queueLocked = 0;

// RHI-025: each entry's lambda is inlined into its guard by force, one call
// fewer per command, and less of the per-call cost left to where the linker
// happens to put each function (perf-ab, 2026-10-23). MSVC never inlines a
// function with a try block (C4714), so there guard stays a call of its own.
#if defined(_MSC_VER) && !defined(__clang__)
#define RHI_FORCE_INLINE inline
#define RHI_INLINE_CALLS [[msvc::forceinline_calls]]
#else
#define RHI_FORCE_INLINE inline __attribute__((always_inline))
#define RHI_INLINE_CALLS
#endif

template <class R, class F>
RHI_FORCE_INLINE R guard(R onError, F&& f) noexcept {
#ifdef RHI_ABLATE_GUARD  // RHI-025, measuring only: the wrapper's own cost
    (void)onError;
    return f();
#endif
    if (t_queueLocked) {
        setLastError("a librhi call from inside rhiQueueRunLocked's callback, refused (it would deadlock; the callback may make native calls only)");
        if constexpr (std::is_same_v<R, RhiResult>) return RHI_ERROR_INVALID_ARGUMENT;
        return onError;
    }
    try {
        RHI_INLINE_CALLS return f();
    } catch (const std::bad_alloc&) {
        setLastError("out of memory (std::bad_alloc inside librhi)");
    } catch (const std::length_error&) {
        setLastError("out of memory (an allocation size was too large)");
    } catch (...) {
        setLastError("internal error: an exception reached the C boundary");
    }
    return onError;
}
template <class F>
RHI_FORCE_INLINE void guardVoid(F&& f) noexcept {
    guard<int>(0, [&] {
        RHI_INLINE_CALLS f();
        return 0;
    });
}

// Reads a caller's struct of any version: a newer caller's extra bytes are
// ignored, an older caller's missing fields read as zero.
template <class T>
T read(const T* in) {
    T out{};
    if (in) std::memcpy(&out, in, std::min<size_t>(in->struct_size, sizeof(T)));
    return out;
}

template <class C, class H>
H fromC(C h) {
    // Generation 0 never names a live slot (handle_pool.h), so it is "none".
    return h.generation == 0 ? H{} : H{h.index, h.generation};
}
template <class C, class H>
C toC(H h) {
    return {h.index, h.generation};
}

core::Format fmt(RhiFormat f) { return core::Format(uint16_t(f)); }
core::QueueType queue(RhiQueue q) { return core::QueueType(uint8_t(q)); }

// RHI-044: reserved words must be zero (rhi.h's ABI rules). Creation calls
// refuse others; commands and submissions pass a flag for validation.
template <class T, size_t N>
bool anyNonZero(const T (&words)[N]) {
    for (const T& w : words)
        if (w) return true;
    return false;
}
bool reservedZero(const RhiShaderBytes& s) { return !anyNonZero(s.reserved); }
bool specReservedZero(const RhiSpecConstant* c, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i)
        if (anyNonZero(c[i].reserved)) return false;
    return true;
}
static_assert(sizeof(RhiSpecConstant) == sizeof(core::SpecConstant) &&
              offsetof(RhiSpecConstant, value) == offsetof(core::SpecConstant, value));

core::ShaderBytes shader(const RhiShaderBytes& s) {
    return {{static_cast<const std::byte*>(s.code), s.code ? s.size : 0}, s.entry_point ? s.entry_point : "main"};
}

core::CommandList* cmd(RhiCommandList* cl) { return reinterpret_cast<core::CommandList*>(cl); }
core::SharedTimeline* tl(RhiSharedTimeline* t) { return reinterpret_cast<core::SharedTimeline*>(t); }
core::ExternalHandle ext(const RhiExternalHandle& h) {
    return {core::ExternalHandleType(uint32_t(h.type)), h.value, h.size};
}
RhiExternalHandle ext(const core::ExternalHandle& h) {
    return {RhiExternalHandleType(uint32_t(h.type)), 0, h.value, h.size};
}

// ---- RHI-061: the boundary checks what it is given ---------------------------
// Every enum's values run from 0 to its last enumerator without gaps
// (rhi.h), so a value is known when it is below that enumerator + 1. Each
// count is tied to its last enumerator by name, so appending one keeps it
// right. A value cast from anything else (a negative int, 99) is refused,
// never mapped to a default.
template <class E>
struct EnumCount;
#define RHI_ENUM_COUNT(E, LAST)                                \
    template <>                                                \
    struct EnumCount<E> {                                      \
        static constexpr uint32_t value = uint32_t(LAST) + 1; \
    }
RHI_ENUM_COUNT(RhiBackend, RHI_BACKEND_METAL);
RHI_ENUM_COUNT(RhiQueue, RHI_QUEUE_COPY);
RHI_ENUM_COUNT(RhiMemory, RHI_MEMORY_READBACK);
RHI_ENUM_COUNT(RhiFormat, RHI_FORMAT_RGBA32_SINT);
RHI_ENUM_COUNT(RhiTextureDimension, RHI_TEXTURE_CUBE);
RHI_ENUM_COUNT(RhiTextureViewType, RHI_TEXTURE_VIEW_3D);  // RHI-064
RHI_ENUM_COUNT(RhiFilter, RHI_FILTER_NEAREST);
RHI_ENUM_COUNT(RhiAddressMode, RHI_ADDRESS_CLAMP_TO_BORDER);
RHI_ENUM_COUNT(RhiBorderColor, RHI_BORDER_OPAQUE_WHITE);       // RHI-066
RHI_ENUM_COUNT(RhiSamplerReduction, RHI_REDUCTION_MAX);
RHI_ENUM_COUNT(RhiDepthResolveMode, RHI_DEPTH_RESOLVE_MAX);  // RHI-068
RHI_ENUM_COUNT(RhiCullMode, RHI_CULL_FRONT);
RHI_ENUM_COUNT(RhiBlendMode, RHI_BLEND_ADDITIVE);
RHI_ENUM_COUNT(RhiLoadOp, RHI_LOAD_LOAD);
RHI_ENUM_COUNT(RhiStoreOp, RHI_STORE_DISCARD);
RHI_ENUM_COUNT(RhiLayout, RHI_LAYOUT_COMMON);
RHI_ENUM_COUNT(RhiBufferWriter, RHI_BUFFER_WRITER_ANY);
RHI_ENUM_COUNT(RhiTopology, RHI_TOPOLOGY_POINT_LIST);
RHI_ENUM_COUNT(RhiCompareOp, RHI_COMPARE_ALWAYS);
RHI_ENUM_COUNT(RhiStencilOp, RHI_STENCIL_DECREMENT_WRAP);
RHI_ENUM_COUNT(RhiFillMode, RHI_FILL_WIREFRAME);
RHI_ENUM_COUNT(RhiFrontFace, RHI_FRONT_FACE_COUNTER_CLOCKWISE);
RHI_ENUM_COUNT(RhiBlendFactor, RHI_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA);
RHI_ENUM_COUNT(RhiBlendOp, RHI_BLEND_OP_MAX);
RHI_ENUM_COUNT(RhiIndirectKind, RHI_INDIRECT_DRAW);
RHI_ENUM_COUNT(RhiExternalHandleType, RHI_EXTERNAL_HANDLE_METAL_SHARED_EVENT);
RHI_ENUM_COUNT(RhiIndexType, RHI_INDEX_UINT16);
RHI_ENUM_COUNT(RhiQueryType, RHI_QUERY_PIPELINE_STATISTICS);
RHI_ENUM_COUNT(RhiAccelType, RHI_ACCEL_TOP);
#undef RHI_ENUM_COUNT
// The queue values index the core's per-queue arrays: the same count.
static_assert(EnumCount<RhiQueue>::value == core::kQueueTypeCount);
template <class E>
bool known(E v) {
    return uint32_t(v) < EnumCount<E>::value;
}
// An array the caller passes with its count: NULL only when the count is 0.
template <class T>
bool present(const T* p, uint64_t count) {
    return count == 0 || p != nullptr;
}
// A command the C API cannot convert is skipped, never half-recorded: the
// reason goes to rhiGetLastErrorMessage and, through the validation device,
// to the caller's callback.
void refuse(RhiCommandList* cl, core::Message why) {
    setLastError(why);
    cmd(cl)->refused(why);
}
// Shader bytes: code NULL only with size 0.
// The lists of a submission: the array with its count, and no NULL in it.
core::Message listsProblem(RhiCommandList* const* lists, uint32_t count) {
    if (!present(lists, count)) return "lists is NULL with a count";
    for (uint32_t i = 0; i < count; ++i)
        if (!lists[i]) return "lists[]: a command list is NULL";
    return {};
}
bool shaderOk(const RhiShaderBytes& b) { return b.code || b.size == 0; }

void forwardValidation(std::string_view message, void* user) {
    auto* d = static_cast<RhiDevice*>(user);
    d->callback(message.data(), message.size(), d->user);
}

// The core values match the C ones by construction; these keep it that way.
static_assert(uint16_t(core::Format::BC7Srgb) == RHI_FORMAT_BC7_SRGB);
static_assert(uint16_t(core::Format::BC1Unorm) == RHI_FORMAT_BC1_UNORM);
static_assert(uint16_t(core::Format::R8Unorm) == RHI_FORMAT_R8_UNORM);
static_assert(uint16_t(core::Format::D32FloatS8Uint) == RHI_FORMAT_D32_FLOAT_S8_UINT);
static_assert(uint16_t(core::Format::R64Uint) == RHI_FORMAT_R64_UINT);
static_assert(uint16_t(core::Format::BC6HSfloat) == RHI_FORMAT_BC6H_SFLOAT);  // RHI-014
static_assert(uint16_t(core::Format::RGBA32Sint) == RHI_FORMAT_RGBA32_SINT);  // RHI-067: the last
static_assert(uint32_t(core::FormatFlag_Integer) == RHI_FORMAT_FLAG_INTEGER);
static_assert(uint32_t(core::FormatSupport_DepthStencil) == RHI_FORMAT_SUPPORT_DEPTH_STENCIL);
static_assert(uint8_t(core::QueueType::Copy) == RHI_QUEUE_COPY);
static_assert(uint32_t(core::Stage_AccelBuild) == RHI_STAGE_ACCEL_BUILD);
static_assert(uint32_t(core::Access_HostRead) == RHI_ACCESS_HOST_READ);
static_assert(uint32_t(core::Access_AccelRead) == RHI_ACCESS_ACCEL_READ);  // RHI-022
static_assert(uint32_t(core::Access_AccelWrite) == RHI_ACCESS_ACCEL_WRITE);
static_assert(uint32_t(core::AccelBuild_AllowCompaction) == RHI_ACCEL_ALLOW_COMPACTION);
static_assert(uint8_t(core::Layout::Present) == RHI_LAYOUT_PRESENT);
static_assert(uint8_t(core::Layout::Common) == RHI_LAYOUT_COMMON);
static_assert(uint32_t(core::BufferUsage_AccelStructure) == RHI_BUFFER_USAGE_ACCEL_STRUCTURE);
static_assert(uint32_t(core::TextureUsage_CopyDst) == RHI_TEXTURE_USAGE_COPY_DST);
static_assert(uint32_t(core::TextureUsage_FormatViews) == RHI_TEXTURE_USAGE_FORMAT_VIEWS);  // RHI-064
static_assert(uint32_t(core::Feature::WorkGraphs) == RHI_FEATURE_WORK_GRAPHS);
static_assert(uint32_t(core::Feature::BufferPointers) == RHI_FEATURE_BUFFER_POINTERS);
static_assert(uint32_t(core::Feature::Timestamps) == RHI_FEATURE_TIMESTAMPS);
static_assert(sizeof(RhiDrawIndexedIndirect) == sizeof(core::DrawIndexedIndirect));
static_assert(RHI_ROOT_CONSTANT_WORDS == core::kRootConstantWords);

}  // namespace

// Why a caller built against `v` may not use this library, or null if it may.
//  - 0 is "never set" (RHI_INIT instead of RHI_DEVICE_DESC_INIT), refused at
//    every version: an unset version is not a version.
//  - a different major is refused: the ABI rules hold within one major only.
//  - while the major is 0, the minor must match too. Nothing is promised in
//    0.x, and 0.2 already renumbered enums (RHI_CULL_*, RHI_FILTER_*), so a
//    0.1 caller asking for "no culling" would silently get back-face culling.
//  - from 1.0 on, an OLDER minor is accepted (appended fields read as zero),
//    and a newer one is refused: the library cannot honour what it predates.
static core::Message abiMismatch(uint32_t v) {
    const uint32_t major = v >> 16, minor = v & 0xFFFFu;
    if (v == 0) return "abi_version is not set: build the RhiDeviceDesc with RHI_DEVICE_DESC_INIT";
    if (major != RHI_ABI_VERSION_MAJOR) return "the caller was built against a different rhi.h major version";
    if (minor > RHI_ABI_VERSION_MINOR) return "the caller was built against a newer rhi.h minor version than this library";
    if (RHI_ABI_VERSION_MAJOR == 0 && minor != RHI_ABI_VERSION_MINOR)
        return "the caller was built against a different 0.x rhi.h; before 1.0 every minor version is breaking";
    return {};
}

// RHI-061: what a descriptor names, checked before it is converted.
// RHI-022: the inputs, checked as RHI-061 has every descriptor checked, and converted.
// `geoms` holds the converted geometries for the inputs' span.
core::Message accelInputs(const RhiAccelBuildInputs* in, std::vector<core::AccelTriangles>& geoms,
                          core::AccelBuildInputs& out) {
    if (!in) return "inputs is NULL";
    const RhiAccelBuildInputs s = read(in);
    if (!known(s.type)) return "inputs.type is not a known RhiAccelType";
    if (!present(s.geometries, s.geometry_count)) return "inputs.geometries is NULL with a count";
    geoms.clear();
    geoms.reserve(s.geometry_count);
    for (uint32_t i = 0; i < s.geometry_count; ++i) {
        const RhiAccelTriangles& g = s.geometries[i];
        if (!known(g.index_type)) return "geometries[]: index_type is not a known RhiIndexType";
        if (anyNonZero(g.reserved)) return "geometries[]: reserved must be zero (rhi.h, ABI rules)";
        geoms.push_back({.vertices = fromC<RhiBuffer, core::BufferHandle>(g.vertices),
                         .vertexOffset = g.vertex_offset,
                         .vertexStride = g.vertex_stride ? g.vertex_stride : 12,
                         .vertexCount = g.vertex_count,
                         .indices = fromC<RhiBuffer, core::BufferHandle>(g.indices),
                         .indexOffset = g.index_offset,
                         .index16 = g.index_type == RHI_INDEX_UINT16,
                         .indexCount = g.index_count,
                         .opaque = g.opaque != 0});
    }
    out = {.type = core::AccelType(s.type),
           .flags = s.flags,
           .geometries = geoms,
           .instances = fromC<RhiBuffer, core::BufferHandle>(s.instances),
           .instanceOffset = s.instance_offset,
           .instanceCount = s.instance_count};
    return {};
}

core::Message bufferProblem(const RhiBufferDesc& b) {
    if (!known(b.memory)) return "memory is not a known RhiMemory";
    if (!known(b.writer)) return "writer is not a known RhiBufferWriter";
    return {};
}
core::Message textureProblem(const RhiTextureDesc& t) {
    if (!known(t.dimension)) return "dimension is not a known RhiTextureDimension";
    if (!known(t.format)) return "format is not a known RhiFormat";
    if (!known(t.home_layout)) return "home_layout is not a known RhiLayout";
    return {};
}

core::BufferDesc bufferDesc(const RhiBufferDesc& b) {
    return {.size = b.size,
            .usage = b.usage ? b.usage : uint32_t(RHI_BUFFER_USAGE_STORAGE),
            .memory = core::MemoryKind(uint8_t(b.memory)),
            .debugName = b.debug_name,
            .allowPartialShaderRange = b.allow_partial_shader_range != 0,
            .exportable = b.exportable != 0,
            .writer = core::BufferWriter(uint8_t(b.writer)),
            .block = fromC<RhiMemoryBlock, core::MemoryBlockHandle>(b.block),  // RHI-019a
            .blockOffset = b.block_offset};
}
core::TextureDesc textureDesc(const RhiTextureDesc& t) {
    return {.dimension = core::TextureDimension(uint8_t(t.dimension)),
            .format = fmt(t.format),
            .width = t.width,
            .height = t.height,
            .depthOrLayers = t.depth_or_layers ? t.depth_or_layers : 1,
            .mipLevels = t.mip_levels ? t.mip_levels : 1,
            .usage = t.usage ? t.usage : uint32_t(RHI_TEXTURE_USAGE_SAMPLED),
            .debugName = t.debug_name,
            .homeLayout = core::Layout(uint8_t(t.home_layout)),
            .sampleCount = t.sample_count ? t.sample_count : 1,  // RHI-013
            .block = fromC<RhiMemoryBlock, core::MemoryBlockHandle>(t.block),  // RHI-019a
            .blockOffset = t.block_offset};
}
RhiResult requirementsOut(const rhi::core::Result<core::MemoryRequirements>& r, RhiMemoryRequirements* out) {
    if (!r) return fail(r.error());
    RhiMemoryRequirements full{};
    full.struct_size = out->struct_size;
    full.block_flags = r->blockFlags;
    full.size = r->size;
    full.alignment = r->alignment;
    std::memcpy(out, &full, std::min<size_t>(out->struct_size, sizeof full));
    return RHI_SUCCESS;
}

// RHI-025: up to N elements on the stack, each constructed only when it is
// written. A default-constructed `T local[N]` initialised all N on every
// call (16 barriers, about 1 KB, for one barrier), which perf_cpu measured;
// more than N go to the heap, which is rare.
template <class T, size_t N>
class Scratch {
public:
    static_assert(std::is_trivially_destructible_v<T>);
    explicit Scratch(uint32_t n) {
        if (n > N) {
            m_heap.reset(new T[n]);
            m_data = m_heap.get();
        }
    }
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
    template <class... A>
    void emplace(uint32_t i, A&&... a) {
        new (m_data + i) T{std::forward<A>(a)...};
    }
    T* data() { return m_data; }

private:
    // RHI-025: typed storage in a union, left unconstructed. A byte array
    // here made MSVC's /GS put a stack cookie check on every barrier call
    // (about 9% of librhi's own time in the Windows profile).
    union {
        T m_local[N];
    };
    // RHI-025: only for more than N; a vector here cost MSVC a construction
    // and a destruction on every call (the barrier path's C boundary).
    std::unique_ptr<T[]> m_heap;
    T* m_data = m_local;
};

extern "C" {

const char* rhiGetLastErrorMessage(void) { return t_lastError; }

#ifdef RHI_PERF_PROBES
// RHI-025, a probes build only (not in rhi.h): the counters, read and reset.
RHI_API void rhiPerfProbes(uint64_t* ticks, uint64_t* calls, int count) {
    for (int i = 0; i < count && i < rhi::probes::kCount; ++i) {
        ticks[i] = rhi::probes::g_ticks[i];
        calls[i] = rhi::probes::g_calls[i];
        rhi::probes::g_ticks[i] = rhi::probes::g_calls[i] = 0;
    }
}
#endif
uint32_t rhiGetAbiVersion(void) { return RHI_ABI_VERSION; }

// ---- device ------------------------------------------------------------------

RhiResult rhiCreateDevice(const RhiDeviceDesc* in, RhiDevice** out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {
    if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out_device is NULL");
    *out = nullptr;
    RhiDeviceDesc d = read(in);
    if (core::Message why = abiMismatch(d.abi_version)) return fail(RHI_ERROR_ABI_MISMATCH, why);
    // RHI-061: an unknown backend is refused; Null only when asked for by name.
    if (!known(d.backend)) return fail(RHI_ERROR_INVALID_ARGUMENT, "backend is not a known RhiBackend");
    auto wrapper = std::make_unique<RhiDevice>();
    wrapper->callback = d.on_validation;
    wrapper->user = d.validation_user;

    core::DeviceDesc cd;
    cd.autoSelect = d.backend == RHI_BACKEND_AUTO;
    switch (d.backend) {
        case RHI_BACKEND_NULL: cd.backend = core::Backend::Null; break;
        case RHI_BACKEND_D3D12: cd.backend = core::Backend::D3D12; break;
        case RHI_BACKEND_VULKAN: cd.backend = core::Backend::Vulkan; break;
        case RHI_BACKEND_METAL: cd.backend = core::Backend::Metal; break;
        default: break;
    }
    cd.validation = d.disable_validation == 0;
    cd.placedOnly = d.placed_only != 0;  // RHI-019a
    cd.deviceBlockBytes = d.device_block_bytes;  // RHI-019c
    cd.hostBlockBytes = d.host_block_bytes;
    cd.maxResources = d.max_resources;  // RHI-057
    // RHI-063: extensions a layer above librhi needs (the present module's).
    if (!present(d.vulkan_instance_extensions, d.vulkan_instance_extension_count) ||
        !present(d.vulkan_device_extensions, d.vulkan_device_extension_count))
        return fail(RHI_ERROR_INVALID_ARGUMENT, "vulkan_*_extensions is NULL with a count");
    for (uint32_t i = 0; i < d.vulkan_instance_extension_count; ++i)
        if (d.vulkan_instance_extensions[i]) cd.vulkanInstanceExtensions.emplace_back(d.vulkan_instance_extensions[i]);
    for (uint32_t i = 0; i < d.vulkan_device_extension_count; ++i)
        if (d.vulkan_device_extensions[i]) cd.vulkanDeviceExtensions.emplace_back(d.vulkan_device_extensions[i]);
    cd.crashEvidence = d.crash_evidence != 0;  // RHI-017
    if (d.cpu_allocator) {
        if (d.cpu_allocator->struct_size < offsetof(RhiAllocationCallbacks, free) + sizeof(void*))
            return fail(RHI_ERROR_INVALID_ARGUMENT, "cpu_allocator: struct_size is not set");
        if (!d.cpu_allocator->alloc != !d.cpu_allocator->free)
            return fail(RHI_ERROR_INVALID_ARGUMENT, "cpu_allocator: give both alloc and free, or neither");
        wrapper->cpu = read(d.cpu_allocator);  // ABI 0.36: of any version
        if (wrapper->cpu.alloc) cd.cpu = {&wrapper->cpu, cpuAlloc, cpuFree};
    }
    if (d.on_validation) {
        cd.onValidationError = forwardValidation;
        cd.validationUser = wrapper.get();
    }
    auto made = core::createDevice(cd);
    if (!made) return fail(made.error());
    wrapper->device = std::move(*made);
    *out = wrapper.release();
    return RHI_SUCCESS;
});
}

void rhiDestroyDevice(RhiDevice* d) {
    guardVoid([&] {  // RHI-061
        if (!d) return;  // like free(NULL)
        d->device->waitIdle();
        delete d;
    });
}

RhiBackend rhiGetBackend(const RhiDevice* d) {
    return guard<RhiBackend>(RHI_BACKEND_AUTO, [&]() -> RhiBackend {  // RHI-061
    if (!d) { setLastError("device is NULL"); return RhiBackend(RHI_BACKEND_AUTO); }
    switch (d->device->backend()) {
        case core::Backend::Null: return RHI_BACKEND_NULL;
        case core::Backend::D3D12: return RHI_BACKEND_D3D12;
        case core::Backend::Vulkan: return RHI_BACKEND_VULKAN;
        case core::Backend::Metal: return RHI_BACKEND_METAL;
    }
    return RHI_BACKEND_AUTO;
});
}

void rhiGetCapabilities(const RhiDevice* d, RhiCapabilities* out) {
    guardVoid([&] {  // RHI-061
    if (!d) { setLastError("device is NULL"); return; }
    if (!out) return;
    const core::Capabilities& c = d->device->capabilities();
    RhiCapabilities full{};
    full.struct_size = out->struct_size;
    full.features = c.features;
    full.max_resource_descriptors = c.maxResourceDescriptors;
    full.max_sampler_descriptors = c.maxSamplerDescriptors;
    full.unified_memory = c.unifiedMemory;
    full.max_storage_buffer_range = c.maxStorageBufferRange;
    full.min_subgroup_size = c.minSubgroupSize;
    full.max_subgroup_size = c.maxSubgroupSize;
    full.max_shared_memory_bytes = c.maxSharedMemoryBytes;
    full.host_coherent = c.hostCoherent;
    full.min_buffer_granularity = c.minBufferGranularity;
    full.accel_instance_bytes = d->device->accelInstanceBytes();  // RHI-022
    std::memcpy(out, &full, std::min<size_t>(out->struct_size, sizeof full));
});
}

RhiResult rhiGetFormatInfo(RhiFormat format, RhiFormatInfo* out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {
        if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out is NULL");
        if (format == RHI_FORMAT_UNKNOWN || !known(format))
            return fail(RHI_ERROR_INVALID_ARGUMENT, "not a known RhiFormat");
        const core::FormatInfo i = core::formatInfo(fmt(format));
        RhiFormatInfo full{};
        full.struct_size = out->struct_size;
        full.block_width = i.blockWidth;
        full.block_height = i.blockHeight;
        full.bytes_per_block = i.bytesPerBlock;
        full.flags = i.flags;
        full.name = i.name;
        std::memcpy(out, &full, std::min<size_t>(out->struct_size, sizeof full));
        return RHI_SUCCESS;
    });
}

uint32_t rhiGetFormatSupport(const RhiDevice* d, RhiFormat format) {
    return guard<uint32_t>(0, [&]() -> uint32_t {  // RHI-061
        if (!d) { setLastError("device is NULL"); return uint32_t(0); }
        if (!known(format)) return 0;
        return d->device->formatSupport(fmt(format));
    });
}

// ---- resources ---------------------------------------------------------------

RhiResult rhiCreateBuffer(RhiDevice* d, const RhiBufferDesc* in, RhiBuffer* out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {  // RHI-061
    if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
    if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out is NULL");
    RhiBufferDesc b = read(in);
    if (core::Message why = bufferProblem(b)) return fail(RHI_ERROR_INVALID_ARGUMENT, why);
    auto r = d->device->createBuffer(bufferDesc(b));
    if (!r) return fail(r.error());
    *out = toC<RhiBuffer>(*r);
    return RHI_SUCCESS;
});
}

RhiResult rhiCreateTexture(RhiDevice* d, const RhiTextureDesc* in, RhiTexture* out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {  // RHI-061
    if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
    if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out is NULL");
    const RhiTextureDesc t = read(in);
    if (core::Message why = textureProblem(t)) return fail(RHI_ERROR_INVALID_ARGUMENT, why);
    auto r = d->device->createTexture(textureDesc(t));
    if (!r) return fail(r.error());
    *out = toC<RhiTexture>(*r);
    return RHI_SUCCESS;
});
}

RhiResult rhiCreateSampler(RhiDevice* d, const RhiSamplerDesc* in, RhiSampler* out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {  // RHI-061
    if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
    if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out is NULL");
    RhiSamplerDesc s = read(in);
    if (!known(s.min_mag) || !known(s.mip)) return fail(RHI_ERROR_INVALID_ARGUMENT, "a filter is not a known RhiFilter");
    if (!known(s.address)) return fail(RHI_ERROR_INVALID_ARGUMENT, "address is not a known RhiAddressMode");
    // RHI-066
    if (s.per_axis_address && (!known(s.address_v) || !known(s.address_w)))
        return fail(RHI_ERROR_INVALID_ARGUMENT, "address_v or address_w is not a known RhiAddressMode");
    if (!known(s.compare)) return fail(RHI_ERROR_INVALID_ARGUMENT, "compare is not a known RhiCompareOp");
    if (!known(s.border_color)) return fail(RHI_ERROR_INVALID_ARGUMENT, "border_color is not a known RhiBorderColor");
    if (!known(s.reduction)) return fail(RHI_ERROR_INVALID_ARGUMENT, "reduction is not a known RhiSamplerReduction");
    if (s.compare_less_equal && s.compare != RHI_COMPARE_DEFAULT && s.compare != RHI_COMPARE_LESS_EQUAL)
        return fail(RHI_ERROR_INVALID_ARGUMENT, "compare_less_equal and another compare are both set");
    auto filter = [](RhiFilter f) { return f == RHI_FILTER_NEAREST ? core::Filter::Nearest : core::Filter::Linear; };
    const auto address = core::AddressMode(uint8_t(s.address));
    core::SamplerDesc cd{.minMag = filter(s.min_mag),
                         .mip = filter(s.mip),
                         .address = address,
                         .addressV = s.per_axis_address ? core::AddressMode(uint8_t(s.address_v)) : address,
                         .addressW = s.per_axis_address ? core::AddressMode(uint8_t(s.address_w)) : address,
                         .maxAnisotropy = s.max_anisotropy > 0 ? s.max_anisotropy : 1.0f,
                         .compare = s.compare_less_equal ? core::CompareOp::LessEqual : core::CompareOp(uint8_t(s.compare)),
                         .border = core::BorderColor(uint8_t(s.border_color)),
                         .reduction = core::SamplerReduction(uint8_t(s.reduction)),
                         .lodBias = s.lod_bias,
                         .minLod = s.lod_clamp ? s.min_lod : 0.0f,
                         .maxLod = s.lod_clamp ? s.max_lod : 1000.0f};
    auto r = d->device->createSampler(cd);
    if (!r) return fail(r.error());
    *out = toC<RhiSampler>(*r);
    return RHI_SUCCESS;
});
}

// ---- pipeline caches (RHI-018) ------------------------------------------------

RhiResult rhiCreatePipelineCache(RhiDevice* d, const RhiPipelineCacheDesc* in, RhiPipelineCache** out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out is NULL");
        *out = nullptr;
        const RhiPipelineCacheDesc s = read(in);
        if (s.size && !s.data) return fail(RHI_ERROR_INVALID_ARGUMENT, "data is NULL with a size");
        auto r = d->device->createPipelineCache({static_cast<const std::byte*>(s.data), s.size});
        if (!r) return fail(r.error());
        *out = reinterpret_cast<RhiPipelineCache*>(r->release());
        return RHI_SUCCESS;
    });
}

void rhiDestroyPipelineCache(RhiDevice* d, RhiPipelineCache* c) {
    guardVoid([&] {
        if (!d) { setLastError("device is NULL"); return; }
        delete reinterpret_cast<core::PipelineCache*>(c);  // NULL: nothing, as delete is
    });
}

RhiBool rhiPipelineCacheLoaded(const RhiPipelineCache* c) {
    return guard<RhiBool>(0, [&]() -> RhiBool {
        if (!c) { setLastError("cache is NULL"); return 0; }
        return reinterpret_cast<const core::PipelineCache*>(c)->loaded();
    });
}

RhiResult rhiGetPipelineCacheData(RhiDevice* d, RhiPipelineCache* c, void* data, size_t* size) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!c) return fail(RHI_ERROR_INVALID_ARGUMENT, "cache is NULL");
        if (!size) return fail(RHI_ERROR_INVALID_ARGUMENT, "size is NULL");
        auto& cache = *reinterpret_cast<core::PipelineCache*>(c);
        std::lock_guard lock(cache.sizedMutex);
        // The bytes call writes the blob the size call measured, so the two
        // agree whatever the cache did in between; without a size call first,
        // the blob is taken now.
        if (!data || cache.sized.empty()) {
            auto r = d->device->pipelineCacheData(cache);
            if (!r) return fail(r.error());
            cache.sized = std::move(*r);
        }
        if (!data) {
            *size = cache.sized.size();
            return RHI_SUCCESS;
        }
        if (*size < cache.sized.size()) return fail(RHI_ERROR_INVALID_ARGUMENT, "size is too small for the cache's data");
        std::memcpy(data, cache.sized.data(), cache.sized.size());
        *size = cache.sized.size();
        cache.sized.clear();
        return RHI_SUCCESS;
    });
}

RhiResult rhiCreateComputePipeline(RhiDevice* d, const RhiComputePipelineDesc* in, RhiPipeline* out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {  // RHI-061
    if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
    if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out is NULL");
    RhiComputePipelineDesc p = read(in);
    if (!reservedZero(p.compute)) return fail(RHI_ERROR_INVALID_ARGUMENT, "RhiShaderBytes.reserved must be zero");
    if (!shaderOk(p.compute)) return fail(RHI_ERROR_INVALID_ARGUMENT, "compute: code is NULL with a size");
    core::ComputePipelineDesc cd;
    cd.compute = shader(p.compute);
    for (int i = 0; i < 3; ++i) cd.threadsPerGroup[i] = p.threads_per_group[i];  // zero: the shader's (RHI-037)
    cd.debugName = p.debug_name;
    if (p.spec_constant_count && !p.spec_constants) return fail(RHI_ERROR_INVALID_ARGUMENT, "spec_constants is NULL");
    if (!specReservedZero(p.spec_constants, p.spec_constant_count))
        return fail(RHI_ERROR_INVALID_ARGUMENT, "RhiSpecConstant.reserved must be zero");
    cd.specialization = {reinterpret_cast<const core::SpecConstant*>(p.spec_constants), p.spec_constant_count};
    cd.requiredSubgroupSize = p.required_subgroup_size;
    cd.fullSubgroups = p.full_subgroups != 0;
    cd.cache = reinterpret_cast<core::PipelineCache*>(p.cache);  // RHI-018
    auto r = d->device->createComputePipeline(cd);
    if (!r) return fail(r.error());
    *out = toC<RhiPipeline>(*r);
    return RHI_SUCCESS;
});
}

RhiResult rhiCreateGraphicsPipeline(RhiDevice* d, const RhiGraphicsPipelineDesc* in, RhiPipeline* out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {  // RHI-061
    if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
    if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out is NULL");
    RhiGraphicsPipelineDesc p = read(in);
    if (!reservedZero(p.vertex) || !reservedZero(p.fragment) || !reservedZero(p.mesh) || !reservedZero(p.task))
        return fail(RHI_ERROR_INVALID_ARGUMENT, "RhiShaderBytes.reserved must be zero");
    if (!shaderOk(p.vertex) || !shaderOk(p.fragment) || !shaderOk(p.mesh) || !shaderOk(p.task))
        return fail(RHI_ERROR_INVALID_ARGUMENT, "a shader's code is NULL with a size");
    if (p.color_count > 8) return fail(RHI_ERROR_INVALID_ARGUMENT, "color_count is more than 8");
    for (uint32_t i = 0; i < p.color_count; ++i)
        if (!known(p.color_formats[i])) return fail(RHI_ERROR_INVALID_ARGUMENT, "color_formats[]: not a known RhiFormat");
    if (!known(p.depth_format)) return fail(RHI_ERROR_INVALID_ARGUMENT, "depth_format is not a known RhiFormat");
    if (!known(p.cull)) return fail(RHI_ERROR_INVALID_ARGUMENT, "cull is not a known RhiCullMode");
    if (!known(p.blend)) return fail(RHI_ERROR_INVALID_ARGUMENT, "blend is not a known RhiBlendMode");
    core::GraphicsPipelineDesc cd;
    cd.vertex = shader(p.vertex);
    cd.fragment = shader(p.fragment);
    cd.mesh = shader(p.mesh);
    cd.task = shader(p.task);
    for (int i = 0; i < 3; ++i) {  // zero: the shaders' (RHI-037)
        cd.threadsPerMeshGroup[i] = p.threads_per_mesh_group[i];
        cd.threadsPerTaskGroup[i] = p.threads_per_task_group[i];
    }
    cd.colorCount = std::min<uint32_t>(p.color_count, 8);
    for (uint32_t i = 0; i < cd.colorCount; ++i) cd.colorFormats[i] = fmt(p.color_formats[i]);
    cd.depthFormat = fmt(p.depth_format);
    cd.cull = p.cull == RHI_CULL_NONE ? core::CullMode::None
              : p.cull == RHI_CULL_FRONT ? core::CullMode::Front
                                         : core::CullMode::Back;
    cd.blend = core::BlendMode(uint8_t(p.blend));
    cd.depthWrite = p.disable_depth_write == 0;
    cd.debugName = p.debug_name;
    if (p.spec_constant_count && !p.spec_constants) return fail(RHI_ERROR_INVALID_ARGUMENT, "spec_constants is NULL");
    if (!specReservedZero(p.spec_constants, p.spec_constant_count))
        return fail(RHI_ERROR_INVALID_ARGUMENT, "RhiSpecConstant.reserved must be zero");
    cd.specialization = {reinterpret_cast<const core::SpecConstant*>(p.spec_constants), p.spec_constant_count};
    // ABI 0.24 (RHI-011): each value in range, or refused naming the field.
    if (!known(p.topology)) return fail(RHI_ERROR_INVALID_ARGUMENT, "topology is not a known RhiTopology");
    if (!known(p.depth_compare)) return fail(RHI_ERROR_INVALID_ARGUMENT, "depth_compare is not a known RhiCompareOp");
    if (!known(p.fill)) return fail(RHI_ERROR_INVALID_ARGUMENT, "fill is not a known RhiFillMode");
    if (!known(p.front_face)) return fail(RHI_ERROR_INVALID_ARGUMENT, "front_face is not a known RhiFrontFace");
    cd.topology = core::Topology(uint8_t(p.topology));
    cd.depthTest = p.disable_depth_test == 0;
    cd.depthCompare = core::CompareOp(uint8_t(p.depth_compare));
    cd.depthClamp = p.depth_clamp != 0;
    cd.stencil = p.stencil_enable != 0;
    for (int f = 0; f < 2; ++f) {
        const RhiStencilFace& face = f ? p.stencil_back : p.stencil_front;
        core::StencilFace& o = f ? cd.stencilBack : cd.stencilFront;
        if (!known(face.fail) || !known(face.depth_fail) || !known(face.pass))
            return fail(RHI_ERROR_INVALID_ARGUMENT, "stencil_front / stencil_back: an op is not a known RhiStencilOp");
        if (!known(face.compare))
            return fail(RHI_ERROR_INVALID_ARGUMENT, "stencil_front / stencil_back: compare is not a known RhiCompareOp");
        if (face.reserved[0] || face.reserved[1])
            return fail(RHI_ERROR_INVALID_ARGUMENT, "RhiStencilFace.reserved must be zero (rhi.h, ABI rules)");
        o = {core::StencilOp(uint8_t(face.fail)), core::StencilOp(uint8_t(face.depth_fail)), core::StencilOp(uint8_t(face.pass)),
             core::CompareOp(uint8_t(face.compare))};
    }
    if (p.stencil_masks_set) {
        cd.stencilReadMask = uint8_t(p.stencil_read_mask);
        cd.stencilWriteMask = uint8_t(p.stencil_write_mask);
    }
    cd.depthBias = p.depth_bias;
    cd.depthBiasSlope = p.depth_bias_slope;
    cd.depthBiasClamp = p.depth_bias_clamp;
    cd.fill = core::FillMode(uint8_t(p.fill));
    cd.frontFace = core::FrontFace(uint8_t(p.front_face));
    cd.perTargetBlend = p.per_target_blend != 0;
    if (cd.perTargetBlend)
        for (uint32_t i = 0; i < 8; ++i) {
            const RhiColorTargetBlend& tb = p.targets[i];
            if (!known(tb.src_color) || !known(tb.dst_color) || !known(tb.src_alpha) || !known(tb.dst_alpha))
                return fail(RHI_ERROR_INVALID_ARGUMENT, "targets[]: a factor is not a known RhiBlendFactor");
            if (!known(tb.color_op) || !known(tb.alpha_op))
                return fail(RHI_ERROR_INVALID_ARGUMENT, "targets[]: an op is not a known RhiBlendOp");
            if (tb.write_off > 0xF) return fail(RHI_ERROR_INVALID_ARGUMENT, "targets[].write_off has unknown bits");
            if (tb.reserved[0] || tb.reserved[1])
                return fail(RHI_ERROR_INVALID_ARGUMENT, "RhiColorTargetBlend.reserved must be zero (rhi.h, ABI rules)");
            cd.targets[i] = {tb.enable != 0, core::BlendFactor(uint8_t(tb.src_color)),
                             core::BlendFactor(uint8_t(tb.dst_color)), core::BlendOp(uint8_t(tb.color_op)),
                             core::BlendFactor(uint8_t(tb.src_alpha)), core::BlendFactor(uint8_t(tb.dst_alpha)),
                             core::BlendOp(uint8_t(tb.alpha_op)), uint8_t(tb.write_off)};
        }
    cd.conservative = p.conservative_raster != 0;
    cd.sampleCount = p.sample_count ? p.sample_count : 1;  // RHI-013
    cd.alphaToCoverage = p.alpha_to_coverage != 0;
    if (p.sample_mask_set) cd.sampleMask = p.sample_mask;
    cd.cache = reinterpret_cast<core::PipelineCache*>(p.cache);  // RHI-018
    auto r = d->device->createGraphicsPipeline(cd);
    if (!r) return fail(r.error());
    *out = toC<RhiPipeline>(*r);
    return RHI_SUCCESS;
});
}

RhiResult rhiCreateBufferView(RhiDevice* d, RhiBuffer buffer, uint64_t offset, uint64_t size, RhiBuffer* out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {  // RHI-061
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out is NULL");
        auto r = d->device->createBufferView(fromC<RhiBuffer, core::BufferHandle>(buffer), offset, size);
        if (!r) return fail(r.error());
        *out = toC<RhiBuffer>(*r);
        return RHI_SUCCESS;
    });
}
uint64_t rhiGetBufferShaderRange(RhiDevice* d, RhiBuffer h) {
    return guard<uint64_t>(0, [&] {  // RHI-061
        if (!d) { setLastError("device is NULL"); return uint64_t(0); } return d->device->bufferShaderRange(fromC<RhiBuffer, core::BufferHandle>(h)); });
}
uint64_t rhiGetBufferAddress(RhiDevice* d, RhiBuffer h) {
    return guard<uint64_t>(0, [&] {  // RHI-061
        if (!d) { setLastError("device is NULL"); return uint64_t(0); } return d->device->bufferAddress(fromC<RhiBuffer, core::BufferHandle>(h)); });
}
void rhiDestroyBuffer(RhiDevice* d, RhiBuffer h) {
    guardVoid([&] {  // RHI-061
        if (!d) { setLastError("device is NULL"); return; } d->device->destroy(fromC<RhiBuffer, core::BufferHandle>(h)); });
}
void rhiDestroyTexture(RhiDevice* d, RhiTexture h) {
    guardVoid([&] {  // RHI-061
        if (!d) { setLastError("device is NULL"); return; } d->device->destroy(fromC<RhiTexture, core::TextureHandle>(h)); });
}
void rhiDestroySampler(RhiDevice* d, RhiSampler h) {
    guardVoid([&] {  // RHI-061
        if (!d) { setLastError("device is NULL"); return; } d->device->destroy(fromC<RhiSampler, core::SamplerHandle>(h)); });
}
void rhiDestroyPipeline(RhiDevice* d, RhiPipeline h) {
    guardVoid([&] {  // RHI-061
    if (!d) { setLastError("device is NULL"); return; }
    d->device->destroy(fromC<RhiPipeline, core::PipelineHandle>(h));
});
}
RhiResult rhiCreateTimestampHeap(RhiDevice* d, uint32_t count, RhiTimestampHeap* out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {  // RHI-061
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out is NULL");
        auto r = d->device->createTimestampHeap(count);
        if (!r) return fail(r.error());
        *out = toC<RhiTimestampHeap>(*r);
        return RHI_SUCCESS;
    });
}

void rhiDestroyTimestampHeap(RhiDevice* d, RhiTimestampHeap h) {
    guardVoid([&] {  // RHI-061
        if (!d) { setLastError("device is NULL"); return; } d->device->destroy(fromC<RhiTimestampHeap, core::TimestampHeapHandle>(h)); });
}

// ---- memory blocks (RHI-019a, DR-0025) ------------------------------------------

RhiResult rhiCreateMemoryBlock(RhiDevice* d, const RhiMemoryBlockDesc* in, RhiMemoryBlock* out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {  // RHI-061
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out is NULL");
        const RhiMemoryBlockDesc b = read(in);
        if (!known(b.memory)) return fail(RHI_ERROR_INVALID_ARGUMENT, "not a known RhiMemory");
        auto r = d->device->createMemoryBlock({.size = b.size,
                                               .memory = core::MemoryKind(uint8_t(b.memory)),
                                               .flags = b.flags,
                                               .debugName = b.debug_name});
        if (!r) return fail(r.error());
        *out = toC<RhiMemoryBlock>(*r);
        return RHI_SUCCESS;
    });
}
void rhiDestroyMemoryBlock(RhiDevice* d, RhiMemoryBlock h) {
    guardVoid([&] {  // RHI-061
        if (!d) { setLastError("device is NULL"); return; } d->device->destroy(fromC<RhiMemoryBlock, core::MemoryBlockHandle>(h)); });
}
RhiResult rhiGetBufferRequirements(RhiDevice* d, const RhiBufferDesc* in, RhiMemoryRequirements* out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {  // RHI-061
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out is NULL");
        const RhiBufferDesc b = read(in);
        if (core::Message why = bufferProblem(b)) return fail(RHI_ERROR_INVALID_ARGUMENT, why);
        return requirementsOut(d->device->bufferRequirements(bufferDesc(b)), out);
    });
}
RhiResult rhiGetTextureRequirements(RhiDevice* d, const RhiTextureDesc* in, RhiMemoryRequirements* out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {  // RHI-061
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out is NULL");
        const RhiTextureDesc t = read(in);
        if (core::Message why = textureProblem(t)) return fail(RHI_ERROR_INVALID_ARGUMENT, why);
        return requirementsOut(d->device->textureRequirements(textureDesc(t)), out);
    });
}

RhiResult rhiReadTimestamps(RhiDevice* d, RhiTimestampHeap h, uint32_t first, uint32_t count, uint64_t* ticks) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {  // RHI-061
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!ticks && count) return fail(RHI_ERROR_INVALID_ARGUMENT, "ticks is NULL");
        if (!d->device->readTimestamps(fromC<RhiTimestampHeap, core::TimestampHeapHandle>(h), first, count, ticks))
            return fail(RHI_ERROR_INVALID_ARGUMENT, "not a live timestamp heap, or slots outside it");
        return RHI_SUCCESS;
    });
}

uint64_t rhiGetTimestampFrequency(const RhiDevice* d) {
    return guard<uint64_t>(0, [&]() -> uint64_t {  // RHI-061
        if (!d) { setLastError("device is NULL"); return uint64_t(0); } return d->device->timestampFrequency(); });
}

void rhiCmdWriteTimestamp(RhiCommandList* cl, RhiTimestampHeap h, uint32_t index) {
    guardVoid([&] {  // RHI-061
        if (!cl) { setLastError("command list is NULL"); return; } cmd(cl)->writeTimestamp(fromC<RhiTimestampHeap, core::TimestampHeapHandle>(h), index); });
}

// RHI-064 (DR-0026).
RhiResult rhiCreateTextureView(RhiDevice* d, const RhiTextureViewDesc* in, RhiTexture* out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out_view is NULL");
        if (!in) return fail(RHI_ERROR_INVALID_ARGUMENT, "desc is NULL");
        const RhiTextureViewDesc v = read(in);
        if (!known(v.type)) return fail(RHI_ERROR_INVALID_ARGUMENT, "type is not a known RhiTextureViewType");
        if (!known(v.format)) return fail(RHI_ERROR_INVALID_ARGUMENT, "format is not a known RhiFormat");
        core::TextureViewDesc cd{.texture = fromC<RhiTexture, core::TextureHandle>(v.texture),
                                 .type = core::TextureViewType(uint8_t(v.type)),
                                 .format = fmt(v.format),
                                 .usage = v.usage ? v.usage : uint32_t(RHI_TEXTURE_USAGE_SAMPLED),
                                 .baseMip = v.base_mip,
                                 .mipCount = v.mip_count,
                                 .baseLayer = v.base_layer,
                                 .layerCount = v.layer_count,
                                 .debugName = v.debug_name};
        auto r = d->device->createTextureView(cd);
        if (!r) return fail(r.error());
        *out = toC<RhiTexture>(*r);
        return RHI_SUCCESS;
    });
}

RhiResult rhiGetTextureStorageIndex(RhiDevice* d, RhiTexture t, uint32_t mip, uint32_t* out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {  // RHI-061
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out_index is NULL");
        *out = d->device->storageIndex(fromC<RhiTexture, core::TextureHandle>(t), mip);
        if (*out == core::kInvalidIndex)
            return fail(RHI_ERROR_INVALID_ARGUMENT, "no storage index: not a live storage texture, or mip out of range");
        return RHI_SUCCESS;
    });
}

void* rhiMapBuffer(RhiDevice* d, RhiBuffer h) {
    return guard<void*>(nullptr, [&]() -> void* {  // RHI-061
    if (!d) { setLastError("device is NULL"); return nullptr; }
    return d->device->mappedPointer(fromC<RhiBuffer, core::BufferHandle>(h));
});
}

void rhiFlushBuffer(RhiDevice* d, RhiBuffer h, uint64_t offset, uint64_t size) {
    guardVoid([&] {  // RHI-061
        if (!d) { setLastError("device is NULL"); return; } d->device->flushBuffer(fromC<RhiBuffer, core::BufferHandle>(h), offset, size); });
}

void rhiInvalidateBuffer(RhiDevice* d, RhiBuffer h, uint64_t offset, uint64_t size) {
    guardVoid([&] {  // RHI-061
        if (!d) { setLastError("device is NULL"); return; } d->device->invalidateBuffer(fromC<RhiBuffer, core::BufferHandle>(h), offset, size); });
}

// ---- command lists -------------------------------------------------------------

RhiCommandList* rhiBeginCommandList(RhiDevice* d, RhiQueue q) {
    return guard<RhiCommandList*>(nullptr, [&]() -> RhiCommandList* {  // RHI-061
    if (!d) { setLastError("device is NULL"); return nullptr; }
    if (!known(q)) {
        setLastError("queue is not a known RhiQueue");
        return nullptr;
    }
    core::CommandList* cl = d->device->beginCommandList(queue(q));
    if (!cl) setLastError("the device could not make a command list (out of memory, or a native begin was refused)");
    return reinterpret_cast<RhiCommandList*>(cl);
});
}

void rhiDiscardCommandList(RhiDevice* d, RhiCommandList* cl) {
    guardVoid([&] {  // RHI-061
        if (!d) { setLastError("device is NULL"); return; }
        if (!cl) { setLastError("command list is NULL"); return; }
        d->device->discard(reinterpret_cast<core::CommandList*>(cl));
    });
}


RhiTimelineValue rhiQueueSubmit(RhiDevice* d, const RhiSubmitDesc* in) {
    return guard<RhiTimelineValue>(0, [&]() -> RhiTimelineValue {  // RHI-061
        if (!d) { setLastError("device is NULL"); return RhiTimelineValue(0); }
        RhiSubmitDesc s = read(in);
        // RHI-061: every array with its count and every queue it names, before
        // anything is read. A refused submission submits nothing.
        auto refused = [](core::Message why) {
            setLastError(why);
            return RhiTimelineValue(0);
        };
        if (!known(s.queue)) return refused("queue is not a known RhiQueue");
        if (core::Message why = listsProblem(s.lists, s.list_count)) return refused(why);
        if (!present(s.waits, s.wait_count)) return refused("waits is NULL with a count");
        if (!present(s.shared_waits, s.shared_wait_count)) return refused("shared_waits is NULL with a count");
        if (!present(s.shared_signals, s.shared_signal_count)) return refused("shared_signals is NULL with a count");
        for (uint32_t i = 0; i < s.wait_count; ++i)
            if (!known(s.waits[i].queue)) return refused("waits[]: queue is not a known RhiQueue");
        for (uint32_t i = 0; i < s.shared_wait_count; ++i)
            if (!s.shared_waits[i].timeline) return refused("shared_waits[]: timeline is NULL");
        for (uint32_t i = 0; i < s.shared_signal_count; ++i)
            if (!s.shared_signals[i].timeline) return refused("shared_signals[]: timeline is NULL");
        core::QueueWait local[8];
        std::vector<core::QueueWait> heap;
        core::QueueWait* waits = local;
        if (s.wait_count > 8) {
            heap.resize(s.wait_count);
            waits = heap.data();
        }
        for (uint32_t i = 0; i < s.wait_count; ++i)
            waits[i] = {queue(s.waits[i].queue), s.waits[i].value, s.waits[i].reserved != 0};
        std::vector<core::TimelinePoint> shared;
        shared.reserve(s.shared_wait_count + s.shared_signal_count);
        for (uint32_t i = 0; i < s.shared_wait_count; ++i)
            shared.push_back({tl(s.shared_waits[i].timeline), s.shared_waits[i].value, anyNonZero(s.shared_waits[i].reserved)});
        for (uint32_t i = 0; i < s.shared_signal_count; ++i)
            shared.push_back({tl(s.shared_signals[i].timeline), s.shared_signals[i].value,
                              anyNonZero(s.shared_signals[i].reserved)});
        const std::span<const core::TimelinePoint> all(shared);
        return d->device->submit(queue(s.queue), {reinterpret_cast<core::CommandList* const*>(s.lists), s.list_count},
                                 {waits, s.wait_count}, all.first(s.shared_wait_count),
                                 all.subspan(s.shared_wait_count));
    });
}

RhiTimelineValue rhiGetCompletedValue(const RhiDevice* d, RhiQueue q) {
    return guard<RhiTimelineValue>(0, [&]() -> RhiTimelineValue {  // RHI-061
        if (!d) { setLastError("device is NULL"); return RhiTimelineValue(0); }
        if (!known(q)) {
            setLastError("queue is not a known RhiQueue");
            return RhiTimelineValue(0);
        }
        return d->device->completedValue(queue(q));
    });
}
RhiResult rhiWait(RhiDevice* d, RhiQueue q, RhiTimelineValue v) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {  // RHI-061
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!known(q)) return fail(RHI_ERROR_INVALID_ARGUMENT, "queue is not a known RhiQueue");
        d->device->wait(queue(q), v);
        if (auto lost = d->device->lost()) return fail(*lost);
        return RHI_SUCCESS;
    });
}
RhiResult rhiWaitIdle(RhiDevice* d) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {  // RHI-061
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        d->device->waitIdle();
        if (auto lost = d->device->lost()) return fail(*lost);
        return RHI_SUCCESS;
    });
}
RhiResult rhiGetDeviceStatus(const RhiDevice* d) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {  // RHI-061
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (auto lost = d->device->lost()) return fail(*lost);
        return RHI_SUCCESS;
    });
}
RhiResult rhiGetDeviceLostReport(const RhiDevice* d, char* text, size_t* size) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {  // RHI-017
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!size) return fail(RHI_ERROR_INVALID_ARGUMENT, "size is NULL");
        std::string report;
        if (auto lost = d->device->lost()) {
            report = lost->message.c_str();
            const std::string evidence = d->device->lostReport();
            if (!evidence.empty()) report += "\n" + evidence;
        }
        const size_t need = report.size() + 1;
        if (!text) {
            *size = need;
            return RHI_SUCCESS;
        }
        if (*size == 0) return fail(RHI_ERROR_INVALID_ARGUMENT, "size is 0 with a text buffer");
        const size_t n = std::min(*size - 1, report.size());
        std::memcpy(text, report.data(), n);
        text[n] = 0;
        *size = n + 1;
        return RHI_SUCCESS;
    });
}

RhiResult rhiGetMemoryBudget(const RhiDevice* d, RhiMemoryBudget* out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {  // RHI-061
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out is NULL");
        auto r = d->device->memoryBudget();
        if (!r) return fail(r.error());
        RhiMemoryBudget full{};
        full.struct_size = out->struct_size;
        full.unified = r->unified;
        full.local_budget = r->localBudget;
        full.local_usage = r->localUsage;
        full.nonlocal_budget = r->nonlocalBudget;
        full.nonlocal_usage = r->nonlocalUsage;
        std::memcpy(out, &full, std::min<size_t>(out->struct_size, sizeof full));
        return RHI_SUCCESS;
    });
}

void rhiGetMemoryStats(const RhiDevice* d, RhiMemoryStats* out) {
    guardVoid([&] {  // RHI-061
        if (!d) { setLastError("device is NULL"); return; }
        if (!out) return;
        const core::MemoryStats m = d->device->memoryStats();
        RhiMemoryStats full{};
        full.struct_size = out->struct_size;
        for (int k = 0; k < 3; ++k)
            full.kinds[k] = {m.kinds[k].blockBytes, m.kinds[k].usedBytes, m.kinds[k].blocks, m.kinds[k].resources,
                           m.kinds[k].alignmentLossBytes, m.kinds[k].internalBytes};
        std::memcpy(out, &full, std::min<size_t>(out->struct_size, sizeof full));
    });
}
void rhiSimulateDeviceLoss(RhiDevice* d) {
    guardVoid([&] {  // RHI-061
        if (!d) { setLastError("device is NULL"); return; } d->device->simulateLoss(); });
}

void rhiCmdBarrier(RhiCommandList* cl, const RhiBarrier* in, uint32_t count) {
    RHI_PROBE(0);
    guardVoid([&] {  // RHI-061
    if (!cl) { setLastError("command list is NULL"); return; }
    if (!present(in, count)) return refuse(cl, "barrier: barriers is NULL with a count");
    Scratch<core::Barrier, 16> out(count);
    {
    RHI_PROBE(11);
    for (uint32_t i = 0; i < count; ++i) {
        const RhiBarrier& b = in[i];
        out.emplace(i, core::Barrier{.srcStages = b.src_stages,
                  .dstStages = b.dst_stages,
                  .srcAccess = b.src_access,
                  .dstAccess = b.dst_access,
                  .buffer = fromC<RhiBuffer, core::BufferHandle>(b.buffer),
                  .texture = fromC<RhiTexture, core::TextureHandle>(b.texture),
                  .baseMip = b.base_mip,
                  .mipCount = b.mip_count,
                  .baseLayer = b.base_layer,
                  .layerCount = b.layer_count,
                  .reservedNonZero = anyNonZero(b.reserved) || (b.flags & ~uint32_t(RHI_BARRIER_ALIASING)) != 0,
                  .aliasing = (b.flags & RHI_BARRIER_ALIASING) != 0});  // RHI-019b
    }
    }
    RHI_PROBE(12);
    cmd(cl)->barrier({out.data(), count});
});
}

void rhiCmdTransition(RhiCommandList* cl, const RhiTransition* in, uint32_t count) {
    guardVoid([&] {  // RHI-061
        if (!cl) { setLastError("command list is NULL"); return; }
        if (!present(in, count)) return refuse(cl, "transition: transitions is NULL with a count");
        for (uint32_t i = 0; i < count; ++i)
            if (!known(in[i].layout) || !known(in[i].from))
                return refuse(cl, "transition: layout or from is not a known RhiLayout");
        Scratch<core::Transition, 16> out(count);
        for (uint32_t i = 0; i < count; ++i) {
            const RhiTransition& t = in[i];
            out.emplace(i, core::Transition{.texture = fromC<RhiTexture, core::TextureHandle>(t.texture),
                      .layout = core::Layout(uint8_t(t.layout)),
                      .baseMip = t.base_mip,
                      .mipCount = t.mip_count,
                      .baseLayer = t.base_layer,
                      .layerCount = t.layer_count,
                      .discard = t.discard != 0,
                      .from = core::Layout(uint8_t(t.from)),
                      .keep = t.keep != 0,
                      .reservedNonZero = anyNonZero(t.reserved)});
        }
        cmd(cl)->transition({out.data(), count});
    });
}

void rhiCmdSetPipeline(RhiCommandList* cl, RhiPipeline p) {
    guardVoid([&] {  // RHI-061
    if (!cl) { setLastError("command list is NULL"); return; }
    cmd(cl)->setPipeline(fromC<RhiPipeline, core::PipelineHandle>(p));
});
}
void rhiCmdSetRootConstants(RhiCommandList* cl, uint32_t first, const uint32_t* words, uint32_t count) {
    guardVoid([&] {  // RHI-061
    if (!cl) { setLastError("command list is NULL"); return; }
    if (!present(words, count)) return refuse(cl, "setRootConstants: words is NULL with a count");
    cmd(cl)->setRootConstants(first, {words, count});
});
}
void rhiCmdSetStencilReference(RhiCommandList* cl, uint32_t reference) {
    guardVoid([&] {  // RHI-061
        if (!cl) { setLastError("command list is NULL"); return; } cmd(cl)->setStencilReference(reference); });
}
void rhiCmdDispatch(RhiCommandList* cl, uint32_t x, uint32_t y, uint32_t z) {
    RHI_PROBE(2);
    guardVoid([&] {  // RHI-061
        if (!cl) { setLastError("command list is NULL"); return; } cmd(cl)->dispatch(x, y, z); });
}
void rhiCmdDispatchIndirect(RhiCommandList* cl, RhiBuffer args, uint64_t offset) {
    guardVoid([&] {  // RHI-061
    if (!cl) { setLastError("command list is NULL"); return; }
    cmd(cl)->dispatchIndirect(fromC<RhiBuffer, core::BufferHandle>(args), offset);
});
}

void rhiCmdBeginRendering(RhiCommandList* cl, const RhiRenderingDesc* in) {
    guardVoid([&] {  // RHI-061
    if (!cl) { setLastError("command list is NULL"); return; }
    RhiRenderingDesc r = read(in);
    if (r.color_count > 8) return refuse(cl, "beginRendering: color_count is more than 8");
    for (uint32_t i = 0; i < r.color_count; ++i)
        if (!known(r.colors[i].load) || !known(r.colors[i].store))
            return refuse(cl, "beginRendering: a colour's load or store op is not known");
    if (!known(r.depth_load) || !known(r.depth_store))
        return refuse(cl, "beginRendering: depth_load or depth_store is not known");
    core::RenderingDesc cd;
    cd.colorCount = r.color_count;
    for (uint32_t i = 0; i < cd.colorCount; ++i) {
        cd.colors[i].texture = fromC<RhiTexture, core::TextureHandle>(r.colors[i].texture);
        cd.colors[i].clear = r.colors[i].load == RHI_LOAD_CLEAR;
        std::memcpy(cd.colors[i].clearColor, r.colors[i].clear_color, sizeof cd.colors[i].clearColor);
        cd.colors[i].store = r.colors[i].store != RHI_STORE_DISCARD;
        cd.colors[i].reservedNonZero = r.colors[i].reserved != 0;
        cd.colors[i].resolve = fromC<RhiTexture, core::TextureHandle>(r.colors[i].resolve_target);  // RHI-013
    }
    cd.depth = fromC<RhiTexture, core::TextureHandle>(r.depth);
    cd.clearDepth = r.depth_load == RHI_LOAD_CLEAR;
    cd.clearDepthValue = r.clear_depth;
    cd.width = r.width;
    cd.height = r.height;
    cd.storeDepth = r.depth_store != RHI_STORE_DISCARD;
    cd.occlusionQueries = fromC<RhiQueryHeap, core::QueryHeapHandle>(r.occlusion_queries);  // RHI-020
    if (!known(r.depth_resolve_mode)) return refuse(cl, "beginRendering: depth_resolve_mode is not known");  // RHI-068
    cd.depthResolve = fromC<RhiTexture, core::TextureHandle>(r.depth_resolve);
    cd.depthResolveMode = core::RenderingDesc::DepthResolve(uint8_t(r.depth_resolve_mode));
    cmd(cl)->beginRendering(cd);
});
}

void rhiCmdEndRendering(RhiCommandList* cl) {
    guardVoid([&] {  // RHI-061
        if (!cl) { setLastError("command list is NULL"); return; } cmd(cl)->endRendering(); });
}
// RHI-012 (ABI 0.25), the only draw since ABI 0.51 (DR-0027)
void rhiCmdDraw(RhiCommandList* cl, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi, uint32_t id) {
    guardVoid([&] {  // RHI-061
        if (!cl) { setLastError("command list is NULL"); return; } cmd(cl)->drawInstanced(vc, ic, fv, fi, id); });
}
void rhiCmdDrawIndexed(RhiCommandList* cl, uint32_t indexCount, uint32_t ic, uint32_t firstIndex, int32_t vertexOffset,
                       uint32_t firstInstance, uint32_t id) {
    guardVoid([&] {  // RHI-061
        if (!cl) { setLastError("command list is NULL"); return; } cmd(cl)->drawIndexed(indexCount, ic, firstIndex, vertexOffset, firstInstance, id); });
}
void rhiCmdDrawIndirect(RhiCommandList* cl, RhiBuffer args, uint64_t offset, uint32_t drawCount) {
    guardVoid([&] {  // RHI-061
        if (!cl) { setLastError("command list is NULL"); return; } cmd(cl)->drawIndirect(fromC<RhiBuffer, core::BufferHandle>(args), offset, drawCount); });
}
void rhiCmdDrawIndexedIndirect(RhiCommandList* cl, RhiBuffer args, uint64_t offset, uint32_t drawCount) {
    guardVoid([&] {  // RHI-061
        if (!cl) { setLastError("command list is NULL"); return; } cmd(cl)->drawIndexedIndirect(fromC<RhiBuffer, core::BufferHandle>(args), offset, drawCount); });
}
void rhiCmdSetViewport(RhiCommandList* cl, const RhiViewport* v) {
    guardVoid([&] {  // RHI-061
        if (!cl) { setLastError("command list is NULL"); return; }
        if (!v) return;
        const RhiViewport r = read(v);  // ABI 0.36: of any version
        cmd(cl)->setViewport({r.x, r.y, r.width, r.height, r.min_depth, r.max_depth});
    });
}
void rhiCmdSetScissor(RhiCommandList* cl, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    guardVoid([&] {  // RHI-061
        if (!cl) { setLastError("command list is NULL"); return; } cmd(cl)->setScissor(x, y, w, h); });
}
void rhiCmdSetBlendConstants(RhiCommandList* cl, const float rgba[4]) {
    guardVoid([&] {  // RHI-061
        if (!cl) { setLastError("command list is NULL"); return; }
        if (rgba) cmd(cl)->setBlendConstants(rgba);
    });
}
void rhiCmdSetIndexBuffer(RhiCommandList* cl, RhiBuffer buffer, uint64_t offset, RhiIndexType type) {
    guardVoid([&] {  // RHI-061
        if (!cl) { setLastError("command list is NULL"); return; }
        if (!known(type)) return refuse(cl, "setIndexBuffer: type is not a known RhiIndexType");
        cmd(cl)->setIndexBuffer(fromC<RhiBuffer, core::BufferHandle>(buffer), offset,
                                type == RHI_INDEX_UINT16 ? core::IndexType::Uint16 : core::IndexType::Uint32);
    });
}

void rhiCmdDrawMeshTasks(RhiCommandList* cl, uint32_t x, uint32_t y, uint32_t z, uint32_t drawId) {
    guardVoid([&] {  // RHI-061
        if (!cl) { setLastError("command list is NULL"); return; } cmd(cl)->drawMeshTasks(x, y, z, drawId); });
}

void rhiCmdDrawMeshTasksIndirectCount(RhiCommandList* cl, RhiBuffer args, uint64_t argsOffset, RhiBuffer count,
                                      uint64_t countOffset, uint32_t maxDraws) {
    guardVoid([&] {  // RHI-061
    if (!cl) { setLastError("command list is NULL"); return; }
    cmd(cl)->drawMeshTasksIndirectCount(fromC<RhiBuffer, core::BufferHandle>(args), argsOffset,
                                        fromC<RhiBuffer, core::BufferHandle>(count), countOffset, maxDraws);
});
}

void rhiCmdDrawIndexedIndirectCount(RhiCommandList* cl, RhiBuffer ib, RhiBuffer args, uint64_t argsOffset,
                                    RhiBuffer count, uint64_t countOffset, uint32_t maxDraws) {
    guardVoid([&] {  // RHI-061
    if (!cl) { setLastError("command list is NULL"); return; }
    cmd(cl)->drawIndexedIndirectCount(fromC<RhiBuffer, core::BufferHandle>(ib),
                                      fromC<RhiBuffer, core::BufferHandle>(args), argsOffset,
                                      fromC<RhiBuffer, core::BufferHandle>(count), countOffset, maxDraws);
});
}

RhiIndirectSet rhiCmdPrepareIndirect(RhiCommandList* cl, const RhiIndirectDesc* in) {
    RhiIndirectSet out{};
    guardVoid([&] {  // RHI-061
        if (!cl) { setLastError("command list is NULL"); return; }
        const RhiIndirectDesc d = read(in);
        if (!known(d.kind)) return refuse(cl, "prepareIndirect: kind is not a known RhiIndirectKind");
        const core::IndirectSet s = cmd(cl)->prepareIndirect(
            {.kind = core::IndirectKind(uint32_t(d.kind)),
             .pipeline = fromC<RhiPipeline, core::PipelineHandle>(d.pipeline),
             .indexBuffer = fromC<RhiBuffer, core::BufferHandle>(d.index_buffer),
             .args = fromC<RhiBuffer, core::BufferHandle>(d.args),
             .argsOffset = d.args_offset,
             .count = fromC<RhiBuffer, core::BufferHandle>(d.count),
             .countOffset = d.count_offset,
             .maxDraws = d.max_draws});
        out = {s.list, s.index};
    });
    return out;
}

void rhiCmdExecuteIndirect(RhiCommandList* cl, RhiIndirectSet set) {
    guardVoid([&] {  // RHI-061
        if (!cl) { setLastError("command list is NULL"); return; } cmd(cl)->executeIndirect({set.list, set.index}); });
}

void rhiCmdCopyBuffer(RhiCommandList* cl, RhiBuffer dst, uint64_t dstOffset, RhiBuffer src, uint64_t srcOffset,
                      uint64_t size) {
    guardVoid([&] {  // RHI-061
    if (!cl) { setLastError("command list is NULL"); return; }
    cmd(cl)->copyBuffer(fromC<RhiBuffer, core::BufferHandle>(dst), dstOffset,
                        fromC<RhiBuffer, core::BufferHandle>(src), srcOffset, size);
});
}
// ---- queries (RHI-020) ------------------------------------------------------------
// ---- acceleration structures (RHI-022) ---------------------------------------

RhiResult rhiGetAccelStructSizes(RhiDevice* d, const RhiAccelBuildInputs* in, RhiAccelSizes* out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out is NULL");
        std::vector<core::AccelTriangles> geoms;
        core::AccelBuildInputs ci;
        if (core::Message why = accelInputs(in, geoms, ci)) return fail(RHI_ERROR_INVALID_ARGUMENT, why);
        auto r = d->device->accelStructSizes(ci);
        if (!r) return fail(r.error());
        RhiAccelSizes full{};
        full.struct_size = out->struct_size;
        full.size = r->size;
        full.build_scratch = r->buildScratch;
        full.update_scratch = r->updateScratch;
        std::memcpy(out, &full, std::min<size_t>(out->struct_size, sizeof full));
        return RHI_SUCCESS;
    });
}

RhiResult rhiCreateAccelStruct(RhiDevice* d, const RhiAccelStructDesc* in, RhiAccelStruct* out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out is NULL");
        *out = {};
        const RhiAccelStructDesc s = read(in);
        if (!known(s.type)) return fail(RHI_ERROR_INVALID_ARGUMENT, "type is not a known RhiAccelType");
        auto r = d->device->createAccelStruct({.type = core::AccelType(s.type), .size = s.size, .debugName = s.debug_name});
        if (!r) return fail(r.error());
        *out = toC<RhiAccelStruct>(*r);
        return RHI_SUCCESS;
    });
}

void rhiDestroyAccelStruct(RhiDevice* d, RhiAccelStruct a) {
    guardVoid([&] {
        if (!d) { setLastError("device is NULL"); return; }
        d->device->destroy(fromC<RhiAccelStruct, core::AccelStructHandle>(a));
    });
}

void rhiCmdBuildAccelStruct(RhiCommandList* cl, const RhiAccelBuildDesc* in) {
    guardVoid([&] {
        if (!cl) { setLastError("command list is NULL"); return; }
        if (!in) return refuse(cl, "buildAccelStruct: desc is NULL");
        const RhiAccelBuildDesc s = read(in);
        std::vector<core::AccelTriangles> geoms;
        core::AccelBuildInputs ci;
        if (core::Message why = accelInputs(s.inputs, geoms, ci)) return refuse(cl, why);
        cmd(cl)->buildAccelStruct({.dst = fromC<RhiAccelStruct, core::AccelStructHandle>(s.dst),
                                   .src = fromC<RhiAccelStruct, core::AccelStructHandle>(s.src),
                                   .scratch = fromC<RhiBuffer, core::BufferHandle>(s.scratch),
                                   .scratchOffset = s.scratch_offset,
                                   .inputs = ci});
    });
}

RhiResult rhiWriteAccelInstances(RhiDevice* d, const RhiAccelInstance* in, uint32_t count, void* dst) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!present(in, count)) return fail(RHI_ERROR_INVALID_ARGUMENT, "instances is NULL with a count");
        if (count && !dst) return fail(RHI_ERROR_INVALID_ARGUMENT, "dst is NULL");
        std::vector<core::AccelInstance> v(count);
        for (uint32_t i = 0; i < count; ++i) {
            if (anyNonZero(in[i].reserved)) return fail(RHI_ERROR_INVALID_ARGUMENT, "instances[]: reserved must be zero");
            std::memcpy(v[i].transform, in[i].transform, sizeof v[i].transform);
            v[i].id = in[i].id;
            v[i].mask = in[i].mask;
            v[i].opaque = in[i].opaque != 0;
            v[i].cullDisable = in[i].cull_disable != 0;
            v[i].blas = fromC<RhiAccelStruct, core::AccelStructHandle>(in[i].blas);
        }
        auto r = d->device->writeAccelInstances(v, dst);
        if (!r) return fail(r.error());
        return RHI_SUCCESS;
    });
}

uint64_t rhiGetAccelStructReference(RhiDevice* d, RhiAccelStruct a) {
    return guard<uint64_t>(0, [&]() -> uint64_t {
        if (!d) { setLastError("device is NULL"); return 0; }
        return d->device->accelStructReference(fromC<RhiAccelStruct, core::AccelStructHandle>(a));
    });
}

RhiResult rhiCreateQueryHeap(RhiDevice* d, RhiQueryType type, uint32_t count, RhiQueryHeap* out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {  // RHI-061
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out is NULL");
        if (!known(type)) return fail(RHI_ERROR_INVALID_ARGUMENT, "not a known RhiQueryType");
        auto r = d->device->createQueryHeap(core::QueryType(type), count);
        if (!r) return fail(r.error());
        *out = toC<RhiQueryHeap>(*r);
        return RHI_SUCCESS;
    });
}
void rhiDestroyQueryHeap(RhiDevice* d, RhiQueryHeap h) {
    guardVoid([&] {  // RHI-061
        if (!d) { setLastError("device is NULL"); return; } d->device->destroy(fromC<RhiQueryHeap, core::QueryHeapHandle>(h)); });
}
RhiResult rhiReadQueries(RhiDevice* d, RhiQueryHeap h, uint32_t first, uint32_t count, uint64_t* results) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {  // RHI-061
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!results && count) return fail(RHI_ERROR_INVALID_ARGUMENT, "results is NULL");
        if (!d->device->readQueries(fromC<RhiQueryHeap, core::QueryHeapHandle>(h), first, count, results))
            return fail(RHI_ERROR_INVALID_ARGUMENT, "not a live query heap, or the range is outside it");
        return RHI_SUCCESS;
    });
}
void rhiCmdBeginQuery(RhiCommandList* cl, RhiQueryHeap h, uint32_t index) {
    guardVoid([&] {  // RHI-061
        if (!cl) { setLastError("command list is NULL"); return; } cmd(cl)->beginQuery(fromC<RhiQueryHeap, core::QueryHeapHandle>(h), index); });
}
void rhiCmdEndQuery(RhiCommandList* cl, RhiQueryHeap h, uint32_t index) {
    guardVoid([&] {  // RHI-061
        if (!cl) { setLastError("command list is NULL"); return; } cmd(cl)->endQuery(fromC<RhiQueryHeap, core::QueryHeapHandle>(h), index); });
}
void rhiCmdResolveQueries(RhiCommandList* cl, RhiQueryHeap h, uint32_t first, uint32_t count, RhiBuffer dst,
                          uint64_t offset) {
    guardVoid([&] {  // RHI-061
        if (!cl) { setLastError("command list is NULL"); return; }
        cmd(cl)->resolveQueries(fromC<RhiQueryHeap, core::QueryHeapHandle>(h), first, count,
                                fromC<RhiBuffer, core::BufferHandle>(dst), offset);
    });
}

void rhiCmdBeginLabel(RhiCommandList* cl, const char* name, const float color[4]) {
    guardVoid([&] {  // RHI-061
        if (!cl) { setLastError("command list is NULL"); return; }
        if (!name) return refuse(cl, "beginLabel: name is NULL");
        cmd(cl)->beginLabel(name, color);
    });
}
void rhiCmdEndLabel(RhiCommandList* cl) {
    guardVoid([&] {  // RHI-061
        if (!cl) { setLastError("command list is NULL"); return; } cmd(cl)->endLabel(); });
}
void rhiCmdInsertLabel(RhiCommandList* cl, const char* name, const float color[4]) {
    guardVoid([&] {  // RHI-061
        if (!cl) { setLastError("command list is NULL"); return; }
        if (!name) return refuse(cl, "insertLabel: name is NULL");
        cmd(cl)->insertLabel(name, color);
    });
}
// RHI-015: a NULL region is mip 0, layer 0, the whole of it.
static core::TextureRegion regionOf(const RhiTextureRegion* r) {
    if (!r) return {};
    // ABI 0.36: a region without its struct_size is refused (every backend and
    // validation read this mip as "struct_size is not set"), never read as zeros.
    if (r->struct_size < offsetof(RhiTextureRegion, height) + sizeof r->height)
        return {.mip = core::kRegionStructSizeUnset};
    const RhiTextureRegion v = read(r);  // of any version
    return {v.mip, v.layer, v.x, v.y, v.width, v.height, v.z, v.depth, v.layer_count};
}
void rhiCmdCopyBufferToTexture(RhiCommandList* cl, RhiTexture dst, const RhiTextureRegion* region, RhiBuffer src,
                               uint64_t srcOffset, uint32_t rowPitch) {
    guardVoid([&] {  // RHI-061
    if (!cl) { setLastError("command list is NULL"); return; }
    cmd(cl)->copyBufferToTexture(fromC<RhiTexture, core::TextureHandle>(dst), regionOf(region),
                                 fromC<RhiBuffer, core::BufferHandle>(src), srcOffset, rowPitch);
});
}
void rhiCmdCopyTextureToBuffer(RhiCommandList* cl, RhiBuffer dst, uint64_t dstOffset, uint32_t rowPitch,
                               RhiTexture src, const RhiTextureRegion* region) {
    guardVoid([&] {  // RHI-061
    if (!cl) { setLastError("command list is NULL"); return; }
    cmd(cl)->copyTextureToBuffer(fromC<RhiBuffer, core::BufferHandle>(dst), dstOffset, rowPitch,
                                 fromC<RhiTexture, core::TextureHandle>(src), regionOf(region));
});
}
void rhiCmdCopyTexture(RhiCommandList* cl, RhiTexture dst, const RhiTextureRegion* dstAt, RhiTexture src,
                       const RhiTextureRegion* srcRegion) {
    guardVoid([&] {  // RHI-061
    if (!cl) { setLastError("command list is NULL"); return; }
    cmd(cl)->copyTexture(fromC<RhiTexture, core::TextureHandle>(dst), regionOf(dstAt),
                         fromC<RhiTexture, core::TextureHandle>(src), regionOf(srcRegion));
});
}
void rhiCmdClearBuffer(RhiCommandList* cl, RhiBuffer buffer, uint64_t offset, uint64_t size, uint32_t value) {
    guardVoid([&] {  // RHI-061
        if (!cl) { setLastError("command list is NULL"); return; } cmd(cl)->clearBuffer(fromC<RhiBuffer, core::BufferHandle>(buffer), offset, size, value); });
}
void rhiCmdClearTexture(RhiCommandList* cl, RhiTexture texture, uint32_t mip, uint32_t layer, const float color[4],
                        float depth, uint8_t stencil) {
    guardVoid([&] {  // RHI-061
    if (!cl) { setLastError("command list is NULL"); return; }
    static const float black[4] = {0, 0, 0, 0};
    cmd(cl)->clearTexture(fromC<RhiTexture, core::TextureHandle>(texture), mip, layer, color ? color : black, depth,
                          stencil);
});
}

void rhiCmdClearAttachment(RhiCommandList* cl, uint32_t attachment, uint32_t x, uint32_t y, uint32_t width,
                           uint32_t height, const float color[4], float depth, uint8_t stencil) {
    guardVoid([&] {  // RHI-065
        if (!cl) { setLastError("command list is NULL"); return; }
        static const float black[4] = {0, 0, 0, 0};
        cmd(cl)->clearAttachment(attachment, x, y, width, height, color ? color : black, depth, stencil);
    });
}
static_assert(core::CommandList::kAttachmentDepthStencil == RHI_ATTACHMENT_DEPTH_STENCIL);

// ---- interop (RHI-039) -----------------------------------------------------

RhiResult rhiExportBuffer(RhiDevice* d, RhiBuffer b, RhiExternalHandle* out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {  // RHI-061
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out is NULL");
        auto r = d->device->exportBuffer(fromC<RhiBuffer, core::BufferHandle>(b));
        if (!r) return fail(r.error());
        *out = ext(*r);
        return RHI_SUCCESS;
    });
}

RhiResult rhiImportBuffer(RhiDevice* d, const RhiImportBufferDesc* in, RhiBuffer* out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {  // RHI-061
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out is NULL");
        RhiImportBufferDesc b = read(in);
        if (b.handle.reserved) return fail(RHI_ERROR_INVALID_ARGUMENT, "RhiExternalHandle.reserved must be zero");
        if (!known(b.handle.type)) return fail(RHI_ERROR_INVALID_ARGUMENT, "handle.type is not a known RhiExternalHandleType");
        auto r = d->device->importBuffer({.handle = ext(b.handle),
                                          .size = b.size,
                                          .usage = b.usage ? b.usage : uint32_t(RHI_BUFFER_USAGE_STORAGE),
                                          .debugName = b.debug_name});
        if (!r) return fail(r.error());
        *out = toC<RhiBuffer>(*r);
        return RHI_SUCCESS;
    });
}

void rhiCloseExternalHandle(const RhiExternalHandle* h) {
    guardVoid([&] {
        if (h && known(h->type)) core::closeExternalHandle(ext(*h));
    });
}

RhiResult rhiCreateSharedTimeline(RhiDevice* d, uint64_t initial, RhiSharedTimeline** out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {  // RHI-061
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out is NULL");
        auto r = d->device->createSharedTimeline(initial);
        if (!r) return fail(r.error());
        *out = reinterpret_cast<RhiSharedTimeline*>(r->release());
        return RHI_SUCCESS;
    });
}

RhiResult rhiImportSharedTimeline(RhiDevice* d, const RhiExternalHandle* h, RhiSharedTimeline** out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {  // RHI-061
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!out || !h) return fail(RHI_ERROR_INVALID_ARGUMENT, "handle or out is NULL");
        if (!known(h->type)) return fail(RHI_ERROR_INVALID_ARGUMENT, "handle type is not a known RhiExternalHandleType");
        auto r = d->device->importSharedTimeline(ext(*h));
        if (!r) return fail(r.error());
        *out = reinterpret_cast<RhiSharedTimeline*>(r->release());
        return RHI_SUCCESS;
    });
}

RhiResult rhiExportSharedTimeline(RhiSharedTimeline* t, RhiExternalHandle* out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {  // RHI-061
        if (!t) return fail(RHI_ERROR_INVALID_ARGUMENT, "timeline is NULL");
        if (!t || !out) return fail(RHI_ERROR_INVALID_ARGUMENT, "timeline or out is NULL");
        auto r = tl(t)->exportHandle();
        if (!r) return fail(r.error());
        *out = ext(*r);
        return RHI_SUCCESS;
    });
}

void rhiDestroySharedTimeline(RhiSharedTimeline* t) {
    guardVoid([&] {  // RHI-061
        if (!t) { setLastError("timeline is NULL"); return; } delete tl(t); });
}
uint64_t rhiGetSharedTimelineValue(RhiSharedTimeline* t) {
    return guard<uint64_t>(0, [&]() -> uint64_t {  // RHI-061
        if (!t) { setLastError("timeline is NULL"); return uint64_t(0); } return t ? tl(t)->value() : 0; });
}
void rhiSignalSharedTimeline(RhiSharedTimeline* t, uint64_t v) {
    guardVoid([&] {  // RHI-061
        if (!t) { setLastError("timeline is NULL"); return; }
        if (t) tl(t)->signal(v);
    });
}
RhiBool rhiWaitSharedTimeline(RhiSharedTimeline* t, uint64_t v, uint64_t timeoutNs) {
    return guard<RhiBool>(0, [&]() -> RhiBool {  // RHI-061
        if (!t) { setLastError("timeline is NULL"); return RhiBool(0); } return t && tl(t)->wait(v, timeoutNs) ? 1 : 0; });
}


// ---- native interop (RHI-063) ----------------------------------------------

RhiResult rhiGetNativeHandles(const RhiDevice* d, RhiNativeHandles* out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out is NULL");
        const core::NativeHandles h = d->device->nativeHandles();
        RhiNativeHandles full{};
        full.struct_size = out->struct_size;
        full.backend = rhiGetBackend(d);
        full.device = h.device;
        for (int q = 0; q < 3; ++q) {
            full.queues[q] = h.queues[q];
            full.vulkan_queue_families[q] = h.vkQueueFamilies[q];
        }
        full.vulkan_instance = h.vkInstance;
        full.vulkan_physical_device = h.vkPhysicalDevice;
        full.vulkan_get_instance_proc = h.vkGetInstanceProc;
        full.vulkan_instance_extensions = h.vkInstanceExtensions.data();
        full.vulkan_instance_extension_count = uint32_t(h.vkInstanceExtensions.size());
        full.vulkan_device_extensions = h.vkDeviceExtensions.data();
        full.vulkan_device_extension_count = uint32_t(h.vkDeviceExtensions.size());
        std::memcpy(out, &full, std::min<size_t>(out->struct_size, sizeof full));
        return RHI_SUCCESS;
    });
}

RhiResult rhiImportNativeTexture(RhiDevice* d, const RhiNativeTextureDesc* in, RhiTexture* out) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!out) return fail(RHI_ERROR_INVALID_ARGUMENT, "out is NULL");
        const RhiNativeTextureDesc t = read(in);
        if (!t.image) return fail(RHI_ERROR_INVALID_ARGUMENT, "image is NULL");
        if (!known(t.format) || t.format == RHI_FORMAT_UNKNOWN)
            return fail(RHI_ERROR_INVALID_ARGUMENT, "format is not a known RhiFormat");
        if (t.width == 0 || t.height == 0) return fail(RHI_ERROR_INVALID_ARGUMENT, "width or height is 0");
        if (!known(t.home_layout) || !known(t.current_layout))
            return fail(RHI_ERROR_INVALID_ARGUMENT, "home_layout or current_layout is not a known RhiLayout");
        if (t.flags & ~uint32_t(RHI_NATIVE_TEXTURE_RESIDENT_ELSEWHERE))
            return fail(RHI_ERROR_INVALID_ARGUMENT, "flags has an unknown RHI_NATIVE_TEXTURE_* bit");
        const uint32_t usage = t.usage ? t.usage : uint32_t(RHI_TEXTURE_USAGE_SAMPLED);
        if (usage & ~uint32_t(RHI_TEXTURE_USAGE_SAMPLED | RHI_TEXTURE_USAGE_RENDER_TARGET | RHI_TEXTURE_USAGE_COPY_DST))
            return fail(RHI_ERROR_INVALID_ARGUMENT, "usage: a native texture is SAMPLED, RENDER_TARGET or COPY_DST");
        const core::Layout home = core::homeLayout(usage, core::Layout(uint8_t(t.home_layout)));
        if (!core::nativeHomeAllowed(usage, home))
            return fail(RHI_ERROR_INVALID_ARGUMENT, "home_layout is not one the texture's usage allows");
        const core::Layout now = core::Layout(uint8_t(t.current_layout));
        if (now != core::Layout::Undefined && now != home)
            return fail(RHI_ERROR_INVALID_ARGUMENT, "current_layout must be UNDEFINED or the home layout");
        auto r = d->device->importNativeTexture({.image = t.image,
                                                 .format = fmt(t.format),
                                                 .width = t.width,
                                                 .height = t.height,
                                                 .usage = usage,
                                                 .homeLayout = home,
                                                 .undefinedNow = now == core::Layout::Undefined,
                                                 .residentElsewhere = (t.flags & RHI_NATIVE_TEXTURE_RESIDENT_ELSEWHERE) != 0,
                                                 .debugName = t.debug_name});
        if (!r) return fail(r.error());
        *out = toC<RhiTexture>(*r);
        return RHI_SUCCESS;
    });
}

RhiResult rhiQueueAddNextSubmitWait(RhiDevice* d, RhiQueue q, void* semaphore, uint32_t stages) {
    return guard<RhiResult>(RHI_ERROR_OUT_OF_MEMORY, [&]() -> RhiResult {
        if (!d) return fail(RHI_ERROR_INVALID_ARGUMENT, "device is NULL");
        if (!known(q)) return fail(RHI_ERROR_INVALID_ARGUMENT, "queue is not a known RhiQueue");
        if (!semaphore) return fail(RHI_ERROR_INVALID_ARGUMENT, "native_semaphore is NULL");
        auto r = d->device->addNextSubmitWait(queue(q), semaphore, stages ? stages : RHI_STAGE_ALL);
        if (!r) return fail(r.error());
        return RHI_SUCCESS;
    });
}

RhiTimelineValue rhiQueueSignal(RhiDevice* d, RhiQueue q, void* semaphore) {
    return guard<RhiTimelineValue>(0, [&]() -> RhiTimelineValue {
        if (!d) { setLastError("device is NULL"); return RhiTimelineValue(0); }
        if (!known(q)) { setLastError("queue is not a known RhiQueue"); return RhiTimelineValue(0); }
        const RhiTimelineValue v = d->device->signalQueue(queue(q), semaphore);
        if (v) return v;
        if (semaphore && d->device->backend() != core::Backend::Vulkan)
            setLastError("a native semaphore is Vulkan's only");
        else
            setLastError("the device is lost");
        return v;
    });
}

RhiTimelineValue rhiQueueRunLocked(RhiDevice* d, RhiQueue q, void (*fn)(void*, void*), void* user) {
    return guard<RhiTimelineValue>(0, [&]() -> RhiTimelineValue {
        if (!d) { setLastError("device is NULL"); return RhiTimelineValue(0); }
        if (!known(q)) { setLastError("queue is not a known RhiQueue"); return RhiTimelineValue(0); }
        if (!fn) { setLastError("fn is NULL"); return RhiTimelineValue(0); }
        struct Locked {  // the callback's librhi calls are refused (guard)
            Locked() { ++t_queueLocked; }
            ~Locked() { --t_queueLocked; }
        };
        std::pair<void (*)(void*, void*), void*> call{fn, user};
        return d->device->runQueueLocked(queue(q), [](void* native, void* u) {
            Locked locked;
            auto* c = static_cast<std::pair<void (*)(void*, void*), void*>*>(u);
            c->first(native, c->second);
        }, &call);
    });
}

RhiTimelineValue rhiGetSubmittedValue(const RhiDevice* d, RhiQueue q) {
    return guard<RhiTimelineValue>(0, [&]() -> RhiTimelineValue {
        if (!d) { setLastError("device is NULL"); return RhiTimelineValue(0); }
        if (!known(q)) { setLastError("queue is not a known RhiQueue"); return RhiTimelineValue(0); }
        return d->device->submittedValue(queue(q));
    });
}

uint32_t rhiGetUnretiredCount(const RhiDevice* d) {
    return guard<uint32_t>(0, [&]() -> uint32_t {
        if (!d) { setLastError("device is NULL"); return 0u; }
        return d->device->unretiredCount();
    });
}

uint64_t rhiGetRefusedSubmitCount(const RhiDevice* d) {
    return guard<uint64_t>(0, [&]() -> uint64_t {
        if (!d) { setLastError("device is NULL"); return 0u; }
        return d->device->refusedSubmitCount();
    });
}

void rhiReportDeviceLost(RhiDevice* d) {
    guardVoid([&] {
        if (!d) { setLastError("device is NULL"); return; }
        d->device->reportLost();
    });
}

uint32_t rhiGetNativeFormat(const RhiDevice* d, RhiFormat f) {
    return guard<uint32_t>(0, [&]() -> uint32_t {
        if (!d) { setLastError("device is NULL"); return 0u; }
        if (!known(f)) { setLastError("format is not a known RhiFormat"); return 0u; }
        return d->device->nativeFormat(fmt(f));
    });
}

void rhiReportValidationError(RhiDevice* d, const char* message) {
    guardVoid([&] {
        if (!d) { setLastError("device is NULL"); return; }
        d->device->reportValidation(message ? std::string_view(message) : std::string_view("(no message)"));
    });
}

void rhiSetLastErrorMessage(const char* message) {
    // The caller's promise (rhi.h): static storage, like librhi's own.
    t_lastError = message ? message : "";
}

}  // extern "C"
