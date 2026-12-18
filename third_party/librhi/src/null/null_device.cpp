// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// null_device.cpp — a backend with no GPU behind it.
//
// Unreal's FNullDynamicRHI is the model (headless.md §3.1): everything above
// runs, and terminates in a backend that does nothing. Two things it does do
// for real, because tests depend on them: handles follow the same generation
// and retirement rules as a GPU backend, and timelines behave asynchronously —
// a submission is only complete once wait() or waitIdle() has been called, so
// deferred retirement can be tested without a device.
#include "null_device.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <optional>
#include <memory>
#include <vector>

#include "../common/handle_pool.h"
#include "../common/pipeline_cache_blob.h"
#include "core/formats.h"

namespace rhi::core::detail {
namespace {

enum class ResourceKind : uint8_t { None, Buffer, Texture, StorageView, BufferView, TextureView };

struct Resource {
    ResourceKind kind = ResourceKind::None;
    std::vector<std::byte> host;     // Upload / Readback buffers only
    std::vector<RawHandle> storage;  // Textures with storage usage: one slot per mip
    uint64_t size = 0;               // buffers and buffer views
    uint64_t placed = 0;             // buffers: the placement D3D12 would give (RHI-040)
    uint8_t memory = 0;              // buffers: MemoryKind
    ViewParent texture{};            // textures: what views of them may be (RHI-064)
};

// RHI-040: no memory, but D3D12's placement rules (its arena path, the
// strictest backend), so the cost of small buffers and validation's warning
// about it can be tested without a GPU.
inline uint64_t d3d12Placement(const BufferDesc& d) {
    constexpr uint64_t kArenaMax = 16 << 10, kArenaAlign = 512, kPlaced = 64 << 10;
    if (d.size <= kArenaMax && d.writer != BufferWriter::Any && !d.exportable)
        return (d.size + kArenaAlign - 1) / kArenaAlign * kArenaAlign;
    return (d.size + kPlaced - 1) / kPlaced * kPlaced;
}

struct Empty {};

class NullCommandList final : public CommandList {
public:
    QueueType queue = QueueType::Graphics;
    uint64_t epoch = 0;  // RHI-042: its place among recording lists (device lock)

