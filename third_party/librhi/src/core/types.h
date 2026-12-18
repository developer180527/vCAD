// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// rhi/types.h — handles, enums and errors shared by every tier-L backend.
//
// The load-bearing rule (axiom 2): a resource handle's `index` IS the
// shader-visible bindless index. There is no binding API and no view object.
// `generation` exists only for the CPU: a stale handle is an error the
// validation device reports, never a silent read of whatever reused the slot.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <expected>
#include <optional>
#include <string_view>

namespace rhi::core {

enum class Backend : uint8_t { Null, D3D12, Vulkan, Metal };

std::string_view backendName(Backend b);

// ---- Handles ---------------------------------------------------------------

inline constexpr uint32_t kInvalidIndex = 0xFFFFFFFFu;

template <class Tag>
struct Handle {
    uint32_t index = kInvalidIndex;  // bindless index; what shaders read
    uint32_t generation = 0;         // CPU-side only; bumped on every reuse

    constexpr bool valid() const { return index != kInvalidIndex; }
    friend constexpr bool operator==(Handle, Handle) = default;
};

// Buffers and textures share ONE resource index space (the D3D12
// CBV_SRV_UAV heap, the Metal argument buffer, Slang's resource heap on
// Vulkan). Samplers have their own, small, index space (DR-0014 §3).
using BufferHandle = Handle<struct BufferTag>;
using TextureHandle = Handle<struct TextureTag>;
using SamplerHandle = Handle<struct SamplerTag>;
// Pipelines are never indexed by shaders; their handle is just an id.
using PipelineHandle = Handle<struct PipelineTag>;
// Timestamp heaps are never indexed by shaders either (RHI-006).
using TimestampHeapHandle = Handle<struct TimestampHeapTag>;
using QueryHeapHandle = Handle<struct QueryHeapTag>;  // RHI-020
// RHI-019a (DR-0025): a block of memory the caller made and owns. Never
// indexed by shaders.
using MemoryBlockHandle = Handle<struct MemoryBlockTag>;

// RHI-058: [first, first + count) inside [0, total), without the addition
// that wraps at 2^32 (the review's S01).
constexpr bool rangeInside(uint32_t first, uint32_t count, uint32_t total) {
    return first <= total && count <= total - first;
}

// ---- CPU memory (RHI-019c, DR-0025) -----------------------------------------

// What librhi's own CPU memory is for, so a tagged allocator can file it.
enum class AllocationTag : uint32_t {
    Other = 0,
    Handles = 1,  // the handle tables: a segment of slots per 4,096 handles
};
// The caller's allocator for librhi's CPU memory, per device. Both functions
// or neither (then aligned new and delete). Called from any thread that
// calls the API: they must be thread-safe.
struct CpuAllocator {
    void* user = nullptr;
    void* (*alloc)(void* user, size_t size, size_t align, uint32_t tag) = nullptr;
    void (*free)(void* user, void* p, size_t size, size_t align, uint32_t tag) = nullptr;

    void* allocate(size_t size, size_t align, AllocationTag tag) const {
        if (alloc) return alloc(user, size, align, uint32_t(tag));
        return ::operator new(size, std::align_val_t(align), std::nothrow);
    }
    void release(void* p, size_t size, size_t align, AllocationTag tag) const {
        if (!p) return;
        if (free) free(user, p, size, align, uint32_t(tag));
        else ::operator delete(p, std::align_val_t(align));
    }
};

// ---- Queues and timelines (axiom 3) ----------------------------------------

enum class QueueType : uint8_t { Graphics, Compute, Copy };
inline constexpr uint32_t kQueueTypeCount = 3;
// RHI-061: a queue value that indexes nothing. Every backend refuses one
// where it would index its per-queue arrays, a second line behind the C
// API's own check.
inline constexpr bool validQueue(QueueType q) { return uint32_t(q) < kQueueTypeCount; }

// Submit returns one; wait on it. Monotonic per queue. 0 means "nothing".
using TimelineValue = uint64_t;

// ---- Capabilities ----------------------------------------------------------

// Optional features are queried, never baseline (DR-0014 §5).
enum class Feature : uint32_t {
    MeshShaders = 1u << 0,
    RayQuery = 1u << 1,
    Atomic64 = 1u << 2,  // 64-bit buffer/image atomics (visibility buffer)
    WaveOps = 1u << 3,
    WorkGraphs = 1u << 4,  // D3D12 only today
    Timestamps = 1u << 5,  // GPU timestamps (RHI-006)
    BufferPointers = 1u << 6,  // RHI-034: buffers by GPU address (Vulkan, Metal; DXIL has no pointers)
    // RHI-039 (DR-0021)
    SpecializationConstants = 1u << 7,  // Vulkan, Metal; DXIL has none (build variants instead)
    SubgroupSizeControl = 1u << 8,      // a pipeline may require a subgroup size within [min, max]
    ExternalMemory = 1u << 9,           // buffers exported to / imported from other devices and processes
    ExternalTimeline = 1u << 10,        // shared timelines across devices and processes
    UnifiedLayouts = 1u << 11,          // RHI-041: Vulkan's layouts are one (GENERAL); informational
    // RHI-011
    Wireframe = 1u << 12,           // FillMode::Wireframe
    ConservativeRaster = 1u << 13,  // GraphicsPipelineDesc::conservative
    DepthClamp = 1u << 14,          // GraphicsPipelineDesc::depthClamp
    SampleMask = 1u << 15,          // RHI-013: GraphicsPipelineDesc::sampleMask (not on Metal)
    PipelineStatistics = 1u << 16,  // RHI-020 (not on Metal)
    CrashEvidence = 1u << 17,
    SamplerReduction = 1u << 18,    // RHI-066: MIN and MAX sampler reductions
    DepthResolve = 1u << 19,        // RHI-068: a pass's depth resolved by MIN or MAX
    DualSourceBlend = 1u << 20,     // RHI-069: the SRC1 blend factors
    ShaderFloat64 = 1u << 21,       // RHI-070: doubles in shaders       // RHI-017: DRED on (D3D12), VK_EXT_device_fault (Vulkan)
};

struct Capabilities {
    uint32_t features = 0;
    uint32_t maxResourceDescriptors = 0;
    uint32_t maxSamplerDescriptors = 0;
    bool unifiedMemory = false;  // Apple / iGPU: mapped == device-local
    // The most bytes of one buffer a shader reaches through its heap entry.
    // Vulkan guarantees only 128 MB (maxStorageBufferRange); a bigger buffer
    // is still usable, past that range only through copies or addresses.
    uint64_t maxStorageBufferRange = 0;
    // RHI-039 (DR-0021)
    uint32_t minSubgroupSize = 0, maxSubgroupSize = 0;  // lanes; equal where fixed
    uint32_t maxSharedMemoryBytes = 0;                  // per compute thread group
    // Every mapped memory type the RHI uses is coherent: flushBuffer and
    // invalidateBuffer are then no-ops (they are always legal).
    bool hostCoherent = true;
    // RHI-040: the placement alignment a buffer of its own pays on this
    // device; smaller buffers waste the rest (views of one buffer avoid it).
    uint64_t minBufferGranularity = 0;

