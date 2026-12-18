// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// metal_device.mm — the Metal 4 backend (tier L).
//
// Objective-C++ against the SDK's MTL4 headers directly (ARC), not metal-cpp:
// no third-party wrapper to lag behind Metal 4, and nothing here leaks into a
// public header.
//
// The binding layout, identical for every pipeline (DR-0014 §3's "one global
// root signature", in Metal's vocabulary). One MTL4ArgumentTable per command
// list, bound to every stage:
//   buffer 0  root constants: 16 words, word 0 = draw ID (rhi/indirect.h)
//   buffer 1  resource heap: one 64-bit entry per bindless index. A texture's
//             entry is its MTLResourceID; a buffer's is its GPU address.
//   buffer 2  sampler heap: one MTLResourceID per sampler index.
// MSL reads a texture as `struct T { texture2d<float> t; }; constant T* h
// [[buffer(1)]]; h[i].t`, and a buffer as `(device X*)heap[i]`.
//
// Metal 4 resources are untracked: residency comes from one MTLResidencySet
// attached to every queue, and ordering from explicit barriers (sync.h).
#include "metal_device.h"

#import <Foundation/Foundation.h>
#if TARGET_OS_IPHONE
#include <os/proc.h>
#endif
#import <Metal/Metal.h>

#include <fcntl.h>
#include <objc/runtime.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <array>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <cstdlib>
#include <string>
#include <shared_mutex>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "../common/aliasing.h"
#include "../common/handle_pool.h"
#include "../common/pipeline_cache_blob.h"
#include "../common/inject.h"
#include "../common/indirect_sets.h"
#include "../common/layouts.h"
#include "../common/memory_blocks.h"
#include "../common/memory_pool.h"
#include "../common/shader_reflect.h"
#include "core/formats.h"
#include "metal_internal_lib.h"  // generated: the embedded internal.metallib

// RHI-033: the blocks behind resources. Buffers are ranges of big MTLBuffers
// (a buffer's heap entry is a GPU address, so a range is exact); textures are
// placed in MTLHeaps. The residency set holds the blocks, not each resource.
// Outside the macOS 26 region below: the shared pool template is too, and
// both types predate Metal 4.
struct MtlBufferBlock {
    id<MTLBuffer> buffer;
};
struct MtlHeapBlock {
    id<MTLHeap> heap;
};
using BufferPool = rhi::common::BlockPool<MtlBufferBlock>;
using HeapPool = rhi::common::BlockPool<MtlHeapBlock>;
// RHI-019a: a caller's block is a placement MTLHeap of its own.
using CallerHeap = rhi::common::CallerBlock<MtlHeapBlock>;
using CallerHeapRef = rhi::common::CallerBlockRef<MtlHeapBlock>;

// Everything below uses Metal 4, which exists only on macOS 26 / iOS 26. The
// library itself may be built for an OLDER deployment target, so an app that
// links it still launches on an older OS: these declarations are marked
// macOS 26-only, the linker weak-links the Metal 4 symbols, and
// createMetalDevice() checks the OS before touching any of them (DR-0014 §5).
#pragma clang attribute push(__attribute__((availability(macos, introduced = 26.0))), apply_to = any(function, record, objc_method))
#pragma clang attribute push(__attribute__((availability(ios, introduced = 26.0))), apply_to = any(function, record, objc_method))

namespace rhi::core::detail {
namespace {

// RHI-032: why a committed command buffer failed on the GPU, as a literal.
// Metal 4 reports a commit's failure in its own domain (MTL4CommandQueueError);
// the older MTLCommandBufferError domain is kept for what still uses it.
Message lossReason(NSError* e) {
    if ([e.domain isEqualToString:MTL4CommandQueueErrorDomain]) {
        switch (MTL4CommandQueueError(e.code)) {
            case MTL4CommandQueueErrorTimeout: return "device lost: a command buffer ran too long (GPU timeout)";
            case MTL4CommandQueueErrorNotPermitted: return "device lost: the process may not use the GPU";
            case MTL4CommandQueueErrorOutOfMemory: return "device lost: the GPU ran out of memory while executing";
            case MTL4CommandQueueErrorAccessRevoked: return "device lost: GPU access revoked";
            case MTL4CommandQueueErrorInternal: return "device lost: internal GPU error";
            default: return "device lost: a command buffer failed on the GPU";
        }
    }
    if (![e.domain isEqualToString:MTLCommandBufferErrorDomain]) return "device lost: a command buffer failed on the GPU";
    switch (MTLCommandBufferError(e.code)) {
        case MTLCommandBufferErrorTimeout: return "device lost: a command buffer ran too long (GPU timeout)";
        case MTLCommandBufferErrorPageFault: return "device lost: GPU page fault (a shader read or wrote unmapped memory)";
        case MTLCommandBufferErrorAccessRevoked: return "device lost: GPU access revoked";
        case MTLCommandBufferErrorOutOfMemory: return "device lost: the GPU ran out of memory while executing";
        case MTLCommandBufferErrorInvalidResource: return "device lost: a command buffer used an invalid resource";
        case MTLCommandBufferErrorStackOverflow: return "device lost: GPU stack overflow";
        case MTLCommandBufferErrorInternal: return "device lost: internal GPU error";
        default: return "device lost: a command buffer failed on the GPU";
    }
}


// iOS and iPadOS refuse GPU work from an app in the background: its commits
// fail as "not permitted". The device is not lost: work committed in the
// foreground runs again. Elsewhere "not permitted" stays a loss.
bool refusedInBackground(NSError* e) {
#if TARGET_OS_IPHONE
    return ([e.domain isEqualToString:MTL4CommandQueueErrorDomain] && e.code == MTL4CommandQueueErrorNotPermitted) ||
           ([e.domain isEqualToString:MTLCommandBufferErrorDomain] && e.code == MTLCommandBufferErrorNotPermitted);
#else
    (void)e;
    return false;
#endif
}

constexpr uint32_t kMaxResources = 1u << 20;
constexpr uint32_t kMaxSamplers = 2048;  // the D3D12 limit, kept common
constexpr uint32_t kRootSlot = 0, kResourceHeapSlot = 1, kSamplerHeapSlot = 2;
constexpr uint32_t kSamplerCmpSlot = 3;  // RHI-066: the sampler heap again, as comparison samplers (rhi.bindless)
constexpr uint64_t kRingChunkBytes = 256 * 1024;
constexpr uint64_t kRingAlign = 64;
constexpr uint64_t kScratchChunkBytes = 1 << 20;
constexpr uint32_t kIcbChunkCommands = 4096;

// Mirrors TranslateParams in internal.metal; the static_assert pins it.
// The root block a Metal shader is bound: Slang's RootConstants (16 words,
// then words 16-17, the draw's base vertex and base instance, DR-0024),
// rounded up to the struct's 16-byte alignment.
constexpr uint32_t kMetalRootWords = 20;
static_assert(kMetalRootWords >= kRootBlockWords);

struct TranslateParams {
    uint64_t records, count, indices, roots, range, resourceHeap, samplerHeap;
    uint32_t maxDraws, icbBase;
    uint32_t root[kMetalRootWords];
    uint32_t primitive;  // RHI-011: the pipeline's MTLPrimitiveType
    uint32_t mode;       // RHI-012: 0 uint32 indices, 1 uint16, 2 not indexed
};

enum class ResourceKind : uint8_t { None, Buffer, Texture, StorageView, BufferView, Accel, TextureView };

struct Resource {
    ResourceKind kind = ResourceKind::None;
    id<MTLBuffer> buffer = nil;
    id<MTLTexture> texture = nil;
    bool external = false;  // an imported texture (RHI-063): not librhi's to free
    // Storage textures (RHI-005): one single-mip view per mip, each in its own
    // heap slot. A view shares its parent's allocation, so residency is the
    // parent's; the views are kept alive here and die with the texture.
    std::vector<RawHandle> storage;
    // RHI-063: an import librhi keeps resident (in its own residency set
    // until retired); nil when the caller keeps it resident.
    id<MTLTexture> residentImport = nil;
    // RHI-033: where the memory is. A buffer's `buffer` is its block.
    BufferPool* bufferPool = nullptr;
    BufferPool::Allocation bufferRange{};
    HeapPool::Allocation heapRange{};
    // RHI-019a: the caller's block it is placed in, kept alive while it lives.
    CallerHeapRef callerBlock{};
    common::Placement placement{};  // RHI-019b: where in it
    // Buffers and buffer views (RHI-034): what a shader sees, and where.
    uint64_t size = 0;
    MTLGPUAddress address = 0;
    // RHI-039: an exportable buffer's shared memory (the fd stays open for
    // exports; the buffer's deallocator unmaps and closes it).
    int sharedFd = -1;
    uint64_t sharedBytes = 0;
    // Textures (RHI-041): the shape a command list's layout table needs.
    uint32_t mips = 1, layers = 1;
    Layout home = Layout::ShaderRead;
    Format format = Format::Unknown;  // RHI-059: textures, for the copies' rules
    ViewParent viewParent{};          // RHI-064: textures, what views of them may be
    id<MTLAccelerationStructure> accel = nil;  // RHI-022 (kind Accel)
};

struct TimestampHeap {
    id<MTL4CounterHeap> heap = nil;
    uint32_t count = 0;
};

struct Sampler {
    id<MTLSamplerState> state = nil;
};

// RHI-020: an occlusion query heap is a visibility result buffer, one uint64
// a query, shared with the CPU (read directly, zeroed when a query begins).
struct QueryHeap {
    id<MTLBuffer> buffer = nil;
    uint32_t count = 0;
    QueryType type = QueryType::Occlusion;
};

struct Pipeline {
    id<MTLComputePipelineState> compute = nil;
    id<MTLRenderPipelineState> render = nil;
    id<MTLDepthStencilState> depth = nil;
    MTLSize threadsPerGroup = {1, 1, 1};
    MTLCullMode cull = MTLCullModeNone;
    // RHI-011: encoder state on Metal, applied with the pipeline.
    MTLPrimitiveType primitive = MTLPrimitiveTypeTriangle;
    MTLWinding winding = MTLWindingClockwise;
    MTLTriangleFillMode fill = MTLTriangleFillModeFill;
    MTLDepthClipMode clip = MTLDepthClipModeClip;
    float bias = 0, biasSlope = 0, biasClamp = 0;
    // Mesh pipelines: Metal takes both stages' threadgroup sizes at each draw.
    bool mesh = false;
    MTLSize objectThreads = {1, 1, 1}, meshThreads = {1, 1, 1};
};

// What a list's bound pipeline points at when none is bound.
const Pipeline kNoPipeline{};

// internal.metal's MeshTranslateParams.
struct MeshTranslateParams {
    uint64_t records, count, roots, range, resourceHeap, samplerHeap;
    uint32_t maxDraws, icbBase;
    uint32_t objectThreads[3], meshThreads[3];
    uint32_t root[kMetalRootWords];
};

// Which bindless heap a grave's entry lives in.
enum class Heap : uint8_t { None, Resource, Sampler };

// An object whose handle is dead but which the GPU may still read.
//
// Its heap entry stays exactly as it was until the grave is freed: work
// submitted before the destroy reads the heap WHILE IT RUNS (the heap is a
// shared buffer), so clearing the entry at destroy time would hand in-flight
// shaders a null resource. It is cleared when the slot retires, in collect().
struct Grave {
    id<MTLAllocation> allocation = nil;  // removed from residency when freed
    id object = nil;                     // keeps pipelines and samplers alive
    QueueValues after{};
    Heap heap = Heap::None;
    uint32_t index = kInvalidIndex;      // the entry to clear once retired
    // RHI-033: the memory goes back to its block once retired.
    BufferPool* bufferPool = nullptr;
    BufferPool::Allocation bufferRange{};
    HeapPool::Allocation heapRange{};
    CallerHeapRef callerBlock{};  // RHI-019a: released once retired
    // RHI-042: freed only after the lists recording at the destroy ended
    // (then `after` is taken again, covering their submissions).
    uint64_t stamp = 0;
    bool armed = false;
};

// A buffer as the command list uses it: its block and where it starts. Not a
// strong reference: thousands of buffers share one block object, and 16
// recording threads retaining and releasing it on every lookup serialised on
// its reference count (RHI-036, measured: 0.2 us to 20 us per command). The
// block lives as long as any live buffer in it, and a buffer may not be
// destroyed while a call uses it (the threading contract).
struct BufferRef {
    __unsafe_unretained id<MTLBuffer> buffer = nil;
    uint64_t offset = 0;
    uint64_t size = 0;  // RHI-059: the buffer's bytes, for the copies' range rules
    explicit operator bool() const { return buffer != nil; }
    MTLGPUAddress address() const { return buffer.gpuAddress + offset; }
};

MTLPixelFormat toMtl(Format f) {
    switch (f) {
        case Format::RGBA8Unorm: return MTLPixelFormatRGBA8Unorm;
        case Format::RGBA8Srgb: return MTLPixelFormatRGBA8Unorm_sRGB;
        case Format::BGRA8Unorm: return MTLPixelFormatBGRA8Unorm;
        case Format::BGRA8Srgb: return MTLPixelFormatBGRA8Unorm_sRGB;
        case Format::RGBA16Float: return MTLPixelFormatRGBA16Float;
        case Format::RGBA32Float: return MTLPixelFormatRGBA32Float;
        case Format::R32Uint: return MTLPixelFormatR32Uint;
        case Format::R32Float: return MTLPixelFormatR32Float;
        case Format::RG32Uint: return MTLPixelFormatRG32Uint;
        case Format::D32Float: return MTLPixelFormatDepth32Float;
        case Format::BC7Unorm: return MTLPixelFormatBC7_RGBAUnorm;
        case Format::BC7Srgb: return MTLPixelFormatBC7_RGBAUnorm_sRGB;
        case Format::BC1Unorm: return MTLPixelFormatBC1_RGBA;
        case Format::BC1Srgb: return MTLPixelFormatBC1_RGBA_sRGB;
        case Format::BC2Unorm: return MTLPixelFormatBC2_RGBA;
        case Format::BC2Srgb: return MTLPixelFormatBC2_RGBA_sRGB;
        case Format::BC3Unorm: return MTLPixelFormatBC3_RGBA;
        case Format::BC3Srgb: return MTLPixelFormatBC3_RGBA_sRGB;
        case Format::BC4Unorm: return MTLPixelFormatBC4_RUnorm;
        case Format::BC4Snorm: return MTLPixelFormatBC4_RSnorm;
        case Format::BC5Unorm: return MTLPixelFormatBC5_RGUnorm;
        case Format::BC5Snorm: return MTLPixelFormatBC5_RGSnorm;
        case Format::R8Unorm: return MTLPixelFormatR8Unorm;
        case Format::RG8Unorm: return MTLPixelFormatRG8Unorm;
        case Format::R16Float: return MTLPixelFormatR16Float;
        case Format::RG16Float: return MTLPixelFormatRG16Float;
        case Format::D32FloatS8Uint: return MTLPixelFormatDepth32Float_Stencil8;
        case Format::R64Uint: return MTLPixelFormatRG32Uint;  // Metal's 64-bit texture atomics format
        case Format::R8Uint: return MTLPixelFormatR8Uint;
        case Format::R16Uint: return MTLPixelFormatR16Uint;
        case Format::R16Unorm: return MTLPixelFormatR16Unorm;
        case Format::RG16Unorm: return MTLPixelFormatRG16Unorm;
        case Format::RGBA16Unorm: return MTLPixelFormatRGBA16Unorm;
        case Format::RG32Float: return MTLPixelFormatRG32Float;
        case Format::RGB10A2Unorm: return MTLPixelFormatRGB10A2Unorm;
        case Format::RG11B10Float: return MTLPixelFormatRG11B10Float;
        case Format::D16Unorm: return MTLPixelFormatDepth16Unorm;
        case Format::BC6HUfloat: return MTLPixelFormatBC6H_RGBUfloat;
        case Format::BC6HSfloat: return MTLPixelFormatBC6H_RGBFloat;
        case Format::R8Snorm: return MTLPixelFormatR8Snorm;
        case Format::RG8Snorm: return MTLPixelFormatRG8Snorm;
        case Format::RGBA8Snorm: return MTLPixelFormatRGBA8Snorm;
        case Format::R16Snorm: return MTLPixelFormatR16Snorm;
        case Format::RG16Snorm: return MTLPixelFormatRG16Snorm;
        case Format::RGBA16Snorm: return MTLPixelFormatRGBA16Snorm;
        case Format::R8Sint: return MTLPixelFormatR8Sint;
        case Format::RG8Uint: return MTLPixelFormatRG8Uint;
        case Format::RG8Sint: return MTLPixelFormatRG8Sint;
        case Format::RGBA8Uint: return MTLPixelFormatRGBA8Uint;
        case Format::RGBA8Sint: return MTLPixelFormatRGBA8Sint;
        case Format::R16Sint: return MTLPixelFormatR16Sint;
        case Format::RG16Uint: return MTLPixelFormatRG16Uint;
        case Format::RG16Sint: return MTLPixelFormatRG16Sint;
        case Format::RGBA16Uint: return MTLPixelFormatRGBA16Uint;
        case Format::RGBA16Sint: return MTLPixelFormatRGBA16Sint;
        case Format::R32Sint: return MTLPixelFormatR32Sint;
        case Format::RG32Sint: return MTLPixelFormatRG32Sint;
        case Format::RGBA32Uint: return MTLPixelFormatRGBA32Uint;
        case Format::RGBA32Sint: return MTLPixelFormatRGBA32Sint;
        // "Never supported on Apple Silicon" (MTLDevice.h), and Metal 4 is
        // Apple Silicon only: D32FloatS8Uint is the portable depth-stencil.
        case Format::D24UnormS8Uint: break;
        case Format::Unknown: break;
    }
    return MTLPixelFormatInvalid;
}


uint64_t bitsOf(MTLResourceID id) {
    uint64_t b;
    static_assert(sizeof id == sizeof b);
    std::memcpy(&b, &id, sizeof b);
    return b;
}

MTLStages toMtlStages(uint32_t s) {
    if (s == Stage_All) return MTLStageAll;
    MTLStages m = 0;
    if (s & Stage_Copy) m |= MTLStageBlit;
    if (s & Stage_Compute) m |= MTLStageDispatch;
    if (s & Stage_Indirect) m |= MTLStageDispatch | MTLStageVertex | MTLStageObject | MTLStageMesh;
    if (s & Stage_Vertex) m |= MTLStageVertex | MTLStageObject | MTLStageMesh;
    if (s & (Stage_Fragment | Stage_DepthStencil | Stage_ColorOutput)) m |= MTLStageFragment;
    if (s & Stage_AccelBuild) m |= MTLStageAccelerationStructure;
    return m;
}

Error err(ErrorCode c, Message m) { return Error{c, m}; }

// RHI-018: on Metal a pipeline cache passes creation through. Metal's own
// shader cache (the system's, kept across processes) is Metal's native
// pipeline cache, and an archive of librhi's on top of it measured slower,
// not faster (pipeline_cache_bench, M4 Pro: about 840 us warm against 610 us
// without it). The blob is librhi's envelope with nothing in it, checked as
// every backend's is, so the API behaves the same everywhere.
class MetalPipelineCache final : public PipelineCache {
public:
    explicit MetalPipelineCache(bool loaded) { m_loaded = loaded; }
};

class MetalDevice;

class MetalCommandList final : public CommandList {
public:
    MetalCommandList(MetalDevice& dev, id<MTLDevice> mtl);
    // RHI-058 (review MT-02): false when a native object was refused; such a
    // list is never handed out.
    bool valid() const { return m_allocator && m_cb && m_table && m_internalTable; }

    void begin(QueueType queue);
    void abandon();  // RHI-043: ended unrun (rhiDiscardCommandList)
    id<MTL4CommandBuffer> finish();
    QueueType queue() const { return m_queue; }
    QueueValues retireAfter{};  // completion values that make it reusable
    uint64_t epoch = 0;         // RHI-042: its place among recording lists (device lock)

    void barrier(std::span<const Barrier> barriers) override;
    void transition(std::span<const Transition> transitions) override;
    void setPipeline(PipelineHandle pipeline) override;
    void setRootConstants(uint32_t firstWord, std::span<const uint32_t> words) override;
    void setStencilReference(uint32_t reference) override { m_stencilRef = reference & 0xFF; }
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
        m_viewport = v;
        m_viewportSet = true;
        m_viewportApplied = false;
    }
    void setScissor(uint32_t x, uint32_t y, uint32_t w, uint32_t h) override {
        m_scissor = {x, y, w, h};
        m_scissorSet = true;
        m_scissorApplied = false;
    }
    void setBlendConstants(const float rgba[4]) override {
        std::memcpy(m_blend, rgba, sizeof m_blend);
        m_blendApplied = false;
    }
    void setIndexBuffer(BufferHandle b, uint64_t offset, IndexType t) override {
        m_index = b;
        m_indexOffset = offset;
        m_indexType = t;
    }
    void drawIndexedIndirectCount(BufferHandle, BufferHandle, uint64_t, BufferHandle, uint64_t, uint32_t) override;
    void drawMeshTasks(uint32_t x, uint32_t y, uint32_t z, uint32_t drawId) override;
    void drawMeshTasksIndirectCount(BufferHandle args, uint64_t argsOffset, BufferHandle count, uint64_t countOffset,
                                    uint32_t maxDraws) override;
    IndirectSet prepareIndirect(const IndirectDesc& desc) override;
    void executeIndirect(IndirectSet set) override;
    void copyBuffer(BufferHandle dst, uint64_t dstOffset, BufferHandle src, uint64_t srcOffset,
                    uint64_t size) override;
    void copyBufferToTexture(TextureHandle dst, const TextureRegion& region, BufferHandle src, uint64_t srcOffset,
                             uint32_t rowPitch) override;
    void copyTextureToBuffer(BufferHandle dst, uint64_t dstOffset, uint32_t rowPitch, TextureHandle src,
                             const TextureRegion& region) override;
    void copyTexture(TextureHandle dst, const TextureRegion& dstAt, TextureHandle src,
                     const TextureRegion& srcRegion) override;
    void clearBuffer(BufferHandle buffer, uint64_t offset, uint64_t size, uint32_t value) override;
    void clearAttachment(uint32_t attachment, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                         const float color[4], float depth, uint8_t stencil) override;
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
    struct Chunk {
        id<MTLBuffer> buffer;
    };
    struct IcbChunk {
        id<MTLIndirectCommandBuffer> icb;
        uint32_t capacity;
    };

    // RHI-038: a prepared set is translated draws waiting in an indirect
    // command buffer, with the GPU-written range of them to execute.
    struct PreparedDraws {
        id<MTLIndirectCommandBuffer> icb;
        MTLGPUAddress range;
        PipelineHandle pipeline;
    };
    bool translate(const IndirectDesc& d, PreparedDraws& out);
    common::IndirectSets<PreparedDraws> m_sets;
    bool m_translated = false;  // a translation since the last render encoder opened
    PipelineHandle m_boundHandle{};

    void openRender(const RenderingDesc& d, bool resume);
    void setDrawRoot(uint32_t drawId, uint32_t baseVertex, uint32_t baseInstance);  // RHI-012
    void closeRender(bool split);
    MTLGPUAddress scratchAlloc(uint64_t size);
    // Draws and mesh draws live in separate indirect command buffers.
    id<MTLIndirectCommandBuffer> icbAlloc(uint32_t commands, uint32_t* base, bool mesh = false);
    id<MTL4ComputeCommandEncoder> computeEncoder();
    // RHI-025: the same, for the hot paths, which then message m_compute
    // itself: returning the encoder cost a retain, an autorelease and a
    // release on every dispatch (perf_cpu).
    void openCompute();
    bool m_computeWork = false;  // work encoded in m_compute since its last timestamp
    // RHI-016: whether each open label was begun in a pass; the pass's own,
    // pushed on its render encoder (again after a split).
    std::vector<bool> m_labelInPass;
    // RHI-020: the occlusion query open in the pass (its index, its mode).
    uint32_t m_openQuery = UINT32_MAX;
    MTLVisibilityResultMode m_openQueryMode = MTLVisibilityResultModeDisabled;
    MTLVisibilityResultMode m_appliedVisMode = MTLVisibilityResultModeDisabled;  // on the open encoder
    NSUInteger m_appliedVisOffset = 0;
    std::vector<NSString*> m_passLabels;
    void closeCompute();
    void applyPendingBarrier(id<MTL4CommandEncoder> enc, bool freshEncoder);
    void flushRootConstants();
    MTLGPUAddress ringAlloc(const void* data, uint64_t size);
    // `size` bytes (at most a chunk) of this list's upload ring: the chunk and
    // the offset in it.
    // RHI-025: each chunk's addresses, read once: asking the buffer for
    // them on every root-constant change cost two message sends and an ARC
    // retain and release (perf_cpu).
    struct RingChunk {
        id<MTLBuffer> buffer;
        uint8_t* cpu;
        MTLGPUAddress gpu;
    };
    std::pair<const RingChunk*, uint64_t> ringReserve(uint64_t size);
    // RHI-015: the region resolved against `t`, or false (validation said why).
    bool resolve(TextureHandle h, id<MTLTexture> t, const TextureRegion& r, TextureRegion& out);

    MetalDevice& m_dev;
    id<MTLDevice> m_mtl;
    id<MTL4CommandAllocator> m_allocator;
    id<MTL4CommandBuffer> m_cb;
    id<MTL4ArgumentTable> m_table;
    id<MTL4ComputeCommandEncoder> m_compute = nil;
    id<MTL4RenderCommandEncoder> m_render = nil;
    QueueType m_queue = QueueType::Graphics;
    common::ListLayouts m_layouts;  // RHI-035: the old layouts transitions start from

