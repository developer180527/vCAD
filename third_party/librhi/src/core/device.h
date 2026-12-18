// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// rhi/device.h — the device and command list.
//
// Backend choice is a runtime decision made once, in createDevice
// (design-api.md §4.7). After that every call is one virtual hop into the
// chosen backend, which records straight into the native command buffer:
// there is no intermediate command stream. Measured at ~0.68 ns a call
// (swappability.md §2), and GPU-driven frames make few calls.
//
// Notably absent (design-api.md §4.2): setUniform, setTexture, setState,
// setTransform, view ids, descriptor sets, bind groups.
#pragma once

#include <algorithm>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/accel.h"  // RHI-022
#include "core/formats.h"
#include "core/indirect.h"
#include "core/resources.h"
#include "core/sync.h"
#include "core/types.h"

namespace rhi::core {

struct ColorAttachment {
    TextureHandle texture;
    bool clear = true;
    float clearColor[4] = {0, 0, 0, 1};
    bool store = true;  // false: contents not needed after the pass
    bool reservedNonZero = false;  // RHI-044: see core::Barrier
    // RHI-013: a single-sample texture of the same format the multisampled
    // `texture` is resolved into when the pass ends. It is in ColorTarget
    // layout during the pass, like an attachment.
    TextureHandle resolve{};
};

struct RenderingDesc {
    ColorAttachment colors[8];
    uint32_t colorCount = 0;
    TextureHandle depth{};
    bool clearDepth = true;
    float clearDepthValue = 0.0f;  // reversed-Z
    uint32_t width = 0, height = 0;
    bool storeDepth = true;
    QueryHeapHandle occlusionQueries{};  // RHI-020: the pass's occlusion heap (none: invalid)
    // RHI-068: the depth attachment resolved into this texture when the pass
    // ends (none: invalid), by the min or max of its samples.
    TextureHandle depthResolve{};
    enum class DepthResolve : uint8_t { None, Min, Max } depthResolveMode = DepthResolve::None;
};

// RHI-020
enum class QueryType : uint32_t { Occlusion = 0, OcclusionBinary = 1, PipelineStatistics = 2 };
constexpr uint32_t kStatisticsWords = 6;  // RhiPipelineStatistics
inline uint32_t queryWords(QueryType t) { return t == QueryType::PipelineStatistics ? kStatisticsWords : 1; }

// RHI-012: the viewport, in pixels from the pass's top-left corner, and the
// depth range it maps to.
struct Viewport {
    float x = 0, y = 0, width = 0, height = 0;
    float minDepth = 0, maxDepth = 1;
};
enum class IndexType : uint8_t { Uint32, Uint16 };

// RHI-038 (DR-0020): a GPU-driven draw in two steps. What prepare reads.
// RHI-012: Draw is non-indexed (DrawIndirect records).
enum class IndirectKind : uint32_t { DrawIndexed = 0, DrawMesh = 1, Draw = 2 };
struct IndirectDesc {
    IndirectKind kind = IndirectKind::DrawIndexed;
    PipelineHandle pipeline;    // a vertex pipeline (DrawIndexed) or a mesh pipeline (DrawMesh)
    BufferHandle indexBuffer;   // DrawIndexed: uint32 indices
    BufferHandle args;          // DrawIndexedIndirect or DispatchMeshIndirect records
    uint64_t argsOffset = 0;
    BufferHandle count;         // one uint32; min(count, maxDraws) draws run. RHI-012: none: maxDraws run
    uint64_t countOffset = 0;
    uint32_t maxDraws = 0;
    // RHI-012: the index buffer's offset and width (the one-step calls with
    // a count take uint32 indices from offset 0).
    uint64_t indexOffset = 0;
    IndexType indexType = IndexType::Uint32;
};
// A prepared set: valid in the list that prepared it, until it is submitted.
struct IndirectSet {
    uint32_t list = 0, index = 0;  // list: that recording's serial (never 0)
    bool valid() const { return list != 0; }
    friend bool operator==(const IndirectSet&, const IndirectSet&) = default;
};

// Records; never allocates from the heap; thread-affine. Obtained from
// Device::beginCommandList and returned to the device by submit.
class CommandList {
public:
    virtual ~CommandList() = default;