    void barrier(std::span<const Barrier>) override {}
    void transition(std::span<const Transition>) override {}
    void setPipeline(PipelineHandle) override {}
    void setRootConstants(uint32_t, std::span<const uint32_t>) override {}
    void setStencilReference(uint32_t) override {}
    void dispatch(uint32_t, uint32_t, uint32_t) override {}
    void dispatchIndirect(BufferHandle, uint64_t) override {}
    void beginRendering(const RenderingDesc&) override {}
    void endRendering() override {}
    void drawInstanced(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) override {}
    void drawIndexed(uint32_t, uint32_t, uint32_t, int32_t, uint32_t, uint32_t) override {}  // RHI-012
    void drawIndirect(BufferHandle, uint64_t, uint32_t) override {}
    void drawIndexedIndirect(BufferHandle, uint64_t, uint32_t) override {}
    void setViewport(const Viewport&) override {}
    void setScissor(uint32_t, uint32_t, uint32_t, uint32_t) override {}
    void setBlendConstants(const float[4]) override {}
    void setIndexBuffer(BufferHandle, uint64_t, IndexType) override {}
    void drawIndexedIndirectCount(BufferHandle, BufferHandle, uint64_t, BufferHandle, uint64_t, uint32_t) override {}
    void drawMeshTasks(uint32_t, uint32_t, uint32_t, uint32_t) override {}
    void drawMeshTasksIndirectCount(BufferHandle, uint64_t, BufferHandle, uint64_t, uint32_t) override {}
    IndirectSet prepareIndirect(const IndirectDesc&) override { return {1, m_prepared++}; }
    void executeIndirect(IndirectSet) override {}
    void copyBuffer(BufferHandle, uint64_t, BufferHandle, uint64_t, uint64_t) override {}
    void copyBufferToTexture(TextureHandle, const TextureRegion&, BufferHandle, uint64_t, uint32_t) override {}
    void copyTextureToBuffer(BufferHandle, uint64_t, uint32_t, TextureHandle, const TextureRegion&) override {}
    void copyTexture(TextureHandle, const TextureRegion&, TextureHandle, const TextureRegion&) override {}
    void clearBuffer(BufferHandle, uint64_t, uint64_t, uint32_t) override {}
    void clearTexture(TextureHandle, uint32_t, uint32_t, const float*, float, uint8_t) override {}
    void clearAttachment(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const float*, float, uint8_t) override {}
    void writeTimestamp(TimestampHeapHandle, uint32_t) override {}  // no Feature::Timestamps
    void beginQuery(QueryHeapHandle, uint32_t) override {}
    void endQuery(QueryHeapHandle, uint32_t) override {}
    void resolveQueries(QueryHeapHandle, uint32_t, uint32_t, BufferHandle, uint64_t) override {}
    void beginLabel(const char*, const float*) override {}
    void endLabel() override {}
    void insertLabel(const char*, const float*) override {}

private:
    uint32_t m_prepared = 0;
};

class NullDevice final : public Device {
public:
    explicit NullDevice(const BackendOptions& o) : m_options(o) {
        m_resources.setAllocator(&m_options.cpu);  // RHI-019c
        m_samplers.setAllocator(&m_options.cpu);
        m_pipelines.setAllocator(&m_options.cpu);
        m_timestampHeaps.setAllocator(&m_options.cpu);
        m_blocks.setAllocator(&m_options.cpu);
        m_caps.maxResourceDescriptors = m_options.resources(kMaxResources);  // RHI-057
        m_resources.setCapacity(m_caps.maxResourceDescriptors);
        m_caps.maxSamplerDescriptors = kMaxSamplers;
        m_caps.unifiedMemory = true;
        m_caps.maxStorageBufferRange = UINT64_MAX;  // no GPU, no limit
        m_caps.minBufferGranularity = 64 << 10;      // RHI-040: D3D12's, as d3d12Placement
        m_caps.features |= uint32_t(Feature::Wireframe) | uint32_t(Feature::DepthClamp);  // RHI-011
        m_caps.features |= uint32_t(Feature::SamplerReduction);                           // RHI-066
        m_caps.features |= uint32_t(Feature::DualSourceBlend);                            // RHI-069
    }

    Backend backend() const override { return Backend::Null; }
    const Capabilities& capabilities() const override { return m_caps; }

    Result<BufferHandle> createBuffer(const BufferDesc& d) override {
        std::lock_guard lock(m_mutex);
        if (d.size == 0) return std::unexpected(Error{ErrorCode::InvalidArgument, "buffer size is zero"});
        if (Message p = shaderRangeProblem(d, m_caps.maxStorageBufferRange))
            return std::unexpected(Error{ErrorCode::InvalidArgument, p});
        // Host memory past what a CPU can address (48-bit virtual addresses)
        // is refused as a driver would, not attempted: a failed allocation
        // may abort rather than throw (under Address Sanitizer it does).
        constexpr uint64_t kMaxHostBytes = uint64_t(1) << 47;
        if (d.memory != MemoryKind::DeviceLocal && d.size > kMaxHostBytes)
            return std::unexpected(Error{ErrorCode::OutOfMemory, "out of memory: host-visible buffer larger than the address space"});
        if (!d.block.valid() && placedOnly()) return std::unexpected(Error{ErrorCode::InvalidArgument, kPlacedOnly});
        if (d.block.valid()) {  // RHI-019a: checked as a GPU backend would; no memory of the block's is used
            if (d.exportable)
                return std::unexpected(Error{ErrorCode::InvalidArgument, "placement: an exportable buffer has its own allocation"});
            if (auto why = placementIn(d.block, *bufferRequirements(d), d.blockOffset, d.memory, false)) return std::unexpected(*why);
        }
        Resource r{ResourceKind::Buffer, {}, {}, d.size, d.block.valid() ? 0 : d3d12Placement(d), uint8_t(d.memory)};
        if (d.memory != MemoryKind::DeviceLocal) r.host.resize(size_t(d.size));
        const uint64_t loss = r.placed - d.size;
        RawHandle h = m_resources.acquire(std::move(r));
        if (h.index == kInvalidIndex) return outOfDescriptors();
        m_alignmentLoss[size_t(d.memory)] += loss;
        return typed<BufferHandle>(h);
    }