    // The bound pipeline, copied (not a pointer into the device's pool, which
    // may reallocate while this list records). State reaches an encoder only
    // at the next draw or dispatch, and only if it differs from what that
    // encoder already has: Metal's validation treats an unused or repeated
    // set as a warning, and warnings are fatal (RHI-002).
    // RHI-025: the bound pipeline in place (the device's slot, which never
    // moves and is not cleared while this list records, DR-0023), never a
    // copy: copying one retained and released three Metal objects per bind.
    const Pipeline* m_bound = &kNoPipeline;
    bool m_hasPipeline = false;
    // beginRendering opens the render encoder lazily, at the pass's first
    // real use: a pass that starts with a GPU-driven draw runs its translation
    // first and opens once, and a pass with no attachments and no draws never
    // opens (Metal refuses to end an encoder with no side effects).
    bool m_renderPending = false;
    bool ensureRender();
    id<MTLRenderPipelineState> m_appliedRender = nil;
    id<MTLDepthStencilState> m_appliedDepth = nil;
    MTLCullMode m_appliedCull = MTLCullModeNone;  // a new render encoder's default
    // RHI-011: the rest of the encoder state, as applied to this encoder.
    MTLWinding m_appliedWinding = MTLWindingClockwise;
    MTLTriangleFillMode m_appliedFill = MTLTriangleFillModeFill;
    MTLDepthClipMode m_appliedClip = MTLDepthClipModeClip;
    float m_appliedBias[3] = {0, 0, 0};
    uint32_t m_stencilRef = 0, m_appliedStencilRef = 0;
    // RHI-012: pass state (viewport, scissor; the whole pass unless set) and
    // list state (blend constants, the index buffer), applied to each encoder.
    Viewport m_viewport{};
    MTLScissorRect m_scissor{};
    bool m_viewportSet = false, m_viewportApplied = false, m_scissorSet = false, m_scissorApplied = false;
    float m_blend[4] = {0, 0, 0, 0};
    bool m_blendApplied = true;  // a new encoder's blend colour is zero, as is ours
    BufferHandle m_index{};
    uint64_t m_indexOffset = 0;
    IndexType m_indexType = IndexType::Uint32;
    id<MTLComputePipelineState> m_appliedCompute = nil;

    void applyRenderState();
    void applyComputeState();
    uint32_t m_root[kMetalRootWords] = {};
    bool m_rootDirty = true;
    MTLStages m_pendingAfter = 0, m_pendingBefore = 0;
    // A per-list allocation failure cannot be returned through CommandList's
    // void recording API.  Stop encoding meaningful work and make submit
    // reject the device instead of feeding Metal null resources/addresses.
    bool m_allocationFailed = false;

    std::vector<RingChunk> m_ring;
    size_t m_ringChunk = 0;
    uint64_t m_ringOffset = 0;

    // drawIndexedIndirectCount: the pass being drawn, so it can be resumed;
    // GPU-written root blocks and ranges; indirect command buffers.
    RenderingDesc m_renderDesc{};
    bool m_inPass = false;  // RHI-065: between beginRendering and endRendering
    bool m_scissorStale = false;  // RHI-065: a clear left its scissor; the next draw sets the pass's back
    id<MTL4ArgumentTable> m_internalTable;
    std::vector<id<MTLBuffer>> m_scratch;
    size_t m_scratchChunk = 0;
    uint64_t m_scratchOffset = 0;
    std::vector<IcbChunk> m_icbs;
    size_t m_icbChunk = 0;
    uint32_t m_icbUsed = 0;
    std::vector<IcbChunk> m_meshIcbs;
    size_t m_meshIcbChunk = 0;
    uint32_t m_meshIcbUsed = 0;
};

class MetalDevice final : public Device {
public:
    id<MTLDevice> mtl;
    id<MTLResidencySet> residency;
    bool residencyDirty = false;

    static Result<std::unique_ptr<Device>> create(const BackendOptions& options) {
        id<MTLDevice> d = MTLCreateSystemDefaultDevice();
        if (!d) return std::unexpected(err(ErrorCode::MissingCapability, "no Metal device"));
        if (![d supportsFamily:MTLGPUFamilyMetal4])
            return std::unexpected(
                err(ErrorCode::MissingCapability, "Metal 4 needs an Apple M1/A14 or later (MTLGPUFamilyMetal4)"));
        auto dev = std::unique_ptr<MetalDevice>(new MetalDevice(d, options));
        if (!dev->m_resourceHeap || !dev->m_samplerHeap)  // RHI-058
            return std::unexpected(err(ErrorCode::OutOfMemory, "the bindless tables' buffers were refused"));
        for (uint32_t q = 0; q < kQueueTypeCount; ++q)
            if (!dev->m_queues[q] || !dev->m_events[q])
                return std::unexpected(err(ErrorCode::OutOfMemory, "a Metal 4 command queue or its shared event was refused"));
        if (!dev->m_compiler || !dev->residency)
            return std::unexpected(err(ErrorCode::MissingCapability, "Metal 4 compiler or residency set unavailable"));
        if (!dev->m_translate)
            return std::unexpected(err(ErrorCode::MissingCapability, "the internal draw-translation kernel did not build"));
        return std::unique_ptr<Device>(std::move(dev));
    }

    ~MetalDevice() override {
        waitIdle();
        std::unique_lock lock(m_mutex);
        collect();
        m_graves.clear();
        m_heapsKept.clear();
        for (auto& p : m_bufferPools) p.reset();  // the blocks back to the driver
        m_texturePool.reset();
    }

    Backend backend() const override { return Backend::Metal; }
    const Capabilities& capabilities() const override { return m_caps; }

    // ---- resources -----------------------------------------------------

    Result<BufferHandle> createBuffer(const BufferDesc& d) override {
        if (d.size == 0) return std::unexpected(err(ErrorCode::InvalidArgument, "buffer size is zero"));
        if (Message p = shaderRangeProblem(d, m_caps.maxStorageBufferRange))
            return std::unexpected(err(ErrorCode::InvalidArgument, p));
        if (d.block.valid()) return createPlacedBuffer(d);
        if (placedOnly()) return std::unexpected(err(ErrorCode::InvalidArgument, kPlacedOnly));
        if (d.exportable) return createSharedBuffer(d.size, -1, d.debugName);
        BufferPool& pool = *m_bufferPools[size_t(d.memory)];
        if (common::injectFailure("buffer.native"))  // RHI-058: as a refused block
            return std::unexpected(err(ErrorCode::OutOfMemory, "a Metal buffer block could not be allocated"));
        const BufferPool::Allocation range = pool.allocate(d.size, common::kBufferAlignment);
        if (!range) return std::unexpected(err(ErrorCode::OutOfMemory, "a Metal buffer block could not be allocated"));
        id<MTLBuffer> b = range.native->buffer;
        if (d.debugName) [b addDebugMarker:@(d.debugName) range:NSMakeRange(NSUInteger(range.offset), NSUInteger(d.size))];
        std::unique_lock lock(m_mutex);
        Resource res{ResourceKind::Buffer, b, nil, false, {}};
        res.bufferPool = &pool;
        res.bufferRange = range;
        res.size = d.size;
        res.address = b.gpuAddress + range.offset;
        RawHandle h = m_resources.acquire(std::move(res));
        if (h.index == kInvalidIndex) {
            pool.free(range);
            return std::unexpected(err(ErrorCode::OutOfDescriptors, "resource heap full"));
        }
        writeResourceHeap(h.index, b.gpuAddress + range.offset);
        m_alignmentLoss[size_t(d.memory)] += range.size - d.size;  // RHI-040
        return typed<BufferHandle>(h);
    }

    Result<TextureHandle> createTexture(const TextureDesc& d) override {
        MTLPixelFormat pf = toMtl(d.format);
        if (d.width == 0 || d.height == 0 || d.format == Format::Unknown)
            return std::unexpected(err(ErrorCode::InvalidArgument, "texture extent or format is empty"));
        const uint32_t need = supportNeeded(d.usage);
        if (pf == MTLPixelFormatInvalid || (formatSupport(d.format) & need) != need)
            return std::unexpected(err(ErrorCode::MissingCapability,
                                       "this device does not support the format for the requested usage"));
        if (Message why = textureHomeProblem(d)) return std::unexpected(err(ErrorCode::InvalidArgument, why));  // RHI-058
        if (Message why = textureSampleProblem(d, formatSupport(d.format)))  // RHI-013
            return std::unexpected(err(ErrorCode::MissingCapability, why));
        if (!d.block.valid() && placedOnly()) return std::unexpected(err(ErrorCode::InvalidArgument, kPlacedOnly));
        if (Message why = textureFormatViewsProblem(d)) return std::unexpected(err(ErrorCode::InvalidArgument, why));
        MTLTextureDescriptor* td = textureDescriptor(d);
        CallerHeapRef placedIn;
        uint64_t placedBytes = 0;
        HeapPool::Allocation range{};
        id<MTLTexture> t = nil;
        if (d.block.valid()) {  // RHI-019a: in the caller's block
            const MTLSizeAndAlign sa = [mtl heapTextureSizeAndAlignWithDescriptor:td];
            placedBytes = sa.size;
            auto placed = placedHeap(d.block, {sa.size, sa.align, textureBlockFlags(d)}, d.blockOffset, MemoryKind::DeviceLocal, true);
            if (!placed) return std::unexpected(placed.error());
            placedIn = std::move(*placed);
            t = [placedIn->native.heap newTextureWithDescriptor:td offset:NSUInteger(d.blockOffset)];
            if (!t) return std::unexpected(err(ErrorCode::OutOfMemory, "newTextureWithDescriptor:offset: failed in the caller's block"));
            keepHeapAlive(t, placedIn->native.heap);
        } else {
            const MTLSizeAndAlign sa = [mtl heapTextureSizeAndAlignWithDescriptor:td];
            range = m_texturePool->allocate(sa.size, sa.align);
            if (!range) return std::unexpected(err(ErrorCode::OutOfMemory, "a Metal texture heap could not be allocated"));
            t = common::injectFailure("texture.native")  // RHI-058
                    ? nil
                    : [range.native->heap newTextureWithDescriptor:td offset:NSUInteger(range.offset)];
            if (!t) {
                m_texturePool->free(range);
                return std::unexpected(err(ErrorCode::OutOfMemory, "newTextureWithDescriptor:offset: failed"));
            }
        }
        if (d.debugName) t.label = @(d.debugName);
        std::unique_lock lock(m_mutex);
        Resource res{ResourceKind::Texture, nil, t, false, {}};
        res.heapRange = range;
        res.callerBlock = placedIn;
        if (placedIn) res.placement = {placedIn.get(), d.blockOffset, d.blockOffset + placedBytes};
        res.mips = std::max(1u, d.mipLevels);
        res.layers = td.textureType == MTLTextureType3D ? 1u : td.textureType == MTLTextureTypeCube ? 6u : uint32_t(td.arrayLength);
        res.home = homeLayout(d.usage, d.homeLayout);
        res.format = d.format;
        res.viewParent = viewParent(d);  // RHI-064
        Grave failed{nil, t, m_submitted, Heap::None, kInvalidIndex, nullptr, {}, range};
        failed.callerBlock = placedIn;
        if (d.usage & TextureUsage_Storage) {
            for (uint32_t m = 0; m < d.mipLevels; ++m) {
                id<MTLTexture> view = [t newTextureViewWithPixelFormat:pf
                                                           textureType:td.textureType
                                                                levels:NSMakeRange(m, 1)
                                                                slices:NSMakeRange(0, td.textureType == MTLTextureType3D ? 1 : (td.textureType == MTLTextureTypeCube ? 6 : td.arrayLength))];
                if (common::injectFailure("texture.view")) view = nil;  // RHI-058
                if (!view) {  // RHI-058 (review MT-07): Metal refused it; the table is not full
                    for (RawHandle o : res.storage) releaseSlot(o);
                    pushGrave(failed);
                    return std::unexpected(err(ErrorCode::OutOfMemory, "newTextureViewWithPixelFormat failed (storage mip)"));
                }
                RawHandle v = m_resources.acquire({ResourceKind::StorageView, nil, view, false, {}});
                if (v.index == kInvalidIndex) {
                    for (RawHandle o : res.storage) releaseSlot(o);
                    pushGrave(failed);
                    return std::unexpected(err(ErrorCode::OutOfDescriptors, "resource heap full (storage mips)"));
                }
                writeResourceHeap(v.index, bitsOf(view.gpuResourceID));
                res.storage.push_back(v);
            }
        }
        std::vector<RawHandle> views = res.storage;
        RawHandle h = m_resources.acquire(std::move(res));
        if (h.index == kInvalidIndex) {
            for (RawHandle o : views) releaseSlot(o);
            pushGrave(failed);
            return std::unexpected(err(ErrorCode::OutOfDescriptors, "resource heap full"));
        }
        writeResourceHeap(h.index, bitsOf(t.gpuResourceID));
        // Its heap is resident, which Metal documents as enough; but API
        // validation (macOS 27) reports a render-pass attachment placed in a
        // resident heap as not resident. The texture joins the residency set
        // as well: an entry, not a driver allocation.
        makeResident(t);
        return typed<TextureHandle>(h);
    }

    // ---- RHI-019a (DR-0025): the caller's memory blocks --------------------

    static MTLResourceOptions blockOptions(MemoryKind k) {
        switch (k) {
            case MemoryKind::DeviceLocal: return MTLResourceStorageModePrivate;
            case MemoryKind::Upload: return MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined;
            case MemoryKind::Readback: return MTLResourceStorageModeShared | MTLResourceCPUCacheModeDefaultCache;
        }
        return MTLResourceStorageModePrivate;
    }
    static uint32_t textureBlockFlags(const TextureDesc& d) { return d.sampleCount > 1 ? MemoryBlockFlag_Msaa : 0u; }
    // A placed resource does not keep its heap alive, and the debug layer
    // follows the heap from a live resource: the heap object lives as long as
    // every resource placed in it (its memory is the CallerHeap's to release,
    // through residency, once nothing uses it).
    static void keepHeapAlive(id resource, id<MTLHeap> heap) {
        static char key;
        objc_setAssociatedObject(resource, &key, heap, OBJC_ASSOCIATION_RETAIN);
    }

    Result<MemoryBlockHandle> createMemoryBlock(const MemoryBlockDesc& d) override {
        if (Message why = memoryBlockProblem(d)) return std::unexpected(err(ErrorCode::InvalidArgument, why));
        MTLHeapDescriptor* hd = [MTLHeapDescriptor new];
        hd.type = MTLHeapTypePlacement;
        hd.resourceOptions = blockOptions(d.memory) | MTLResourceHazardTrackingModeUntracked;
        hd.size = NSUInteger(d.size);
        id<MTLHeap> heap = [mtl newHeapWithDescriptor:hd];
        if (!heap) return std::unexpected(err(ErrorCode::OutOfMemory, "newHeapWithDescriptor failed for a memory block"));
        if (d.debugName) heap.label = @(d.debugName);
        makeResident(heap);
        auto block = std::make_shared<CallerHeap>(
            MtlHeapBlock{heap}, d,
            [this](MtlHeapBlock& b) {
                std::lock_guard rlock(m_residencyMutex);
                [residency removeAllocation:b.heap];
                residencyDirty = true;
                m_leavingResidency.push_back(b.heap);  // alive until the removal is committed
            },
            &m_callerBlockStats);
        std::unique_lock lock(m_mutex);
        RawHandle h = m_blocks.acquire(std::move(block));
        if (h.index == kInvalidIndex) return std::unexpected(err(ErrorCode::OutOfMemory, "memory block table full"));
        return typed<MemoryBlockHandle>(h);
    }
    void destroy(MemoryBlockHandle h) override {
        std::unique_lock lock(m_mutex);
        if (const CallerHeapRef* b = m_blocks.get(raw(h))) {
            Grave g{};
            g.callerBlock = *b;  // the GPU may still use what is placed in it
            pushGrave(std::move(g));
            m_blocks.release(raw(h), m_submitted, m_epochs.stamp());
        }
    }
    Result<MemoryRequirements> bufferRequirements(const BufferDesc& d) override {
        if (d.size == 0) return std::unexpected(err(ErrorCode::InvalidArgument, "buffer size is zero"));
        const MTLSizeAndAlign sa = [mtl heapBufferSizeAndAlignWithLength:NSUInteger(d.size) options:blockOptions(d.memory)];
        return MemoryRequirements{sa.size, sa.align, 0};
    }
    Result<MemoryRequirements> textureRequirements(const TextureDesc& d) override {
        if (d.width == 0 || d.height == 0 || toMtl(d.format) == MTLPixelFormatInvalid)
            return std::unexpected(err(ErrorCode::InvalidArgument, "texture extent or format is empty"));
        const MTLSizeAndAlign sa = [mtl heapTextureSizeAndAlignWithDescriptor:textureDescriptor(d)];
        return MemoryRequirements{sa.size, sa.align, textureBlockFlags(d)};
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
    Result<BufferHandle> createPlacedBuffer(const BufferDesc& d) {
        if (d.exportable)
            return std::unexpected(err(ErrorCode::InvalidArgument, "placement: an exportable buffer has its own allocation"));
        const MTLResourceOptions opts = blockOptions(d.memory) | MTLResourceHazardTrackingModeUntracked;
        const MTLSizeAndAlign sa = [mtl heapBufferSizeAndAlignWithLength:NSUInteger(d.size) options:opts];
        auto placed = placedHeap(d.block, {sa.size, sa.align, 0}, d.blockOffset, d.memory, false);
        if (!placed) return std::unexpected(placed.error());
        id<MTLBuffer> b = [(*placed)->native.heap newBufferWithLength:NSUInteger(d.size) options:opts offset:NSUInteger(d.blockOffset)];
        if (!b) return std::unexpected(err(ErrorCode::OutOfMemory, "newBufferWithLength:options:offset: failed in the caller's block"));
        keepHeapAlive(b, (*placed)->native.heap);
        if (d.debugName) b.label = @(d.debugName);
        std::unique_lock lock(m_mutex);
        Resource res{ResourceKind::Buffer, b, nil, false, {}};
        res.placement = {placed->get(), d.blockOffset, d.blockOffset + sa.size};  // RHI-019b
        res.callerBlock = std::move(*placed);
        res.size = d.size;
        res.address = b.gpuAddress;
        RawHandle h = m_resources.acquire(std::move(res));
        if (h.index == kInvalidIndex) return std::unexpected(err(ErrorCode::OutOfDescriptors, "resource heap full"));
        writeResourceHeap(h.index, b.gpuAddress);
        return typed<BufferHandle>(h);
    }

    MTLTextureDescriptor* textureDescriptor(const TextureDesc& d) {
        MTLTextureDescriptor* td = [MTLTextureDescriptor new];
        td.pixelFormat = toMtl(d.format);
        td.width = d.width;
        td.height = d.height;
        td.mipmapLevelCount = d.mipLevels;
        td.storageMode = MTLStorageModePrivate;
        switch (d.dimension) {
            case TextureDimension::Tex2D:
                td.textureType = d.sampleCount > 1        ? MTLTextureType2DMultisample  // RHI-013
                                 : d.depthOrLayers > 1 ? MTLTextureType2DArray
                                                       : MTLTextureType2D;
                td.arrayLength = d.depthOrLayers;
                td.sampleCount = d.sampleCount;
                break;
            case TextureDimension::Tex3D:
                td.textureType = MTLTextureType3D;
                td.depth = d.depthOrLayers;
                break;
            case TextureDimension::Cube: td.textureType = MTLTextureTypeCube; break;
        }
        MTLTextureUsage u = 0;
        if (d.usage & TextureUsage_Sampled) u |= MTLTextureUsageShaderRead;
        if (d.usage & TextureUsage_Storage) u |= MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        if (d.format == Format::R64Uint) u |= MTLTextureUsageShaderAtomic;  // 64-bit atomics on it
        if (d.usage & (TextureUsage_RenderTarget | TextureUsage_DepthStencil)) u |= MTLTextureUsageRenderTarget;
        if (d.usage & TextureUsage_FormatViews) u |= MTLTextureUsagePixelFormatView;  // RHI-064: the sRGB twin
        td.usage = u;
        // Placed textures share their block with others: untracked, like the
        // pool's heaps (Metal 4 tracks nothing anyway).
        td.hazardTrackingMode = MTLHazardTrackingModeUntracked;
        return td;
    }

    Result<SamplerHandle> createSampler(const SamplerDesc& d) override {
        if (Message why = samplerProblem(d, false))  // RHI-066: no reductions claimed (see the capabilities)
            return std::unexpected(err(d.reduction != SamplerReduction::Average ? ErrorCode::MissingCapability
                                                                                : ErrorCode::InvalidArgument,
                                       why));
        MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];
        MTLSamplerMinMagFilter mm = d.minMag == Filter::Linear ? MTLSamplerMinMagFilterLinear
                                                               : MTLSamplerMinMagFilterNearest;
        sd.minFilter = sd.magFilter = mm;
        sd.mipFilter = d.mip == Filter::Linear ? MTLSamplerMipFilterLinear : MTLSamplerMipFilterNearest;
        auto am = [](AddressMode a) {
            return a == AddressMode::Repeat          ? MTLSamplerAddressModeRepeat
                   : a == AddressMode::Mirror        ? MTLSamplerAddressModeMirrorRepeat
                   : a == AddressMode::ClampToBorder ? MTLSamplerAddressModeClampToBorderColor
                                                     : MTLSamplerAddressModeClampToEdge;
        };
        sd.sAddressMode = am(d.address);
        sd.tAddressMode = am(d.addressV);
        sd.rAddressMode = am(d.addressW);
        sd.borderColor = d.border == BorderColor::OpaqueBlack   ? MTLSamplerBorderColorOpaqueBlack
                         : d.border == BorderColor::OpaqueWhite ? MTLSamplerBorderColorOpaqueWhite
                                                                : MTLSamplerBorderColorTransparentBlack;
        sd.maxAnisotropy = NSUInteger(d.maxAnisotropy < 1 ? 1 : d.maxAnisotropy);
        if (d.compare != CompareOp::Default) sd.compareFunction = mtlCompare(d.compare, MTLCompareFunctionNever);
        sd.reductionMode = d.reduction == SamplerReduction::Min   ? MTLSamplerReductionModeMinimum
                           : d.reduction == SamplerReduction::Max ? MTLSamplerReductionModeMaximum
                                                                  : MTLSamplerReductionModeWeightedAverage;
        sd.lodBias = d.lodBias;
        sd.lodMinClamp = d.minLod;
        sd.lodMaxClamp = d.maxLod;
        sd.supportArgumentBuffers = YES;  // required to read it from the heap
        id<MTLSamplerState> s = [mtl newSamplerStateWithDescriptor:sd];
        if (!s) return std::unexpected(err(ErrorCode::OutOfMemory, "newSamplerStateWithDescriptor failed"));
        std::unique_lock lock(m_mutex);
        RawHandle h = m_samplers.acquire({s});
        if (h.index == kInvalidIndex) return std::unexpected(err(ErrorCode::OutOfDescriptors, "sampler heap full"));
        MTLResourceID rid = s.gpuResourceID;
        std::memcpy(static_cast<uint64_t*>(m_samplerHeap.contents) + h.index, &rid, sizeof rid);
        return typed<SamplerHandle>(h);
    }

    // RHI-037: a metallib does not state its [numthreads]. The build's sized
    // package does (shader_reflect.h); a bare metallib (hand-written MSL has
    // no [numthreads]) needs the desc's. Gives the size to dispatch with.
    static Message metalThreads(const ShaderBytes& b, const uint32_t given[3], common::ThreadGroup& out) {
        auto pkg = common::readMetalPackage(b.code);
        if (!pkg) return "malformed sized-metallib package";
        const bool none = !given[0] && !given[1] && !given[2];
        const auto stated = pkg->threads(b.entryPoint ? b.entryPoint : "main");
        if (none && !stated)
            return "no thread-group size: a bare metallib does not state one, so the pipeline desc must give it "
                   "(or build the metallib through tools/rhi_threads pack)";
        if (Message why = common::threadGroupProblem(given, stated)) return why;
        if (!none && (!given[0] || !given[1] || !given[2])) return "a thread-group size of zero in one dimension";
        out = none ? *stated : common::ThreadGroup{given[0], given[1], given[2]};
        return {};
    }
    static Message overMax(const common::ThreadGroup& t, NSUInteger max) {
        if (uint64_t(t[0]) * t[1] * t[2] > max) return "the thread-group size exceeds this pipeline's maximum";
        return {};
    }