    // RHI-061: the C API skipped a command it could not convert (an unknown
    // enum value, a NULL array with a count). The backends ignore it; the
    // validation device reports it, so the caller hears of it.
    virtual void refused(Message why) { (void)why; }

    virtual void barrier(std::span<const Barrier> barriers) = 0;
    // RHI-035: textures into new layouts; the old layout is tracked.
    virtual void transition(std::span<const Transition> transitions) = 0;
    virtual void setPipeline(PipelineHandle pipeline) = 0;
    // Words [firstWord, firstWord + words.size()) of the root-constant block.
    // Word 0 is reserved for the draw ID (rhi/indirect.h).
    virtual void setRootConstants(uint32_t firstWord, std::span<const uint32_t> words) = 0;
    // RHI-011: the value stencil tests compare with and REPLACE writes (the
    // low 8 bits). Zero when a list begins; it lasts until changed.
    virtual void setStencilReference(uint32_t reference) = 0;

    virtual void dispatch(uint32_t x, uint32_t y, uint32_t z) = 0;
    virtual void dispatchIndirect(BufferHandle args, uint64_t offset) = 0;

    virtual void beginRendering(const RenderingDesc& desc) = 0;
    virtual void endRendering() = 0;
    // The CPU-driven path (axiom 5: the debug path and G4's port). Non-indexed;
    // vertices come from buffers by index. `drawId` arrives in root-constant
    // word 0 exactly as it does for an indirect draw.
    void draw(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t drawId) {
        drawInstanced(vertexCount, instanceCount, firstVertex, 0, drawId);
    }
    // RHI-012. Bases reach rhi_vertexIndex() and rhi_instanceIndex() on every
    // backend (DR-0024).
    virtual void drawInstanced(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex,
                               uint32_t firstInstance, uint32_t drawId) = 0;
    // From the index buffer set by setIndexBuffer.
    virtual void drawIndexed(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset,
                             uint32_t firstInstance, uint32_t drawId) = 0;
    // drawCount records, no count buffer: DrawIndirect, or DrawIndexedIndirect
    // with the bound index buffer.
    virtual void drawIndirect(BufferHandle args, uint64_t argsOffset, uint32_t drawCount) = 0;
    virtual void drawIndexedIndirect(BufferHandle args, uint64_t argsOffset, uint32_t drawCount) = 0;
    // Pass state: reset to the whole pass by beginRendering.
    virtual void setViewport(const Viewport& v) = 0;
    virtual void setScissor(uint32_t x, uint32_t y, uint32_t width, uint32_t height) = 0;
    // List state: zero when a list begins; it lasts across passes.
    virtual void setBlendConstants(const float rgba[4]) = 0;
    virtual void setIndexBuffer(BufferHandle buffer, uint64_t offset, IndexType type) = 0;
    // The GPU-driven path. `args` holds DrawIndexedIndirect records
    // (rhi/indirect.h), `count` one uint32; min(count, maxDraws) draws run.
    // Indices are uint32. Prepare and execute in one (below): on Metal this
    // splits the render pass unless it is the pass's first command.
    virtual void drawIndexedIndirectCount(BufferHandle indexBuffer, BufferHandle args, uint64_t argsOffset,
                                          BufferHandle count, uint64_t countOffset, uint32_t maxDraws) = 0;

    // Feature::MeshShaders, with a mesh pipeline: x*y*z task groups (mesh
    // groups when the pipeline has no task shader); `drawId` arrives as for
    // draw. The GPU-driven form reads DispatchMeshIndirect records (rhi/
    // indirect.h), min(count, maxDraws) of them.
    virtual void drawMeshTasks(uint32_t x, uint32_t y, uint32_t z, uint32_t drawId) = 0;
    virtual void drawMeshTasksIndirectCount(BufferHandle args, uint64_t argsOffset, BufferHandle count,
                                            uint64_t countOffset, uint32_t maxDraws) = 0;

    // RHI-038 (DR-0020): the GPU-driven draws without a pass split on Metal.
    // prepare is recorded OUTSIDE a render pass, after the barrier that makes
    // the records and count visible to Stage_Indirect: Metal turns them into
    // an indirect command buffer there. execute, inside a pass, binds the
    // prepared pipeline (it stays bound) and draws. The draws see the root
    // constants set at prepare; keep them, and the records and count, as they
    // are until execute (validation checks). The two calls above are prepare
    // and execute in one, which splits the pass on Metal.
    virtual IndirectSet prepareIndirect(const IndirectDesc& desc) = 0;
    virtual void executeIndirect(IndirectSet set) = 0;