    Result<TextureHandle> createTexture(const TextureDesc& d) override {
        std::lock_guard lock(m_mutex);
        if (d.width == 0 || d.height == 0 || d.format == Format::Unknown)
            return std::unexpected(Error{ErrorCode::InvalidArgument, "texture extent or format is empty"});
        if ((formatSupport(d.format) & supportNeeded(d.usage)) != supportNeeded(d.usage))
            return std::unexpected(Error{ErrorCode::MissingCapability,
                                         "this device does not support the format for the requested usage"});
        if (Message why = textureHomeProblem(d)) return std::unexpected(Error{ErrorCode::InvalidArgument, why});  // RHI-058
        if (Message why = textureSampleProblem(d, formatSupport(d.format)))  // RHI-013
            return std::unexpected(Error{ErrorCode::MissingCapability, why});
        if (!d.block.valid() && placedOnly()) return std::unexpected(Error{ErrorCode::InvalidArgument, kPlacedOnly});
        if (d.block.valid())  // RHI-019a
            if (auto why = placementIn(d.block, *textureRequirements(d), d.blockOffset, MemoryKind::DeviceLocal, true))
                return std::unexpected(*why);
        if (Message why = textureFormatViewsProblem(d)) return std::unexpected(Error{ErrorCode::InvalidArgument, why});
        Resource r{ResourceKind::Texture, {}, {}};
        r.texture = viewParent(d);  // RHI-064
        if (d.usage & TextureUsage_Storage) {
            for (uint32_t m = 0; m < d.mipLevels; ++m) {
                RawHandle v = m_resources.acquire({ResourceKind::StorageView, {}, {}});
                if (v.index == kInvalidIndex) {
                    for (RawHandle o : r.storage) m_resources.release(o, m_submitted, m_epochs.stamp());
                    return outOfDescriptors();
                }
                r.storage.push_back(v);
            }
        }
        std::vector<RawHandle> views = r.storage;
        RawHandle h = m_resources.acquire(std::move(r));
        if (h.index == kInvalidIndex) {
            for (RawHandle o : views) m_resources.release(o, m_submitted, m_epochs.stamp());
            return outOfDescriptors();
        }
        return typed<TextureHandle>(h);
    }

    // ---- RHI-019a (DR-0025): memory blocks, with D3D12's alignments (the
    // strictest backend's), and no memory behind them --------------------------

    // RHI-019c: a pretend 8 GB of unified memory, used by nothing.
    Result<MemoryBudget> memoryBudget() const override { return MemoryBudget{true, 8ull << 30, 0, 0, 0}; }

    Result<MemoryBlockHandle> createMemoryBlock(const MemoryBlockDesc& d) override {
        if (Message why = memoryBlockProblem(d)) return std::unexpected(Error{ErrorCode::InvalidArgument, why});
        std::lock_guard lock(m_mutex);
        MemoryBlockDesc kept = d;
        kept.debugName = nullptr;
        RawHandle h = m_blocks.acquire(kept);
        if (h.index == kInvalidIndex) return outOfDescriptors();
        return typed<MemoryBlockHandle>(h);
    }
    void destroy(MemoryBlockHandle h) override {
        std::lock_guard lock(m_mutex);
        if (m_blocks.get(raw(h))) m_blocks.release(raw(h), m_submitted, m_epochs.stamp());
    }
    Result<MemoryRequirements> bufferRequirements(const BufferDesc& d) override {
        if (d.size == 0) return std::unexpected(Error{ErrorCode::InvalidArgument, "buffer size is zero"});
        constexpr uint64_t k64 = 64 << 10;
        return MemoryRequirements{(d.size + k64 - 1) / k64 * k64, k64, 0};
    }
    Result<MemoryRequirements> textureRequirements(const TextureDesc& d) override {
        if (d.width == 0 || d.height == 0 || d.format == Format::Unknown)
            return std::unexpected(Error{ErrorCode::InvalidArgument, "texture extent or format is empty"});
        const FormatInfo f = formatInfo(d.format);
        uint64_t bytes = 0;
        for (uint32_t m = 0; m < std::max(1u, d.mipLevels); ++m)
            bytes += uint64_t((std::max(1u, d.width >> m) + f.blockWidth - 1) / f.blockWidth) *
                     ((std::max(1u, d.height >> m) + f.blockHeight - 1) / f.blockHeight) * f.bytesPerBlock;
        bytes *= uint64_t(std::max(1u, d.depthOrLayers)) * std::max(1u, d.sampleCount);
        const uint64_t align = d.sampleCount > 1 ? 4ull << 20 : 64ull << 10;
        return MemoryRequirements{(bytes + align - 1) / align * align, align,
                                  d.sampleCount > 1 ? uint32_t(MemoryBlockFlag_Msaa) : 0u};
    }
    std::optional<Error> placementIn(MemoryBlockHandle h, const MemoryRequirements& req, uint64_t offset,
                                     MemoryKind memory, bool texture) {
        const MemoryBlockDesc* b = m_blocks.get(raw(h));  // m_mutex held
        if (!b) return Error{ErrorCode::StaleHandle, "placement: not a live memory block"};
        if (Message why = placementProblem(*b, req, offset, memory, texture)) return Error{ErrorCode::InvalidArgument, why};
        return std::nullopt;
    }