    Result<PipelineHandle> createComputePipeline(const ComputePipelineDesc& d) override {
        NSError* e = nil;
        common::ThreadGroup threads{};
        if (Message why = metalThreads(d.compute, d.threadsPerGroup, threads))
            return std::unexpected(err(ErrorCode::InvalidArgument, why));
        Message why = "metallib did not load";
        MTL4FunctionDescriptor* fn = function(d.compute, &e, d.specialization, &why);
        if (!fn) return std::unexpected(err(ErrorCode::InvalidArgument, why));
        MTL4ComputePipelineDescriptor* pd = [MTL4ComputePipelineDescriptor new];
        pd.computeFunctionDescriptor = fn;
        if (d.debugName) pd.label = @(d.debugName);
        id<MTLComputePipelineState> ps = [m_compiler newComputePipelineStateWithDescriptor:pd
                                                                      compilerTaskOptions:nil
                                                                                    error:&e];
        if (!ps) return pipelineError(e);
        if (Message over = overMax(threads, ps.maxTotalThreadsPerThreadgroup))
            return std::unexpected(err(ErrorCode::InvalidArgument, over));
        // RHI-039 (DR-0021): the SIMD-group width is the pipeline's; it is
        // fixed (32 on Apple GPUs), so a required size is either it or refused.
        if (ps.staticThreadgroupMemoryLength > m_caps.maxSharedMemoryBytes)
            return std::unexpected(err(ErrorCode::InvalidArgument,
                                       "the shader's shared (threadgroup) memory exceeds the device's "
                                       "max_shared_memory_bytes"));
        const NSUInteger width = ps.threadExecutionWidth;
        if (d.requiredSubgroupSize && d.requiredSubgroupSize != width)
            return std::unexpected(err(ErrorCode::InvalidArgument,
                                       "required_subgroup_size: Metal's SIMD-group width is fixed, and this is "
                                       "not it (see min/max_subgroup_size)"));
        if (d.fullSubgroups && threads[0] % width)
            return std::unexpected(err(ErrorCode::InvalidArgument,
                                       "full_subgroups: the group's x size must be a multiple of the subgroup size"));
        Pipeline p;
        p.compute = ps;
        p.threadsPerGroup = MTLSizeMake(threads[0], threads[1], threads[2]);
        return addPipeline(std::move(p));
    }

    // Colour attachments, the same for vertex and mesh pipelines.
    static MTLBlendFactor mtlFactor(BlendFactor f, bool source) {
        switch (f) {
            case BlendFactor::Default: return source ? MTLBlendFactorOne : MTLBlendFactorZero;
            case BlendFactor::Zero: return MTLBlendFactorZero;
            case BlendFactor::One: return MTLBlendFactorOne;
            case BlendFactor::SrcColor: return MTLBlendFactorSourceColor;
            case BlendFactor::OneMinusSrcColor: return MTLBlendFactorOneMinusSourceColor;
            case BlendFactor::SrcAlpha: return MTLBlendFactorSourceAlpha;
            case BlendFactor::OneMinusSrcAlpha: return MTLBlendFactorOneMinusSourceAlpha;
            case BlendFactor::DstColor: return MTLBlendFactorDestinationColor;
            case BlendFactor::OneMinusDstColor: return MTLBlendFactorOneMinusDestinationColor;
            case BlendFactor::DstAlpha: return MTLBlendFactorDestinationAlpha;
            case BlendFactor::OneMinusDstAlpha: return MTLBlendFactorOneMinusDestinationAlpha;
            case BlendFactor::SrcAlphaSaturate: return MTLBlendFactorSourceAlphaSaturated;
            case BlendFactor::Constant: return MTLBlendFactorBlendColor;  // RHI-012
            case BlendFactor::OneMinusConstant: return MTLBlendFactorOneMinusBlendColor;
            case BlendFactor::Src1Color: return MTLBlendFactorSource1Color;  // RHI-069
            case BlendFactor::OneMinusSrc1Color: return MTLBlendFactorOneMinusSource1Color;
            case BlendFactor::Src1Alpha: return MTLBlendFactorSource1Alpha;
            case BlendFactor::OneMinusSrc1Alpha: return MTLBlendFactorOneMinusSource1Alpha;
        }
        return MTLBlendFactorZero;
    }
    static MTLBlendOperation mtlBlendOp(BlendOp o) {
        switch (o) {
            case BlendOp::Add: return MTLBlendOperationAdd;
            case BlendOp::Subtract: return MTLBlendOperationSubtract;
            case BlendOp::ReverseSubtract: return MTLBlendOperationReverseSubtract;
            case BlendOp::Min: return MTLBlendOperationMin;
            case BlendOp::Max: return MTLBlendOperationMax;
        }
        return MTLBlendOperationAdd;
    }
    static MTLCompareFunction mtlCompare(CompareOp c, MTLCompareFunction fallback) {
        switch (c) {
            case CompareOp::Default: return fallback;
            case CompareOp::Never: return MTLCompareFunctionNever;
            case CompareOp::Less: return MTLCompareFunctionLess;
            case CompareOp::Equal: return MTLCompareFunctionEqual;
            case CompareOp::LessEqual: return MTLCompareFunctionLessEqual;
            case CompareOp::Greater: return MTLCompareFunctionGreater;
            case CompareOp::NotEqual: return MTLCompareFunctionNotEqual;
            case CompareOp::GreaterEqual: return MTLCompareFunctionGreaterEqual;
            case CompareOp::Always: return MTLCompareFunctionAlways;
        }
        return fallback;
    }
    static MTLStencilOperation mtlStencil(StencilOp o) {
        switch (o) {
            case StencilOp::Keep: return MTLStencilOperationKeep;
            case StencilOp::Zero: return MTLStencilOperationZero;
            case StencilOp::Replace: return MTLStencilOperationReplace;
            case StencilOp::IncrementClamp: return MTLStencilOperationIncrementClamp;
            case StencilOp::DecrementClamp: return MTLStencilOperationDecrementClamp;
            case StencilOp::Invert: return MTLStencilOperationInvert;
            case StencilOp::IncrementWrap: return MTLStencilOperationIncrementWrap;
            case StencilOp::DecrementWrap: return MTLStencilOperationDecrementWrap;
        }
        return MTLStencilOperationKeep;
    }

    static void colorAttachments(const GraphicsPipelineDesc& d, MTL4RenderPipelineColorAttachmentDescriptorArray* cas) {
        for (uint32_t i = 0; i < d.colorCount && i < 8; ++i) {
            MTL4RenderPipelineColorAttachmentDescriptor* ca = cas[i];
            ca.pixelFormat = toMtl(d.colorFormats[i]);
            if (d.perTargetBlend) {  // RHI-011
                const ColorTargetBlend& b = d.targets[i];
                if (b.enable) {
                    ca.blendingState = MTL4BlendStateEnabled;
                    ca.sourceRGBBlendFactor = mtlFactor(b.srcColor, true);
                    ca.destinationRGBBlendFactor = mtlFactor(b.dstColor, false);
                    ca.rgbBlendOperation = mtlBlendOp(b.colorOp);
                    ca.sourceAlphaBlendFactor = mtlFactor(b.srcAlpha, true);
                    ca.destinationAlphaBlendFactor = mtlFactor(b.dstAlpha, false);
                    ca.alphaBlendOperation = mtlBlendOp(b.alphaOp);
                }
                MTLColorWriteMask m = MTLColorWriteMaskAll;
                if (b.writeOff & ColorWriteOff_R) m &= ~MTLColorWriteMaskRed;
                if (b.writeOff & ColorWriteOff_G) m &= ~MTLColorWriteMaskGreen;
                if (b.writeOff & ColorWriteOff_B) m &= ~MTLColorWriteMaskBlue;
                if (b.writeOff & ColorWriteOff_A) m &= ~MTLColorWriteMaskAlpha;
                ca.writeMask = m;
            } else if (d.blend != BlendMode::Opaque) {
                ca.blendingState = MTL4BlendStateEnabled;
                ca.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
                ca.destinationRGBBlendFactor =
                    d.blend == BlendMode::Additive ? MTLBlendFactorOne : MTLBlendFactorOneMinusSourceAlpha;
                ca.sourceAlphaBlendFactor = MTLBlendFactorOne;
                ca.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            }
        }
    }

    // RHI-011: the state Metal keeps in the encoder or in a depth-stencil
    // object, shared by vertex and mesh pipelines.
    void renderState(const GraphicsPipelineDesc& d, Pipeline& p) {
        p.cull = d.cull == CullMode::Back ? MTLCullModeBack : d.cull == CullMode::Front ? MTLCullModeFront
                                                                                       : MTLCullModeNone;
        p.winding = d.frontFace == FrontFace::Clockwise ? MTLWindingClockwise : MTLWindingCounterClockwise;
        p.fill = d.fill == FillMode::Wireframe ? MTLTriangleFillModeLines : MTLTriangleFillModeFill;
        p.clip = d.depthClamp ? MTLDepthClipModeClamp : MTLDepthClipModeClip;
        p.bias = float(d.depthBias);
        p.biasSlope = d.depthBiasSlope;
        p.biasClamp = d.depthBiasClamp;
        switch (d.topology) {
            case Topology::TriangleList: p.primitive = MTLPrimitiveTypeTriangle; break;
            case Topology::TriangleStrip: p.primitive = MTLPrimitiveTypeTriangleStrip; break;
            case Topology::LineList: p.primitive = MTLPrimitiveTypeLine; break;
            case Topology::LineStrip: p.primitive = MTLPrimitiveTypeLineStrip; break;
            case Topology::PointList: p.primitive = MTLPrimitiveTypePoint; break;
        }
        const uint32_t flags = formatInfo(d.depthFormat).flags;
        if (!(flags & FormatFlag_Depth)) return;
        MTLDepthStencilDescriptor* dd = [MTLDepthStencilDescriptor new];
        dd.depthCompareFunction = d.depthTest ? mtlCompare(d.depthCompare, MTLCompareFunctionGreaterEqual)  // reversed-Z
                                              : MTLCompareFunctionAlways;
        dd.depthWriteEnabled = d.depthTest && d.depthWrite;
        if (d.stencil && (flags & FormatFlag_Stencil)) {
            for (int f = 0; f < 2; ++f) {
                const StencilFace& in = f ? d.stencilBack : d.stencilFront;
                MTLStencilDescriptor* sd = [MTLStencilDescriptor new];
                sd.stencilFailureOperation = mtlStencil(in.fail);
                sd.depthFailureOperation = mtlStencil(in.depthFail);
                sd.depthStencilPassOperation = mtlStencil(in.pass);
                sd.stencilCompareFunction = mtlCompare(in.compare, MTLCompareFunctionAlways);
                sd.readMask = d.stencilReadMask;
                sd.writeMask = d.stencilWriteMask;
                if (f) dd.backFaceStencil = sd;
                else dd.frontFaceStencil = sd;
            }
        }
        p.depth = [mtl newDepthStencilStateWithDescriptor:dd];
    }

    // A mesh pipeline: object (task) stage optional, mesh, fragment.
    Result<PipelineHandle> createMeshPipeline(const GraphicsPipelineDesc& d) {
        NSError* e = nil;
        common::ThreadGroup meshThreads{}, taskThreads{};
        Message threads = metalThreads(d.mesh, d.threadsPerMeshGroup, meshThreads);
        if (!threads && !d.task.code.empty()) threads = metalThreads(d.task, d.threadsPerTaskGroup, taskThreads);
        if (threads) return std::unexpected(err(ErrorCode::InvalidArgument, threads));
        Message why = "metallib did not load";
        MTL4FunctionDescriptor* ms = function(d.mesh, &e, d.specialization, &why);
        MTL4FunctionDescriptor* os = d.task.code.empty() ? nil : function(d.task, &e, d.specialization, &why);
        MTL4FunctionDescriptor* fs = d.fragment.code.empty() ? nil : function(d.fragment, &e, d.specialization, &why);
        if (!ms || (!d.task.code.empty() && !os) || (!d.fragment.code.empty() && !fs))
            return std::unexpected(err(ErrorCode::InvalidArgument, why));
        MTL4MeshRenderPipelineDescriptor* pd = [MTL4MeshRenderPipelineDescriptor new];
        pd.objectFunctionDescriptor = os;
        pd.meshFunctionDescriptor = ms;
        pd.fragmentFunctionDescriptor = fs;
        // The object stage hands its payload to the mesh groups it launches:
        // Metal's maximum, so any task shader's payload fits.
        if (os) pd.payloadMemoryLength = 16384;
        pd.supportIndirectCommandBuffers = MTL4IndirectCommandBufferSupportStateEnabled;
        if (d.debugName) pd.label = @(d.debugName);
        colorAttachments(d, pd.colorAttachments);
        pd.rasterSampleCount = d.sampleCount;  // RHI-013
        pd.alphaToCoverageState = d.alphaToCoverage ? MTL4AlphaToCoverageStateEnabled : MTL4AlphaToCoverageStateDisabled;
        id<MTLRenderPipelineState> ps = [m_compiler newRenderPipelineStateWithDescriptor:pd
                                                                     compilerTaskOptions:nil
                                                                                   error:&e];
        if (!ps) return pipelineError(e);
        Message over = overMax(meshThreads, ps.maxTotalThreadsPerMeshThreadgroup);
        if (!over && os) over = overMax(taskThreads, ps.maxTotalThreadsPerObjectThreadgroup);
        if (over) return std::unexpected(err(ErrorCode::InvalidArgument, over));
        Pipeline p;
        p.render = ps;
        p.mesh = true;
        p.objectThreads = MTLSizeMake(taskThreads[0], taskThreads[1], taskThreads[2]);
        p.meshThreads = MTLSizeMake(meshThreads[0], meshThreads[1], meshThreads[2]);
        renderState(d, p);  // RHI-011
        return addPipeline(std::move(p));
    }

    Result<PipelineHandle> createGraphicsPipeline(const GraphicsPipelineDesc& d) override {
        if (Message why = pipelineStateProblem(d, m_caps.features))  // RHI-011: never ignored
            return std::unexpected(err(ErrorCode::MissingCapability, why));
        if (!d.mesh.code.empty()) return createMeshPipeline(d);
        NSError* e = nil;
        Message why = "metallib did not load";
        MTL4FunctionDescriptor* vs = function(d.vertex, &e, d.specialization, &why);
        MTL4FunctionDescriptor* fs = d.fragment.code.empty() ? nil : function(d.fragment, &e, d.specialization, &why);
        if (!vs || (!d.fragment.code.empty() && !fs))
            return std::unexpected(err(ErrorCode::InvalidArgument, why));
        MTL4RenderPipelineDescriptor* pd = [MTL4RenderPipelineDescriptor new];
        pd.vertexFunctionDescriptor = vs;
        pd.fragmentFunctionDescriptor = fs;
        pd.inputPrimitiveTopology = d.topology == Topology::PointList   ? MTLPrimitiveTopologyClassPoint
                                    : d.topology == Topology::LineList ||
                                              d.topology == Topology::LineStrip ? MTLPrimitiveTopologyClassLine
                                                                                 : MTLPrimitiveTopologyClassTriangle;
        // Every render pipeline can be driven from an indirect command buffer,
        // which is how drawIndexedIndirectCount runs on Metal.
        pd.supportIndirectCommandBuffers = MTL4IndirectCommandBufferSupportStateEnabled;
        if (d.debugName) pd.label = @(d.debugName);
        colorAttachments(d, pd.colorAttachments);
        pd.rasterSampleCount = d.sampleCount;  // RHI-013
        pd.alphaToCoverageState = d.alphaToCoverage ? MTL4AlphaToCoverageStateEnabled : MTL4AlphaToCoverageStateDisabled;
        id<MTLRenderPipelineState> ps = [m_compiler newRenderPipelineStateWithDescriptor:pd
                                                                     compilerTaskOptions:nil
                                                                                   error:&e];
        if (!ps) return pipelineError(e);
        Pipeline p;
        p.render = ps;
        renderState(d, p);  // RHI-011
        return addPipeline(std::move(p));
    }