    virtual void copyBuffer(BufferHandle dst, uint64_t dstOffset, BufferHandle src, uint64_t srcOffset,
                            uint64_t size) = 0;
    // Mip 0, layer 0, the whole texture. `rowPitch` is in bytes.
    void copyBufferToTexture(TextureHandle dst, BufferHandle src, uint64_t srcOffset, uint32_t rowPitch) {
        copyBufferToTexture(dst, TextureRegion{}, src, srcOffset, rowPitch);
    }
    void copyTextureToBuffer(BufferHandle dst, uint64_t dstOffset, uint32_t rowPitch, TextureHandle src) {
        copyTextureToBuffer(dst, dstOffset, rowPitch, src, TextureRegion{});
    }
    // RHI-015: one region of one subresource (formats.h, regionProblem).
    virtual void copyBufferToTexture(TextureHandle dst, const TextureRegion& region, BufferHandle src,
                                     uint64_t srcOffset, uint32_t rowPitch) = 0;
    virtual void copyTextureToBuffer(BufferHandle dst, uint64_t dstOffset, uint32_t rowPitch, TextureHandle src,
                                     const TextureRegion& region) = 0;
    // `srcRegion`'s extent, from `dstAt`'s mip, layer and offset (its extent
    // is ignored). The same format; src in CopySrc, dst in CopyDst (or
    // General, Common), different subresources.
    virtual void copyTexture(TextureHandle dst, const TextureRegion& dstAt, TextureHandle src,
                             const TextureRegion& srcRegion) = 0;
    // [offset, offset + size) filled with `value`; both multiples of 4.
    virtual void clearBuffer(BufferHandle buffer, uint64_t offset, uint64_t size, uint32_t value) = 0;
    // One subresource, outside a render pass: a RenderTarget texture in
    // ColorTarget layout to `color` (integer formats take it converted), a
    // DepthStencil one in DepthTarget layout to `depth` and `stencil`.
    virtual void clearTexture(TextureHandle texture, uint32_t mip, uint32_t layer, const float color[4], float depth,
                              uint8_t stencil) = 0;
    // RHI-065: a rectangle of the open pass's colour attachment `attachment`
    // (or, at kAttachmentDepthStencil, its depth and stencil), cleared inside
    // the pass; the list's other state is unchanged. Checked by
    // clearAttachmentProblem (formats.h) before it arrives.
    static constexpr uint32_t kAttachmentDepthStencil = 8;
    virtual void clearAttachment(uint32_t attachment, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                                 const float color[4], float depth, uint8_t stencil) = 0;
    // RHI-006: the GPU time at this point in the list, into slot `index`.
    // Records nothing on a device without Feature::Timestamps.
    virtual void writeTimestamp(TimestampHeapHandle heap, uint32_t index) = 0;
    // RHI-016: debug labels for capture tools (RenderDoc, PIX, Xcode),
    // ignored where none is attached. `color` (RGBA, 0 to 1) may be null.
    // A label begun inside a pass ends inside it; one begun outside ends
    // outside; every label begun in a list ends in it.
    // RHI-020: queries (rhi.h has the rules).
    virtual void beginQuery(QueryHeapHandle heap, uint32_t index) = 0;
    virtual void endQuery(QueryHeapHandle heap, uint32_t index) = 0;
    virtual void resolveQueries(QueryHeapHandle heap, uint32_t first, uint32_t count, BufferHandle dst,
                                uint64_t offset) = 0;
    virtual void beginLabel(const char* name, const float* color) = 0;
    // RHI-022: a build, or an update (refit) of src into dst, at
    // Stage_AccelBuild. Refused (reported by validation) where the device
    // has no Feature::RayQuery.
    virtual void buildAccelStruct(const AccelBuildDesc& desc) { (void)desc; }
    virtual void endLabel() = 0;
    virtual void insertLabel(const char* name, const float* color) = 0;
};

// A GPU-side wait: the submission starts only after `queue` has reached
// `value` on its timeline. The CPU does not block (RHI-004).
struct QueueWait {
    QueueType queue;
    TimelineValue value;
    bool reservedNonZero = false;  // RHI-044: see core::Barrier
};

// RHI-039 (DR-0021), Feature::ExternalTimeline: a timeline shared with other
// devices and processes (Vulkan timeline semaphore, D3D12 shared fence,
// Metal shared event). Values only increase. A submission may wait for a
// value and signal one; the CPU may read, signal and wait too.
class SharedTimeline {
public:
    virtual ~SharedTimeline() = default;
    virtual uint64_t value() = 0;
    // From the CPU. RHI-058 (review S04): values only increase; a signal at
    // or below the current value is ignored (and said on stderr), never
    // passed to the driver (Vulkan forbids it). A signal the driver refuses
    // makes later waits on unreached values return false at once.
    virtual void signal(uint64_t value) = 0;
    // From the CPU; false on timeout. timeoutNs UINT64_MAX waits forever.
    virtual bool wait(uint64_t value, uint64_t timeoutNs) = 0;
    // A new handle the caller owns (closeExternalHandle).
    virtual Result<ExternalHandle> exportHandle() = 0;
};
struct TimelinePoint {
    SharedTimeline* timeline;
    uint64_t value;
    bool reservedNonZero = false;  // RHI-044: see core::Barrier
};

class Device {
public:
    virtual ~Device() = default;