    Result<SamplerHandle> createSampler(const SamplerDesc& d) override {
        if (Message why = samplerProblem(d, true)) return std::unexpected(Error{ErrorCode::InvalidArgument, why});  // RHI-066
        std::lock_guard lock(m_mutex);
        RawHandle h = m_samplers.acquire({});
        if (h.index == kInvalidIndex) return outOfDescriptors();
        return typed<SamplerHandle>(h);
    }

    Result<PipelineHandle> createComputePipeline(const ComputePipelineDesc&) override {
        std::lock_guard lock(m_mutex); return newPipeline(); }
    // RHI-018: a cache with nothing to keep; its blob checks as every
    // backend's does, so the C ABI's rules are exercised without a GPU.
    class NullPipelineCache final : public PipelineCache {
    public:
        explicit NullPipelineCache(bool loaded) { m_loaded = loaded; }
    };
    static common::CacheIdentity identity() { return common::CacheIdentityBuilder().text("librhi null device").done(); }
    Result<std::unique_ptr<PipelineCache>> createPipelineCache(std::span<const std::byte> blob) override {
        const bool ok = !blob.empty() && common::unwrapCache(Backend::Null, identity(), blob).has_value();
        return std::unique_ptr<PipelineCache>(new NullPipelineCache(ok));
    }
    Result<std::vector<std::byte>> pipelineCacheData(PipelineCache&) override {
        return common::wrapCache(Backend::Null, identity(), {});
    }

    Result<PipelineHandle> createGraphicsPipeline(const GraphicsPipelineDesc& d) override {
        // RHI-011: claims Wireframe and DepthClamp (nothing to draw, nothing
        // to lack), not ConservativeRaster, so its refusal is testable headless.
        if (Message p = pipelineStateProblem(d, m_caps.features))
            return std::unexpected(Error{ErrorCode::MissingCapability, p});
        std::lock_guard lock(m_mutex);
        return newPipeline();
    }

    void destroy(BufferHandle h) override {
        std::lock_guard lock(m_mutex);
        const Resource* r = m_resources.get(raw(h));
        if (r && r->kind == ResourceKind::Buffer) m_alignmentLoss[r->memory] -= r->placed - r->size;
        releaseResource(raw(h), r && r->kind == ResourceKind::BufferView ? ResourceKind::BufferView : ResourceKind::Buffer);
    }
    uint64_t bufferPlacementBytes(BufferHandle h) override {
        std::lock_guard lock(m_mutex);
        const Resource* r = m_resources.get(raw(h));
        return r && r->kind == ResourceKind::Buffer ? r->placed : 0;
    }