    void destroy(BufferHandle h) override {
        std::unique_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(h));
        if (r && r->kind == ResourceKind::BufferView) {  // its heap entry only
            releaseSlot(raw(h));
            return;
        }
        if (r && r->kind == ResourceKind::Buffer && r->bufferPool)  // RHI-040
            for (size_t k = 0; k < 3; ++k)
                if (m_bufferPools[k].get() == r->bufferPool) m_alignmentLoss[k] -= r->bufferRange.size - r->size;
        releaseResource(raw(h), ResourceKind::Buffer);
    }
    uint64_t bufferPlacementBytes(BufferHandle h) override {  // RHI-040
        std::shared_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(h));
        return r && r->kind == ResourceKind::Buffer && r->bufferPool ? r->bufferRange.size : 0;
    }

    // RHI-034: a second heap entry over part of a buffer (its address).
    Result<BufferHandle> createBufferView(BufferHandle b, uint64_t offset, uint64_t size) override {
        std::unique_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(b));
        if (!r || r->kind != ResourceKind::Buffer)
            return std::unexpected(err(ErrorCode::StaleHandle, "createBufferView: not a live buffer"));
        if (Message p = bufferViewProblem(r->size, offset, size, m_caps.maxStorageBufferRange))
            return std::unexpected(err(ErrorCode::InvalidArgument, p));
        Resource v{ResourceKind::BufferView, nil, nil, false, {}};
        v.size = size;
        v.address = r->address + offset;
        const MTLGPUAddress address = v.address;
        RawHandle h = m_resources.acquire(std::move(v));
        if (h.index == kInvalidIndex) return std::unexpected(err(ErrorCode::OutOfDescriptors, "resource heap full"));
        writeResourceHeap(h.index, address);
        return typed<BufferHandle>(h);
    }
    uint64_t bufferShaderRange(BufferHandle h) override {
        // RHI-043: a device-level lookup (not inside a list, so no epoch):
        // reclamation, which needs this lock exclusively, cannot clear the
        // payload while it is read.
        std::shared_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(h));
        return r && (r->kind == ResourceKind::Buffer || r->kind == ResourceKind::BufferView) ? r->size : 0;
    }
    uint64_t bufferAddress(BufferHandle h) override {
        // RHI-043: a device-level lookup (not inside a list, so no epoch):
        // reclamation, which needs this lock exclusively, cannot clear the
        // payload while it is read.
        std::shared_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(h));
        return r && (r->kind == ResourceKind::Buffer || r->kind == ResourceKind::BufferView) ? r->address : 0;
    }
    void destroy(TextureHandle h) override {
        std::unique_lock lock(m_mutex);
        if (const Resource* r = m_resources.get(raw(h)); r && r->kind == ResourceKind::TextureView) {
            if (r->residentImport) {  // an attachment view: out of the residency set when it retires
                pushGrave({r->residentImport, r->texture, m_submitted, Heap::Resource, h.index});
                m_resources.release(raw(h), m_submitted, m_epochs.stamp());
                return;
            }
            releaseSlot(raw(h));  // RHI-064: the view's own MTLTexture, retired with its index
            return;
        }
        releaseResource(raw(h), ResourceKind::Texture);
    }

    // RHI-064 (DR-0026): a Metal texture view in a heap slot of its own. It
    // shares its texture's allocation, so residency is the texture's.
    Result<TextureHandle> createTextureView(const TextureViewDesc& d) override {
        id<MTLTexture> parent = nil;
        ViewParent p;
        {
            std::shared_lock lock(m_mutex);
            const Resource* r = m_resources.get(raw(d.texture));
            if (!r || r->kind != ResourceKind::Texture)
                return std::unexpected(err(ErrorCode::StaleHandle, "createTextureView: not a live texture"));
            parent = r->texture;
            p = r->viewParent;
        }
        ResolvedView v;
        if (Message why = textureViewProblem(p, d, v)) return std::unexpected(err(ErrorCode::InvalidArgument, why));
        // An attachment view (one mip, one layer) is a plain 2D texture to the
        // render pass, whatever its type in shaders.
        const bool target = v.usage == TextureUsage_RenderTarget || v.usage == TextureUsage_DepthStencil;
        const MTLTextureType type = target                                  ? MTLTextureType2D
                                    : v.type == TextureViewType::Cube       ? MTLTextureTypeCube
                                    : v.type == TextureViewType::Tex3D      ? MTLTextureType3D
                                    : v.type == TextureViewType::Tex2DArray ? MTLTextureType2DArray
                                                                            : MTLTextureType2D;
        id<MTLTexture> view = [parent newTextureViewWithPixelFormat:toMtl(v.format)
                                                        textureType:type
                                                             levels:NSMakeRange(v.baseMip, v.mipCount)
                                                             slices:NSMakeRange(v.baseLayer, v.layerCount)];
        if (!view) return std::unexpected(err(ErrorCode::OutOfMemory, "newTextureViewWithPixelFormat failed (texture view)"));
        if (d.debugName) view.label = @(d.debugName);
        std::unique_lock lock(m_mutex);
        Resource res{ResourceKind::TextureView, nil, view, false, {}};
        res.format = v.format;
        // An attachment joins the residency set as a texture does (API
        // validation asks it of attachments); it leaves when the view retires.
        if (target) res.residentImport = view;
        RawHandle h = m_resources.acquire(std::move(res));
        if (h.index == kInvalidIndex) return std::unexpected(err(ErrorCode::OutOfDescriptors, "resource heap full"));
        writeResourceHeap(h.index, bitsOf(view.gpuResourceID));
        if (target) makeResident(view);
        return typed<TextureHandle>(h);
    }
    void destroy(SamplerHandle h) override {
        std::unique_lock lock(m_mutex);
        RawHandle r = raw(h);
        if (Sampler* s = m_samplers.get(r)) {
            pushGrave({nil, s->state, m_submitted, Heap::Sampler, r.index});
            m_samplers.release(r, m_submitted, m_epochs.stamp());
        }
    }
    void destroy(PipelineHandle h) override {
        std::unique_lock lock(m_mutex);
        RawHandle r = raw(h);
        if (Pipeline* p = m_pipelines.get(r)) {
            pushGrave({nil, p->compute ? (id)p->compute : (id)p->render, m_submitted});
            m_pipelines.release(r, m_submitted, m_epochs.stamp());
        }
    }

    void* mappedPointer(BufferHandle h) override {
        // RHI-043: a device-level lookup (not inside a list, so no epoch):
        // reclamation, which needs this lock exclusively, cannot clear the
        // payload while it is read.
        std::shared_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(h));
        if (!r || r->kind != ResourceKind::Buffer || r->buffer.storageMode != MTLStorageModeShared) return nullptr;
        return static_cast<char*>(r->buffer.contents) + r->bufferRange.offset;
    }

    // ---- lookups for command lists ---------------------------------------

    // Lookups while recording take no lock (RHI-036, HandlePool): a live
    // handle's payload never changes. They still return values (strong
    // references, a copied Pipeline), so a destroy after the lookup cannot
    // free what the caller holds.
    BufferRef buffer(BufferHandle h) {
        const Resource* r = m_resources.get(raw(h));
        if (!r || r->kind != ResourceKind::Buffer) return {};
        return {r->buffer, r->bufferRange.offset, r->size};
    }
    Format textureFormat(TextureHandle h) {  // RHI-059
        const Resource* r = m_resources.get(raw(h));
        return r && r->kind == ResourceKind::Texture ? r->format : Format::Unknown;
    }
    id<MTLTexture> texture(TextureHandle h) {
        const Resource* r = m_resources.get(raw(h));
        return r && r->kind == ResourceKind::Texture ? r->texture : nil;
    }
    // RHI-064 phase 2: a render pass's attachment: a texture, or an attachment
    // view (its own single-mip, single-layer texture).
    // RHI-065: an attachment's format (a texture's, or a view's own).
    Format attachmentFormat(TextureHandle h) {
        const Resource* r = m_resources.get(raw(h));
        if (!r || (r->kind != ResourceKind::Texture && !(r->kind == ResourceKind::TextureView && r->residentImport)))
            return Format::Unknown;
        return r->format;
    }
    // RHI-065: the pipeline that clears colour target `target` (0-7) of a
    // pass with these colour formats and sample count, or its depth and
    // stencil (target 8: no fragment function, depth from the vertex).
    // Made once per shape, kept for the device's life. Nil if Metal refused.
    struct ClearPipeline {
        id<MTLRenderPipelineState> state = nil;
    };
    id<MTLRenderPipelineState> clearPipeline(const MTLPixelFormat (&colors)[8], uint32_t count, NSUInteger samples,
                                             uint32_t target) {
        std::string key = std::to_string(samples) + ":" + std::to_string(target);
        for (uint32_t i = 0; i < count; ++i) key += ":" + std::to_string(uint32_t(colors[i]));
        std::lock_guard lock(m_clearMutex);
        if (auto it = m_clearPipelines.find(key); it != m_clearPipelines.end()) return it->second;
        if (!m_internalLib) return nil;
        MTL4LibraryFunctionDescriptor* vs = [MTL4LibraryFunctionDescriptor new];
        vs.library = m_internalLib;
        vs.name = @"rhi_clear_vs";
        MTL4RenderPipelineDescriptor* pd = [MTL4RenderPipelineDescriptor new];
        pd.vertexFunctionDescriptor = vs;
        if (target < 8) {
            MTL4LibraryFunctionDescriptor* fs = [MTL4LibraryFunctionDescriptor new];
            fs.library = m_internalLib;
            fs.name = @"rhi_clear_fs";
            MTLFunctionConstantValues* values = [MTLFunctionConstantValues new];
            const int t = int(target);
            [values setConstantValue:&t type:MTLDataTypeInt atIndex:0];
            MTL4SpecializedFunctionDescriptor* sp = [MTL4SpecializedFunctionDescriptor new];
            sp.functionDescriptor = fs;
            sp.constantValues = values;
            pd.fragmentFunctionDescriptor = sp;
        }
        for (uint32_t i = 0; i < count; ++i) {
            pd.colorAttachments[i].pixelFormat = colors[i];
            pd.colorAttachments[i].writeMask = i == target ? MTLColorWriteMaskAll : MTLColorWriteMaskNone;
        }
        pd.rasterSampleCount = samples;
        pd.label = @"rhi.clearAttachment";
        NSError* e = nil;
        id<MTLRenderPipelineState> ps = [m_compiler newRenderPipelineStateWithDescriptor:pd compilerTaskOptions:nil error:&e];
        if (!ps && e) std::fprintf(stderr, "rhi metal: clearAttachment pipeline: %s\n", e.localizedDescription.UTF8String);
        m_clearPipelines[key] = ps;
        return ps;
    }
    // RHI-065: depth always written (with stencil replaced), or never.
    id<MTLDepthStencilState> clearDepthState(bool write) {
        std::lock_guard lock(m_clearMutex);
        __strong id<MTLDepthStencilState>& s = write ? m_clearDepthWrite : m_clearDepthNone;
        if (!s) {
            MTLDepthStencilDescriptor* dd = [MTLDepthStencilDescriptor new];
            dd.depthCompareFunction = MTLCompareFunctionAlways;
            dd.depthWriteEnabled = write;
            if (write) {
                MTLStencilDescriptor* sd = [MTLStencilDescriptor new];
                sd.stencilCompareFunction = MTLCompareFunctionAlways;
                sd.stencilFailureOperation = sd.depthFailureOperation = MTLStencilOperationReplace;
                sd.depthStencilPassOperation = MTLStencilOperationReplace;
                dd.frontFaceStencil = dd.backFaceStencil = sd;
            }
            s = [mtl newDepthStencilStateWithDescriptor:dd];
        }
        return s;
    }

    id<MTLTexture> attachment(TextureHandle h) {
        const Resource* r = m_resources.get(raw(h));
        if (!r) return nil;
        if (r->kind == ResourceKind::Texture) return r->texture;
        return r->kind == ResourceKind::TextureView && r->residentImport ? r->texture : nil;
    }

    // ---- acceleration structures (RHI-022) ------------------------------------
    // Metal 4 builds from GPU address ranges; instance records are Metal's
    // indirect ones (72 bytes, naming each BLAS by its resource ID) with the
    // transform read row-major, as D3D12's and Vulkan's are.
    static constexpr uint32_t kInstanceBytes = sizeof(MTLIndirectAccelerationStructureInstanceDescriptor);
    static_assert(kInstanceBytes == 72);

    id<MTLAccelerationStructure> accel(AccelStructHandle h) {
        const Resource* r = m_resources.get(raw(h));
        return r && r->kind == ResourceKind::Accel ? r->accel : nil;
    }
    // The Metal descriptor of `in`; nil with the reason for an input it cannot take.
    MTL4AccelerationStructureDescriptor* accelDescriptor(const AccelBuildInputs& in, Message& why) {
        MTL4AccelerationStructureDescriptor* desc = nil;
        if (in.type == AccelType::Bottom) {
            if (in.geometries.empty()) {
                why = "a bottom-level structure needs geometries";
                return nil;
            }
            NSMutableArray* geoms = [[NSMutableArray alloc] initWithCapacity:in.geometries.size()];
            for (const AccelTriangles& g : in.geometries) {
                const BufferRef v = buffer(g.vertices);
                if (!v || g.vertexStride < 12 || g.vertexOffset > v.size ||
                    (g.vertexCount && (v.size - g.vertexOffset) / g.vertexStride < g.vertexCount - 1)) {
                    why = "a geometry's vertices are not inside a live buffer (stride at least 12)";
                    return nil;
                }
                MTL4AccelerationStructureTriangleGeometryDescriptor* t = [MTL4AccelerationStructureTriangleGeometryDescriptor new];
                t.vertexBuffer = MTL4BufferRange{v.address() + g.vertexOffset, v.size - g.vertexOffset};
                t.vertexFormat = MTLAttributeFormatFloat3;
                t.vertexStride = g.vertexStride;
                t.opaque = g.opaque;
                if (g.indices.valid()) {
                    const BufferRef ib = buffer(g.indices);
                    const uint64_t bytes = uint64_t(g.indexCount) * (g.index16 ? 2 : 4);
                    if (!ib || g.indexOffset > ib.size || ib.size - g.indexOffset < bytes) {
                        why = "a geometry's indices are not inside a live buffer";
                        return nil;
                    }
                    t.indexBuffer = MTL4BufferRange{ib.address() + g.indexOffset, bytes};
                    t.indexType = g.index16 ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32;
                    t.triangleCount = g.indexCount / 3;
                } else {
                    t.triangleCount = g.vertexCount / 3;
                }
                [geoms addObject:t];
            }
            MTL4PrimitiveAccelerationStructureDescriptor* p = [MTL4PrimitiveAccelerationStructureDescriptor new];
            p.geometryDescriptors = geoms;
            desc = p;
        } else {
            const BufferRef ib = buffer(in.instances);
            const uint64_t bytes = uint64_t(in.instanceCount) * kInstanceBytes;
            if (!ib || in.instanceOffset > ib.size || ib.size - in.instanceOffset < bytes) {
                why = "the instance records are not inside a live buffer";
                return nil;
            }
            MTL4InstanceAccelerationStructureDescriptor* t = [MTL4InstanceAccelerationStructureDescriptor new];
            t.instanceDescriptorBuffer = MTL4BufferRange{ib.address() + in.instanceOffset, bytes};
            t.instanceDescriptorStride = kInstanceBytes;
            t.instanceCount = in.instanceCount;
            t.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeIndirect;
            t.instanceTransformationMatrixLayout = MTLMatrixLayoutRowMajor;
            desc = t;
        }
        MTLAccelerationStructureUsage usage = MTLAccelerationStructureUsageNone;
        if (in.flags & AccelBuild_AllowUpdate) usage |= MTLAccelerationStructureUsageRefit;
        if (in.flags & AccelBuild_PreferFastBuild) usage |= MTLAccelerationStructureUsagePreferFastBuild;
        else if (in.flags & AccelBuild_PreferFastTrace) usage |= MTLAccelerationStructureUsagePreferFastIntersection;
        desc.usage = usage;
        return desc;
    }

    Result<AccelSizes> accelStructSizes(const AccelBuildInputs& in) override {
        if (!m_caps.has(Feature::RayQuery))
            return std::unexpected(err(ErrorCode::MissingCapability, "this GPU has no ray tracing"));
        @autoreleasepool {
            Message why;
            MTL4AccelerationStructureDescriptor* desc = accelDescriptor(in, why);
            if (!desc) return std::unexpected(err(ErrorCode::InvalidArgument, why));
            const MTLAccelerationStructureSizes s = [mtl accelerationStructureSizesWithDescriptor:desc];
            return AccelSizes{s.accelerationStructureSize, s.buildScratchBufferSize, s.refitScratchBufferSize};
        }
    }
    Result<AccelStructHandle> createAccelStruct(const AccelStructDesc& d) override {
        if (!m_caps.has(Feature::RayQuery))
            return std::unexpected(err(ErrorCode::MissingCapability, "this GPU has no ray tracing"));
        if (d.size == 0) return std::unexpected(err(ErrorCode::InvalidArgument, "an acceleration structure needs a size (accelStructSizes)"));
        id<MTLAccelerationStructure> a = [mtl newAccelerationStructureWithSize:d.size];
        if (!a) return std::unexpected(err(ErrorCode::OutOfMemory, "newAccelerationStructureWithSize failed"));
        if (d.debugName) a.label = [[NSString alloc] initWithUTF8String:d.debugName];
        std::unique_lock lock(m_mutex);
        Resource res{};
        res.kind = ResourceKind::Accel;
        res.accel = a;
        res.size = d.size;
        RawHandle h = m_resources.acquire(std::move(res));
        if (h.index == kInvalidIndex) return std::unexpected(err(ErrorCode::OutOfDescriptors, "resource heap full"));
        makeResident(a);
        // A TLAS is read by shaders through its heap entry (rhi.raytracing).
        if (d.type == AccelType::Top) writeResourceHeap(h.index, bitsOf(a.gpuResourceID));
        return typed<AccelStructHandle>(h);
    }
    void destroy(AccelStructHandle h) override {
        std::unique_lock lock(m_mutex);
        releaseResource(raw(h), ResourceKind::Accel);
    }
    uint64_t accelStructReference(AccelStructHandle h) const override {
        const Resource* r = m_resources.get(raw(h));
        return r && r->kind == ResourceKind::Accel ? bitsOf(r->accel.gpuResourceID) : 0;
    }
    uint32_t accelInstanceBytes() const override { return m_caps.has(Feature::RayQuery) ? kInstanceBytes : 0; }
    Result<void> writeAccelInstances(std::span<const AccelInstance> instances, void* dst) override {
        if (!m_caps.has(Feature::RayQuery))
            return std::unexpected(err(ErrorCode::MissingCapability, "this GPU has no ray tracing"));
        auto* out = static_cast<MTLIndirectAccelerationStructureInstanceDescriptor*>(dst);
        for (size_t i = 0; i < instances.size(); ++i) {
            const AccelInstance& in = instances[i];
            const uint64_t ref = accelStructReference(in.blas);
            if (!ref) return std::unexpected(err(ErrorCode::StaleHandle, "an instance's blas is not a live acceleration structure"));
            MTLIndirectAccelerationStructureInstanceDescriptor rec{};
            static_assert(sizeof rec.transformationMatrix == sizeof in.transform);
            std::memcpy(&rec.transformationMatrix, in.transform, sizeof in.transform);  // row-major (the descriptor says so)
            rec.options = (in.opaque ? MTLAccelerationStructureInstanceOptionOpaque : MTLAccelerationStructureInstanceOptionNone) |
                          (in.cullDisable ? MTLAccelerationStructureInstanceOptionDisableTriangleCulling
                                          : MTLAccelerationStructureInstanceOptionNone);
            rec.mask = in.mask & 0xFF;
            rec.userID = in.id & 0xFFFFFF;
            std::memcpy(&rec.accelerationStructureID, &ref, sizeof ref);
            std::memcpy(out + i, &rec, sizeof rec);
        }
        return {};
    }
    bool pipeline(PipelineHandle h, Pipeline& out) {
        const Pipeline* p = m_pipelines.get(raw(h));
        if (p) out = *p;
        return p != nullptr;
    }
    const Pipeline* pipelineRef(PipelineHandle h) const { return m_pipelines.get(raw(h)); }  // RHI-025
    // RHI-041: what a command list's layout table needs, lock-free.
    // RHI-057: librhi's own memory (bindless tables, rings, scratch).
    void addInternal(MemoryKind k, int64_t bytes) { m_internal[size_t(k)] += uint64_t(bytes); }
    // RHI-019b: a live resource's place in a caller's block (empty if none).
    common::Placement placementOf(RawHandle h) {
        const Resource* r = m_resources.get(h);
        return r ? r->placement : common::Placement{};
    }
    std::optional<common::TextureShape> textureShape(TextureHandle h) {
        const Resource* r = m_resources.get(raw(h));
        if (!r || r->kind != ResourceKind::Texture) return std::nullopt;
        return common::TextureShape{h.generation, r->mips, r->layers, r->home};
    }
    id<MTLBuffer> resourceHeap() const { return m_resourceHeap; }
    id<MTLBuffer> samplerHeap() const { return m_samplerHeap; }

    id<MTLComputePipelineState> translatePipeline() const { return m_translate; }
    id<MTLComputePipelineState> translateMeshPipeline() const { return m_translateMesh; }
    id<MTL4CommandQueue> queue(QueueType q) const { return m_queues[size_t(q)]; }
    TimelineValue lastSubmitted(QueueType q) const {
        std::shared_lock lock(m_mutex);
        return m_submitted[size_t(q)];
    }

    // ---- native interop (RHI-063) -------------------------------------------------
    NativeHandles nativeHandles() const override {
        NativeHandles h;
        h.device = (__bridge void*)mtl;
        for (uint32_t q = 0; q < kQueueTypeCount; ++q) h.queues[q] = (__bridge void*)m_queues[q];
        return h;
    }
    // A 2D texture someone else made: a bindless index, and (unless the
    // caller keeps it resident) a place in librhi's residency set. A format
    // other than its own is a view of it (an sRGB view of a UNORM drawable).
    Result<TextureHandle> importNativeTexture(const NativeTextureDesc& d) override {
        id obj = (__bridge id)d.image;
        if (![obj conformsToProtocol:@protocol(MTLTexture)])
            return std::unexpected(err(ErrorCode::InvalidArgument, "importNativeTexture: on Metal the image is an id<MTLTexture>"));
        id<MTLTexture> image = (id<MTLTexture>)obj;
        if (image.textureType != MTLTextureType2D || image.mipmapLevelCount != 1 || image.sampleCount != 1)
            return std::unexpected(err(ErrorCode::InvalidArgument, "importNativeTexture: a 2D texture of one mip and one sample"));
        if (image.width != d.width || image.height != d.height)
            return std::unexpected(err(ErrorCode::InvalidArgument, "importNativeTexture: width and height are not the texture's"));
        id<MTLTexture> t = image;
        if (d.format != Format::Unknown && toMtl(d.format) != image.pixelFormat) {
            @autoreleasepool {
                t = [image newTextureViewWithPixelFormat:toMtl(d.format)];
            }
            if (!t) return std::unexpected(err(ErrorCode::InvalidArgument, "importNativeTexture: no view of the texture in that format"));
        }
        if (!d.residentElsewhere) makeResident(image);
        std::unique_lock lock(m_mutex);
        Resource res{ResourceKind::Texture, nil, t, true, {}};
        res.residentImport = d.residentElsewhere ? nil : image;
        res.home = d.homeLayout;
        RawHandle h = m_resources.acquire(std::move(res));
        if (h.index == kInvalidIndex) {
            if (!d.residentElsewhere) {
                std::lock_guard rlock(m_residencyMutex);
                [residency removeAllocation:image];
                residencyDirty = true;
            }
            return std::unexpected(err(ErrorCode::OutOfDescriptors, "resource heap full"));
        }
        writeResourceHeap(h.index, bitsOf(t.gpuResourceID));
        return typed<TextureHandle>(h);
    }
    // An empty submission: the queue's event alone, in order after the
    // queue's last submission.
    TimelineValue signalQueue(QueueType queue, void* semaphore) override {
        if (!validQueue(queue) || semaphore) return 0;
        std::unique_lock lock(m_mutex);
        if (m_loss) return 0;
        const size_t q = size_t(queue);
        const TimelineValue value = ++m_submitted[q];
        if (value > 1) [m_queues[q] waitForEvent:m_events[q] value:value - 1];
        [m_queues[q] signalEvent:m_events[q] value:value];
        (*m_commitsAt)[q][value % kReportRing] = m_commits[q];  // no commit of its own
        return value;
    }
    // Every submission holds m_mutex exclusively while it commits.
    TimelineValue runQueueLocked(QueueType queue, void (*fn)(void*, void*), void* user) override {
        if (!validQueue(queue)) return 0;
        std::unique_lock lock(m_mutex);
        fn((__bridge void*)m_queues[size_t(queue)], user);
        return m_submitted[size_t(queue)];
    }
    uint32_t unretiredCount() const override {
        std::shared_lock lock(m_mutex);
        return uint32_t(m_graves.size());
    }
    TimelineValue submittedValue(QueueType queue) const override {
        return validQueue(queue) ? lastSubmitted(queue) : 0;
    }
    void reportLost() override { m_loss.mark("device lost (reported through rhiReportDeviceLost)"); }
    uint32_t nativeFormat(Format f) const override { return uint32_t(toMtl(f)); }


    // ---- pipeline caches (RHI-018) ------------------------------------------------
    // A blob's identity: this GPU and this OS (a blob from elsewhere is still
    // refused, so the API's rules hold on Metal too).
    common::CacheIdentity cacheIdentity() const {
        return common::CacheIdentityBuilder()
            .text(mtl.name.UTF8String)
            .text("|")
            .text(NSProcessInfo.processInfo.operatingSystemVersionString.UTF8String)
            .done();
    }
    Result<std::unique_ptr<PipelineCache>> createPipelineCache(std::span<const std::byte> blob) override {
        const bool ok = !blob.empty() && common::unwrapCache(Backend::Metal, cacheIdentity(), blob).has_value();
        return std::unique_ptr<PipelineCache>(new MetalPipelineCache(ok));
    }
    Result<std::vector<std::byte>> pipelineCacheData(PipelineCache&) override {
        return common::wrapCache(Backend::Metal, cacheIdentity(), {});
    }

    // Metal has no general per-format query, so this follows Apple's Metal
    // feature set tables for the Apple7+ (M1 and later) family, and uses the
    // device's own properties where they exist: BC compression, and the
    // read-write texture tier for storage (RHI-008).
    uint32_t formatSupport(Format f) const override {
        uint32_t s = baseFormatSupport(f);
        // RHI-013: the counts the GPU offers (Apple GPUs: 2 and 4), for colour
        // formats that blend and resolve, except 32-bit float, and for depth.
        const bool msaa = ((s & FormatSupport_Blend) && f != Format::RGBA32Float && f != Format::R32Float) ||
                          (s & FormatSupport_DepthStencil);
        if (msaa)
            for (uint32_t n : {2u, 4u, 8u})
                if ([mtl supportsTextureSampleCount:n]) s |= msaaSupportBit(n);
        return s;
    }
    uint32_t baseFormatSupport(Format f) const {
        // Apple's Metal feature set tables, Apple7 and later (Metal 4's
        // floor). RHI-014: W is shader write ("Write" in the tables, every
        // non-sRGB colour format here); W | rw adds reads, the read-write
        // tier 2 formats (R and RGBA of 8, 16 and 32 bits, unorm or float or
        // integer).
        constexpr uint32_t S = FormatSupport_Sampled, R = FormatSupport_RenderTarget, B = FormatSupport_Blend,
                           D = FormatSupport_DepthStencil, W = FormatSupport_StorageWrite;
        const uint32_t rw = mtl.readWriteTextureSupport == MTLReadWriteTextureTier2 ? uint32_t(FormatSupport_Storage) : 0;
        const uint32_t bc = mtl.supportsBCTextureCompression ? S : 0;
        switch (f) {
            case Format::RGBA8Unorm: case Format::RGBA16Float: case Format::RGBA32Float:
            case Format::R32Float: case Format::R8Unorm: case Format::R16Float:
                return S | W | rw | R | B;
            case Format::RGBA8Srgb: case Format::BGRA8Srgb: return S | R | B;
            case Format::BGRA8Unorm: case Format::RG8Unorm: case Format::RG16Float:
            case Format::RG16Unorm: case Format::RG32Float: case Format::RGB10A2Unorm: case Format::RG11B10Float:
                return S | W | R | B;
            case Format::R16Unorm: case Format::RGBA16Unorm: return S | W | rw | R | B;
            case Format::R32Uint: case Format::R8Uint: case Format::R16Uint: return S | W | rw | R;
            // RHI-067: SNORM filter, write, render and blend; the read-write
            // tier 2 integer formats (R and RGBA of 8, 16, 32 bits) and the RG ones.
            case Format::R8Snorm: case Format::RG8Snorm: case Format::RGBA8Snorm: case Format::R16Snorm:
            case Format::RG16Snorm: case Format::RGBA16Snorm:
                return S | W | R | B;
            case Format::R8Sint: case Format::RGBA8Uint: case Format::RGBA8Sint: case Format::R16Sint:
            case Format::RGBA16Uint: case Format::RGBA16Sint: case Format::R32Sint: case Format::RGBA32Uint:
            case Format::RGBA32Sint:
                return S | W | rw | R;
            case Format::RG8Uint: case Format::RG8Sint: case Format::RG16Uint: case Format::RG16Sint: case Format::RG32Sint:
                return S | W | R;
            case Format::RG32Uint: return S | W | R;
            case Format::D32Float: case Format::D32FloatS8Uint: case Format::D16Unorm: return S | D;
            case Format::BC1Unorm: case Format::BC1Srgb: case Format::BC2Unorm: case Format::BC2Srgb:
            case Format::BC3Unorm: case Format::BC3Srgb: case Format::BC4Unorm: case Format::BC4Snorm:
            case Format::BC5Unorm: case Format::BC5Snorm: case Format::BC7Unorm: case Format::BC7Srgb:
            case Format::BC6HUfloat: case Format::BC6HSfloat:
                return bc;
            // 64-bit texture atomics: Apple9 (M3, A17 and later), MSL's
            // texture2d<ulong>::atomic_max/min on RG32Uint.
            case Format::R64Uint: return m_atomic64 ? uint32_t(FormatSupport_Storage | W) : 0;
            case Format::D24UnormS8Uint: case Format::Unknown: return 0;
        }
        return 0;
    }

    // ---- timestamps (RHI-006): Metal 4 counter heaps ---------------------

    Result<TimestampHeapHandle> createTimestampHeap(uint32_t count) override {
        if (count == 0) return std::unexpected(err(ErrorCode::InvalidArgument, "a timestamp heap needs slots"));
        MTL4CounterHeapDescriptor* d = [MTL4CounterHeapDescriptor new];
        d.type = MTL4CounterHeapTypeTimestamp;
        d.count = count;
        NSError* e = nil;
        id<MTL4CounterHeap> heap = [mtl newCounterHeapWithDescriptor:d error:&e];
        if (!heap) return std::unexpected(err(ErrorCode::MissingCapability, "newCounterHeapWithDescriptor failed"));
        heap.label = @"rhi.timestamps";
        std::unique_lock lock(m_mutex);
        RawHandle h = m_timestampHeaps.acquire({heap, count});
        if (h.index == kInvalidIndex) return std::unexpected(err(ErrorCode::OutOfMemory, "timestamp heap table full"));
        return typed<TimestampHeapHandle>(h);
    }
    void destroy(TimestampHeapHandle h) override {
        std::unique_lock lock(m_mutex);
        if (const TimestampHeap* t = m_timestampHeaps.get(raw(h))) {
            pushGrave({nil, t->heap, m_submitted});  // the GPU may still write it
            m_timestampHeaps.release(raw(h), m_submitted, m_epochs.stamp());
        }
    }
    // ---- queries (RHI-020): occlusion only; Metal 4's counter heaps have no
    // pipeline statistics.
    Result<QueryHeapHandle> createQueryHeap(QueryType type, uint32_t count) override {
        if (count == 0) return std::unexpected(err(ErrorCode::InvalidArgument, "a query heap needs queries"));
        if (type == QueryType::PipelineStatistics)
            return std::unexpected(err(ErrorCode::MissingCapability, "Metal has no pipeline-statistics queries"));
        id<MTLBuffer> b = [mtl newBufferWithLength:uint64_t(count) * 8 options:MTLResourceStorageModeShared];
        if (!b) return std::unexpected(err(ErrorCode::OutOfMemory, "visibility result buffer refused"));
        b.label = @"rhi.occlusionQueries";
        std::memset(b.contents, 0, size_t(count) * 8);
        std::unique_lock lock(m_mutex);
        makeResident(b);
        RawHandle h = m_queryHeaps.acquire({b, count, type});
        if (h.index == kInvalidIndex) return std::unexpected(err(ErrorCode::OutOfMemory, "query heap table full"));
        addInternal(MemoryKind::Upload, int64_t(count) * 8);  // RHI-057
        return typed<QueryHeapHandle>(h);
    }
    void destroy(QueryHeapHandle h) override {
        std::unique_lock lock(m_mutex);
        if (const QueryHeap* q = m_queryHeaps.get(raw(h))) {
            addInternal(MemoryKind::Upload, -int64_t(q->count) * 8);
            pushGrave({q->buffer, nil, m_submitted});  // the GPU may still write it
            m_queryHeaps.release(raw(h), m_submitted, m_epochs.stamp());
        }
    }
    QueryHeap queryHeap(QueryHeapHandle h) {
        const QueryHeap* q = m_queryHeaps.get(raw(h));
        return q ? *q : QueryHeap{};
    }
    bool readQueries(QueryHeapHandle h, uint32_t first, uint32_t count, uint64_t* results) override {
        std::shared_lock lock(m_mutex);
        const QueryHeap* q = m_queryHeaps.get(raw(h));
        if (!q || !rangeInside(first, count, q->count)) return false;
        if (count) std::memcpy(results, static_cast<const uint64_t*>(q->buffer.contents) + first, size_t(count) * 8);
        return true;
    }

    id<MTL4CounterHeap> timestampHeap(TimestampHeapHandle h) {
        const TimestampHeap* t = m_timestampHeaps.get(raw(h));
        return t ? t->heap : nil;
    }
    // Resolved on the CPU timeline: valid once the writing submission has
    // completed (MTL4Counters.h); tightly packed 64-bit ticks.
    bool readTimestamps(TimestampHeapHandle h, uint32_t first, uint32_t count, uint64_t* ticks) override {
        // RHI-043: a device-level lookup (not inside a list, so no epoch):
        // reclamation, which needs this lock exclusively, cannot clear the
        // payload while it is read.
        std::shared_lock lock(m_mutex);
        id<MTL4CounterHeap> heap;
        {
            const TimestampHeap* t = m_timestampHeaps.get(raw(h));
            if (!t || !rangeInside(first, count, t->count)) return false;
            heap = t->heap;
        }
        if (count == 0) return true;  // RHI-058: nothing to read (ticks may be null)
        @autoreleasepool {
            NSData* data = [heap resolveCounterRange:NSMakeRange(first, count)];
            if (!data || data.length < count * sizeof(uint64_t)) return false;
            std::memcpy(ticks, data.bytes, count * sizeof(uint64_t));
        }
        return true;
    }
    uint64_t timestampFrequency() const override { return m_timestampFrequency; }
    void failCommandListAllocation() { m_loss.mark("device lost: an internal Metal command-list allocation failed"); }

    uint32_t storageIndex(TextureHandle t, uint32_t mip) override {
        // RHI-043: a device-level lookup (not inside a list, so no epoch):
        // reclamation, which needs this lock exclusively, cannot clear the
        // payload while it is read.
        std::shared_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(t));
        if (!r || r->kind != ResourceKind::Texture || mip >= r->storage.size()) return kInvalidIndex;
        return r->storage[mip].index;
    }

    // ---- external memory and shared timelines (RHI-039, DR-0021) ------------

    // A buffer over POSIX shared memory: new (fd -1), or an imported fd. On
    // Apple's unified memory the same pages are the GPU's, in this process
    // and any other that maps them. `bytes` is the buffer's size; the mapping
    // is rounded to pages.
    Result<BufferHandle> createSharedBuffer(uint64_t bytes, int importFd, const char* debugName,
                                            uint64_t mappedBytes = 0) {
        const uint64_t page = uint64_t(getpagesize());
        const uint64_t length = mappedBytes ? mappedBytes : (bytes + page - 1) / page * page;
        int fd = importFd;
        if (fd < 0) {
            static std::atomic<uint32_t> serial{0};
            char name[32];
            std::snprintf(name, sizeof name, "/rhi.%d.%u", int(getpid()), serial.fetch_add(1));
            fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
            if (fd >= 0) {
                shm_unlink(name);  // anonymous from here: the fd is the only way in
            } else {
                // iOS and iPadOS: the app sandbox refuses POSIX shared memory,
                // so an unlinked file in the app's temporary directory instead.
                const char* tmp = std::getenv("TMPDIR");
                std::string path = std::string(tmp && *tmp ? tmp : "/tmp/") + "rhi.XXXXXX";
                fd = mkstemp(path.data());
                if (fd < 0) return std::unexpected(err(ErrorCode::OutOfMemory, "no shared memory for an exportable buffer"));
                unlink(path.c_str());
            }
            if (ftruncate(fd, off_t(length)) != 0) {
                close(fd);
                return std::unexpected(err(ErrorCode::OutOfMemory, "ftruncate failed for an exportable buffer"));
            }
        } else {
            fd = dup(fd);  // imports never take the caller's handle
            if (fd < 0) return std::unexpected(err(ErrorCode::InvalidArgument, "the imported fd is not valid"));
        }
        void* p = mmap(nullptr, size_t(length), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) {
            close(fd);
            return std::unexpected(err(ErrorCode::InvalidArgument, "mmap of shared memory failed"));
        }
        const int keepFd = importFd < 0 ? fd : -1;  // an import needs no fd once mapped
        if (importFd >= 0) close(fd);
        id<MTLBuffer> b = [mtl newBufferWithBytesNoCopy:p
                                                 length:NSUInteger(length)
                                                options:MTLResourceStorageModeShared
                                            deallocator:^(void* ptr, NSUInteger len) {
                                                munmap(ptr, len);
                                                if (keepFd >= 0) close(keepFd);
                                            }];
        if (!b) {
            munmap(p, size_t(length));
            if (keepFd >= 0) close(keepFd);
            return std::unexpected(err(ErrorCode::OutOfMemory, "newBufferWithBytesNoCopy failed"));
        }
        if (debugName) b.label = @(debugName);
        makeResident(b);
        std::unique_lock lock(m_mutex);
        Resource res{ResourceKind::Buffer, b, nil, false, {}};
        res.size = bytes;
        res.address = b.gpuAddress;
        res.sharedFd = keepFd;
        res.sharedBytes = length;
        RawHandle h = m_resources.acquire(std::move(res));
        if (h.index == kInvalidIndex) return std::unexpected(err(ErrorCode::OutOfDescriptors, "resource heap full"));
        writeResourceHeap(h.index, b.gpuAddress);
        return typed<BufferHandle>(h);
    }

    Result<ExternalHandle> exportBuffer(BufferHandle h) override {
        std::shared_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(h));
        if (!r || r->kind != ResourceKind::Buffer || r->sharedFd < 0)
            return std::unexpected(err(ErrorCode::InvalidArgument, "exportBuffer: not a live buffer created exportable"));
        const int fd = dup(r->sharedFd);
        if (fd < 0) return std::unexpected(err(ErrorCode::OutOfMemory, "dup failed"));
        return ExternalHandle{ExternalHandleType::MetalSharedMemoryFd, uint64_t(fd), r->sharedBytes};
    }

    Result<BufferHandle> importBuffer(const ImportBufferDesc& d) override {
        if (d.handle.type != ExternalHandleType::MetalSharedMemoryFd)
            return std::unexpected(err(ErrorCode::InvalidArgument, "importBuffer: Metal imports MetalSharedMemoryFd only"));
        if (d.size == 0 || d.size > d.handle.size)
            return std::unexpected(err(ErrorCode::InvalidArgument, "importBuffer: size is zero or past the memory"));
        return createSharedBuffer(d.size, int(d.handle.value), d.debugName, d.handle.size);
    }

    class MetalSharedTimeline final : public SharedTimeline {
    public:
        explicit MetalSharedTimeline(id<MTLSharedEvent> e) : event(e) {}
        uint64_t value() override { return event.signaledValue; }
        void signal(uint64_t v) override {
            if (v <= event.signaledValue) {  // RHI-058: values only increase (SharedTimeline)
                std::fprintf(stderr, "rhi: shared timeline signal(%llu) is not above its value; ignored\n",
                             (unsigned long long)v);
                return;
            }
            event.signaledValue = v;
        }
        bool wait(uint64_t v, uint64_t timeoutNs) override {
            // Rounded up without an addition that could wrap (RHI-043).
            const uint64_t ms = timeoutNs == UINT64_MAX ? UINT64_MAX : timeoutNs / 1000000 + (timeoutNs % 1000000 != 0);
            return [event waitUntilSignaledValue:v timeoutMS:ms];
        }
        Result<ExternalHandle> exportHandle() override {
            MTLSharedEventHandle* handle = [event newSharedEventHandle];
            if (!handle) return std::unexpected(err(ErrorCode::OutOfMemory, "newSharedEventHandle failed"));
            return ExternalHandle{ExternalHandleType::MetalSharedEvent, uint64_t(uintptr_t((__bridge_retained void*)handle)), 0};
        }
        id<MTLSharedEvent> event;
    };

    Result<std::unique_ptr<SharedTimeline>> createSharedTimeline(uint64_t initial) override {
        id<MTLSharedEvent> e = [mtl newSharedEvent];
        if (!e) return std::unexpected(err(ErrorCode::OutOfMemory, "newSharedEvent failed"));
        e.signaledValue = initial;
        return std::unique_ptr<SharedTimeline>(new MetalSharedTimeline(e));
    }

    Result<std::unique_ptr<SharedTimeline>> importSharedTimeline(const ExternalHandle& h) override {
        if (h.type != ExternalHandleType::MetalSharedEvent || !h.value)
            return std::unexpected(err(ErrorCode::InvalidArgument, "importSharedTimeline: Metal imports MetalSharedEvent only"));
        MTLSharedEventHandle* handle = (__bridge MTLSharedEventHandle*)(void*)uintptr_t(h.value);
        id<MTLSharedEvent> e = [mtl newSharedEventWithHandle:handle];
        if (!e) return std::unexpected(err(ErrorCode::InvalidArgument, "newSharedEventWithHandle failed"));
        return std::unique_ptr<SharedTimeline>(new MetalSharedTimeline(e));
    }

    void makeResident(id<MTLAllocation> a) {
        std::lock_guard lock(m_residencyMutex);
        [residency addAllocation:a];
        residencyDirty = true;
    }

    // ---- submission ---------------------------------------------------------

    // RHI-043: back to the pool unrun; its command buffer ends here and is
    // begun again (on a reset allocator) at the next begin.
    void discard(CommandList* l) override {
        auto* cl = static_cast<MetalCommandList*>(l);
        cl->abandon();
        std::unique_lock lock(m_mutex);
        cl->retireAfter = {};
        m_epochs.end(cl->epoch);
        m_freeLists.push_back(cl);
    }

    CommandList* beginCommandList(QueueType queue) override {
        if (!validQueue(queue)) return nullptr;  // RHI-061
        std::unique_lock lock(m_mutex);
        collect();
        MetalCommandList* cl = nullptr;
        for (size_t i = 0; i < m_freeLists.size(); ++i) {
            bool done = true;
            for (uint32_t q = 0; q < kQueueTypeCount; ++q)
                done = done && m_freeLists[i]->retireAfter[q] <= completedValue(QueueType(q));
            if (done) {
                cl = m_freeLists[i];
                m_freeLists.erase(m_freeLists.begin() + ptrdiff_t(i));
                break;
            }
        }
        if (!cl) {
            auto made = std::make_unique<MetalCommandList>(*this, mtl);
            if (!made->valid()) return nullptr;  // RHI-058
            m_allLists.push_back(std::move(made));
            cl = m_allLists.back().get();
        } else if (common::injectFailure("list.native")) {  // RHI-058: a refused begin's path, tested
            m_freeLists.push_back(cl);
            return nullptr;
        }
        cl->begin(queue);
        cl->epoch = m_epochs.begin();
        return cl;
    }

    TimelineValue submit(QueueType queue, std::span<CommandList* const> lists, std::span<const QueueWait> waits,
                         std::span<const TimelinePoint> sharedWaits, std::span<const TimelinePoint> sharedSignals) override {
        if (!validQueue(queue)) return 0;  // RHI-061
        for (const QueueWait& w : waits)
            if (!validQueue(w.queue)) return 0;
        std::unique_lock lock(m_mutex);
        collect();  // before the residency commit, so removals go out with it
        std::vector<id<MTLAllocation>> committedOut;  // RHI-019a: see m_leavingResidency
        {
            std::lock_guard rlock(m_residencyMutex);
            if (residencyDirty) {
                [residency commit];
                residencyDirty = false;
                committedOut.swap(m_leavingResidency);
            }
        }
        // RHI-025: reused under the lock, so a submit allocates nothing.
        std::vector<id<MTL4CommandBuffer>>& cbs = m_submitScratch;
        cbs.clear();
        for (CommandList* l : lists) cbs.push_back(static_cast<MetalCommandList*>(l)->finish());
        if (m_loss) {  // RHI-032: nothing is submitted to a lost device
            for (CommandList* l : lists) {
                static_cast<MetalCommandList*>(l)->retireAfter = {};
                m_epochs.end(static_cast<MetalCommandList*>(l)->epoch);  // RHI-042: never runs
                m_freeLists.push_back(static_cast<MetalCommandList*>(l));
            }
            return 0;
        }
        size_t q = size_t(queue);
        TimelineValue value = ++m_submitted[q];
        // Cross-queue ordering on the GPU: the queue waits on the other
        // queue's shared event. Metal 4 resources are untracked, so this wait
        // is also what makes the other queue's writes visible here.
        for (const QueueWait& w : waits)
            if (w.value) [m_queues[q] waitForEvent:m_events[size_t(w.queue)] value:w.value];
        // Submissions on one queue are ordered (design-api §4.6b), the same
        // rule as Vulkan: after the previous one on this queue completes.
        if (value > 1) [m_queues[q] waitForEvent:m_events[q] value:value - 1];
        // RHI-039: shared timelines from other devices and processes.
        for (const TimelinePoint& p : sharedWaits)
            [m_queues[q] waitForEvent:static_cast<MetalSharedTimeline*>(p.timeline)->event value:p.value];
        // RHI-017: an empty submission commits nothing (its event signal is
        // all it is), so every commit has exactly one report to wait for.
        if (!cbs.empty()) {
            // The handler is added again for every commit: a commit takes the
            // options' handlers with it, so a handler added once reports the
            // first commit only (measured on macOS 27, M4 Pro: one report for
            // any number of commits; 25 of 25 this way). Before this, a GPU
            // failure after a queue's first commit went unseen (RHI-032's
            // loss detection; found by RHI-017's report wait). No allocation
            // per submit (RHI-025): the options are the queue's own.
            [m_commitOptions[q] addFeedbackHandler:m_feedback[q]];
            [m_queues[q] commit:cbs.data() count:cbs.size() options:m_commitOptions[q]];
            ++m_commits[q];
        }
        (*m_commitsAt)[q][value % kReportRing] = m_commits[q];
        cbs.clear();
        if (m_shaderValidation)  // see m_leavingResidency
            m_heapsKept.insert(m_heapsKept.end(), committedOut.begin(), committedOut.end());
        [m_queues[q] signalEvent:m_events[q] value:value];
        for (const TimelinePoint& p : sharedSignals)
            [m_queues[q] signalEvent:static_cast<MetalSharedTimeline*>(p.timeline)->event value:p.value];
        for (CommandList* l : lists) {
            auto* cl = static_cast<MetalCommandList*>(l);
            cl->retireAfter = {};
            cl->retireAfter[q] = value;
            // RHI-042: it stops recording now that its submission is counted,
            // so what was destroyed while it recorded retires after `value`.
            m_epochs.end(cl->epoch);
            m_freeLists.push_back(cl);
        }
        return value;
    }

    TimelineValue completedValue(QueueType queue) const override {
        if (!validQueue(queue)) return 0;  // RHI-061
        return m_events[size_t(queue)].signaledValue;
    }

    // The blocking wait holds no lock, so other threads keep creating,
    // recording and submitting while one thread waits.
    void wait(QueueType queue, TimelineValue value) override {
        if (!validQueue(queue)) return;  // RHI-061
        waitEvent(queue, value);
        std::unique_lock lock(m_mutex);
        collect();
    }

    void waitIdle() override {
        QueueValues target;
        {
            std::shared_lock lock(m_mutex);
            target = m_submitted;
        }
        for (uint32_t q = 0; q < kQueueTypeCount; ++q) waitEvent(QueueType(q), target[q]);
        std::unique_lock lock(m_mutex);
        collect();
    }

    std::optional<Error> lost() const override { return m_loss.get(); }
    std::string lostReport() const override {
        std::lock_guard lock(m_reportMutex);
        return m_report;
    }
    // RHI-017: what the first failed commit says (Metal 4 command buffers
    // report no per-encoder status: MTL4 has no errorOptions).
    void recordFailure(QueueType q, NSError* e) {
        static const char* const queues[] = {"graphics", "compute", "copy"};
        const unsigned long long done = m_events[size_t(q)].signaledValue;
        std::string r = std::string("metal: a command buffer failed on the ") + queues[size_t(q)] +
                        " queue; its timeline had reached " + std::to_string(done) + " when Metal reported it\n";
        r += std::string("metal: ") + (e.domain ? e.domain.UTF8String : "?") + " code " + std::to_string(long(e.code)) +
             ": " + (e.localizedDescription ? e.localizedDescription.UTF8String : "") + "\n";
        for (NSErrorUserInfoKey key in e.userInfo) {
            if ([key isEqualToString:NSLocalizedDescriptionKey]) continue;
            r += std::string("metal: ") + key.UTF8String + " = " + [[e.userInfo[key] description] UTF8String] + "\n";
        }
        if (!r.empty() && r.back() == '\n') r.pop_back();
        std::lock_guard lock(m_reportMutex);
        if (m_report.empty()) m_report = std::move(r);
    }
    void simulateLoss() override { m_loss.mark("device lost (simulated by rhiSimulateDeviceLoss)"); }
    std::atomic<uint64_t> m_backgroundRefusals{0};  // iOS: commits refused in the background (not losses)
    uint64_t refusedSubmitCount() const override { return m_backgroundRefusals.load(); }
    // RHI-019c: Apple GPUs share the system's memory.
    Result<MemoryBudget> memoryBudget() const override {
        MemoryBudget b;
        b.unified = mtl.hasUnifiedMemory;
        b.localBudget = mtl.recommendedMaxWorkingSetSize;
        b.localUsage = mtl.currentAllocatedSize;
#if TARGET_OS_IPHONE
        // iOS ends a process past its memory limit, which is usually far below
        // recommendedMaxWorkingSetSize: what is in use plus what the process
        // may still take (os_proc_available_memory) is the real budget.
        b.localBudget = std::min<uint64_t>(b.localBudget, b.localUsage + os_proc_available_memory());
#endif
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
        add(out.kinds[0], m_texturePool->stats());
        for (size_t k = 0; k < 3; ++k) out.kinds[k].alignmentLossBytes = m_alignmentLoss[k].load();
        for (size_t k = 0; k < 3; ++k) out.kinds[k].internalBytes = m_internal[k].load();  // RHI-057
        for (size_t k = 0; k < 3; ++k) {  // RHI-019a: the caller's blocks count as blocks
            out.kinds[k].blockBytes += m_callerBlockStats.bytes[k].load();
            out.kinds[k].blocks += m_callerBlockStats.blocks[k].load();
        }
        return out;
    }