    virtual Backend backend() const = 0;
    virtual const Capabilities& capabilities() const = 0;

    virtual Result<BufferHandle> createBuffer(const BufferDesc& desc) = 0;
    virtual Result<TextureHandle> createTexture(const TextureDesc& desc) = 0;
    virtual Result<SamplerHandle> createSampler(const SamplerDesc& desc) = 0;
    virtual Result<PipelineHandle> createComputePipeline(const ComputePipelineDesc& desc) = 0;
    virtual Result<PipelineHandle> createGraphicsPipeline(const GraphicsPipelineDesc& desc) = 0;

    // Destruction is deferred: the handle is dead at once (its generation
    // moves on), but the slot and its index are only reused once every queue
    // has completed the work submitted before the destroy.
    virtual void destroy(BufferHandle h) = 0;
    virtual void destroy(TextureHandle h) = 0;
    virtual void destroy(SamplerHandle h) = 0;
    virtual void destroy(PipelineHandle h) = 0;

    // RHI-006: GPU timestamps. A heap of `count` slots; read them on the CPU
    // once the submission that wrote them has completed. Ticks; divide by
    // timestampFrequency() (ticks per second, 0 without the feature).
    virtual Result<TimestampHeapHandle> createTimestampHeap(uint32_t count) = 0;
    virtual void destroy(TimestampHeapHandle h) = 0;
    virtual bool readTimestamps(TimestampHeapHandle h, uint32_t first, uint32_t count, uint64_t* ticks) = 0;
    // RHI-020: queryWords(type) uint64s per query into `results`.
    virtual Result<QueryHeapHandle> createQueryHeap(QueryType type, uint32_t count) = 0;
    virtual void destroy(QueryHeapHandle h) = 0;
    virtual bool readQueries(QueryHeapHandle h, uint32_t first, uint32_t count, uint64_t* results) = 0;
    virtual uint64_t timestampFrequency() const = 0;

    // RHI-018: pipeline caches (pipeline_cache.h). `blob` may be empty; one
    // that is not this device's is ignored (loaded() false), never an error.
    virtual Result<std::unique_ptr<PipelineCache>> createPipelineCache(std::span<const std::byte> blob) {
        (void)blob;
        return std::unexpected(Error{ErrorCode::MissingCapability, "pipeline caches are not built for this backend"});
    }
    // The cache as a blob (librhi's envelope around the native data).
    virtual Result<std::vector<std::byte>> pipelineCacheData(PipelineCache& cache) {
        (void)cache;
        return std::unexpected(Error{ErrorCode::MissingCapability, "pipeline caches are not built for this backend"});
    }