    Result<BufferHandle> createBufferView(BufferHandle b, uint64_t offset, uint64_t size) override {
        std::lock_guard lock(m_mutex);
        const Resource* r = m_resources.get(raw(b));
        if (!r || r->kind != ResourceKind::Buffer)
            return std::unexpected(Error{ErrorCode::StaleHandle, "createBufferView: not a live buffer"});
        if (Message p = bufferViewProblem(r->size, offset, size, m_caps.maxStorageBufferRange))
            return std::unexpected(Error{ErrorCode::InvalidArgument, p});
        RawHandle h = m_resources.acquire({ResourceKind::BufferView, {}, {}, size});
        if (h.index == kInvalidIndex) return outOfDescriptors();
        return typed<BufferHandle>(h);
    }
    uint64_t bufferShaderRange(BufferHandle h) override {
        std::lock_guard lock(m_mutex);
        const Resource* r = m_resources.get(raw(h));
        return r ? std::min(r->size, m_caps.maxStorageBufferRange) : 0;
    }
    uint64_t bufferAddress(BufferHandle) override { return 0; }  // no GPU, no addresses
    void destroy(TextureHandle h) override {
        std::lock_guard lock(m_mutex);
        const Resource* r = m_resources.get(raw(h));
        releaseResource(raw(h), r && r->kind == ResourceKind::TextureView ? ResourceKind::TextureView : ResourceKind::Texture);
    }
    // RHI-064: a view is an index and nothing else here.
    Result<TextureHandle> createTextureView(const TextureViewDesc& d) override {
        std::lock_guard lock(m_mutex);
        const Resource* r = m_resources.get(raw(d.texture));
        if (!r || r->kind != ResourceKind::Texture)
            return std::unexpected(Error{ErrorCode::StaleHandle, "createTextureView: not a live texture"});
        ResolvedView v;
        if (Message p = textureViewProblem(r->texture, d, v)) return std::unexpected(Error{ErrorCode::InvalidArgument, p});
        RawHandle h = m_resources.acquire({ResourceKind::TextureView, {}, {}});
        if (h.index == kInvalidIndex) return outOfDescriptors();
        return typed<TextureHandle>(h);
    }
    void destroy(SamplerHandle h) override {
        std::lock_guard lock(m_mutex); m_samplers.release(raw(h), m_submitted, m_epochs.stamp()); }
    void destroy(PipelineHandle h) override {
        std::lock_guard lock(m_mutex); m_pipelines.release(raw(h), m_submitted, m_epochs.stamp()); }

    // The null backend has no hardware to lack anything: every format, every
    // use its kind allows (formats.h). So it never refuses a format a GPU
    // backend would accept; validation's by-name check runs against it too.
    // No GPU, so no Feature::Timestamps: heaps exist so code paths are the
    // same everywhere, writes record nothing, reads give zeros (RHI-006).
    Result<TimestampHeapHandle> createTimestampHeap(uint32_t count) override {
        std::lock_guard lock(m_mutex);
        if (count == 0) return std::unexpected(Error{ErrorCode::InvalidArgument, "a timestamp heap needs slots"});
        RawHandle h = m_timestampHeaps.acquire(count);
        if (h.index == kInvalidIndex) return std::unexpected(Error{ErrorCode::OutOfMemory, "timestamp heap table full"});
        return typed<TimestampHeapHandle>(h);
    }
    void destroy(TimestampHeapHandle h) override {
        std::lock_guard lock(m_mutex);
        m_timestampHeaps.release(raw(h), m_submitted, m_epochs.stamp());
    }
    // RHI-020: heaps the Null device keeps only to check ranges; every result
    // is 0. Payload: the query count, and the type in the top 32 bits.
    Result<QueryHeapHandle> createQueryHeap(QueryType type, uint32_t count) override {
        std::lock_guard lock(m_mutex);
        if (count == 0) return std::unexpected(Error{ErrorCode::InvalidArgument, "a query heap needs queries"});
        RawHandle h = m_queryHeaps.acquire(uint64_t(count) | (uint64_t(type) << 32));
        if (h.index == kInvalidIndex) return std::unexpected(Error{ErrorCode::OutOfMemory, "query heap table full"});
        return typed<QueryHeapHandle>(h);
    }
    void destroy(QueryHeapHandle h) override {
        std::lock_guard lock(m_mutex);
        m_queryHeaps.release(raw(h), m_submitted, m_epochs.stamp());
    }
    bool readQueries(QueryHeapHandle h, uint32_t first, uint32_t count, uint64_t* results) override {
        std::lock_guard lock(m_mutex);
        const uint64_t* p = m_queryHeaps.get(raw(h));
        if (!p || !rangeInside(first, count, uint32_t(*p))) return false;
        std::fill(results, results + size_t(count) * queryWords(QueryType(*p >> 32)), uint64_t(0));
        return true;
    }
    bool readTimestamps(TimestampHeapHandle h, uint32_t first, uint32_t count, uint64_t* ticks) override {
        std::lock_guard lock(m_mutex);
        const uint32_t* size = m_timestampHeaps.get(raw(h));
        if (!size || !rangeInside(first, count, *size)) return false;
        for (uint32_t i = 0; i < count; ++i) ticks[i] = 0;
        return true;
    }
    uint64_t timestampFrequency() const override { return 0; }