private:
    // A failed command buffer may never signal its event: wait in slices and
    // give up once the device is lost (RHI-032), so no wait hangs.
    void waitEvent(QueueType queue, TimelineValue value) {
        while (!m_loss && ![m_events[size_t(queue)] waitUntilSignaledValue:value timeoutMS:100]) {
        }
        waitReports(queue, value);
    }
    // RHI-017: Metal reports a commit's failure on its own thread after the
    // GPU moves on, so the event reaching `value` is not yet the failure's
    // report. A wait also waits for the reports of every commit up to
    // `value`, so that after it rhiGetDeviceStatus is exact (review
    // 2026-10-21). The reports land within microseconds of the work; the
    // bound only guards against a report that never comes.
    void waitReports(QueueType queue, TimelineValue value) {
        const size_t q = size_t(queue);
        uint64_t need = 0;
        {
            std::shared_lock lock(m_mutex);
            if (value == 0 || value > m_submitted[q] || m_submitted[q] - value >= kReportRing) return;  // older: long reported
            need = (*m_commitsAt)[q][value % kReportRing];
        }
        if (m_reported[q].load() >= need) return;
        // Woken by the report itself (polling in sleeps cost every
        // submit-and-wait up to a sleep: the perf gate's pipeline+dispatch,
        // whose batches end in one, went from +15 ns to +38 ns).
        std::unique_lock lock(m_reportWaitMutex);
        m_reportArrived.wait_for(lock, std::chrono::seconds(2), [&] { return m_reported[q].load() >= need; });

    }

    MetalDevice(id<MTLDevice> d, const BackendOptions& options) : mtl(d), m_options(options) {
        m_resources.setAllocator(&m_options.cpu);  // RHI-019c
        m_samplers.setAllocator(&m_options.cpu);
        m_pipelines.setAllocator(&m_options.cpu);
        m_timestampHeaps.setAllocator(&m_options.cpu);
        m_queryHeaps.setAllocator(&m_options.cpu);
        m_blocks.setAllocator(&m_options.cpu);
        NSError* e = nil;
        m_compiler = [mtl newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&e];
        MTLResidencySetDescriptor* rd = [MTLResidencySetDescriptor new];
        rd.label = @"rhi.residency";
        rd.initialCapacity = 1024;
        residency = [mtl newResidencySetWithDescriptor:rd error:&e];

        m_resourceSlots = m_options.resources(kMaxResources);  // RHI-057
        m_resources.setCapacity(m_resourceSlots);
        // RHI-058 (review MT-01): refused tables are never written; create()
        // then refuses the device.
        if (!common::injectFailure("device.native")) {
            m_resourceHeap = [mtl newBufferWithLength:m_resourceSlots * 8 options:MTLResourceStorageModeShared];
            m_samplerHeap = [mtl newBufferWithLength:kMaxSamplers * 8 options:MTLResourceStorageModeShared];
        }
        if (m_resourceHeap && m_samplerHeap) {
            m_resourceHeap.label = @"rhi.resourceHeap";
            m_samplerHeap.label = @"rhi.samplerHeap";
            std::memset(m_resourceHeap.contents, 0, size_t(m_resourceSlots) * 8);
            addInternal(MemoryKind::Upload, int64_t(m_resourceSlots + kMaxSamplers) * 8);  // RHI-057: shared memory
            std::memset(m_samplerHeap.contents, 0, kMaxSamplers * 8);
            [residency addAllocation:m_resourceHeap];
            [residency addAllocation:m_samplerHeap];
            [residency commit];
        }

        if (const char* v = std::getenv("MTL_SHADER_VALIDATION"); v && *v == '1') m_shaderValidation = true;  // RHI-019a
        // RHI-033: the blocks, made on demand and resident while they live.
        auto resident = [this](id<MTLAllocation> a) { makeResident(a); };
        // A pool's emptied block leaves as a caller's block does (RHI-019a):
        // alive until its removal is committed, and kept under shader
        // validation, whose heap table reads it at later commits (a
        // deallocated MTLGPUDebugHeap in gpu_metal_slang_shader otherwise,
        // whenever the texture pool emptied a block).
        auto unresident = [this](id<MTLAllocation> a) {
            std::lock_guard rlock(m_residencyMutex);
            [residency removeAllocation:a];
            residencyDirty = true;
            m_leavingResidency.push_back(a);
        };
        const MTLResourceOptions bufferOptions[3] = {
            MTLResourceStorageModePrivate,
            MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined,
            MTLResourceStorageModeShared | MTLResourceCPUCacheModeDefaultCache};
        for (size_t k = 0; k < 3; ++k) {
            const MTLResourceOptions opts = bufferOptions[k];
            m_bufferPools[k] = std::make_unique<BufferPool>(
                k == 0 ? m_options.deviceBlockBytes : m_options.hostBlockBytes,
                [this, opts, resident](uint64_t bytes) -> std::optional<MtlBufferBlock> {
                    id<MTLBuffer> b = [mtl newBufferWithLength:NSUInteger(bytes) options:opts];
                    if (!b) return std::nullopt;
                    resident(b);
                    return MtlBufferBlock{b};
                },
                [unresident](MtlBufferBlock& b) { unresident(b.buffer); });
        }
        m_texturePool = std::make_unique<HeapPool>(
            m_options.deviceBlockBytes,
            [this, resident](uint64_t bytes) -> std::optional<MtlHeapBlock> {
                MTLHeapDescriptor* hd = [MTLHeapDescriptor new];
                hd.type = MTLHeapTypePlacement;
                hd.storageMode = MTLStorageModePrivate;
                hd.hazardTrackingMode = MTLHazardTrackingModeUntracked;  // Metal 4 tracks nothing anyway
                hd.size = NSUInteger(bytes);
                id<MTLHeap> heap = [mtl newHeapWithDescriptor:hd];
                if (!heap) return std::nullopt;
                resident(heap);
                return MtlHeapBlock{heap};
            },
            [unresident](MtlHeapBlock& b) { unresident(b.heap); });

        // Every commit reports GPU failures here (RHI-032). The device
        // outlives its queues (the destructor waits for them), so the block
        // may hold the raw pointer.
        // RHI-017: one report handler per queue, so a failure knows its queue.
        // Each commit gets options of its own (see submit).
        MetalDevice* self = this;
        for (uint32_t q = 0; q < kQueueTypeCount; ++q) {
            m_commitOptions[q] = [MTL4CommitOptions new];
            m_feedback[q] = ^(id<MTL4CommitFeedback> feedback) {
              NSError* failed = feedback.error;
              if (!failed && common::injectFailure("commit.gpu"))  // RHI-017: the report's path, tested
                  failed = [NSError errorWithDomain:MTLCommandBufferErrorDomain
                                               code:MTLCommandBufferErrorPageFault
                                           userInfo:@{NSLocalizedDescriptionKey : @"injected (RHI_INJECT_FAILURE=commit.gpu)"}];
              if (failed && refusedInBackground(failed)) {
                  // Not a loss (see refusedInBackground): the work did not
                  // run; the app pauses while in the background.
                  if (self->m_backgroundRefusals.fetch_add(1) == 0)
                      std::fprintf(stderr, "rhi metal: a commit was refused while the app was in the background; its "
                                           "work did not run (not a device loss: pause rendering in the background)\n");
              } else if (failed) {
                  self->recordFailure(QueueType(q), failed);
                  self->m_loss.mark(lossReason(failed));
              }
              {  // after the loss is marked: a waiter that sees the count sees the loss
                  std::lock_guard lock(self->m_reportWaitMutex);
                  ++self->m_reported[q];
              }
              self->m_reportArrived.notify_all();
            };
        }
        for (uint32_t q = 0; q < kQueueTypeCount; ++q) {
            m_queues[q] = [mtl newMTL4CommandQueue];
            [m_queues[q] addResidencySet:residency];
            m_events[q] = [mtl newSharedEvent];
            m_events[q].signaledValue = 0;
        }

        dispatch_data_t lib = dispatch_data_create(rhi_metal_internal_lib, rhi_metal_internal_lib_size, nullptr,
                                                   DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        if (id<MTLLibrary> l = [mtl newLibraryWithData:lib error:&e]) {
            m_internalLib = l;  // RHI-065: the clear pipelines are made from it when first needed
            MTL4LibraryFunctionDescriptor* fn = [MTL4LibraryFunctionDescriptor new];
            fn.library = l;
            fn.name = @"rhi_translate_draws";
            MTL4ComputePipelineDescriptor* pd = [MTL4ComputePipelineDescriptor new];
            pd.computeFunctionDescriptor = fn;
            pd.label = @"rhi.translateDraws";
            m_translate = [m_compiler newComputePipelineStateWithDescriptor:pd compilerTaskOptions:nil error:&e];
            MTL4LibraryFunctionDescriptor* meshFn = [MTL4LibraryFunctionDescriptor new];
            meshFn.library = l;
            meshFn.name = @"rhi_translate_mesh_draws";
            MTL4ComputePipelineDescriptor* mpd = [MTL4ComputePipelineDescriptor new];
            mpd.computeFunctionDescriptor = meshFn;
            mpd.label = @"rhi.translateMeshDraws";
            m_translateMesh = [m_compiler newComputePipelineStateWithDescriptor:mpd compilerTaskOptions:nil error:&e];
        }
        if (!m_translate && e) std::fprintf(stderr, "rhi metal: %s\n", e.localizedDescription.UTF8String);

        m_timestampFrequency = [mtl queryTimestampFrequency];
        if (m_timestampFrequency) m_caps.features |= uint32_t(Feature::Timestamps);

        m_caps.maxResourceDescriptors = m_resourceSlots;
        m_caps.maxStorageBufferRange = mtl.maxBufferLength;  // a heap entry is the whole buffer's address
        m_caps.features |= uint32_t(Feature::BufferPointers);  // heap entries are addresses already (RHI-034)
        m_caps.maxSamplerDescriptors = kMaxSamplers;
        m_caps.unifiedMemory = mtl.hasUnifiedMemory;
        m_caps.features |= uint32_t(Feature::WaveOps);  // SIMD-groups on every Metal 4 GPU
        // RHI-039 (DR-0021): function constants; a fixed SIMD-group width (the
        // translation kernel's, 32 on every Apple GPU), so a required size
        // equal to it is guaranteed; shared storage is coherent.
        m_caps.features |= uint32_t(Feature::SpecializationConstants) | uint32_t(Feature::SubgroupSizeControl) |
                           uint32_t(Feature::UnifiedLayouts);  // RHI-041: no layouts at all
        m_caps.minSubgroupSize = m_caps.maxSubgroupSize = m_translate ? uint32_t(m_translate.threadExecutionWidth) : 32;
        m_caps.maxSharedMemoryBytes = uint32_t(mtl.maxThreadgroupMemoryLength);
        // RHI-011: triangle fill as lines and depth clamping are on every Apple
        // GPU; conservative rasterisation is not (not claimed).
        m_caps.features |= uint32_t(Feature::Wireframe) | uint32_t(Feature::DepthClamp);
        m_caps.features |= uint32_t(Feature::DualSourceBlend);  // RHI-069: every Apple GPU
        // RHI-068: no Feature::DepthResolve. The M4 Pro's driver resolves a
        // multisampled depth wrongly (unwritten, NaN) when both textures are
        // untracked, as every Metal 4 resource is: 15 to 18 of 20 wrong in
        // plain Metal, 0 of 20 with either texture tracked (2026-10-23). The
        // pass-end code below stays for when a GPU is seen to do it right.
        // RHI-066: no Feature::SamplerReduction. Metal 26 takes a sampler's
        // reductionMode, but the M4 Pro (Apple 9) ignores it: MIN and MAX read
        // the average, in librhi and in plain Metal alike (2026-10-23). Not
        // claimed until a GPU is seen to honour it (gaps.md).
        m_caps.minBufferGranularity = common::kBufferAlignment;  // RHI-040: ranges of shared MTLBuffers
        m_caps.hostCoherent = true;
        m_caps.features |= uint32_t(Feature::ExternalMemory) | uint32_t(Feature::ExternalTimeline);
        // RHI-058 (review MT-04): mesh draws through indirect counts need the
        // translation kernel; without it the feature is not advertised.
        if ([mtl supportsFamily:MTLGPUFamilyMetal3] && m_translateMesh) m_caps.features |= uint32_t(Feature::MeshShaders);
        // RHI-022: ray queries where the GPU traces rays (Apple7+ has it; the
        // device says).
        if ([mtl supportsRaytracing]) m_caps.features |= uint32_t(Feature::RayQuery);
        // 64-bit min/max on buffers and RG32Uint textures: Apple9 (M3, A17 and later).
        m_atomic64 = [mtl supportsFamily:MTLGPUFamilyApple9];
        if (m_atomic64) m_caps.features |= uint32_t(Feature::Atomic64);
    }

    void writeResourceHeap(uint32_t index, uint64_t value) {
        static_cast<uint64_t*>(m_resourceHeap.contents)[index] = value;
    }

    // RHI-039: with specialisation constants, a specialised descriptor whose
    // function constants (Slang: [vk::constant_id(N)] is function_constant(N))
    // take the given values, typed as the function declares them. Ids the
    // function does not declare are ignored, as on Vulkan. `why` says why a
    // nil came back when the bytes loaded but the constants could not apply.
    MTL4FunctionDescriptor* function(const ShaderBytes& s, NSError** e, std::span<const SpecConstant> spec,
                                     Message* why) {
        MTL4LibraryFunctionDescriptor* fn = function(s, e);
        if (!fn) return fn;
        // A function that declares function constants must be specialised
        // even with none given (Metal's validation refuses it otherwise); the
        // shader's defaults then apply (Slang: is_function_constant_defined).
        id<MTLFunction> plain = [fn.library newFunctionWithName:fn.name];
        if (!plain) return fn;  // pipeline creation says why
        NSArray<MTLFunctionConstant*>* declared = plain.functionConstantsDictionary.allValues;
        if (declared.count == 0) return fn;
        MTLFunctionConstantValues* values = [MTLFunctionConstantValues new];
        for (const SpecConstant& c : spec)
            for (MTLFunctionConstant* k in declared) {
                if (k.index != c.id) continue;
                if (k.type == MTLDataTypeBool) {
                    const bool b = c.value != 0;
                    [values setConstantValue:&b type:MTLDataTypeBool atIndex:c.id];
                } else if (k.type == MTLDataTypeUInt || k.type == MTLDataTypeInt || k.type == MTLDataTypeFloat) {
                    [values setConstantValue:&c.value type:k.type atIndex:c.id];
                } else {
                    *why = "a specialisation constant is not 32-bit (bool, int, uint or float); only those are "
                           "portable";
                    return nil;
                }
            }
        MTL4SpecializedFunctionDescriptor* sp = [MTL4SpecializedFunctionDescriptor new];
        sp.functionDescriptor = fn;
        sp.constantValues = values;
        return sp;
    }

    MTL4LibraryFunctionDescriptor* function(const ShaderBytes& s, NSError** e) {
        if (s.code.empty()) return nil;
        auto pkg = common::readMetalPackage(s.code);  // a sized package holds the metallib (RHI-037)
        if (!pkg) return nil;
        dispatch_data_t data = dispatch_data_create(pkg->metallib.data(), pkg->metallib.size(), nullptr,
                                                    DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        id<MTLLibrary> lib = [mtl newLibraryWithData:data error:e];
        if (!lib) {
            if (e && *e) std::fprintf(stderr, "rhi metal: %s\n", (*e).localizedDescription.UTF8String);
            return nil;
        }
        MTL4LibraryFunctionDescriptor* fn = [MTL4LibraryFunctionDescriptor new];
        fn.library = lib;
        fn.name = @(s.entryPoint);
        return fn;
    }

    static std::unexpected<Error> pipelineError(NSError* e) {
        if (e) std::fprintf(stderr, "rhi metal: %s\n", e.localizedDescription.UTF8String);
        return std::unexpected(err(ErrorCode::InvalidArgument, "Metal pipeline creation failed"));
    }

    Result<PipelineHandle> addPipeline(Pipeline p) {
        std::unique_lock lock(m_mutex);
        RawHandle h = m_pipelines.acquire(std::move(p));
        if (h.index == kInvalidIndex) return std::unexpected(err(ErrorCode::OutOfMemory, "pipeline table full"));
        return typed<PipelineHandle>(h);
    }

    // A storage view's slot: the view is kept alive until the GPU is done.
    void releaseSlot(RawHandle v) {
        const Resource* r = m_resources.get(v);
        pushGrave({nil, r ? r->texture : nil, m_submitted, Heap::Resource, v.index});
        m_resources.release(v, m_submitted, m_epochs.stamp());
    }

    void releaseResource(RawHandle h, ResourceKind kind) {
        const Resource* r = m_resources.get(h);
        if (!r || r->kind != kind) return;
        for (RawHandle v : std::vector<RawHandle>(r->storage)) releaseSlot(v);
        r = m_resources.get(h);  // releaseSlot does not reallocate, but be exact
        Grave g{};
        if (r->external) {
            g = {r->residentImport, r->texture, m_submitted, Heap::Resource, h.index};
        } else if (r->kind == ResourceKind::Accel) {  // RHI-022: resident on its own, kept until retired
            g = {r->accel, r->accel, m_submitted, Heap::Resource, h.index};
        } else if (r->kind == ResourceKind::Buffer && !r->bufferPool) {
            // RHI-039: a dedicated (exported or imported) buffer: resident on
            // its own, kept alive until retired. RHI-019a: or one placed in
            // a caller's block, whose heap is the resident one.
            g = {r->callerBlock ? nil : r->buffer, r->buffer, m_submitted, Heap::Resource, h.index};
        } else {  // the memory goes back to its block once retired (RHI-033)
            g = {r->texture, r->texture, m_submitted, Heap::Resource, h.index, r->bufferPool, r->bufferRange,
                 r->heapRange};
        }
        g.callerBlock = r->callerBlock;  // RHI-019a
        pushGrave(std::move(g));
        // The heap entry is left alone: see Grave.
        m_resources.release(h, m_submitted, m_epochs.stamp());
    }

    // Retires what the GPU has finished with. m_mutex held exclusively. Cheap
    // when nothing is retiring, so it runs on every beginCommandList and submit
    // too: a caller that only polls completedValue (a compute program with no
    // swapchain) must not grow the retire lists forever (review 2026-10-13).
    void collect() {
        if (m_graves.empty() && !m_resources.retiringCount() && !m_samplers.retiringCount() &&
            !m_pipelines.retiringCount() && !m_blocks.retiringCount())
            return;
        QueueValues done{};
        for (uint32_t q = 0; q < kQueueTypeCount; ++q) done[q] = completedValue(QueueType(q));
        // Graves first: a grave and its slot retire on the same values, and the
        // entry must be cleared BEFORE the slot is free to be handed out again.
        size_t kept = 0;
        for (Grave& g : m_graves) {
            if (!g.armed) {  // RHI-042: the lists recording at the destroy first
                if (!m_epochs.settled(g.stamp)) {
                    m_graves[kept++] = std::move(g);
                    continue;
                }
                g.after = m_submitted;
                g.armed = true;
            }
            bool free = true;
            for (uint32_t q = 0; q < kQueueTypeCount; ++q) free = free && g.after[q] <= done[q];
            if (free) {
                // A stale index read after retirement reads null, not freed memory.
                if (g.heap == Heap::Resource) writeResourceHeap(g.index, 0);
                if (g.heap == Heap::Sampler) static_cast<uint64_t*>(m_samplerHeap.contents)[g.index] = 0;
                if (g.allocation) {
                    std::lock_guard rlock(m_residencyMutex);
                    [residency removeAllocation:g.allocation];
                    residencyDirty = true;
                }
                if (g.bufferPool) g.bufferPool->free(g.bufferRange);
                if (g.heapRange) m_texturePool->free(g.heapRange);
            } else {
                m_graves[kept++] = std::move(g);
            }
        }
        m_graves.resize(kept);
        m_resources.collect(done, &m_epochs, &m_submitted);
        m_samplers.collect(done, &m_epochs, &m_submitted);
        m_pipelines.collect(done, &m_epochs, &m_submitted);
        m_timestampHeaps.collect(done, &m_epochs, &m_submitted);
        m_queryHeaps.collect(done, &m_epochs, &m_submitted);
        m_blocks.collect(done, &m_epochs, &m_submitted);
    }

    // RHI-042: every destroyed object waits for the lists recording at its
    // destroy (stamped here), then for the GPU. m_mutex held exclusively.
    void pushGrave(Grave g) {
        g.stamp = m_epochs.stamp();
        m_graves.push_back(std::move(g));
    }

    // Threading (RHI-007, rhi.h): m_mutex guards the pools' structure, the
    // graves, the command-list lists and m_submitted. Creation, destruction,
    // submit and retirement take it exclusively; lookups while recording take
    // no lock at all (RHI-036: HandlePool's tags), so recording on many
    // threads shares nothing but read-only cache lines. m_residencyMutex guards
    // the residency set alone, because a recording list grows its upload ring
    // (and so the set) without the device lock. Order: m_mutex, then
    // m_residencyMutex, never the reverse.
    mutable std::shared_mutex m_mutex;
    std::mutex m_residencyMutex;
    // RHI-019a: caller heaps and the pools' emptied blocks removed from the residency set (under
    // m_residencyMutex), kept until the queue commit after that removal's
    // commit (the debug layer reads the set's heaps there), except under Metal
    // shader validation (MTL_SHADER_VALIDATION=1): its heap table reads a heap
    // that was ever used on the GPU at every later commit, after the heap is
    // out of the residency set and no work uses it (found by gpu_metal_shader:
    // a message to a deallocated MTLGPUDebugHeap). There they are kept until
    // the device goes: memory, in a debugging configuration only. m_mutex.
    std::vector<id<MTLAllocation>> m_leavingResidency;
    bool m_shaderValidation = false;
    std::vector<id<MTLAllocation>> m_heapsKept;
    Capabilities m_caps;
    id<MTL4Compiler> m_compiler;
    id<MTLComputePipelineState> m_translate;
    id<MTLComputePipelineState> m_translateMesh;
    // RHI-065: the in-pass clear's library and pipelines (one per pass shape).
    id<MTLLibrary> m_internalLib = nil;
    std::mutex m_clearMutex;
    std::unordered_map<std::string, id<MTLRenderPipelineState>> m_clearPipelines;
    id<MTLDepthStencilState> m_clearDepthWrite = nil, m_clearDepthNone = nil;
    id<MTLBuffer> m_resourceHeap, m_samplerHeap;
    id<MTL4CommandQueue> m_queues[kQueueTypeCount];
    id<MTLSharedEvent> m_events[kQueueTypeCount];
    MTL4CommitFeedbackHandler m_feedback[kQueueTypeCount];
    MTL4CommitOptions* m_commitOptions[kQueueTypeCount];  // m_mutex (submit)
    // RHI-017: commits made and reported, per queue, and the commits made up
    // to each recent timeline value (m_mutex; the last kReportRing values).
    static constexpr size_t kReportRing = 4096;
    uint64_t m_commits[kQueueTypeCount] = {};
    std::atomic<uint64_t> m_reported[kQueueTypeCount] = {};
    std::mutex m_reportWaitMutex;               // with m_reportArrived: waits for reports
    std::condition_variable m_reportArrived;
    // Its own allocation: 96 KB inside the device pushed the fields recording
    // reads onto other pages (pipeline+dispatch +10 ns in the perf gate).
    std::unique_ptr<std::array<std::array<uint64_t, kReportRing>, kQueueTypeCount>> m_commitsAt =
        std::make_unique<std::array<std::array<uint64_t, kReportRing>, kQueueTypeCount>>();
    // RHI-017: the first failed commit's evidence (rhiGetDeviceLostReport).
    mutable std::mutex m_reportMutex;
    std::string m_report;
    LossState m_loss;
    // RHI-019a: before every table holding blocks, so it outlives them.
    common::CallerBlockStats m_callerBlockStats;
    BackendOptions m_options;  // RHI-019c: before the pools, which use its allocator
    uint32_t m_resourceSlots = kMaxResources;  // RHI-057: the bindless table's entries
    std::atomic<uint64_t> m_internal[3] = {};   // RHI-057: librhi's own memory, by MemoryKind
    HandlePool<Resource> m_resources{kMaxResources};
    HandlePool<Sampler> m_samplers{kMaxSamplers};
    HandlePool<Pipeline> m_pipelines{1u << 16};
    HandlePool<TimestampHeap> m_timestampHeaps{1u << 12};
    HandlePool<QueryHeap> m_queryHeaps{1u << 12};  // RHI-020
    HandlePool<CallerHeapRef> m_blocks{1u << 12};  // RHI-019a
    uint64_t m_timestampFrequency = 0;
    bool m_atomic64 = false;  // Feature::Atomic64
    std::vector<Grave> m_graves;
    common::RecordingEpochs m_epochs;  // RHI-042: the lists recording now
    QueueValues m_submitted{};
    std::unique_ptr<BufferPool> m_bufferPools[3];  // by MemoryKind (RHI-033)
    std::atomic<uint64_t> m_alignmentLoss[3] = {};  // RHI-040: per MemoryKind
    std::unique_ptr<HeapPool> m_texturePool;
    std::vector<std::unique_ptr<MetalCommandList>> m_allLists;
    std::vector<MetalCommandList*> m_freeLists;
    std::vector<id<MTL4CommandBuffer>> m_submitScratch;  // RHI-025: submit's, under m_mutex
};

// ---- command list ------------------------------------------------------------

MetalCommandList::MetalCommandList(MetalDevice& dev, id<MTLDevice> mtl) : m_dev(dev), m_mtl(mtl) {
    if (common::injectFailure("list.native")) return;  // RHI-058: valid() is false
    m_allocator = [mtl newCommandAllocator];
    m_cb = [mtl newCommandBuffer];
    MTL4ArgumentTableDescriptor* td = [MTL4ArgumentTableDescriptor new];
    td.maxBufferBindCount = 4;
    td.label = @"rhi.rootTable";
    NSError* e = nil;
    m_table = [mtl newArgumentTableWithDescriptor:td error:&e];
    MTL4ArgumentTableDescriptor* it = [MTL4ArgumentTableDescriptor new];
    it.maxBufferBindCount = 2;
    it.label = @"rhi.internalTable";
    m_internalTable = [mtl newArgumentTableWithDescriptor:it error:&e];
}

void MetalCommandList::begin(QueueType queue) {
    m_queue = queue;
    m_layouts.clear();
    [m_allocator reset];
    [m_cb beginCommandBufferWithAllocator:m_allocator];
    [m_table setAddress:m_dev.resourceHeap().gpuAddress atIndex:kResourceHeapSlot];
    [m_table setAddress:m_dev.samplerHeap().gpuAddress atIndex:kSamplerHeapSlot];
    [m_table setAddress:m_dev.samplerHeap().gpuAddress atIndex:kSamplerCmpSlot];
    m_bound = &kNoPipeline;
    m_hasPipeline = false;
    m_stencilRef = 0;  // RHI-011: zero when a list begins
    std::memset(m_blend, 0, sizeof m_blend);  // RHI-012: list state, zero at begin
    m_index = {};
    std::memset(m_root, 0, sizeof m_root);
    m_rootDirty = true;
    m_renderPending = false;
    m_pendingAfter = m_pendingBefore = 0;
    m_allocationFailed = false;
    m_labelInPass.clear();
    m_passLabels.clear();
    m_openQuery = UINT32_MAX;
    m_ringChunk = 0;
    m_ringOffset = 0;
    m_scratchChunk = 0;
    m_scratchOffset = 0;
    m_icbChunk = 0;
    m_icbUsed = 0;
    m_meshIcbChunk = 0;
    m_meshIcbUsed = 0;
    m_sets.reset();
    m_translated = false;
    m_boundHandle = {};
}

void MetalCommandList::abandon() {
    closeCompute();
    m_renderPending = false;
    closeRender(false);
    [m_cb endCommandBuffer];
}

id<MTL4CommandBuffer> MetalCommandList::finish() {
    closeCompute();
    closeRender(false);  // an unended pass (validation reports it)
    // Labels left open (validation reports it): closed, so Metal's own
    // validation sees balanced groups.
    for (bool inPass : m_labelInPass)
        if (!inPass) [m_cb popDebugGroup];
    m_labelInPass.clear();
    [m_cb endCommandBuffer];
    return m_cb;
}

MTLGPUAddress MetalCommandList::ringAlloc(const void* data, uint64_t size) {
    auto [c, at] = ringReserve(size);
    if (!c) return 0;
    std::memcpy(c->cpu + at, data, size);
    return c->gpu + at;
}

std::pair<const MetalCommandList::RingChunk*, uint64_t> MetalCommandList::ringReserve(uint64_t size) {
    m_ringOffset = (m_ringOffset + kRingAlign - 1) & ~(kRingAlign - 1);
    if (m_ringChunk < m_ring.size() && m_ringOffset + size > kRingChunkBytes) {
        ++m_ringChunk;
        m_ringOffset = 0;
    }
    if (m_ringChunk == m_ring.size()) {
        // RHI-025: cached, not write-combined. The CPU writes 80-byte root
        // blocks here; on Apple silicon's unified memory write-combining made
        // those small stores slower (perf_cpu), and the GPU reads shared
        // memory coherently either way.
        id<MTLBuffer> b = [m_mtl newBufferWithLength:kRingChunkBytes options:MTLResourceStorageModeShared];
        if (!b) {
            m_allocationFailed = true;
            m_dev.failCommandListAllocation();
            return {nullptr, 0};
        }
        b.label = @"rhi.rootRing";
        m_dev.addInternal(MemoryKind::Upload, int64_t(kRingChunkBytes));  // RHI-057: kept with the list
        m_dev.makeResident(b);  // committed at the next submit, before this list runs
        m_ring.push_back({b, static_cast<uint8_t*>(b.contents), b.gpuAddress});
    }
    const RingChunk* c = &m_ring[m_ringChunk];
    const uint64_t at = m_ringOffset;
    m_ringOffset += size;
    return {c, at};
}

void MetalCommandList::flushRootConstants() {
    if (!m_rootDirty) return;
    const MTLGPUAddress root = ringAlloc(m_root, sizeof m_root);
    if (!root) return;
    [m_table setAddress:root atIndex:kRootSlot];
    m_rootDirty = false;
}

void MetalCommandList::applyPendingBarrier(id<MTL4CommandEncoder> enc, bool freshEncoder) {
    if (!m_pendingAfter && !m_pendingBefore) return;
    MTLStages before = m_pendingBefore ? m_pendingBefore : MTLStageAll;
    const MTLStages own = enc == (id<MTL4CommandEncoder>)m_compute
                              ? (MTLStageDispatch | MTLStageBlit | MTLStageAccelerationStructure)
                              : (MTLStageVertex | MTLStageFragment | MTLStageTile | MTLStageObject | MTLStageMesh);
    if (freshEncoder) {
        // Across encoders: the earlier ones may be of any type, so full masks.
        [enc barrierAfterQueueStages:m_pendingAfter beforeStages:before visibilityOptions:MTL4VisibilityOptionDevice];
    } else {
        // Inside an open encoder Metal accepts only that encoder type's
        // stages (an assertion otherwise: found when a barrier from Stage_All
        // was issued between two copies in one compute encoder): this
        // encoder's own earlier work is ordered with an encoder barrier...
        const MTLStages after = m_pendingAfter & own, beforeOwn = before & own;
        if (after && beforeOwn)
            [enc barrierAfterEncoderStages:after beforeEncoderStages:beforeOwn visibilityOptions:MTL4VisibilityOptionDevice];
        // ...and earlier encoders' work (the other stages) with a queue
        // barrier. Dropping it let a copy in an already-open compute encoder
        // read a render target before the pass that wrote it had finished
        // (RHI-030; RHI-048's particles read half-cleared, never-drawn targets).
        if ((m_pendingAfter & ~own) && beforeOwn)
            [enc barrierAfterQueueStages:m_pendingAfter & ~own
                            beforeStages:beforeOwn
                       visibilityOptions:MTL4VisibilityOptionDevice];
    }
    // An encoder barrier can only name this encoder's destination stages.  Do
    // not consume a dependency for a later encoder: the next fresh encoder
    // must lower it as a queue barrier.  Keeping all source stages for that
    // deferred part is conservative and, unlike the old two-mask clear, does
    // not lose render -> compute/copy (or compute -> render) ordering.
    if (freshEncoder || !(before & ~own)) {
        m_pendingAfter = m_pendingBefore = 0;
    } else {
        m_pendingBefore = before & ~own;
    }
}

id<MTL4ComputeCommandEncoder> MetalCommandList::computeEncoder() {
    openCompute();
    return m_compute;
}

void MetalCommandList::openCompute() {
    m_computeWork = true;  // every caller encodes work next (writeTimestamp does not call this)
    bool fresh = m_compute == nil;
    if (fresh) {
        // RHI-024: an encoder comes back autoreleased; without a pool of
        // librhi's own, a caller with none (a plain loop, a worker thread)
        // keeps every one ever made (the soak: 474,000 after 45 s). The
        // pool drops that reference; m_compute keeps the encoder.
        @autoreleasepool {
            m_compute = [m_cb computeCommandEncoder];
        }
        [m_compute setArgumentTable:m_table];
        m_appliedCompute = nil;
    }
    applyPendingBarrier(m_compute, fresh);
}

void MetalCommandList::closeCompute() {
    if (m_compute) {
        [m_compute endEncoding];
        m_compute = nil;
    }
}

void MetalCommandList::barrier(std::span<const Barrier> barriers) {
    // Metal 4 orders by stage only; scope and layout have no Metal meaning.
    for (const Barrier& b : barriers) {
        if (b.aliasing) {  // RHI-019b: layouts only; placement heaps alias freely
            const RawHandle taker = b.buffer.valid() ? raw(b.buffer) : raw(b.texture);
            const common::Placement p = m_dev.placementOf(taker);
            if (p.block) {
                common::takeOver(m_layouts, taker, p, [&](RawHandle h) { return m_dev.placementOf(h); });
                if (b.texture.valid())
                    if (const auto shape = m_dev.textureShape(b.texture)) m_layouts.activate(b.texture.index, *shape);
            }
        }
        m_pendingAfter |= toMtlStages(b.srcStages);
        m_pendingBefore |= toMtlStages(b.dstStages);
    }
    // Inside a render pass the barrier applies to that encoder now.
    if (m_render) applyPendingBarrier(m_render, false);
}

// Metal has no layouts, but a transition still orders the work: what used
// the texture in its old layout before what uses it in the new one (RHI-035).
void MetalCommandList::transition(std::span<const Transition> transitions) {
    for (const Transition& t : transitions) {
        if (!validLayout(t.layout) || !validLayout(t.from)) continue;  // RHI-061
        const auto shape = m_dev.textureShape(t.texture);
        if (!shape) continue;
        const auto& runs = m_layouts.change(t.texture.index, *shape, t.baseMip, t.mipCount, t.baseLayer, t.layerCount,
                                           t.layout, t.from, t.keep);
        const LayoutSync to = layoutSync(t.layout);
        for (const common::LayoutRun& r : runs) {
            const uint32_t from = layoutSync(r.from).stages;
            if (from == Stage_None || to.stages == Stage_None) continue;  // nothing to wait for, or nothing waits
            m_pendingAfter |= toMtlStages(from);
            m_pendingBefore |= toMtlStages(to.stages);
        }
    }
    if (m_render) applyPendingBarrier(m_render, false);
}

void MetalCommandList::setPipeline(PipelineHandle h) {
    m_boundHandle = h;
    const Pipeline* p = m_dev.pipelineRef(h);
    m_hasPipeline = p != nullptr;
    m_bound = p ? p : &kNoPipeline;
}

// RHI-065: Metal has no in-pass clear: a triangle over a viewport set to the
// rectangle, through librhi's own pipeline. The list's own state is marked
// stale, so the next draw sets it all again.
void MetalCommandList::clearAttachment(uint32_t attachment, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                                       const float color[4], float depth, uint8_t stencil) {
    const TextureHandle t = attachment < 8 ? (attachment < m_renderDesc.colorCount ? m_renderDesc.colors[attachment].texture
                                                                                    : TextureHandle{})
                                           : m_renderDesc.depth;
    const Format f = m_inPass && t.valid() ? m_dev.attachmentFormat(t) : Format::Unknown;
    if (clearAttachmentProblem(m_inPass, attachment, f, x, y, width, height, m_renderDesc.width, m_renderDesc.height) ||
        !width || !height || !ensureRender())
        return;  // validation has said why
    MTLPixelFormat colors[8] = {};
    NSUInteger samples = 1;
    const uint32_t count = std::min<uint32_t>(m_renderDesc.colorCount, 8);
    for (uint32_t i = 0; i < count; ++i)
        if (id<MTLTexture> c = m_dev.attachment(m_renderDesc.colors[i].texture)) {
            colors[i] = c.pixelFormat;
            samples = c.sampleCount;
        }
    if (m_renderDesc.depth.valid())
        if (id<MTLTexture> d = m_dev.attachment(m_renderDesc.depth)) samples = d.sampleCount;
    id<MTLRenderPipelineState> ps = m_dev.clearPipeline(colors, count, samples, attachment);
    if (!ps) return;
    struct {
        float color[4];
        float depth;
        float pad[3];
    } params{{color[0], color[1], color[2], color[3]}, depth, {}};
    const MTLGPUAddress at = ringAlloc(&params, sizeof params);
    if (!at) return;
    [m_table setAddress:at atIndex:kRootSlot];
    m_rootDirty = true;  // the next draw binds its root words again
    if (m_appliedRender != ps) {
        [m_render setRenderPipelineState:ps];
        m_appliedRender = ps;
    }
    if (m_renderDesc.depth.valid())
        if (id<MTLDepthStencilState> ds = m_dev.clearDepthState(attachment == 8); m_appliedDepth != ds) {
            [m_render setDepthStencilState:ds];
            m_appliedDepth = ds;
        }
    if (attachment == 8 && m_appliedStencilRef != stencil) {
        [m_render setStencilReferenceValue:stencil];
        m_appliedStencilRef = stencil;
    }
    // Each only where it differs (Metal's validation refuses a state set and
    // then set again before a draw used it, as applyRenderState does).
    if (m_appliedCull != MTLCullModeNone) {
        [m_render setCullMode:MTLCullModeNone];
        m_appliedCull = MTLCullModeNone;
    }
    if (m_appliedFill != MTLTriangleFillModeFill) {
        [m_render setTriangleFillMode:MTLTriangleFillModeFill];
        m_appliedFill = MTLTriangleFillModeFill;
    }
    if (m_appliedClip != MTLDepthClipModeClip) {
        [m_render setDepthClipMode:MTLDepthClipModeClip];
        m_appliedClip = MTLDepthClipModeClip;
    }
    if (m_appliedBias[0] != 0 || m_appliedBias[1] != 0 || m_appliedBias[2] != 0) {
        [m_render setDepthBias:0 slopeScale:0 clamp:0];
        m_appliedBias[0] = m_appliedBias[1] = m_appliedBias[2] = 0;
    }
    if (m_appliedVisMode != MTLVisibilityResultModeDisabled) {  // a clear is no sample an occlusion query counts
        [m_render setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
        m_appliedVisMode = MTLVisibilityResultModeDisabled;
        m_appliedVisOffset = 0;
    }
    [m_render setViewport:MTLViewport{double(x), double(y), double(width), double(height), 0, 1}];
    m_viewportApplied = false;
    [m_render setScissorRect:MTLScissorRect{x, y, width, height}];
    [m_render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    // The scissor is the caller's again, or the whole pass if it set none, at
    // the next draw (set now, a second clear would set it again unused).
    m_scissorApplied = false;
    m_scissorStale = true;
}

void MetalCommandList::applyRenderState() {
    // RHI-020: the visibility mode the open (or just ended) query wants, set
    // only now, before a draw: Metal's validation refuses a mode no draw used.
    const NSUInteger visOffset = m_openQuery == UINT32_MAX ? 0 : NSUInteger(m_openQuery) * 8;
    const MTLVisibilityResultMode visMode = m_openQuery == UINT32_MAX ? MTLVisibilityResultModeDisabled : m_openQueryMode;
    if (visMode != m_appliedVisMode || visOffset != m_appliedVisOffset) {
        [m_render setVisibilityResultMode:visMode offset:visOffset];
        m_appliedVisMode = visMode;
        m_appliedVisOffset = visOffset;
    }
    if (m_bound->render != m_appliedRender) {
        [m_render setRenderPipelineState:m_bound->render];
        m_appliedRender = m_bound->render;
    }
    if (m_bound->cull != m_appliedCull) {
        [m_render setCullMode:m_bound->cull];
        m_appliedCull = m_bound->cull;
    }
    if (m_bound->depth && m_bound->depth != m_appliedDepth) {
        [m_render setDepthStencilState:m_bound->depth];
        m_appliedDepth = m_bound->depth;
    }
    // RHI-011: encoder state on Metal (pipeline state elsewhere).
    if (m_bound->winding != m_appliedWinding) {
        [m_render setFrontFacingWinding:m_bound->winding];
        m_appliedWinding = m_bound->winding;
    }
    if (m_bound->fill != m_appliedFill) {
        [m_render setTriangleFillMode:m_bound->fill];
        m_appliedFill = m_bound->fill;
    }
    if (m_bound->clip != m_appliedClip) {
        [m_render setDepthClipMode:m_bound->clip];
        m_appliedClip = m_bound->clip;
    }
    if (m_bound->bias != m_appliedBias[0] || m_bound->biasSlope != m_appliedBias[1] || m_bound->biasClamp != m_appliedBias[2]) {
        [m_render setDepthBias:m_bound->bias slopeScale:m_bound->biasSlope clamp:m_bound->biasClamp];
        m_appliedBias[0] = m_bound->bias;
        m_appliedBias[1] = m_bound->biasSlope;
        m_appliedBias[2] = m_bound->biasClamp;
    }
    if (m_stencilRef != m_appliedStencilRef) {
        [m_render setStencilReferenceValue:m_stencilRef];
        m_appliedStencilRef = m_stencilRef;
    }
    // RHI-012
    if (!m_viewportApplied) {  // the caller's, or the whole pass
        const MTLViewport v = m_viewportSet ? MTLViewport{m_viewport.x, m_viewport.y, m_viewport.width,
                                                          m_viewport.height, m_viewport.minDepth, m_viewport.maxDepth}
                                            : MTLViewport{0, 0, double(m_renderDesc.width),
                                                          double(m_renderDesc.height), 0, 1};
        [m_render setViewport:v];
        m_viewportApplied = true;
    }
    if (m_scissorSet && !m_scissorApplied) {
        [m_render setScissorRect:m_scissor];
        m_scissorApplied = true;
        m_scissorStale = false;
    } else if (!m_scissorSet && m_scissorStale) {  // RHI-065: after a clear
        [m_render setScissorRect:MTLScissorRect{0, 0, m_renderDesc.width, m_renderDesc.height}];
        m_scissorStale = false;
    }
    if (!m_blendApplied) {
        [m_render setBlendColorRed:m_blend[0] green:m_blend[1] blue:m_blend[2] alpha:m_blend[3]];
        m_blendApplied = true;
    }
}

void MetalCommandList::applyComputeState() {
    if (m_bound->compute != m_appliedCompute) {
        [m_compute setComputePipelineState:m_bound->compute];
        m_appliedCompute = m_bound->compute;
    }
}

void MetalCommandList::setRootConstants(uint32_t firstWord, std::span<const uint32_t> words) {
    for (size_t i = 0; i < words.size() && firstWord + i < kRootConstantWords; ++i) m_root[firstWord + i] = words[i];
    m_rootDirty = true;
}

void MetalCommandList::dispatch(uint32_t x, uint32_t y, uint32_t z) {
    if (!m_hasPipeline || !m_bound->compute) return;
    openCompute();
    __unsafe_unretained id<MTL4ComputeCommandEncoder> enc = m_compute;
    applyComputeState();
    flushRootConstants();
    [enc dispatchThreadgroups:MTLSizeMake(x, y, z) threadsPerThreadgroup:m_bound->threadsPerGroup];
}

void MetalCommandList::dispatchIndirect(BufferHandle args, uint64_t offset) {
    BufferRef b = m_dev.buffer(args);
    if (!m_hasPipeline || !m_bound->compute || !b) return;
    openCompute();
    __unsafe_unretained id<MTL4ComputeCommandEncoder> enc = m_compute;
    applyComputeState();
    flushRootConstants();
    [enc dispatchThreadgroupsWithIndirectBuffer:b.address() + offset
                          threadsPerThreadgroup:m_bound->threadsPerGroup];
}

void MetalCommandList::beginRendering(const RenderingDesc& d) {
    closeCompute();
    closeRender(false);  // a pass left open (validation reports it) still ends cleanly
    m_renderDesc = d;
    m_renderPending = true;
    m_inPass = true;
    m_scissorStale = false;
    m_viewportSet = m_scissorSet = false;  // RHI-012: the whole pass, until set
}

bool MetalCommandList::ensureRender() {
    if (m_renderPending) {
        m_renderPending = false;
        openRender(m_renderDesc, false);
    }
    return m_render != nil;
}

// `resume` reopens a pass that was split for draw translation: every
// attachment loads what the first half stored.
void MetalCommandList::openRender(const RenderingDesc& d, bool resume) {
    // A dead attachment (stale or destroyed handle) would hand the driver a nil
    // texture, which crashes it. Skip the whole pass instead; every draw in it
    // becomes a no-op. The validation device has already said why.
    bool dead = d.depth.valid() && !m_dev.attachment(d.depth);
    for (uint32_t i = 0; i < d.colorCount && i < 8; ++i) dead = dead || !m_dev.attachment(d.colors[i].texture);
    if (dead) {
        std::fprintf(stderr, "rhi metal: beginRendering with a dead attachment; pass skipped\n");
        return;
    }
    MTL4RenderPassDescriptor* rp = [MTL4RenderPassDescriptor new];
    for (uint32_t i = 0; i < d.colorCount && i < 8; ++i) {
        MTLRenderPassColorAttachmentDescriptor* ca = rp.colorAttachments[i];
        ca.texture = m_dev.attachment(d.colors[i].texture);
        ca.loadAction = d.colors[i].clear && !resume ? MTLLoadActionClear : MTLLoadActionLoad;
        // A discarded attachment's action is decided when the pass ends
        // (closeRender): if the pass is split for draw translation, its first
        // half must store whatever the caller asked. A stored one is Store
        // from the start; Metal's validation reads a clear-only pass whose
        // actions are all still Unknown as an encoder with no side effects.
        ca.storeAction = d.colors[i].store ? MTLStoreActionStore : MTLStoreActionUnknown;
        // RHI-013: a resolve is decided when the pass ends too (a split half
        // stores the samples and resolves nothing).
        if (id<MTLTexture> r = m_dev.texture(d.colors[i].resolve)) {
            ca.resolveTexture = r;
            ca.storeAction = MTLStoreActionUnknown;
        }
        const float* c = d.colors[i].clearColor;
        ca.clearColor = MTLClearColorMake(c[0], c[1], c[2], c[3]);
    }
    if (d.depth.valid()) {
        rp.depthAttachment.texture = m_dev.attachment(d.depth);
        rp.depthAttachment.loadAction = d.clearDepth && !resume ? MTLLoadActionClear : MTLLoadActionLoad;
        rp.depthAttachment.storeAction = d.storeDepth ? MTLStoreActionStore : MTLStoreActionUnknown;
        rp.depthAttachment.clearDepth = d.clearDepthValue;
        // RHI-068: decided when the pass ends, as a colour resolve is.
        if (id<MTLTexture> r = d.depthResolveMode != RenderingDesc::DepthResolve::None ? m_dev.texture(d.depthResolve) : nil) {
            rp.depthAttachment.resolveTexture = r;
            rp.depthAttachment.depthResolveFilter = d.depthResolveMode == RenderingDesc::DepthResolve::Min
                                                        ? MTLMultisampleDepthResolveFilterMin
                                                        : MTLMultisampleDepthResolveFilterMax;
            rp.depthAttachment.storeAction = MTLStoreActionUnknown;
        }
        // RHI-011: a depth-stencil texture's stencil follows its depth: the
        // same load and store, cleared to 0 (as on D3D12 and Vulkan).
        id<MTLTexture> dt = rp.depthAttachment.texture;
        if (dt.pixelFormat == MTLPixelFormatDepth32Float_Stencil8) {  // D24S8 is refused on Apple GPUs
            rp.stencilAttachment.texture = dt;
            rp.stencilAttachment.loadAction = rp.depthAttachment.loadAction;
            rp.stencilAttachment.storeAction = rp.depthAttachment.storeAction;
            rp.stencilAttachment.clearStencil = 0;
        }
    }
    // A pass with no attachments (e.g. one that only writes storage, like a
    // visibility buffer) rasterizes at the sample count Metal is told.
    // RHI-013: or the attachments' sample count, which a pipeline must match.
    NSUInteger samples = 1;
    for (uint32_t i = 0; i < d.colorCount && i < 8; ++i)
        if (id<MTLTexture> t = rp.colorAttachments[i].texture) samples = t.sampleCount;
    if (id<MTLTexture> t = rp.depthAttachment.texture) samples = t.sampleCount;
    rp.defaultRasterSampleCount = samples;
    rp.renderTargetWidth = d.width;
    rp.renderTargetHeight = d.height;
    // RHI-020: the pass's occlusion queries, accumulated (a split pass's two
    // halves add up; each query's slot was zeroed when it began).
    if (id<MTLBuffer> vis = m_dev.queryHeap(d.occlusionQueries).buffer) {
        rp.visibilityResultBuffer = vis;
        rp.visibilityResultType = MTLVisibilityResultTypeAccumulate;
    }
    @autoreleasepool {  // RHI-024: see openCompute
        m_render = [m_cb renderCommandEncoderWithDescriptor:rp];
    }
    m_appliedVisMode = MTLVisibilityResultModeDisabled;  // a new encoder: set again at its first draw
    m_appliedVisOffset = 0;
    for (NSString* label : m_passLabels) [m_render pushDebugGroup:label];  // RHI-016: a resumed pass's labels
    [m_render setArgumentTable:m_table
                      atStages:MTLRenderStageVertex | MTLRenderStageFragment | MTLRenderStageObject |
                               MTLRenderStageMesh];
    // The viewport (the whole pass unless set) is applied at the first draw
    // (applyRenderState): set here and replaced before a draw, Metal's API
    // validation reports the first as unused (RHI-012).
    applyPendingBarrier(m_render, true);
    // A pass split around a draw translation resumes in a new encoder on the
    // same attachments, and Metal 4 orders nothing between encoders on its
    // own: without this the first half's attachment stores (its clear, its
    // draws) could land after the second half drew, erasing what it drew.
    // Found under GPU load: testIndirectAfterDrawHeap lost its indirect
    // triangle 9 runs in 20 while the soak ran (RHI-024).
    if (resume)
        [m_render barrierAfterQueueStages:MTLStageFragment
                             beforeStages:MTLStageFragment
                        visibilityOptions:MTL4VisibilityOptionDevice];
    // Draws translated since the last pass opened (RHI-038): their indirect
    // command buffers and ranges were written by a dispatch.
    if (m_translated) {
        [m_render barrierAfterQueueStages:MTLStageDispatch
                             beforeStages:MTLStageVertex | MTLStageObject | MTLStageMesh | MTLStageFragment
                        visibilityOptions:MTL4VisibilityOptionDevice];
        m_translated = false;
    }
    static const bool trace = [] {
        const char* e = std::getenv("RHI_METAL_TRACE_PASSES");
        return e && *e == '1';
    }();
    if (trace)  // a test counts passes and splits (RHI-038)
        std::fprintf(stderr, resume ? "rhi metal: render pass resumed (split for a draw translation)\n"
                                    : "rhi metal: render pass opened\n");
    // A fresh encoder has no pipeline; whatever is bound is applied lazily at
    // the first draw (applyRenderState), so a pass that sets a new pipeline
    // before drawing never leaves an unused set behind.
    m_appliedRender = nil;
    m_appliedDepth = nil;
    m_appliedCull = MTLCullModeNone;
    // RHI-011: a new encoder (a new pass, or one resumed after a split) has
    // Metal's defaults; applyRenderState sets what differs before a draw.
    m_appliedWinding = MTLWindingClockwise;
    m_appliedFill = MTLTriangleFillModeFill;
    m_appliedClip = MTLDepthClipModeClip;
    m_appliedBias[0] = m_appliedBias[1] = m_appliedBias[2] = 0;
    m_appliedStencilRef = 0;
    // RHI-012: a new encoder (a resumed one too) has the whole-pass viewport
    // and scissor and a zero blend colour; what was set is applied again.
    m_viewportApplied = m_scissorApplied = false;
    m_blendApplied = m_blend[0] == 0 && m_blend[1] == 0 && m_blend[2] == 0 && m_blend[3] == 0;
}

// Ends the open pass. `split`: it resumes after a draw translation, so every
// attachment is stored; otherwise the caller's store choice applies.
void MetalCommandList::closeRender(bool split) {
    if (!m_render) return;
    // Only attachments opened as Unknown (the discarded ones) can be set now.
    for (uint32_t i = 0; i < m_renderDesc.colorCount && i < 8; ++i) {
        const ColorAttachment& c = m_renderDesc.colors[i];
        if (c.resolve.valid() && m_dev.texture(c.resolve))  // RHI-013
            [m_render setColorStoreAction:split       ? MTLStoreActionStore
                                          : c.store ? MTLStoreActionStoreAndMultisampleResolve
                                                    : MTLStoreActionMultisampleResolve
                                  atIndex:i];
        else if (!c.store)
            [m_render setColorStoreAction:split ? MTLStoreActionStore : MTLStoreActionDontCare atIndex:i];
    }
    const bool depthResolve = m_renderDesc.depth.valid() && m_renderDesc.depthResolveMode != RenderingDesc::DepthResolve::None &&
                              m_dev.texture(m_renderDesc.depthResolve);  // RHI-068
    if (depthResolve)
        [m_render setDepthStoreAction:split                     ? MTLStoreActionStore
                                      : m_renderDesc.storeDepth ? MTLStoreActionStoreAndMultisampleResolve
                                                                : MTLStoreActionMultisampleResolve];
    else if (m_renderDesc.depth.valid() && !m_renderDesc.storeDepth)
        [m_render setDepthStoreAction:split ? MTLStoreActionStore : MTLStoreActionDontCare];
    // RHI-016: an encoder ends with its debug groups closed; a split pass's
    // second half pushes them again (openRender).
    for (size_t i = 0; i < m_passLabels.size(); ++i) [m_render popDebugGroup];
    if (!split) m_passLabels.clear();
    [m_render endEncoding];
    m_render = nil;
}

void MetalCommandList::endRendering() {
    // A pass that was never used still clears and stores its attachments; one
    // with none has nothing to do.
    if (m_renderPending && (m_renderDesc.colorCount || m_renderDesc.depth.valid())) ensureRender();
    m_renderPending = false;
    m_inPass = false;
    closeRender(false);
}

void MetalCommandList::setDrawRoot(uint32_t drawId, uint32_t baseVertex, uint32_t baseInstance) {
    if (m_root[kDrawIdRootWord] != drawId || m_root[kBackendRootWord] != baseVertex ||
        m_root[kBackendRootWord + 1] != baseInstance) {
        m_root[kDrawIdRootWord] = drawId;
        m_root[kBackendRootWord] = baseVertex;
        m_root[kBackendRootWord + 1] = baseInstance;
        m_rootDirty = true;
    }
    flushRootConstants();
}

void MetalCommandList::drawInstanced(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex,
                                     uint32_t firstInstance, uint32_t drawId) {
    if (!m_hasPipeline || !m_bound->render || m_bound->mesh || !ensureRender()) return;
    applyRenderState();
    // The draw's bases go to the shader in root words 16-17 (DR-0024), and
    // Metal draws from 0: then [[vertex_id]] and [[instance_id]] are local
    // whatever Slang subtracts, and rhi_vertexIndex() adds the base.
    setDrawRoot(drawId, firstVertex, firstInstance);
    [m_render drawPrimitives:m_bound->primitive
                 vertexStart:0
                 vertexCount:vertexCount
               instanceCount:instanceCount];
}

// RHI-012: from the bound index buffer, bases through root words 16-17.
void MetalCommandList::drawIndexed(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex,
                                   int32_t vertexOffset, uint32_t firstInstance, uint32_t drawId) {
    if (!m_hasPipeline || !m_bound->render || m_bound->mesh) return;
    const BufferRef ib = m_dev.buffer(m_index);
    if (!ib || !ensureRender()) return;
    applyRenderState();
    setDrawRoot(drawId, uint32_t(vertexOffset), firstInstance);
    const uint64_t size = m_indexType == IndexType::Uint16 ? 2 : 4;
    [m_render drawIndexedPrimitives:m_bound->primitive
                         indexCount:indexCount
                          indexType:m_indexType == IndexType::Uint16 ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32
                        indexBuffer:ib.address() + m_indexOffset + firstIndex * size
                  indexBufferLength:indexCount * size
                      instanceCount:instanceCount];
}

// RHI-012: as the count calls, prepare and execute in one, with a constant count.
void MetalCommandList::drawIndirect(BufferHandle args, uint64_t argsOffset, uint32_t drawCount) {
    if ((!m_render && !m_renderPending) || !m_hasPipeline || m_bound->mesh || !drawCount) return;
    executeIndirect(prepareIndirect({.kind = IndirectKind::Draw, .pipeline = m_boundHandle, .args = args,
                                     .argsOffset = argsOffset, .maxDraws = drawCount}));
}
void MetalCommandList::drawIndexedIndirect(BufferHandle args, uint64_t argsOffset, uint32_t drawCount) {
    if ((!m_render && !m_renderPending) || !m_hasPipeline || m_bound->mesh || !drawCount) return;
    executeIndirect(prepareIndirect({.kind = IndirectKind::DrawIndexed, .pipeline = m_boundHandle,
                                     .indexBuffer = m_index, .args = args, .argsOffset = argsOffset,
                                     .maxDraws = drawCount, .indexOffset = m_indexOffset, .indexType = m_indexType}));
}

MTLGPUAddress MetalCommandList::scratchAlloc(uint64_t size) {
    m_scratchOffset = (m_scratchOffset + kRingAlign - 1) & ~(kRingAlign - 1);
    while (m_scratchChunk < m_scratch.size() &&
           m_scratchOffset + size > m_scratch[m_scratchChunk].length) {
        ++m_scratchChunk;
        m_scratchOffset = 0;
    }
    if (m_scratchChunk == m_scratch.size()) {
        uint64_t bytes = size > kScratchChunkBytes ? size : kScratchChunkBytes;
        id<MTLBuffer> b = [m_mtl newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
        if (!b) {
            m_allocationFailed = true;
            m_dev.failCommandListAllocation();
            return 0;
        }
        b.label = @"rhi.drawScratch";
        m_dev.addInternal(MemoryKind::DeviceLocal, int64_t(bytes));  // RHI-057: kept with the list
        m_dev.makeResident(b);
        m_scratch.push_back(b);
    }
    MTLGPUAddress a = m_scratch[m_scratchChunk].gpuAddress + m_scratchOffset;
    m_scratchOffset += size;
    return a;
}

id<MTLIndirectCommandBuffer> MetalCommandList::icbAlloc(uint32_t commands, uint32_t* base, bool mesh) {
    std::vector<IcbChunk>& icbs = mesh ? m_meshIcbs : m_icbs;
    size_t& chunk = mesh ? m_meshIcbChunk : m_icbChunk;
    uint32_t& used = mesh ? m_meshIcbUsed : m_icbUsed;
    while (chunk < icbs.size() && used + commands > icbs[chunk].capacity) {
        ++chunk;
        used = 0;
    }
    if (chunk == icbs.size()) {
        MTLIndirectCommandBufferDescriptor* d = [MTLIndirectCommandBufferDescriptor new];
        d.commandTypes = mesh ? MTLIndirectCommandTypeDrawMeshThreadgroups : MTLIndirectCommandTypeDrawIndexed;
        d.inheritPipelineState = YES;
        d.inheritDepthStencilState = YES;
        d.inheritCullMode = YES;
        d.inheritBuffers = NO;  // each command binds the fixed layout itself
        d.maxVertexBufferBindCount = mesh ? 0 : 4;  // RHI-066: + the comparison-sampler view
        d.maxFragmentBufferBindCount = 4;
        if (mesh) d.maxObjectBufferBindCount = d.maxMeshBufferBindCount = 4;
        uint32_t capacity = commands > kIcbChunkCommands ? commands : kIcbChunkCommands;
        id<MTLIndirectCommandBuffer> icb = [m_mtl newIndirectCommandBufferWithDescriptor:d
                                                                         maxCommandCount:capacity
                                                                                 options:MTLResourceStorageModePrivate];
        if (!icb) {
            m_allocationFailed = true;
            m_dev.failCommandListAllocation();
            return nil;
        }
        icb.label = mesh ? @"rhi.meshDrawTranslation" : @"rhi.drawTranslation";
        m_dev.makeResident(icb);
        icbs.push_back({icb, capacity});
    }
    *base = used;
    used += commands;
    return icbs[chunk].icb;
}

// Metal has no count-buffer draw (open decision 9). An internal dispatch
// turns the records into indirect command buffer draws plus a GPU-written
// execution range, which a render pass then executes; the count never returns
// to the CPU. prepareIndirect runs that dispatch outside the pass (RHI-038,
// DR-0020). The one-step calls run it inside, so the pass is split: its first
// half is stored, and it resumes (loading what was stored) after the dispatch.
// That costs a store and a load of every attachment on a tile-based GPU.
//
// Known (2026-10-13, this Mac): under Metal SHADER validation
// (MTL_SHADER_VALIDATION=1) the GPU-encoded commands do not execute, although
// the kernel writes them correctly; API validation is fine. So the validated
// GPU test lane skips this path rather than reporting a false failure.
//
// Encodes the translation in an encoder of its own; no other may be open.
// The root constants are copied into every draw's root block now.
bool MetalCommandList::translate(const IndirectDesc& d, PreparedDraws& out) {
    Pipeline pl;
    const bool mesh = d.kind == IndirectKind::DrawMesh;
    const bool indexed = d.kind == IndirectKind::DrawIndexed;
    BufferRef ab = m_dev.buffer(d.args), cb = m_dev.buffer(d.count), ib = m_dev.buffer(d.indexBuffer);
    // RHI-012: no count buffer means maxDraws draws.
    if (!m_dev.pipeline(d.pipeline, pl) || !pl.render || pl.mesh != mesh || !ab || (d.count.valid() && !cb) ||
        (indexed && !ib) || d.maxDraws == 0)
        return false;
    const MTLGPUAddress countAddress = cb ? cb.address() + d.countOffset : ringAlloc(&d.maxDraws, sizeof d.maxDraws);
    if (!countAddress) return false;
    uint32_t base = 0;
    id<MTLIndirectCommandBuffer> icb = icbAlloc(d.maxDraws, &base, mesh);
    const MTLGPUAddress range = scratchAlloc(64 + uint64_t(d.maxDraws) * sizeof m_root);
    if (!icb || !range) return false;
    MTLGPUAddress params;
    if (mesh) {
        static_assert(sizeof(MeshTranslateParams) == 160);  // internal.metal's layout
        MeshTranslateParams p{};
        p.records = ab.address() + d.argsOffset;
        p.count = countAddress;
        p.range = range;
        p.roots = range + 64;
        p.resourceHeap = m_dev.resourceHeap().gpuAddress;
        p.samplerHeap = m_dev.samplerHeap().gpuAddress;
        p.maxDraws = d.maxDraws;
        p.icbBase = base;
        const MTLSize o = pl.objectThreads, m = pl.meshThreads;
        const uint32_t ot[3] = {uint32_t(o.width), uint32_t(o.height), uint32_t(o.depth)};
        const uint32_t mt[3] = {uint32_t(m.width), uint32_t(m.height), uint32_t(m.depth)};
        std::memcpy(p.objectThreads, ot, sizeof ot);
        std::memcpy(p.meshThreads, mt, sizeof mt);
        std::memcpy(p.root, m_root, sizeof m_root);
        params = ringAlloc(&p, sizeof p);
    } else {
        static_assert(sizeof(TranslateParams) == 152);  // internal.metal's layout
        TranslateParams p{};
        p.records = ab.address() + d.argsOffset;
        p.count = countAddress;
        p.indices = indexed ? ib.address() + d.indexOffset : 0;
        // RHI-012: 0 indexed (uint32), 1 indexed (uint16), 2 not indexed.
        p.mode = !indexed ? 2u : d.indexType == IndexType::Uint16 ? 1u : 0u;
        p.range = range;
        p.roots = range + 64;
        p.resourceHeap = m_dev.resourceHeap().gpuAddress;
        p.samplerHeap = m_dev.samplerHeap().gpuAddress;
        p.maxDraws = d.maxDraws;
        p.icbBase = base;
        std::memcpy(p.root, m_root, sizeof m_root);
        p.primitive = uint32_t(pl.primitive);
        params = ringAlloc(&p, sizeof p);
    }
    if (m_allocationFailed || !params) return false;
    uint64_t icbId = bitsOf(icb.gpuResourceID);
    const MTLGPUAddress icbIdAddress = ringAlloc(&icbId, sizeof icbId);
    if (!icbIdAddress) return false;
    [m_internalTable setAddress:params atIndex:0];
    [m_internalTable setAddress:icbIdAddress atIndex:1];

    // Translation really reads the records as a dispatch.  It must consume a
    // caller's pending barrier here, rather than leave (for example) a
    // fragment -> indirect dependency until the render encoder opens later.
    id<MTL4ComputeCommandEncoder> enc;
    @autoreleasepool {  // RHI-024: see openCompute
        enc = [m_cb computeCommandEncoder];
    }
    applyPendingBarrier(enc, true);
    // The records and count were written by earlier work (a cull dispatch, a
    // copy); the translation must not start before it.
    [enc barrierAfterQueueStages:MTLStageDispatch | MTLStageBlit
                    beforeStages:MTLStageDispatch
               visibilityOptions:MTL4VisibilityOptionDevice];
    [enc setArgumentTable:m_internalTable];
    [enc setComputePipelineState:mesh ? m_dev.translateMeshPipeline() : m_dev.translatePipeline()];
    [enc dispatchThreads:MTLSizeMake(d.maxDraws, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [enc endEncoding];
    m_translated = true;
    out = {icb, range, d.pipeline};
    return true;
}

IndirectSet MetalCommandList::prepareIndirect(const IndirectDesc& d) {
    // Inside an open pass (validation reports it; the one-step calls do it)
    // the pass is split around the translation.
    const bool split = m_render != nil;
    if (split) closeRender(true);
    closeCompute();
    PreparedDraws out{};
    const bool ok = translate(d, out);
    // The translation's compute encoder ends before the pass resumes: a
    // Metal 4 command buffer has one encoder open at a time, and resuming
    // with it open lost the draws (found by RHI-048: a label inside the pass
    // had opened the encoder, so a one-step indirect draw split it).
    if (split) {
        closeCompute();
        openRender(m_renderDesc, true);
    }
    return ok ? m_sets.add(out) : IndirectSet{};
}

void MetalCommandList::executeIndirect(IndirectSet s) {
    const PreparedDraws* p = m_sets.find(s);
    if (!p) return;
    setPipeline(p->pipeline);
    if (!m_hasPipeline || !ensureRender()) return;
    applyRenderState();  // the indirect commands inherit the encoder's pipeline
    [m_render executeCommandsInBuffer:p->icb indirectBuffer:p->range];
}

void MetalCommandList::drawIndexedIndirectCount(BufferHandle indexBuffer, BufferHandle args, uint64_t argsOffset,
                                                BufferHandle count, uint64_t countOffset, uint32_t maxDraws) {
    if ((!m_render && !m_renderPending) || !m_hasPipeline || m_bound->mesh) return;
    executeIndirect(prepareIndirect({.kind = IndirectKind::DrawIndexed, .pipeline = m_boundHandle,
                                     .indexBuffer = indexBuffer, .args = args, .argsOffset = argsOffset,
                                     .count = count, .countOffset = countOffset, .maxDraws = maxDraws}));
}

void MetalCommandList::drawMeshTasks(uint32_t x, uint32_t y, uint32_t z, uint32_t drawId) {
    if (!m_hasPipeline || !m_bound->render || !m_bound->mesh || !ensureRender()) return;
    applyRenderState();
    if (m_root[kDrawIdRootWord] != drawId) {
        m_root[kDrawIdRootWord] = drawId;
        m_rootDirty = true;
    }
    flushRootConstants();
    [m_render drawMeshThreadgroups:MTLSizeMake(x, y, z)
        threadsPerObjectThreadgroup:m_bound->objectThreads
          threadsPerMeshThreadgroup:m_bound->meshThreads];
}

// As drawIndexedIndirectCount: prepare and execute in one, inside the pass.
void MetalCommandList::drawMeshTasksIndirectCount(BufferHandle args, uint64_t argsOffset, BufferHandle count,
                                                  uint64_t countOffset, uint32_t maxDraws) {
    if ((!m_render && !m_renderPending) || !m_hasPipeline || !m_bound->mesh) return;
    executeIndirect(prepareIndirect({.kind = IndirectKind::DrawMesh, .pipeline = m_boundHandle, .args = args,
                                     .argsOffset = argsOffset, .count = count, .countOffset = countOffset,
                                     .maxDraws = maxDraws}));
}

// Where the timestamp lands depends on what is open: inside a render pass,
// after its fragment work so far; inside compute, after the dispatches so far
// (both Precise: Metal may split the encoder for it); otherwise between
// encoders, on the command buffer itself (RHI-006, design-api.md §4.6e).
// RHI-022: a build or a refit on the compute encoder, after the caller's
// pending barrier (openCompute applies it).
void MetalCommandList::buildAccelStruct(const AccelBuildDesc& d) {
    @autoreleasepool {
        id<MTLAccelerationStructure> dst = m_dev.accel(d.dst);
        const BufferRef s = m_dev.buffer(d.scratch);
        if (!dst || !s || d.scratchOffset > s.size || d.scratchOffset % 256) return;  // validation reports
        id<MTLAccelerationStructure> src = d.src.valid() ? m_dev.accel(d.src) : nil;
        if (d.src.valid() && !src) return;
        Message why;
        MTL4AccelerationStructureDescriptor* desc = m_dev.accelDescriptor(d.inputs, why);
        if (!desc) return;
        openCompute();
        const MTL4BufferRange scratch{s.address() + d.scratchOffset, s.size - d.scratchOffset};
        if (src)
            [m_compute refitAccelerationStructure:src descriptor:desc destination:dst scratchBuffer:scratch];
        else
            [m_compute buildAccelerationStructure:dst descriptor:desc scratchBuffer:scratch];
    }
}

void MetalCommandList::writeTimestamp(TimestampHeapHandle h, uint32_t index) {
    id<MTL4CounterHeap> heap = m_dev.timestampHeap(h);
    if (!heap || !m_dev.timestampFrequency()) return;  // no feature: records nothing
    if (m_renderPending) ensureRender();  // a timestamp inside a pass is in the pass
    if (m_render)
        [m_render writeTimestampWithGranularity:MTL4TimestampGranularityPrecise
                                     afterStage:MTLRenderStageFragment
                                       intoHeap:heap
                                        atIndex:index];
    else if (m_compute && m_computeWork) {
        [m_compute writeTimestampWithGranularity:MTL4TimestampGranularityPrecise intoHeap:heap atIndex:index];
        m_computeWork = false;
    } else {
        // RHI-055: a precise stamp in an encoder with no work since its last
        // stamp reads 0 (two sections back to back): between encoders instead.
        closeCompute();
        [m_cb writeTimestampIntoHeap:heap atIndex:index];
    }
}

// ---- queries (RHI-020) ----------------------------------------------------------
void MetalCommandList::beginQuery(QueryHeapHandle heap, uint32_t index) {
    const QueryHeap q = m_dev.queryHeap(heap);
    if (!q.buffer || index >= q.count || q.type == QueryType::PipelineStatistics) return;
    // Zeroed now, on the CPU: the GPU accumulates into it (a query is not
    // reused until its last use has completed: rhi.h).
    static_cast<uint64_t*>(q.buffer.contents)[index] = 0;
    m_openQuery = index;  // applied at the next draw (applyRenderState)
    m_openQueryMode = q.type == QueryType::OcclusionBinary ? MTLVisibilityResultModeBoolean : MTLVisibilityResultModeCounting;
}

void MetalCommandList::endQuery(QueryHeapHandle, uint32_t) { m_openQuery = UINT32_MAX; }

void MetalCommandList::resolveQueries(QueryHeapHandle heap, uint32_t first, uint32_t count, BufferHandle dst,
                                      uint64_t offset) {
    const QueryHeap q = m_dev.queryHeap(heap);
    BufferRef d = m_dev.buffer(dst);
    if (!q.buffer || !d || !rangeInside(first, count, q.count) || bufferRangeProblem(d.size, offset, uint64_t(count) * 8))
        return;
    if (count == 0) return;
    // Metal writes visibility results as the render encoder ends; the caller
    // cannot name that stage, so the copy is ordered after every render stage
    // here (found in CI: the copy read 0 on the M4 Pro).
    m_pendingAfter |= MTLStageVertex | MTLStageFragment | MTLStageTile;
    if (!m_pendingBefore) m_pendingBefore = MTLStageBlit;
    else m_pendingBefore |= MTLStageBlit;
    closeCompute();  // a fresh encoder takes the barrier across encoders
    [computeEncoder() copyFromBuffer:q.buffer
                        sourceOffset:uint64_t(first) * 8
                            toBuffer:d.buffer
                   destinationOffset:d.offset + offset
                                size:uint64_t(count) * 8];
}

// ---- debug labels (RHI-016) --------------------------------------------------
// Inside a pass, on the render encoder; outside, on the command buffer, with
// any compute encoder ended first (a command buffer's debug group may not
// span an open encoder).
void MetalCommandList::beginLabel(const char* name, const float*) {
    NSString* s = @(name ? name : "");
    const bool inPass = m_renderPending || m_render;
    m_labelInPass.push_back(inPass);
    if (inPass) {
        // Pushed now if the pass's encoder is open, else when it opens
        // (openRender pushes m_passLabels): a label never opens the encoder
        // itself, which would make a following one-step indirect draw split
        // the pass (RHI-048: its draws were lost; RHI-030).
        m_passLabels.push_back(s);
        if (m_render) [m_render pushDebugGroup:s];
    } else {
        closeCompute();
        [m_cb pushDebugGroup:s];
    }
}

void MetalCommandList::endLabel() {
    if (m_labelInPass.empty()) return;  // validation reported it
    const bool inPass = m_labelInPass.back();
    m_labelInPass.pop_back();
    if (inPass) {
        if (m_passLabels.empty()) return;
        m_passLabels.pop_back();
        if (m_render) [m_render popDebugGroup];
    } else {
        closeCompute();
        [m_cb popDebugGroup];
    }
}

void MetalCommandList::insertLabel(const char* name, const float*) {
    NSString* s = @(name ? name : "");
    if (m_render) [m_render insertDebugSignpost:s];
    else if (m_renderPending) {}  // before the pass's first command: nowhere to put it, and opening the encoder would split it
    else if (m_compute) [m_compute insertDebugSignpost:s];
    else {  // between encoders: an empty group stands for the marker
        [m_cb pushDebugGroup:s];
        [m_cb popDebugGroup];
    }
}

void MetalCommandList::copyBuffer(BufferHandle dst, uint64_t dstOffset, BufferHandle src, uint64_t srcOffset,
                                  uint64_t size) {
    BufferRef d = m_dev.buffer(dst), s = m_dev.buffer(src);
    if (!d || !s) return;
    if (bufferRangeProblem(d.size, dstOffset, size) || bufferRangeProblem(s.size, srcOffset, size)) return;  // RHI-059
    [computeEncoder() copyFromBuffer:s.buffer
                        sourceOffset:s.offset + srcOffset
                            toBuffer:d.buffer
                   destinationOffset:d.offset + dstOffset
                                size:size];
}

bool MetalCommandList::resolve(TextureHandle h, id<MTLTexture> t, const TextureRegion& r, TextureRegion& out) {
    return !regionProblem(m_dev.textureFormat(h), uint32_t(t.width), uint32_t(t.height), uint32_t(t.mipmapLevelCount),
                          uint32_t(t.textureType == MTLTextureTypeCube ? 6 : t.arrayLength), r, out,
                          t.textureType == MTLTextureType3D ? uint32_t(t.depth) : 1u);
}

// The bytes one image of a region spans: Metal's bytesPerImage (a cube's
// six faces are slices, as an array's layers are).
static NSUInteger imageBytes(Format f, uint32_t rowPitch, uint32_t height) {
    const uint32_t bh = std::max<uint32_t>(formatInfo(f).blockHeight, 1);  // 0 for an unknown (swapchain) format
    return NSUInteger(rowPitch) * ((height + bh - 1) / bh);
}

void MetalCommandList::copyBufferToTexture(TextureHandle dst, const TextureRegion& wanted, BufferHandle src,
                                           uint64_t srcOffset, uint32_t rowPitch) {
    id<MTLTexture> t = m_dev.texture(dst);
    BufferRef b = m_dev.buffer(src);
    TextureRegion r;
    if (!t || !b || !resolve(dst, t, wanted, r)) return;
    if (textureCopyProblem(m_dev.textureFormat(dst), r.width, r.height, rowPitch, srcOffset, b.size, r.depth,
                           r.layerCount))
        return;  // RHI-059
    // ABI 0.36: a box of slices in one call; layers one call each, a layer's
    // images apart in the buffer.
    const NSUInteger image = imageBytes(m_dev.textureFormat(dst), rowPitch, r.height);
    for (uint32_t l = 0; l < r.layerCount; ++l)
        [computeEncoder() copyFromBuffer:b.buffer
                            sourceOffset:b.offset + srcOffset + NSUInteger(l) * image * r.depth
                       sourceBytesPerRow:rowPitch
                     sourceBytesPerImage:image
                              sourceSize:MTLSizeMake(r.width, r.height, r.depth)
                               toTexture:t
                        destinationSlice:r.layer + l
                        destinationLevel:r.mip
                       destinationOrigin:MTLOriginMake(r.x, r.y, r.z)];
}

void MetalCommandList::copyTextureToBuffer(BufferHandle dst, uint64_t dstOffset, uint32_t rowPitch,
                                           TextureHandle src, const TextureRegion& wanted) {
    id<MTLTexture> t = m_dev.texture(src);
    BufferRef b = m_dev.buffer(dst);
    TextureRegion r;
    if (!t || !b || !resolve(src, t, wanted, r)) return;
    if (textureCopyProblem(m_dev.textureFormat(src), r.width, r.height, rowPitch, dstOffset, b.size, r.depth,
                           r.layerCount))
        return;  // RHI-059
    const NSUInteger image = imageBytes(m_dev.textureFormat(src), rowPitch, r.height);
    for (uint32_t l = 0; l < r.layerCount; ++l)
        [computeEncoder() copyFromTexture:t
                              sourceSlice:r.layer + l
                              sourceLevel:r.mip
                             sourceOrigin:MTLOriginMake(r.x, r.y, r.z)
                               sourceSize:MTLSizeMake(r.width, r.height, r.depth)
                                 toBuffer:b.buffer
                        destinationOffset:b.offset + dstOffset + NSUInteger(l) * image * r.depth
                   destinationBytesPerRow:rowPitch
                 destinationBytesPerImage:image];
}

void MetalCommandList::copyTexture(TextureHandle dst, const TextureRegion& dstAt, TextureHandle src,
                                   const TextureRegion& srcRegion) {
    id<MTLTexture> d = m_dev.texture(dst), s = m_dev.texture(src);
    TextureRegion sr, dr;
    if (!d || !s || m_dev.textureFormat(dst) != m_dev.textureFormat(src) || !resolve(src, s, srcRegion, sr)) return;
    TextureRegion at = dstAt;
    at.width = sr.width;
    at.height = sr.height;
    at.depth = sr.depth;
    at.layerCount = sr.layerCount;
    if (!resolve(dst, d, at, dr)) return;
    for (uint32_t l = 0; l < sr.layerCount; ++l)
        [computeEncoder() copyFromTexture:s
                              sourceSlice:sr.layer + l
                              sourceLevel:sr.mip
                             sourceOrigin:MTLOriginMake(sr.x, sr.y, sr.z)
                               sourceSize:MTLSizeMake(sr.width, sr.height, sr.depth)
                                toTexture:d
                         destinationSlice:dr.layer + l
                         destinationLevel:dr.mip
                        destinationOrigin:MTLOriginMake(dr.x, dr.y, dr.z)];
}

void MetalCommandList::clearBuffer(BufferHandle buffer, uint64_t offset, uint64_t size, uint32_t value) {
    BufferRef b = m_dev.buffer(buffer);
    if (!b || offset % 4 || size % 4 || offset > b.size || size > b.size - offset || !size) return;
    const uint8_t byte = uint8_t(value);
    if (value == byte * 0x01010101u) {  // one byte repeated: Metal fills it directly
        [computeEncoder() fillBuffer:b.buffer range:NSMakeRange(b.offset + offset, size) value:byte];
        return;
    }
    // A word pattern: one chunk of it in this list's upload ring, copied
    // across the range.
    const uint64_t chunk = std::min<uint64_t>(size, kRingChunkBytes);
    auto [ring, at] = ringReserve(chunk);
    if (!ring) return;  // the allocation failed: the device is marked lost
    auto* words = reinterpret_cast<uint32_t*>(ring->cpu + at);
    std::fill(words, words + chunk / 4, value);
    for (uint64_t done = 0; done < size; done += chunk)
        [computeEncoder() copyFromBuffer:ring->buffer
                            sourceOffset:at
                                toBuffer:b.buffer
                       destinationOffset:b.offset + offset + done
                                    size:std::min(chunk, size - done)];
}

// RHI-015: an empty render pass on that mip and slice, which clears it and
// stores the clear.
void MetalCommandList::clearTexture(TextureHandle texture, uint32_t mip, uint32_t layer, const float color[4],
                                    float depth, uint8_t stencil) {
    id<MTLTexture> t = m_dev.texture(texture);
    TextureRegion r;
    if (!t || !resolve(texture, t, TextureRegion{.mip = mip, .layer = layer}, r)) return;
    closeCompute();
    closeRender(false);
    MTL4RenderPassDescriptor* rp = [MTL4RenderPassDescriptor new];
    const bool isDepth = (formatInfo(m_dev.textureFormat(texture)).flags & FormatFlag_Depth) != 0;
    if (isDepth) {
        rp.depthAttachment.texture = t;
        rp.depthAttachment.level = mip;
        rp.depthAttachment.slice = layer;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionStore;
        rp.depthAttachment.clearDepth = depth;
        if (t.pixelFormat == MTLPixelFormatDepth32Float_Stencil8) {
            rp.stencilAttachment.texture = t;
            rp.stencilAttachment.level = mip;
            rp.stencilAttachment.slice = layer;
            rp.stencilAttachment.loadAction = MTLLoadActionClear;
            rp.stencilAttachment.storeAction = MTLStoreActionStore;
            rp.stencilAttachment.clearStencil = stencil;
        }
    } else {
        MTLRenderPassColorAttachmentDescriptor* ca = rp.colorAttachments[0];
        ca.texture = t;
        ca.level = mip;
        ca.slice = layer;
        ca.loadAction = MTLLoadActionClear;
        ca.storeAction = MTLStoreActionStore;
        ca.clearColor = MTLClearColorMake(color[0], color[1], color[2], color[3]);
    }
    rp.renderTargetWidth = r.width;
    rp.renderTargetHeight = r.height;
    rp.defaultRasterSampleCount = t.sampleCount;
    id<MTL4RenderCommandEncoder> e;
    @autoreleasepool {  // RHI-024: see openCompute
        e = [m_cb renderCommandEncoderWithDescriptor:rp];
    }
    applyPendingBarrier(e, true);
    [e endEncoding];
    // The clear lands when this pass's attachments store. Whatever comes next
    // waits for every render stage of it, not only the stage the caller's
    // barrier names: a depth clear of an array layer was read stale in CI
    // under shader validation (RHI-015, twice in 2026-10-18's runs).
    m_pendingAfter |= MTLStageVertex | MTLStageFragment | MTLStageTile;
    m_pendingBefore = MTLStageAll;
}

}  // namespace
}  // namespace rhi::core::detail

#pragma clang attribute pop
#pragma clang attribute pop

namespace rhi::core::detail {

// The one entry point, and the one place the OS is checked: on macOS 15 this
// returns an error the caller can fall back from, instead of the process
// failing to launch on a missing Metal 4 symbol.
Result<std::unique_ptr<Device>> createMetalDevice(const BackendOptions& options) {
    if (@available(macOS 26.0, iOS 26.0, *)) {
        @autoreleasepool {
            return MetalDevice::create(options);
        }
    }
    return std::unexpected(Error{ErrorCode::MissingCapability, "Metal 4 needs macOS 26 / iOS 26 or later"});
}

}  // namespace rhi::core::detail