    // RHI-022: acceleration structures (accel.h). MissingCapability on a
    // device without Feature::RayQuery.
    virtual Result<AccelSizes> accelStructSizes(const AccelBuildInputs& inputs) {
        (void)inputs;
        return std::unexpected(Error{ErrorCode::MissingCapability, "this device has no ray queries (Feature::RayQuery)"});
    }
    virtual Result<AccelStructHandle> createAccelStruct(const AccelStructDesc& desc) {
        (void)desc;
        return std::unexpected(Error{ErrorCode::MissingCapability, "this device has no ray queries (Feature::RayQuery)"});
    }
    virtual void destroy(AccelStructHandle h) { (void)h; }
    // How an instance record names this BLAS (a GPU address, or Metal's
    // resource ID); 0 for an unknown handle.
    virtual uint64_t accelStructReference(AccelStructHandle h) const {
        (void)h;
        return 0;
    }
    // Instances into `dst` in this backend's record layout, accelInstanceBytes() each.
    virtual Result<void> writeAccelInstances(std::span<const AccelInstance> instances, void* dst) {
        (void)instances;
        (void)dst;
        return std::unexpected(Error{ErrorCode::MissingCapability, "this device has no ray queries (Feature::RayQuery)"});
    }
    virtual uint32_t accelInstanceBytes() const { return 0; }


    // What this device can do with a format (FormatSupport bits, formats.h).
    // createTexture refuses a usage the format does not support, by name.
    virtual uint32_t formatSupport(Format format) const = 0;

    // A storage texture's per-mip storage index (RHI-005): the bindless index a
    // shader writes (or reads) mip `mip` through. Allocated with the texture,
    // freed with it; kInvalidIndex if the texture has no storage usage or the
    // mip is out of range. The handle's own index stays the sampled view.
    virtual uint32_t storageIndex(TextureHandle texture, uint32_t mip) = 0;
    // RHI-064 (DR-0026): a second resource-heap index over part of a texture,
    // for shaders; destroyed with destroy(TextureHandle), before the texture.
    // textureViewProblem (formats.h) says what is refused.
    virtual Result<TextureHandle> createTextureView(const TextureViewDesc& desc) = 0;

    // RHI-034. A second heap index over [offset, offset + size) of a buffer:
    // how a shader reaches data past what one index shows, or a part of a
    // buffer. Shader access only (copies and barriers take the buffer);
    // destroyed with destroy(BufferHandle), before its buffer. The offset is a
    // multiple of kBufferViewAlignment, the size a multiple of 4 and at most
    // Capabilities::maxStorageBufferRange.
    virtual Result<BufferHandle> createBufferView(BufferHandle buffer, uint64_t offset, uint64_t size) = 0;
    // The bytes a shader sees through this buffer's (or view's) heap index.
    virtual uint64_t bufferShaderRange(BufferHandle h) = 0;
    // The buffer's GPU address, for shaders that follow pointers; 0 without
    // Feature::BufferPointers.
    virtual uint64_t bufferAddress(BufferHandle h) = 0;

    // Upload / Readback buffers only; persistently mapped.
    virtual void* mappedPointer(BufferHandle h) = 0;
    // RHI-039 (DR-0021): CPU writes to [offset, offset + size) of an upload
    // buffer made visible to the GPU (call before the submit that reads
    // them), and GPU writes to a readback buffer made visible to the CPU
    // (call after the wait, before reading). No-ops on coherent memory
    // (Capabilities::hostCoherent); size UINT64_MAX means to the end.
    virtual void flushBuffer(BufferHandle, uint64_t /*offset*/, uint64_t /*size*/) {}
    virtual void invalidateBuffer(BufferHandle, uint64_t /*offset*/, uint64_t /*size*/) {}

    // RHI-039 (DR-0021). Feature::ExternalMemory: a buffer created exportable
    // as a new OS handle the caller owns; another device or process imports
    // it as a buffer of its own (DeviceLocal, its own bindless index).
    virtual Result<ExternalHandle> exportBuffer(BufferHandle) {
        return std::unexpected(Error{ErrorCode::MissingCapability, "no external memory on this device"});
    }
    virtual Result<BufferHandle> importBuffer(const ImportBufferDesc&) {
        return std::unexpected(Error{ErrorCode::MissingCapability, "no external memory on this device"});
    }
    // Feature::ExternalTimeline.
    virtual Result<std::unique_ptr<SharedTimeline>> createSharedTimeline(uint64_t /*initial*/) {
        return std::unexpected(Error{ErrorCode::MissingCapability, "no shared timelines on this device"});
    }
    virtual Result<std::unique_ptr<SharedTimeline>> importSharedTimeline(const ExternalHandle&) {
        return std::unexpected(Error{ErrorCode::MissingCapability, "no shared timelines on this device"});
    }