    uint32_t formatSupport(Format f) const override {
        const FormatInfo i = formatInfo(f);
        if (f == Format::Unknown) return 0;
        // RHI-013: 2 and 4 samples (not 8) for depth and non-integer targets,
        // so a refused count is testable without a GPU.
        constexpr uint32_t ms = FormatSupport_Msaa2 | FormatSupport_Msaa4;
        if (i.flags & FormatFlag_Depth) return FormatSupport_Sampled | FormatSupport_DepthStencil | ms;
        if (i.flags & FormatFlag_Compressed) return FormatSupport_Sampled;
        return FormatSupport_Sampled | FormatSupport_Storage | FormatSupport_StorageWrite | FormatSupport_RenderTarget | FormatSupport_Blend |
               ((i.flags & FormatFlag_Integer) ? 0u : ms);
    }

    uint32_t storageIndex(TextureHandle t, uint32_t mip) override {
        std::lock_guard lock(m_mutex);
        const Resource* r = m_resources.get(raw(t));
        if (!r || r->kind != ResourceKind::Texture || mip >= r->storage.size()) return kInvalidIndex;
        return r->storage[mip].index;
    }

    void* mappedPointer(BufferHandle h) override {
        std::lock_guard lock(m_mutex);
        Resource* r = m_resources.get(raw(h));
        if (!r || r->kind != ResourceKind::Buffer || r->host.empty()) return nullptr;
        return r->host.data();
    }

    CommandList* beginCommandList(QueueType queue) override {
        if (!validQueue(queue)) return nullptr;  // RHI-061
        std::lock_guard lock(m_mutex);
        if (m_freeLists.empty()) {
            m_allLists.push_back(std::make_unique<NullCommandList>());
            m_freeLists.push_back(m_allLists.back().get());
        }
        NullCommandList* cl = m_freeLists.back();
        m_freeLists.pop_back();
        cl->queue = queue;
        cl->epoch = m_epochs.begin();  // RHI-042
        return cl;
    }

    // The null backend completes nothing until a CPU wait, so a GPU-side wait
    // has nothing to order; it is accepted and ignored.
    void discard(CommandList* cl) override {
        std::lock_guard lock(m_mutex);
        m_epochs.end(static_cast<NullCommandList*>(cl)->epoch);
        m_freeLists.push_back(static_cast<NullCommandList*>(cl));
    }

    TimelineValue submit(QueueType queue, std::span<CommandList* const> lists, std::span<const QueueWait>,
                         std::span<const TimelinePoint>, std::span<const TimelinePoint>) override {
        if (!validQueue(queue)) return 0;  // RHI-061
        std::lock_guard lock(m_mutex);
        const TimelineValue value = m_loss ? 0 : ++m_submitted[size_t(queue)];  // RHI-032: 0 when lost
        for (CommandList* cl : lists) {
            m_epochs.end(static_cast<NullCommandList*>(cl)->epoch);  // RHI-042: after its value is counted
            m_freeLists.push_back(static_cast<NullCommandList*>(cl));
        }
        return value;
    }

    // RHI-063: no native queue; fn still runs with submissions held off.
    TimelineValue runQueueLocked(QueueType queue, void (*fn)(void*, void*), void* user) override {
        std::lock_guard lock(m_mutex);
        fn(nullptr, user);
        return validQueue(queue) ? m_submitted[size_t(queue)] : 0;
    }
    TimelineValue submittedValue(QueueType queue) const override {
        if (!validQueue(queue)) return 0;
        std::lock_guard lock(m_mutex);
        return m_submitted[size_t(queue)];
    }