    bool has(Feature f) const { return (features & uint32_t(f)) != 0; }
};

// ---- Errors ----------------------------------------------------------------

enum class ErrorCode : uint8_t {
    BackendNotBuilt,    // this binary was compiled without that backend
    MissingCapability,  // the device is below the tier-L floor
    OutOfDescriptors,
    OutOfMemory,
    InvalidArgument,
    StaleHandle,
    DeviceLost,   // RHI-032: the GPU was removed, hung or faulted; the device stays lost
    SurfaceLost,  // the window's surface is gone; the swapchain must be recreated
    NotReady,     // RHI-058: nothing to hand out now (no drawable); try again, nothing is broken
};

// RHI-044: an error or loss message with static storage, by construction.
// Only a string literal (or another array of static storage) converts to it,
// in a consteval constructor: a message built at run time (a std::string, a
// buffer, an NSError's text) does not compile. So the pointer that
// rhiGetLastErrorMessage returns can never dangle, and it is always
// NUL-terminated. Default-constructed means "no message".
class Message {
public:
    constexpr Message() noexcept = default;
    template <size_t N>
    consteval Message(const char (&text)[N]) noexcept : m_text(text) {}
    explicit constexpr operator bool() const noexcept { return m_text != nullptr; }
    constexpr const char* c_str() const noexcept { return m_text ? m_text : ""; }
    constexpr std::string_view view() const noexcept { return c_str(); }

private:
    const char* m_text = nullptr;
};

struct Error {
    ErrorCode code;
    Message message;
};

template <class T>
using Result = std::expected<T, Error>;

// RHI-033: what the device's memory blocks hold, per MemoryKind
// (DeviceLocal, Upload, Readback). `blocks` counts live driver allocations:
// the number Vulkan's maxMemoryAllocationCount (4,096 guaranteed) limits.
struct MemoryStats {
    struct Kind {
        uint64_t blockBytes = 0;  // allocated from the driver
        uint64_t usedBytes = 0;   // held by resources (padding excluded)
        uint32_t blocks = 0;      // driver allocations, dedicated ones included
        uint32_t resources = 0;   // buffers and textures living in them
        uint64_t alignmentLossBytes = 0;  // RHI-040: live buffers' placements minus their sizes
        uint64_t internalBytes = 0;       // RHI-057: librhi's own memory of this kind (rhi.h)
    };
    Kind kinds[3];
};

// RHI-032: a lost device stays lost. The first reason recorded wins; reasons
// are Messages, like every Error's.
class LossState {
public:
    void mark(Message reason) noexcept {
        Message none;
        m_reason.compare_exchange_strong(none, reason, std::memory_order_acq_rel);
    }
    std::optional<Error> get() const noexcept {
        if (Message r = m_reason.load(std::memory_order_acquire)) return Error{ErrorCode::DeviceLost, r};
        return std::nullopt;
    }
    explicit operator bool() const noexcept { return bool(m_reason.load(std::memory_order_acquire)); }

private:
    std::atomic<Message> m_reason{};
};

}  // namespace rhi::core