    virtual CommandList* beginCommandList(QueueType queue) = 0;
    // RHI-043: ends a begun list without submitting it (an error path, a pass
    // culled after it was begun); it goes back to the device unrun. Every
    // begun list is submitted or discarded: an open list holds back the
    // reclamation of everything destroyed while it records (RHI-042).
    virtual void discard(CommandList* list) = 0;
    // Returns the value this submission signals on the queue's timeline. The
    // GPU honours every wait in `waits` before any of `lists` starts.
    // RHI-039: `sharedWaits` hold the submission back until those shared
    // timelines reach their values; `sharedSignals` are set when it is done.
    virtual TimelineValue submit(QueueType queue, std::span<CommandList* const> lists,
                                 std::span<const QueueWait> waits = {}, std::span<const TimelinePoint> sharedWaits = {},
                                 std::span<const TimelinePoint> sharedSignals = {}) = 0;
    virtual TimelineValue completedValue(QueueType queue) const = 0;
    virtual void wait(QueueType queue, TimelineValue value) = 0;
    virtual void waitIdle() = 0;

    // RHI-032. A lost device (the GPU removed, hung or faulted) stays lost:
    // submit records nothing and returns 0, waits return at once, presents
    // fail, and nothing crashes. Metal has no device loss as such: a command
    // buffer that fails on the GPU counts as one, since its writes and every
    // result after it are undefined. Empty while the device is healthy.
    virtual std::optional<Error> lost() const = 0;
    // RHI-017: the platform's evidence about the loss (text; empty when the
    // device is not lost or the platform has none). The same text every call.
    virtual std::string lostReport() const { return {}; }
    // RHI-033: the memory blocks behind every resource.
    virtual MemoryStats memoryStats() const = 0;
    // RHI-040: the bytes a live buffer occupies in its block (its placement),
    // or 0 for a view, an unknown handle or an import.
    virtual uint64_t bufferPlacementBytes(BufferHandle) { return 0; }
    // RHI-019a (DR-0025): the caller's memory. A block is released only once
    // the GPU is done with it AND every resource placed in it is destroyed,
    // so destroying it early is safe (validation reports it).
    virtual Result<MemoryBlockHandle> createMemoryBlock(const MemoryBlockDesc&) {
        return std::unexpected(Error{ErrorCode::MissingCapability, "memory blocks are not built for this backend"});
    }
    virtual void destroy(MemoryBlockHandle) {}
    // What a buffer or texture of this description needs from a block. The
    // desc's block fields are ignored.
    virtual Result<MemoryRequirements> bufferRequirements(const BufferDesc&) {
        return std::unexpected(Error{ErrorCode::MissingCapability, "memory blocks are not built for this backend"});
    }
    virtual Result<MemoryRequirements> textureRequirements(const TextureDesc&) {
        return std::unexpected(Error{ErrorCode::MissingCapability, "memory blocks are not built for this backend"});
    }
    // RHI-019c: the OS's budget and this process's usage, at the time of the
    // call (DXGI QueryVideoMemoryInfo, VK_EXT_memory_budget, Metal's
    // recommended working set). React before usage passes the budget.
    virtual Result<MemoryBudget> memoryBudget() const {
        return std::unexpected(Error{ErrorCode::MissingCapability, "no memory budget on this backend"});
    }
    // RHI-019a: with placedOnly, every buffer and texture the caller creates
    // must be placed in a block; one without is refused. Set once, by
    // createDevice, after the device (and its own internal resources) exists;
    // the validation device passes it on to the backend.
    bool placedOnly() const { return m_placedOnly; }
    virtual void setPlacedOnly(bool on) { m_placedOnly = on; }
    // Loses the device on purpose, to test a caller's handling of it: D3D12
    // removes the real device (ID3D12Device5::RemoveDevice); the other
    // backends mark it lost.
    virtual void simulateLoss() = 0;