    TimelineValue completedValue(QueueType queue) const override {
        if (!validQueue(queue)) return 0;  // RHI-061
        std::lock_guard lock(m_mutex); return m_completed[size_t(queue)]; }

    void wait(QueueType queue, TimelineValue value) override {
        if (!validQueue(queue)) return;  // RHI-061
        std::lock_guard lock(m_mutex);
        size_t q = size_t(queue);
        if (value > m_completed[q]) m_completed[q] = value < m_submitted[q] ? value : m_submitted[q];
        collect();
    }

    void waitIdle() override {
        std::lock_guard lock(m_mutex);
        m_completed = m_submitted;
        collect();
    }

    std::optional<Error> lost() const override { return m_loss.get(); }
    MemoryStats memoryStats() const override {  // no GPU memory, no blocks: only what alignment would cost
        std::lock_guard lock(m_mutex);
        MemoryStats out;
        for (size_t k = 0; k < 3; ++k) out.kinds[k].alignmentLossBytes = m_alignmentLoss[k];
        return out;
    }
    void simulateLoss() override { m_loss.mark("device lost (simulated by rhiSimulateDeviceLoss)"); }

private:
    static constexpr uint32_t kMaxResources = 1u << 20;
    static constexpr uint32_t kMaxSamplers = 2048;  // D3D12's shader-visible limit

    static std::unexpected<Error> outOfDescriptors() {
        return std::unexpected(Error{ErrorCode::OutOfDescriptors, "bindless index space exhausted"});
    }

    Result<PipelineHandle> newPipeline() {
        RawHandle h = m_pipelines.acquire({});
        if (h.index == kInvalidIndex)
            return std::unexpected(Error{ErrorCode::OutOfMemory, "pipeline table exhausted"});
        return typed<PipelineHandle>(h);
    }

    void releaseResource(RawHandle h, ResourceKind kind) {
        const Resource* r = m_resources.get(h);
        if (!r || r->kind != kind) return;
        std::vector<RawHandle> views = r->storage;
        m_resources.release(h, m_submitted, m_epochs.stamp());
        for (RawHandle v : views) m_resources.release(v, m_submitted, m_epochs.stamp());
    }

    void collect() {
        m_resources.collect(m_completed, &m_epochs, &m_submitted);
        m_samplers.collect(m_completed, &m_epochs, &m_submitted);
        m_pipelines.collect(m_completed, &m_epochs, &m_submitted);
        m_timestampHeaps.collect(m_completed, &m_epochs, &m_submitted);
        m_queryHeaps.collect(m_completed, &m_epochs, &m_submitted);
        m_blocks.collect(m_completed, &m_epochs, &m_submitted);
    }

    // The null backend is trivial, so one lock around every call is the whole
    // threading story (RHI-007); it is what CI's Thread Sanitizer lane runs.
    mutable std::mutex m_mutex;
    uint64_t m_alignmentLoss[3] = {};  // RHI-040, under m_mutex
    LossState m_loss;
    Capabilities m_caps;
    BackendOptions m_options;  // RHI-019c: before the pools, which use its allocator
    HandlePool<Resource> m_resources{kMaxResources};
    HandlePool<Empty> m_samplers{kMaxSamplers};
    HandlePool<Empty> m_pipelines{1u << 16};
    HandlePool<uint32_t> m_timestampHeaps{1u << 12};  // payload: slot count
    HandlePool<uint64_t> m_queryHeaps{1u << 12};      // RHI-020
    HandlePool<MemoryBlockDesc> m_blocks{1u << 12};   // RHI-019a
    QueueValues m_submitted{};
    QueueValues m_completed{};
    std::vector<std::unique_ptr<NullCommandList>> m_allLists;
    std::vector<NullCommandList*> m_freeLists;
    common::RecordingEpochs m_epochs;  // RHI-042: the lists recording now
};

}  // namespace

std::unique_ptr<Device> createNullDevice(const BackendOptions& options) { return std::make_unique<NullDevice>(options); }

}  // namespace rhi::core::detail