    // ---- native interop (RHI-063) -------------------------------------------
    // What a layer on top of librhi (the present module) needs from the
    // native API underneath: rhi.h's native-interop block.
    virtual NativeHandles nativeHandles() const { return {}; }
    virtual Result<TextureHandle> importNativeTexture(const NativeTextureDesc&) {
        return std::unexpected(Error{ErrorCode::MissingCapability, "no native textures on this backend"});
    }
    // The next submission on `queue` waits for a native binary semaphore
    // (Vulkan only).
    virtual Result<void> addNextSubmitWait(QueueType, void* /*semaphore*/, uint32_t /*stages*/) {
        return std::unexpected(Error{ErrorCode::MissingCapability, "no native semaphores on this backend"});
    }
    // An empty submission: the queue's timeline value it signals, and on
    // Vulkan a native binary semaphore too (0 when refused or lost).
    virtual TimelineValue signalQueue(QueueType queue, void* semaphore) {
        if (semaphore) return 0;
        return submit(queue, {});
    }
    // fn(nativeQueue, user) while nothing else submits to `queue`; returns
    // the queue's submitted value read under that lock.
    virtual TimelineValue runQueueLocked(QueueType, void (*fn)(void*, void*), void* user) = 0;
    // The value the last submission on `queue` signals.
    virtual TimelineValue submittedValue(QueueType queue) const = 0;
    // Destroyed objects whose native object or memory is still held (graves).
    virtual uint32_t unretiredCount() const { return 0; }
    // Submissions the platform refused without a loss (iOS in the background).
    virtual uint64_t refusedSubmitCount() const { return 0; }
    // A layer saw a native call return device-lost.
    virtual void reportLost() { simulateLoss(); }
    // The native format for `format` (MTLPixelFormat, DXGI_FORMAT, VkFormat), 0 if none.
    virtual uint32_t nativeFormat(Format) const { return 0; }
    // A layer's own check failed: the validation device reports it.
    virtual void reportValidation(std::string_view) {}

private:
    bool m_placedOnly = false;
};

using ValidationCallback = void (*)(std::string_view message, void* user);

struct DeviceDesc {
    // autoSelect: take the platform's fallback order. Otherwise exactly
    // `backend`, or an error. Backend::Null is never chosen automatically.
    bool autoSelect = true;
    Backend backend = Backend::Null;

    // Wrap the backend in the validation device (design-api.md §4.6).
    // Defaults on in dev builds; RHI_VALIDATION=OFF compiles it out.
    bool validation = true;
    ValidationCallback onValidationError = nullptr;  // nullptr: print and abort
    void* validationUser = nullptr;
    // RHI-019a (DR-0025): refuse any buffer or texture not placed in a
    // caller's memory block.
    bool placedOnly = false;
    // RHI-019c: the most librhi's own allocator lets one block grow to
    // (0: 64 MB for DeviceLocal, 16 MB for Upload and Readback). Blocks start
    // at 4 MB and double.
    uint64_t deviceBlockBytes = 0, hostBlockBytes = 0;
    CpuAllocator cpu{};  // librhi's own CPU memory (handle tables)
    // RHI-057: the most buffer, texture and view handles alive at once (the
    // bindless table's size). 0: the backend's most (about 10^6).
    uint32_t maxResources = 0;
    // RHI-063: Vulkan extensions to enable besides librhi's own, where offered.
    std::vector<std::string> vulkanInstanceExtensions, vulkanDeviceExtensions;
    bool crashEvidence = false;  // RHI-017: D3D12 DRED
};

// RHI-019c: what createDevice passes every backend.
struct BackendOptions {
    uint64_t deviceBlockBytes = 64ull << 20;  // the most librhi's own blocks grow to
    uint64_t hostBlockBytes = 16ull << 20;
    CpuAllocator cpu{};
    uint32_t maxResources = 0;  // RHI-057: 0, the backend's most
    std::vector<std::string> vulkanInstanceExtensions, vulkanDeviceExtensions;  // RHI-063
    bool crashEvidence = false;                                                // RHI-017

    // RHI-057: the resource handles a device holds, from the caller's ask
    // (0: the backend's most), at least 16 and at most `backendMost`.
    uint32_t resources(uint32_t backendMost) const {
        return maxResources ? std::clamp(maxResources, std::min(16u, backendMost), backendMost) : backendMost;
    }
};

// Follows the named fallback order (design-api.md §4.7) and never silently
// downgrades: if no tier-L backend fits, the error names what was missing.
Result<std::unique_ptr<Device>> createDevice(const DeviceDesc& desc);

}  // namespace rhi::core
