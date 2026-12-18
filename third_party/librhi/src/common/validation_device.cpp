// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// validation_device.cpp — wraps any backend and checks what the CPU can know
// (design-api.md §4.6). NVRHI's nvrhi::validation::createDevice is the model.
//
// Checked here:
//   - every handle on use: live, current generation, and the right kind
//     (buffers and textures share one index space, so a texture's index passed
//     as a buffer is a real, silent bug on the GPU);
//   - buffer usage flags against how a buffer is used (indirect args, index);
//   - root-constant word 0 is reserved for the draw ID (rhi/indirect.h);
//   - rendering scopes balance, and draws happen only inside one;
//   - every handle a command list used is still live when it is submitted;
//   - a wait never targets a value that has not been submitted (a deadlock),
//     on the CPU (wait) or on the GPU (submit's waits, RHI-004);
//   - texture copies: row pitch a multiple of 256, buffer offset of 512;
//   - the copy queue never changes a texture's layout (Common there);
//   - timestamps: inside the heap, on the graphics or compute queue, each
//     slot at most once per command list, read only once written.
// Not checked here: what a shader actually indexes. That is GPU-assisted
// validation's job (Vulkan) and GPU-based validation's (D3D12).
#include "validation_device.h"

#include "aliasing.h"
#include "layouts.h"
#include "fatal.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <vector>

#include "handle_pool.h"
#include "core/formats.h"

namespace rhi::core::detail {
namespace {

enum class Kind : uint8_t { Buffer, Texture, Sampler, Pipeline, StorageView, TimestampHeap, BufferView, MemoryBlock, QueryHeap, TextureView };

// Buffers, textures, views and per-mip storage share the resource heap's
// index space; samplers, pipelines and timestamp heaps each have their own.
bool sameSpace(Kind a, Kind b) {
    auto space = [](Kind k) {
        return k == Kind::Sampler ? 1 : k == Kind::Pipeline ? 2 : k == Kind::TimestampHeap ? 3 : k == Kind::MemoryBlock ? 4
               : k == Kind::QueryHeap ? 5 : 0;
    };
    return space(a) == space(b);
}

const char* kindName(Kind k) {
    switch (k) {
        case Kind::Buffer: return "buffer";
        case Kind::Texture: return "texture";
        case Kind::Sampler: return "sampler";
        case Kind::Pipeline: return "pipeline";
        case Kind::StorageView: return "per-mip storage index";
        case Kind::TimestampHeap: return "timestamp heap";
        case Kind::BufferView: return "buffer view";
        case Kind::MemoryBlock: return "memory block";
        case Kind::QueryHeap: return "query heap";
        case Kind::TextureView: return "texture view";
    }
    return "?";
}

struct Tracked {
    uint32_t generation;
    Kind kind;
    uint32_t usage;  // BufferUsage / TextureUsage bits
    uint32_t mips = 0, layers = 0;  // textures
    std::vector<uint32_t> storage;  // textures: per-mip storage indices
    uint32_t parent = kInvalidIndex;  // buffer and texture views: their resource's index (RHI-034, RHI-064)
    uint32_t views = 0;               // buffers and textures: live views of them
    TextureDimension dim = TextureDimension::Tex2D;  // textures (RHI-064)
    uint32_t viewMip = 0, viewLayer = 0;             // texture views: their first mip and layer (RHI-064)
    uint32_t width = 0, height = 0;   // textures: for the bytes a copy spans (RHI-035)
    uint32_t depth = 1;               // textures: a 3D texture's depth (ABI 0.36)
    Format format = Format::Unknown;
    Layout home = Layout::ShaderRead;  // textures: between lists (RHI-041)
    BufferWriter writer = BufferWriter::Any;  // buffers: the queue that writes them (RHI-040)
    bool wasteful = false;                    // buffers: most of the placement is alignment (RHI-040)
    uint32_t samples = 1;                     // RHI-013: textures and graphics pipelines
    // RHI-019a: a placed buffer or texture's block (index, generation); a
    // block's count of live resources placed in it.
    RawHandle block{kInvalidIndex, 0};
    uint32_t placed = 0;
    // RHI-019b: a placed resource's bytes in its block, and whether it has
    // the memory now (in submission order: replayed at submit).
    uint64_t placedBegin = 0, placedEnd = 0;
    bool active = true;
    uint64_t bytes = UINT64_MAX;  // RHI-058: a buffer's size (unknown: no range check)
};

// A pipeline's Tracked::usage: which draws (or dispatches) it takes.
constexpr uint32_t kPipelineCompute = 1, kPipelineVertex = 2, kPipelineMesh = 3;

struct Used {
    RawHandle handle;
    Kind kind;
};

class ValidationDevice;

class ValidationCommandList final : public CommandList {
public:
    ValidationCommandList(ValidationDevice& dev, CommandList* inner, QueueType queue)
        : m_dev(dev), m_inner(inner), m_queue(queue) {}

    CommandList* inner() const { return m_inner; }
    QueueType queue() const { return m_queue; }
    bool renderingOpen() const { return m_rendering; }
    bool recording() const { return m_busy.load(); }
    // A barrier with no work after it in this list (see barrier()).
    bool endsWithBarrier() const { return m_trailingBarrier; }
    const std::vector<Used>& used() const { return m_used; }
    // RHI-042: whether this list (still recording) has used the handle.
    bool uses(RawHandle h, Kind kind) {  // index spaces differ by kind (samplers, pipelines)
        std::lock_guard lock(m_usedMutex);
        for (const Used& u : m_used)
            if (u.handle.index == h.index && u.handle.generation == h.generation && sameSpace(u.kind, kind)) return true;
        return false;
    }

    void refused(Message why) override;  // RHI-061
    void barrier(std::span<const Barrier> barriers) override;
    void transition(std::span<const Transition> transitions) override;
    void setPipeline(PipelineHandle pipeline) override;
    void setRootConstants(uint32_t firstWord, std::span<const uint32_t> words) override;
    void setStencilReference(uint32_t reference) override;
    void dispatch(uint32_t x, uint32_t y, uint32_t z) override;
    void dispatchIndirect(BufferHandle args, uint64_t offset) override;
    void beginRendering(const RenderingDesc& desc) override;
    void endRendering() override;
    void drawIndexedIndirectCount(BufferHandle indexBuffer, BufferHandle args, uint64_t argsOffset, BufferHandle count,
                                  uint64_t countOffset, uint32_t maxDraws) override;
    void drawInstanced(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance,
                       uint32_t drawId) override;
    // RHI-012
    void drawIndexed(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset,
                     uint32_t firstInstance, uint32_t drawId) override;
    void drawIndirect(BufferHandle args, uint64_t argsOffset, uint32_t drawCount) override;
    void drawIndexedIndirect(BufferHandle args, uint64_t argsOffset, uint32_t drawCount) override;
    void setViewport(const Viewport& v) override;
    void setScissor(uint32_t x, uint32_t y, uint32_t width, uint32_t height) override;
    void setBlendConstants(const float rgba[4]) override;
    void setIndexBuffer(BufferHandle buffer, uint64_t offset, IndexType type) override;
    bool vertexDrawChecks(const char* what);
    uint32_t m_passWidth = 0, m_passHeight = 0;  // RHI-012: the open pass's extent
    RenderingDesc m_pass{};                       // RHI-065: the open pass's attachments
    RawHandle m_indexBuffer{kInvalidIndex, 0};   // RHI-012: list state
    uint32_t m_passSamples = 1, m_boundSamples = 1;  // RHI-013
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
    void beginQuery(QueryHeapHandle heap, uint32_t index) override;
    void endQuery(QueryHeapHandle heap, uint32_t index) override;
    void resolveQueries(QueryHeapHandle heap, uint32_t first, uint32_t count, BufferHandle dst,
                        uint64_t offset) override;
    void beginLabel(const char* name, const float* color) override;
    void buildAccelStruct(const AccelBuildDesc& d) override;  // RHI-022
    void endLabel() override;
    void insertLabel(const char* name, const float* color) override;
    uint32_t openQueries() const { return uint32_t(m_openQueries.size()); }
    uint32_t openLabels() const { return uint32_t(m_labels.size()); }
    const std::vector<TimestampHeapHandle>& writtenHeaps() const { return m_writtenHeaps; }

private:
    // One thread at a time per command list (RHI-007). A list may move between
    // threads, but two threads inside it at once is a data race.
    struct Recording {
        explicit Recording(ValidationCommandList& l);
        ~Recording() {
            if (owner) list.m_busy.store(false);
        }
        ValidationCommandList& list;
        bool owner = false;
    };
    std::atomic<bool> m_busy{false};
public:
    uint64_t begunAt = 0;       // RHI-043: the device's submission count at begin
    bool reportedOpen = false;  // left open too long, said once
private:
    std::mutex m_usedMutex;  // RHI-042: m_used, which a destroy on another thread scans
    std::vector<TimestampHeapHandle> m_writtenHeaps;
    std::vector<std::pair<uint32_t, uint32_t>> m_writtenSlots;  // (heap index, slot)

    bool use(RawHandle h, Kind kind, uint32_t requiredUsage, const char* what);

    // RHI-035: layouts as the backend tracks them (a mirror), and hazards
    // between the accesses the RHI sees. Shaders reach resources by index, so
    // a dispatch or draw counts as a possible write to any storage resource,
    // and as a possible read of any resource a shader can see.
    common::ListLayouts m_layouts;
    struct Pending {
        uint32_t stages;                 // the writer's
        RawHandle resource;              // invalid: any storage resource (a compute shader's write)
        Kind kind = Kind::Buffer;
        uint64_t begin = 0, end = UINT64_MAX;  // buffers: the bytes written
        uint32_t visible = 0;            // stages a barrier made it visible to
        std::vector<std::pair<uint32_t, uint32_t>> scoped{};  // (index, stages) from scoped barriers
        bool reported = false;
    };
    std::vector<Pending> m_writes;
    std::vector<std::pair<RawHandle, bool>> m_touched;  // (resource, written): cross-queue checks at submit
    void checkWriter(RawHandle r, const char* what);
    void access(RawHandle r, Kind kind, uint32_t stages, bool write, const char* what, uint64_t begin = 0,
                uint64_t end = UINT64_MAX);
    void shaderWork(uint32_t stages, const char* what);
    std::vector<std::pair<uint32_t, const char*>> m_reported;  // one report per resource and command kind
    bool once(uint32_t index, const char* what) {
        for (auto [i, w] : m_reported)
            if (i == index && w == what) return false;
        m_reported.emplace_back(index, what);
        return true;
    }
    void cover(uint32_t srcStages, uint32_t dstStages, RawHandle scope);
    void checkLayout(TextureHandle t, std::initializer_list<Layout> allowed, const char* what, uint32_t mip = 0,
                     uint32_t layer = 0, uint32_t layerCount = 1);
    // RHI-064 phase 2: a colour or depth attachment, a texture or a view of
    // one mip and layer of it: used, its layout checked there, its access
    // recorded on the texture.
    void attachment(TextureHandle t, uint32_t usage, Layout layout, uint32_t stages, const char* what);
    void reportLayout(Layout l, const char* what);
    // RHI-015: the region resolved against the texture, or reported (null).
    std::optional<TextureRegion> region(TextureHandle t, const TextureRegion& r, const char* what);
    // The bytes a texture copy of `r` spans in its buffer: rowPitch per block row.
    uint64_t textureCopyBytes(TextureHandle t, const TextureRegion& r, uint32_t rowPitch);
    bool textureCopyFits(TextureHandle t, const TextureRegion& r, RawHandle buffer, uint64_t offset, uint32_t rowPitch,
                         const char* what);
    bool bufferRangeFits(RawHandle buffer, uint64_t offset, uint64_t bytes, const char* what);

    // RHI-038: what each prepare saw, so execute can check nothing it read
    // has changed (Metal read it at prepare; Vulkan and D3D12 read at execute).
    struct Prepared {
        IndirectSet set;
        IndirectDesc desc;
        uint32_t root[kRootConstantWords];
        size_t writes;  // m_writes.size() at prepare
    };
    std::vector<Prepared> m_prepared;
    uint32_t m_root[kRootConstantWords] = {};

    ValidationDevice& m_dev;
    CommandList* m_inner;
    QueueType m_queue;
    bool m_rendering = false;
    bool m_pipelineSet = false;
    uint32_t m_graphicsKind = 0;  // the bound graphics pipeline's kPipeline*
    bool m_trailingBarrier = false;
    std::vector<bool> m_labels;  // RHI-016: open labels, each true if begun inside a pass
    // RHI-020: queries begun and not ended (heap index, query, inside a pass),
    // the queries begun in this list, and the open pass's occlusion heap.
    struct OpenQuery {
        uint32_t heap, index;
        bool inPass;
    };
    std::vector<OpenQuery> m_openQueries;
    std::vector<std::pair<uint32_t, uint32_t>> m_usedQueries;
    QueryHeapHandle m_passQueries{};
    // The open pass: did anything draw, and is every attachment discarded?
    bool m_passDrew = false, m_passDiscardsAll = false;
    std::vector<Used> m_used;
public:
    common::ListLayouts& layouts() { return m_layouts; }
    const std::vector<std::pair<RawHandle, bool>>& touched() const { return m_touched; }
    // RHI-019b: in order, the aliasing barriers (activate) and the named uses
    // of placed resources, replayed at submit against who has the memory.
    struct AliasEvent {
        RawHandle resource;
        bool activate;
        const char* what;
    };
    const std::vector<AliasEvent>& aliasEvents() const { return m_alias; }
    std::vector<AliasEvent> m_alias;
private:
    // Any GPU work after a barrier gives it something to order.
    void work() { m_trailingBarrier = false; }
};


class ValidationDevice final : public Device {
public:
    ValidationDevice(std::unique_ptr<Device> inner, ValidationCallback cb, void* user)
        : m_inner(std::move(inner)), m_cb(cb), m_user(user) {
        initChecks();
    }

    // Destroying the device is "alone" in the threading contract (RHI-007).
    ~ValidationDevice() override {
        if (m_calls.load() != 0) report("destroyDevice: another call on this device is still in progress");
        if (m_checkSizes) {  // RHI-031: what the last work recorded
            m_inner->waitIdle();
            readChecks();
            m_inner->destroy(m_checkSizes.handle);
            m_inner->destroy(m_checkReport.handle);
        }
    }

    // May be called from any thread that calls the API: the callback must be
    // thread-safe (rhi.h says so).
    void report(const std::string& msg) {
        if (m_cb) {
            m_cb(msg, m_user);
            return;
        }
        std::fprintf(stderr, "rhi validation: %s\n", msg.c_str());
        rhi::detail::fatal();
    }

    // Returns false (after reporting) when `h` is not a live handle of `kind`.
    bool check(RawHandle h, Kind kind, const char* what, uint32_t requiredUsage = 0) {
        if (h.index == kInvalidIndex) {
            report(std::string(what) + ": invalid " + kindName(kind) + " handle");
            return false;
        }
        std::string problem;
        {
            std::shared_lock lock(m_mutex);
            const Table& table = tableFor(kind);
            auto it = table.find(h.index);
            if (it == table.end() || it->second.generation != h.generation)
                problem = std::string(what) + ": stale or unknown " + kindName(kind) + " handle (index " +
                          std::to_string(h.index) + ", generation " + std::to_string(h.generation) + ")";
            else if (it->second.kind != kind)
                problem = std::string(what) + ": index " + std::to_string(h.index) + " is a " +
                          kindName(it->second.kind) + ", used as a " + kindName(kind);
            else if ((it->second.usage & requiredUsage) != requiredUsage)
                problem = std::string(what) + ": " + kindName(kind) + " " + std::to_string(h.index) +
                          " lacks the usage flag this call needs";
        }
        if (problem.empty()) return true;
        report(problem);  // outside the lock: the callback may call back into the API
        return false;
    }

    Backend backend() const override { return m_inner->backend(); }
    const Capabilities& capabilities() const override { return m_inner->capabilities(); }

    Result<BufferHandle> createBuffer(const BufferDesc& d) override {
        Call c(*this);
        if (d.exportable && !capabilities().has(Feature::ExternalMemory))
            report("createBuffer: exportable on a device without Feature::ExternalMemory");
        if (d.exportable && d.memory != MemoryKind::DeviceLocal)
            report("createBuffer: an exportable buffer must be DeviceLocal");
        if (uint8_t(d.writer) > uint8_t(BufferWriter::Any)) report("createBuffer: not a known BufferWriter");
        if (!placementChecked("createBuffer", d.block))
            return std::unexpected(Error{ErrorCode::StaleHandle, "placement: not a live memory block"});
        auto r = m_inner->createBuffer(d);
        if (!r) {
            reportPlacementFailure("createBuffer", d.block, r.error());
            return r;
        }
        track(raw(*r), Kind::Buffer, d.usage);
        setBufferBytes(raw(*r), d.size);  // RHI-058
        if (d.block.valid())
            if (auto req = m_inner->bufferRequirements(d)) placedIn(raw(*r), d.block, d.blockOffset, req->size);
        checkBufferEntry(*r);
        // RHI-040: many buffers that are mostly alignment (D3D12 places a
        // buffer of its own at 64 KB without tight alignment). The 4 KB floor
        // keeps a few hundred bytes of padding on Metal or Vulkan quiet.
        const uint64_t placed = m_inner->bufferPlacementBytes(*r);
        const bool wasteful = placed > 2 * d.size && placed - d.size >= 4096;
        bool warn = false;
        {
            std::unique_lock lock(m_mutex);
            Tracked& t = m_resources[r->index];
            t.writer = d.writer;
            t.wasteful = wasteful;
            if (wasteful && ++m_wasteful > kWastefulBuffers && !m_warnedWasteful) warn = m_warnedWasteful = true;
        }
        if (warn)
            report("createBuffer: more than " + std::to_string(kWastefulBuffers) +
                   " live buffers each use less than half of their placement (" + std::to_string(placed) +
                   " bytes for " + std::to_string(d.size) +
                   " here). Put small buffers in one buffer and use views of it (createBufferView), or, on D3D12, "
                   "give them one writing queue: RHI_BUFFER_WRITER_ANY buffers are placed alone (RHI-040). "
                   "Reported once");
        return r;
    }
    uint64_t bufferPlacementBytes(BufferHandle h) override { return m_inner->bufferPlacementBytes(h); }

    // ---- RHI-019a (DR-0025): the caller's memory blocks ---------------------

    void setPlacedOnly(bool on) override {
        Device::setPlacedOnly(on);
        m_inner->setPlacedOnly(on);  // after initChecks: the check tables are librhi's own
    }
    Result<MemoryBlockHandle> createMemoryBlock(const MemoryBlockDesc& d) override {
        Call c(*this);
        if (Message why = memoryBlockProblem(d)) report(std::string("createMemoryBlock: ") + why.c_str());
        auto r = m_inner->createMemoryBlock(d);
        if (r) track(raw(*r), Kind::MemoryBlock, 0);
        return r;
    }
    void destroy(MemoryBlockHandle h) override {
        uint32_t placed = 0;
        {
            std::shared_lock lock(m_mutex);
            auto it = m_blocks.find(h.index);
            if (it != m_blocks.end() && it->second.generation == h.generation) placed = it->second.placed;
        }
        if (placed)
            report("destroy: the memory block still holds " + std::to_string(placed) +
                   " live buffer(s) or texture(s); destroy them first (the memory stays until they are gone, so "
                   "this is safe, but the block is not free for reuse)");
        untrack(raw(h), Kind::MemoryBlock, [&] { m_inner->destroy(h); });
    }
    Result<MemoryRequirements> bufferRequirements(const BufferDesc& d) override {
        Call c(*this);
        return m_inner->bufferRequirements(d);
    }
    Result<MemoryRequirements> textureRequirements(const TextureDesc& d) override {
        Call c(*this);
        return m_inner->textureRequirements(d);
    }
    // Before a create: the block, if any, is live; with placedOnly, there is one.
    bool placementChecked(const char* what, MemoryBlockHandle block) {
        if (!block.valid()) {
            if (placedOnly()) report(std::string(what) + ": " + kPlacedOnly.c_str());
            return true;
        }
        return check(raw(block), Kind::MemoryBlock, what);
    }
    void reportPlacementFailure(const char* what, MemoryBlockHandle block, const Error& e) {
        if (block.valid() && e.code == ErrorCode::InvalidArgument)
            report(std::string(what) + ": " + std::string(e.message.view()));
    }
    // After a create: the resource counts against its block.
    void placedIn(RawHandle resource, MemoryBlockHandle block, uint64_t offset, uint64_t bytes) {
        if (!block.valid()) return;
        std::unique_lock lock(m_mutex);
        auto it = m_blocks.find(block.index);
        if (it == m_blocks.end() || it->second.generation != block.generation) return;
        ++it->second.placed;
        Tracked& t = m_resources[resource.index];
        t.block = raw(block);
        t.placedBegin = offset;
        t.placedEnd = offset + bytes;
        // RHI-019b: over memory another live resource has, it is away until
        // its first aliasing barrier.
        bool shared = false;
        for (const auto& [i, o] : m_resources)
            shared = shared || (i != resource.index && overlap(o, t));
        t.active = !shared;
    }
    static bool overlap(const Tracked& a, const Tracked& b) {
        return a.block.index != kInvalidIndex && a.block.index == b.block.index &&
               a.block.generation == b.block.generation && a.placedBegin < b.placedEnd && b.placedBegin < a.placedEnd;
    }
    // RHI-019b: whether a live resource is placed in a caller's block.
    bool placed(RawHandle h) {
        std::shared_lock lock(m_mutex);
        auto it = m_resources.find(h.index);
        return it != m_resources.end() && it->second.generation == h.generation && it->second.block.index != kInvalidIndex;
    }
    // Its placement as the shared layout code takes it (the block by index).
    common::Placement placementOf(RawHandle h) {
        std::shared_lock lock(m_mutex);
        auto it = m_resources.find(h.index);
        if (it == m_resources.end() || it->second.generation != h.generation || it->second.block.index == kInvalidIndex)
            return {};
        return {reinterpret_cast<const void*>(uintptr_t(it->second.block.index) + 1), it->second.placedBegin,
                it->second.placedEnd};
    }

    // RHI-040: the queue that may write a buffer (a view: its buffer's).
    BufferWriter writerOf(RawHandle h) {
        std::shared_lock lock(m_mutex);
        auto it = m_resources.find(h.index);
        if (it == m_resources.end() || it->second.generation != h.generation) return BufferWriter::Any;
        if (it->second.kind == Kind::BufferView) {
            auto p = m_resources.find(it->second.parent);
            return p == m_resources.end() ? BufferWriter::Any : p->second.writer;
        }
        return it->second.writer;
    }
    // RHI-039 (DR-0021): interop passes through; the imported buffer is
    // tracked like any other.
    Result<ExternalHandle> exportBuffer(BufferHandle h) override {
        Call c(*this);
        if (!check(raw(h), Kind::Buffer, "exportBuffer")) return std::unexpected(Error{ErrorCode::StaleHandle, "stale buffer"});
        return m_inner->exportBuffer(h);
    }
    Result<BufferHandle> importBuffer(const ImportBufferDesc& d) override {
        Call c(*this);
        if (!capabilities().has(Feature::ExternalMemory)) report("importBuffer: no Feature::ExternalMemory");
        if (d.size > d.handle.size) report("importBuffer: size is past the exported memory");
        auto r = m_inner->importBuffer(d);
        if (r) track(raw(*r), Kind::Buffer, d.usage);
        if (r) setBufferBytes(raw(*r), d.size);  // RHI-058
        if (r) checkBufferEntry(*r);
        return r;
    }
    Result<std::unique_ptr<SharedTimeline>> createSharedTimeline(uint64_t initial) override {
        Call c(*this);
        if (!capabilities().has(Feature::ExternalTimeline)) report("createSharedTimeline: no Feature::ExternalTimeline");
        return m_inner->createSharedTimeline(initial);
    }
    Result<std::unique_ptr<SharedTimeline>> importSharedTimeline(const ExternalHandle& h) override {
        Call c(*this);
        if (!capabilities().has(Feature::ExternalTimeline)) report("importSharedTimeline: no Feature::ExternalTimeline");
        return m_inner->importSharedTimeline(h);
    }
    uint32_t formatSupport(Format f) const override { return m_inner->formatSupport(f); }

    Result<TextureHandle> createTexture(const TextureDesc& d) override {
        Call c(*this);
        // RHI-008: an unsupported format is an error at creation, by name,
        // never a silent substitute.
        const uint32_t need = supportNeeded(d.usage), have = m_inner->formatSupport(d.format);
        if ((have & need) != need) {
            static const char* uses[] = {"sampled", "storage", "render-target", "blend", "depth-stencil",
                                         "",        "",        "",              "storage"};
            std::string missing;
            for (int b = 0; b < 9; ++b)
                if (uses[b][0] && ((need & ~have) & (1u << b)))
                    missing += std::string(missing.empty() ? "" : ", ") + uses[b];
            report(std::string("createTexture: format ") + formatInfo(d.format).name + " does not support " + missing +
                   " use on this device");
        }
        if (d.homeLayout != Layout::Undefined && !homeAllowed(d.usage, d.homeLayout))
            report("createTexture: the home layout is one this texture's usage cannot have (RHI-041)");
        if (Message why = textureSampleProblem(d, m_inner->formatSupport(d.format)))  // RHI-013
            report(std::string("createTexture: ") + why.c_str());
        if (Message why = textureFormatViewsProblem(d)) report(std::string("createTexture: ") + why.c_str());  // RHI-064
        if (!placementChecked("createTexture", d.block))
            return std::unexpected(Error{ErrorCode::StaleHandle, "placement: not a live memory block"});
        auto r = m_inner->createTexture(d);
        if (!r) {
            reportPlacementFailure("createTexture", d.block, r.error());
            return r;
        }
        Tracked t{r->generation, Kind::Texture, d.usage, d.mipLevels,
                  d.dimension == TextureDimension::Cube ? 6u : d.dimension == TextureDimension::Tex3D ? 1u : d.depthOrLayers,
                  {}};
        std::vector<uint32_t> missing;
        if (d.usage & TextureUsage_Storage)
            for (uint32_t m = 0; m < d.mipLevels; ++m) {
                uint32_t v = m_inner->storageIndex(*r, m);
                if (v == kInvalidIndex)
                    missing.push_back(m);
                else
                    t.storage.push_back(v);
            }
        {
            std::unique_lock lock(m_mutex);
            for (uint32_t v : t.storage) m_resources[v] = {0, Kind::StorageView, 0, 0, 0, {}};
            t.home = homeLayout(d.usage, d.homeLayout);
            // RHI-041: the RHI brings a new texture home before its first use.
            m_truth[r->index] = {r->generation, std::max(1u, t.mips),
                                 std::vector<Layout>(size_t(std::max(1u, t.mips)) * std::max(1u, t.layers), t.home)};
            t.width = d.width;
            t.depth = d.dimension == TextureDimension::Tex3D ? std::max(d.depthOrLayers, 1u) : 1u;
            t.height = d.height;
            t.format = d.format;
            t.samples = d.sampleCount;  // RHI-013
            t.dim = d.dimension;         // RHI-064
            m_resources[r->index] = std::move(t);
        }
        if (d.block.valid())
            if (auto req = m_inner->textureRequirements(d)) placedIn(raw(*r), d.block, d.blockOffset, req->size);
        for (uint32_t m : missing)
            report("createTexture: the backend gave a storage texture no storage index for mip " + std::to_string(m));
        // RHI-031: each storage mip's extent, for the image atomics' checks.
        if (d.usage & TextureUsage_Storage)
            for (uint32_t m = 0; m < d.mipLevels; ++m)
                if (uint32_t v = m_inner->storageIndex(*r, m); v != kInvalidIndex)
                    checkEntry(v, std::max(1u, d.width >> m), std::max(1u, d.height >> m));
        return r;
    }

    uint32_t storageIndex(TextureHandle h, uint32_t mip) override {
        Call c(*this);
        if (!check(raw(h), Kind::Texture, "storageIndex")) return kInvalidIndex;
        uint32_t usage = 0, mips = 0;
        {
            std::shared_lock lock(m_mutex);
            auto it = m_resources.find(h.index);
            if (it != m_resources.end()) usage = it->second.usage, mips = it->second.mips;
        }
        if (!(usage & TextureUsage_Storage)) {
            report("storageIndex: texture " + std::to_string(h.index) + " was not created with storage usage");
            return kInvalidIndex;
        }
        if (mip >= mips) {
            report("storageIndex: mip " + std::to_string(mip) + " is outside a texture with " + std::to_string(mips) +
                   " mips");
            return kInvalidIndex;
        }
        return m_inner->storageIndex(h, mip);
    }

    // The mip and layer counts of a live texture, for range checks. A copy:
    // another thread may destroy the texture right after.
    // RHI-058: a buffer's bytes, for the copies' range checks (UINT64_MAX:
    // unknown, so unchecked).
    void setBufferBytes(RawHandle h, uint64_t bytes) {
        std::unique_lock lock(m_mutex);
        m_resources[h.index].bytes = bytes;
    }
    uint64_t bufferBytes(RawHandle h) {
        std::shared_lock lock(m_mutex);
        auto it = m_resources.find(h.index);
        return it != m_resources.end() && it->second.generation == h.generation && it->second.kind == Kind::Buffer
                   ? it->second.bytes
                   : UINT64_MAX;
    }
    bool textureSize(TextureHandle h, uint32_t& width, uint32_t& height, Format& format) {
        std::shared_lock lock(m_mutex);
        auto it = m_resources.find(h.index);
        if (it == m_resources.end() || it->second.kind != Kind::Texture || it->second.generation != h.generation ||
            !it->second.width)
            return false;
        width = it->second.width;
        height = it->second.height;
        format = it->second.format;
        return true;
    }
    uint32_t textureDepth(TextureHandle h) {  // ABI 0.36: 1 unless 3D (or unknown)
        std::shared_lock lock(m_mutex);
        auto it = m_resources.find(h.index);
        return it != m_resources.end() && it->second.kind == Kind::Texture && it->second.generation == h.generation
                   ? it->second.depth
                   : 1u;
    }
    bool textureExtent(TextureHandle h, uint32_t& mips, uint32_t& layers) {
        std::shared_lock lock(m_mutex);
        auto it = m_resources.find(h.index);
        if (it == m_resources.end() || it->second.kind != Kind::Texture || it->second.generation != h.generation)
            return false;
        mips = it->second.mips;
        layers = it->second.layers;
        return true;
    }
    Result<SamplerHandle> createSampler(const SamplerDesc& d) override {
        Call c(*this);
        if (Message why = samplerProblem(d, capabilities().has(Feature::SamplerReduction)))  // RHI-066
            report(std::string("createSampler: ") + why.c_str());
        auto r = m_inner->createSampler(d);
        if (r) track(raw(*r), Kind::Sampler, 0);
        return r;
    }
    Result<PipelineHandle> createComputePipeline(const ComputePipelineDesc& d) override {
        Call c(*this);
        if (d.compute.code.empty()) report("createComputePipeline: no shader bytes");
        specChecks(d.specialization, "createComputePipeline");
        if (d.requiredSubgroupSize && (d.requiredSubgroupSize & (d.requiredSubgroupSize - 1)))
            report("createComputePipeline: required_subgroup_size is not a power of two");
        auto r = m_inner->createComputePipeline(d);
        if (r) track(raw(*r), Kind::Pipeline, kPipelineCompute);
        return r;
    }
    Result<PipelineHandle> createGraphicsPipeline(const GraphicsPipelineDesc& d) override {
        Call c(*this);
        if (d.vertex.code.empty() == d.mesh.code.empty())
            report("createGraphicsPipeline: exactly one of vertex or mesh bytes is required");
        if (!d.mesh.code.empty() && !capabilities().has(Feature::MeshShaders))
            report("createGraphicsPipeline: mesh shader on a device without Feature::MeshShaders");
        if (!d.task.code.empty() && d.mesh.code.empty())
            report("createGraphicsPipeline: a task shader needs a mesh shader");
        specChecks(d.specialization, "createGraphicsPipeline");
        // RHI-011: a value the device cannot honour is refused, never ignored.
        const bool meshPipeline = !d.mesh.code.empty();
        if (meshPipeline && d.topology != Topology::TriangleList)
            report("createGraphicsPipeline: topology on a mesh pipeline (its output is triangles; leave it at the default)");
        if (d.fill == FillMode::Wireframe && !capabilities().has(Feature::Wireframe))
            report("createGraphicsPipeline: fill = wireframe on a device without Feature::Wireframe");
        if (d.conservative && !capabilities().has(Feature::ConservativeRaster))
            report("createGraphicsPipeline: conservative_raster on a device without Feature::ConservativeRaster");
        if (d.depthClamp && !capabilities().has(Feature::DepthClamp))
            report("createGraphicsPipeline: depth_clamp on a device without Feature::DepthClamp");
        const uint32_t depthFlags = formatInfo(d.depthFormat).flags;
        if (d.stencil && !(depthFlags & FormatFlag_Stencil))
            report("createGraphicsPipeline: stencil_enable with a depth format that has no stencil (D32FloatS8Uint is the "
                   "portable one)");
        if (!(depthFlags & FormatFlag_Depth) &&
            (d.depthCompare != CompareOp::Default || d.depthBias || d.depthBiasSlope != 0 || d.depthClamp))
            report("createGraphicsPipeline: depth_compare, depth_bias or depth_clamp without a depth format: they would "
                   "do nothing");
        if (d.perTargetBlend)
            for (uint32_t i = d.colorCount; i < 8; ++i)
                if (d.targets[i].enable)
                    report("createGraphicsPipeline: targets[" + std::to_string(i) + "] blends, but the pipeline has " +
                           std::to_string(d.colorCount) + " colour target(s)");
        auto r = m_inner->createGraphicsPipeline(d);
        if (d.sampleCount != 1 && d.sampleCount != 2 && d.sampleCount != 4 && d.sampleCount != 8)
            report("createGraphicsPipeline: sample_count must be 1, 2, 4 or 8");  // RHI-013
        if (d.sampleMask != 0xFFFFFFFFu && !capabilities().has(Feature::SampleMask))
            report("createGraphicsPipeline: sample_mask on a device without Feature::SampleMask (Metal has none)");
        if (r) {
            track(raw(*r), Kind::Pipeline, d.mesh.code.empty() ? kPipelineVertex : kPipelineMesh);
            std::unique_lock lock(m_mutex);
            m_pipelines[r->index].samples = d.sampleCount;
        }
        return r;
    }

    void destroy(BufferHandle h) override {
        const Kind kind = kindOf(raw(h));
        if (kind == Kind::BufferView) {
            uint32_t parent = kInvalidIndex;
            {
                std::shared_lock lock(m_mutex);
                auto it = m_resources.find(h.index);
                if (it != m_resources.end()) parent = it->second.parent;
            }
            untrack(raw(h), Kind::BufferView, [&] { m_inner->destroy(h); });
            std::unique_lock lock(m_mutex);
            if (auto p = m_resources.find(parent); p != m_resources.end() && p->second.views) --p->second.views;
            return;
        }
        uint32_t views = 0;
        {
            std::shared_lock lock(m_mutex);
            auto it = m_resources.find(h.index);
            if (it != m_resources.end() && it->second.generation == h.generation) views = it->second.views;
        }
        if (views)
            report("destroy: the buffer still has " + std::to_string(views) +
                   " live buffer view(s); destroy them first (a view does not keep its buffer alive)");
        untrack(raw(h), Kind::Buffer, [&] { m_inner->destroy(h); });
    }

    // RHI-034.
    Result<BufferHandle> createBufferView(BufferHandle b, uint64_t offset, uint64_t size) override {
        Call c(*this);
        if (!check(raw(b), Kind::Buffer, "createBufferView")) return std::unexpected(Error{ErrorCode::StaleHandle, "createBufferView: not a live buffer"});
        auto r = m_inner->createBufferView(b, offset, size);
        if (!r) {
            report(std::string("createBufferView: ") + std::string(r.error().message.view()));
            return r;
        }
        std::unique_lock lock(m_mutex);
        Tracked t{r->generation, Kind::BufferView, BufferUsage_Storage, 0, 0, {}};
        t.parent = b.index;
        m_resources[r->index] = std::move(t);
        ++m_resources[b.index].views;
        lock.unlock();
        checkBufferEntry(*r);  // RHI-031: a view is checked against its own range
        return r;
    }
    uint64_t bufferShaderRange(BufferHandle h) override {
        Call c(*this);
        if (!check(raw(h), kindOf(raw(h)) == Kind::BufferView ? Kind::BufferView : Kind::Buffer, "bufferShaderRange"))
            return 0;
        return m_inner->bufferShaderRange(h);
    }
    uint64_t bufferAddress(BufferHandle h) override {
        Call c(*this);
        if (!check(raw(h), kindOf(raw(h)) == Kind::BufferView ? Kind::BufferView : Kind::Buffer, "bufferAddress"))
            return 0;
        if (!m_inner->capabilities().has(Feature::BufferPointers))
            report("bufferAddress: this device has no Feature::BufferPointers (D3D12: DXIL has no pointers)");
        return m_inner->bufferAddress(h);
    }
    void destroy(TextureHandle h) override {
        uint32_t parent = kInvalidIndex, views = 0;
        bool view = false;
        {
            std::shared_lock lock(m_mutex);
            auto it = m_resources.find(h.index);
            if (it != m_resources.end() && it->second.generation == h.generation) {
                view = it->second.kind == Kind::TextureView;
                parent = it->second.parent;
                views = it->second.views;
            }
        }
        if (view) {  // RHI-064
            untrack(raw(h), Kind::TextureView, [&] { m_inner->destroy(h); });
            std::unique_lock lock(m_mutex);
            if (auto p = m_resources.find(parent); p != m_resources.end() && p->second.views) --p->second.views;
            return;
        }
        if (views)
            report("destroy: the texture still has " + std::to_string(views) +
                   " live texture view(s); destroy them first (a view does not keep its texture alive)");
        untrack(raw(h), Kind::Texture, [&] { m_inner->destroy(h); });
    }

    // RHI-064 (DR-0026).
    Result<TextureHandle> createTextureView(const TextureViewDesc& d) override {
        Call c(*this);
        if (!check(raw(d.texture), Kind::Texture, "createTextureView"))
            return std::unexpected(Error{ErrorCode::StaleHandle, "createTextureView: not a live texture"});
        ViewParent p;
        uint32_t width = 0, height = 0;
        {
            std::shared_lock lock(m_mutex);
            if (auto it = m_resources.find(d.texture.index); it != m_resources.end()) {
                const Tracked& t = it->second;
                p = {t.dim, t.format, t.usage, std::max(1u, t.mips), std::max(1u, t.layers), t.samples};
                width = t.width, height = t.height;
            }
        }
        ResolvedView v;
        if (Message why = textureViewProblem(p, d, v)) report(std::string("createTextureView: ") + why.c_str());
        auto r = m_inner->createTextureView(d);
        if (!r) return r;
        {
            std::unique_lock lock(m_mutex);
            Tracked t{r->generation, Kind::TextureView, d.usage, v.mipCount, v.layerCount, {}};
            t.parent = d.texture.index;
            t.format = v.format;
            t.viewMip = v.baseMip;
            t.viewLayer = v.baseLayer;
            m_resources[r->index] = std::move(t);
            ++m_resources[d.texture.index].views;
        }
        // RHI-031: a storage view's extent, for the checked image accesses.
        if (d.usage == TextureUsage_Storage)
            checkEntry(r->index, std::max(1u, width >> v.baseMip), std::max(1u, height >> v.baseMip));
        return r;
    }
    void destroy(SamplerHandle h) override { untrack(raw(h), Kind::Sampler, [&] { m_inner->destroy(h); }); }
    void destroy(PipelineHandle h) override { untrack(raw(h), Kind::Pipeline, [&] { m_inner->destroy(h); }); }

    Result<TimestampHeapHandle> createTimestampHeap(uint32_t count) override {
        Call c(*this);
        auto r = m_inner->createTimestampHeap(count);
        if (r) {
            std::unique_lock lock(m_mutex);
            m_timestampHeaps[r->index] = {r->generation, Kind::TimestampHeap, count, 0, 0, {}};  // usage = slot count
        }
        return r;
    }
    void destroy(TimestampHeapHandle h) override {
        untrack(raw(h), Kind::TimestampHeap, [&] { m_inner->destroy(h); });
    }

    // ---- queries (RHI-020) ----------------------------------------------------------
    Result<QueryHeapHandle> createQueryHeap(QueryType type, uint32_t count) override {
        Call c(*this);
        if (count == 0) report("createQueryHeap: a heap needs queries");
        if (type == QueryType::PipelineStatistics && !capabilities().has(Feature::PipelineStatistics))
            report("createQueryHeap: pipeline statistics without Feature::PipelineStatistics");
        auto r = m_inner->createQueryHeap(type, count);
        if (r) {
            std::unique_lock lock(m_mutex);
            Tracked t{r->generation, Kind::QueryHeap, count, 0, 0, {}};
            t.mips = uint32_t(type);  // the heap's type, in a field queries do not otherwise use
            m_queryHeaps[r->index] = t;
        }
        return r;
    }
    void destroy(QueryHeapHandle h) override {
        untrack(raw(h), Kind::QueryHeap, [&] { m_inner->destroy(h); });
    }
    // A live heap's query count and type; count 0 if not live.
    std::pair<uint32_t, QueryType> queryHeap(QueryHeapHandle h) {
        std::shared_lock lock(m_mutex);
        auto it = m_queryHeaps.find(h.index);
        if (it == m_queryHeaps.end() || it->second.generation != h.generation) return {0, QueryType::Occlusion};
        return {it->second.usage, QueryType(it->second.mips)};
    }
    bool readQueries(QueryHeapHandle h, uint32_t first, uint32_t count, uint64_t* results) override {
        Call c(*this);
        if (!check(raw(h), Kind::QueryHeap, "readQueries")) return false;
        const uint32_t n = queryHeap(h).first;
        if (!rangeInside(first, count, n)) {
            report("readQueries: queries [" + std::to_string(first) + ", " + std::to_string(uint64_t(first) + count) +
                   ") are outside a heap of " + std::to_string(n));
            return false;
        }
        return m_inner->readQueries(h, first, count, results);
    }
    uint64_t timestampFrequency() const override { return m_inner->timestampFrequency(); }
    // RHI-018: the cache object is the backend's own; descs carry it through.
    Result<std::unique_ptr<PipelineCache>> createPipelineCache(std::span<const std::byte> blob) override {
        Call c(*this);
        return m_inner->createPipelineCache(blob);
    }
    Result<std::vector<std::byte>> pipelineCacheData(PipelineCache& cache) override {
        return m_inner->pipelineCacheData(cache);
    }
    // RHI-022: acceleration structures, passed on (first pass: the builds'
    // inputs are checked at the C boundary; the backend refuses the rest).
    Result<AccelSizes> accelStructSizes(const AccelBuildInputs& in) override { return m_inner->accelStructSizes(in); }
    Result<AccelStructHandle> createAccelStruct(const AccelStructDesc& d) override {
        Call c(*this);
        return m_inner->createAccelStruct(d);
    }
    void destroy(AccelStructHandle h) override {
        Call c(*this);
        m_inner->destroy(h);
    }
    uint64_t accelStructReference(AccelStructHandle h) const override { return m_inner->accelStructReference(h); }
    Result<void> writeAccelInstances(std::span<const AccelInstance> in, void* dst) override {
        return m_inner->writeAccelInstances(in, dst);
    }
    uint32_t accelInstanceBytes() const override { return m_inner->accelInstanceBytes(); }

    // Slots in a live heap, or 0.
    // What a pipeline is (kPipeline*), 0 if unknown.
    uint32_t pipelineKind(PipelineHandle h) {
        std::shared_lock lock(m_mutex);
        auto it = m_pipelines.find(h.index);
        return it != m_pipelines.end() && it->second.generation == h.generation ? it->second.usage : 0;
    }
    uint32_t heapSlots(TimestampHeapHandle h) {
        std::shared_lock lock(m_mutex);
        auto it = m_timestampHeaps.find(h.index);
        return it != m_timestampHeaps.end() && it->second.generation == h.generation ? it->second.usage : 0;
    }

    bool readTimestamps(TimestampHeapHandle h, uint32_t first, uint32_t count, uint64_t* ticks) override {
        Call c(*this);
        if (!check(raw(h), Kind::TimestampHeap, "readTimestamps")) return false;
        const uint32_t slots = heapSlots(h);
        if (!rangeInside(first, count, slots)) {  // RHI-058: no wrap at 2^32
            report("readTimestamps: slots [" + std::to_string(first) + ", " + std::to_string(uint64_t(first) + count) +
                   ") are outside a heap of " + std::to_string(slots));
            return false;
        }
        // The real mistake with timestamps: reading before the GPU wrote them.
        QueueWait pending{};
        {
            std::shared_lock lock(m_mutex);
            auto it = m_heapWrites.find(h.index);
            if (it != m_heapWrites.end()) pending = it->second;
        }
        if (pending.value && m_inner->completedValue(pending.queue) < pending.value)
            report("readTimestamps: the submission that writes this heap has not completed (wait on value " +
                   std::to_string(pending.value) + " first)");
        return m_inner->readTimestamps(h, first, count, ticks);
    }



    // RHI-013: what a pass's attachments and resolves are checked with.
    struct TextureFacts {
        Format format;
        uint32_t width, height, samples, usage;
    };
    std::optional<TextureFacts> textureFacts(TextureHandle h) {
        std::shared_lock lock(m_mutex);
        auto it = m_resources.find(h.index);
        if (it == m_resources.end() || it->second.generation != h.generation) return std::nullopt;
        if (it->second.kind == Kind::TextureView) {  // RHI-064: its mip of its texture, in its format
            auto p = m_resources.find(it->second.parent);
            if (p == m_resources.end() || p->second.kind != Kind::Texture) return std::nullopt;
            const uint32_t m = it->second.viewMip;
            return TextureFacts{it->second.format, std::max(1u, p->second.width >> m), std::max(1u, p->second.height >> m),
                                p->second.samples, it->second.usage};
        }
        if (it->second.kind != Kind::Texture) return std::nullopt;
        const Tracked& t = it->second;
        return TextureFacts{t.format, t.width, t.height, t.samples, t.usage};
    }
    // RHI-064 phase 2: what an attachment names. A texture is its own mip 0,
    // layer 0; a view is its texture's mip and layer. Null: not a live view.
    struct AttachTarget {
        TextureHandle texture;
        uint32_t mip = 0, layer = 0;
    };
    std::optional<AttachTarget> viewTarget(TextureHandle h) {
        std::shared_lock lock(m_mutex);
        auto it = m_resources.find(h.index);
        if (it == m_resources.end() || it->second.generation != h.generation || it->second.kind != Kind::TextureView)
            return std::nullopt;
        auto p = m_resources.find(it->second.parent);
        if (p == m_resources.end() || p->second.kind != Kind::Texture) return std::nullopt;
        return AttachTarget{TextureHandle{it->second.parent, p->second.generation}, it->second.viewMip, it->second.viewLayer};
    }
    uint32_t pipelineSamples(PipelineHandle h) {
        std::shared_lock lock(m_mutex);
        auto it = m_pipelines.find(h.index);
        return it != m_pipelines.end() && it->second.generation == h.generation ? it->second.samples : 1;
    }

    // RHI-041: what a command list's layout table needs.
    std::optional<common::TextureShape> textureShape(TextureHandle h) {
        std::shared_lock lock(m_mutex);
        auto it = m_resources.find(h.index);
        if (it == m_resources.end() || it->second.generation != h.generation || it->second.kind != Kind::Texture)
            return std::nullopt;
        return common::TextureShape{h.generation, std::max(1u, it->second.mips), std::max(1u, it->second.layers),
                                    it->second.home};
    }
    // The layout a texture is really in once everything submitted so far has
    // run (validation only: the backends keep no such table).
    std::optional<Layout> submittedLayout(TextureHandle h, uint32_t mip, uint32_t layer) {
        std::shared_lock lock(m_mutex);
        auto it = m_truth.find(h.index);
        if (it == m_truth.end() || it->second.generation != h.generation) return std::nullopt;
        const size_t i = size_t(layer) * it->second.mips + mip;
        return i < it->second.layouts.size() ? std::optional<Layout>(it->second.layouts[i]) : std::nullopt;
    }
    // A live resource's usage bits (0 when unknown).
    // RHI-039: a constant given twice has no defined winner.
    void specChecks(std::span<const SpecConstant> spec, const char* what) {
        if (!spec.empty() && !capabilities().has(Feature::SpecializationConstants))
            report(std::string(what) + ": specialisation constants on a device without them (D3D12: compile a variant)");
        for (size_t i = 0; i < spec.size(); ++i)
            for (size_t j = i + 1; j < spec.size(); ++j)
                if (spec[i].id == spec[j].id)
                    report(std::string(what) + ": specialisation constant id " + std::to_string(spec[i].id) +
                           " is given twice");
    }

    uint32_t usageOf(RawHandle h) {
        std::shared_lock lock(m_mutex);
        auto it = m_resources.find(h.index);
        return it != m_resources.end() && it->second.generation == h.generation ? it->second.usage : 0;
    }

    void* mappedPointer(BufferHandle h) override {
        Call c(*this);
        if (!check(raw(h), Kind::Buffer, "mappedPointer")) return nullptr;
        void* p = m_inner->mappedPointer(h);
        if (!p) report("mappedPointer: buffer is DeviceLocal; only Upload/Readback buffers are mapped");
        return p;
    }
    // RHI-039: legal on any mapped buffer; forwarded (the backend decides
    // whether the memory needs it).
    void flushBuffer(BufferHandle h, uint64_t offset, uint64_t size) override {
        Call c(*this);
        if (!check(raw(h), Kind::Buffer, "flushBuffer")) return;
        if (!m_inner->mappedPointer(h)) report("flushBuffer: buffer is DeviceLocal; only mapped buffers flush");
        m_inner->flushBuffer(h, offset, size);
    }
    void invalidateBuffer(BufferHandle h, uint64_t offset, uint64_t size) override {
        Call c(*this);
        if (!check(raw(h), Kind::Buffer, "invalidateBuffer")) return;
        if (!m_inner->mappedPointer(h)) report("invalidateBuffer: buffer is DeviceLocal; only mapped buffers invalidate");
        m_inner->invalidateBuffer(h, offset, size);
    }

    CommandList* beginCommandList(QueueType queue) override {
        if (!validQueue(queue)) return nullptr;  // RHI-061
        Call c(*this);
        CommandList* inner = m_inner->beginCommandList(queue);
        if (!inner) return nullptr;  // RHI-058: the backend could not make one
        auto list = std::make_unique<ValidationCommandList>(*this, inner, queue);
        std::unique_lock lock(m_mutex);
        list->begunAt = m_submits;
        m_lists.push_back(std::move(list));
        return m_lists.back().get();
    }

    // RHI-043: a begun list ended unrun.
    void discard(CommandList* cl) override {
        Call c(*this);
        auto* v = static_cast<ValidationCommandList*>(cl);
        if (v->recording()) report("discard: another thread is still recording into this command list");
        if (v->renderingOpen()) report("discard: the command list has an open beginRendering (discarded anyway)");
        CommandList* inner = v->inner();
        {
            std::unique_lock lock(m_mutex);
            forget(v);  // the wrapper goes
        }
        m_inner->discard(inner);
    }
    static constexpr uint64_t kOpenListSubmissions = 1000;

    TimelineValue submit(QueueType queue, std::span<CommandList* const> lists, std::span<const QueueWait> waits,
                         std::span<const TimelinePoint> sharedWaits, std::span<const TimelinePoint> sharedSignals) override {
        if (!validQueue(queue)) return 0;  // RHI-061
        for (const QueueWait& w : waits)
            if (!validQueue(w.queue)) return 0;
        for (const TimelinePoint& p : sharedSignals) {
            if (!p.timeline) report("submit: a shared signal with no timeline");
            if (p.reservedNonZero) report("submit: RhiTimelinePoint.reserved must be zero (rhi.h, ABI rules)");
        }
        for (const TimelinePoint& p : sharedWaits) {
            if (!p.timeline) report("submit: a shared wait with no timeline");
            if (p.reservedNonZero) report("submit: RhiTimelinePoint.reserved must be zero (rhi.h, ABI rules)");
        }
        for (const QueueWait& w : waits)
            if (w.reservedNonZero) report("submit: RhiQueueWait.reserved must be zero (rhi.h, ABI rules)");
        Call c(*this);
        for (const QueueWait& w : waits)
            if (w.value > lastSubmitted(w.queue))
                report("submit: GPU wait on value " + std::to_string(w.value) +
                       ", which that queue never signalled (the GPU would wait forever)");
        std::vector<CommandList*> inner;
        inner.reserve(lists.size());
        for (CommandList* cl : lists) {
            auto* v = static_cast<ValidationCommandList*>(cl);
            if (v->queue() != queue) report("submit: command list recorded for a different queue");
            if (v->renderingOpen()) report("submit: command list has an open beginRendering");
            if (v->openQueries()) report("submit: the command list leaves a query open (rhiCmdEndQuery)");
            if (v->openLabels()) report("submit: the command list leaves a debug label open (rhiCmdEndLabel)");
            if (v->recording()) report("submit: another thread is still recording into this command list");
            if (v->endsWithBarrier())
                report("submit: the command list ends with a barrier that no later command in it waits on. A "
                       "barrier orders work before it against work after it IN THE SAME LIST; to order another "
                       "list's work, begin that list with the barrier (Metal has nothing to attach a trailing "
                       "barrier to, so it would be lost)");
            for (const Used& u : v->used()) check(u.handle, u.kind, "submit (used after destroy)");
            // RHI-035: a resource written on another queue and used here needs
            // a GPU wait on that write (or the CPU already waited for it).
            for (const auto& [r, written] : v->touched()) {
                (void)written;
                std::shared_lock lock(m_mutex);
                auto it = m_lastWrite.find(r.index);
                if (it == m_lastWrite.end() || it->second.generation != r.generation || it->second.queue == queue) continue;
                const auto [wq, wv] = std::pair{it->second.queue, it->second.value};
                lock.unlock();
                bool waited = m_inner->completedValue(wq) >= wv;
                for (const QueueWait& w : waits) waited = waited || (w.queue == wq && w.value >= wv);
                if (!waited)
                    report("submit: resource index " + std::to_string(r.index) + " was written on another queue (value " +
                           std::to_string(wv) + ") and is used here with no GPU wait on that value");
            }
            inner.push_back(v->inner());
        }
        // Submit and record the value as one step per queue: otherwise two
        // threads' submits (5, then 6) can record 6 first, and 5 would look
        // like a timeline going backwards. Backends serialise submits on a
        // device anyway, so this lock costs no real concurrency.
        TimelineValue value;
        bool increased;
        uint32_t openTooLong = 0;
        {
            std::lock_guard order(m_submitOrder[size_t(queue)]);
            value = m_inner->submit(queue, inner, waits, sharedWaits, sharedSignals);
            std::unique_lock lock(m_mutex);
            TimelineValue& last = m_lastSubmitted[size_t(queue)];
            // A lost device submits nothing and returns 0 (RHI-032).
            increased = value > last || (value == 0 && m_inner->lost());
            if (value > last) last = value;
            for (CommandList* cl : lists) {
                auto* v = static_cast<ValidationCommandList*>(cl);
                // RHI-041: each list's assumptions against where the textures
                // really are, in submission order; then where it leaves them.
                // RHI-019b: who has each block's memory, list by list.
                std::vector<uint32_t> reportedAway;
                for (const ValidationCommandList::AliasEvent& a : v->aliasEvents()) {
                    auto it = m_resources.find(a.resource.index);
                    if (it == m_resources.end() || it->second.generation != a.resource.generation) continue;
                    if (a.activate) {
                        for (auto& [i, o] : m_resources)
                            if (i != a.resource.index && overlap(o, it->second)) o.active = false;
                        it->second.active = true;
                    } else if (!it->second.active &&
                               std::find(reportedAway.begin(), reportedAway.end(), a.resource.index) == reportedAway.end()) {
                        reportedAway.push_back(a.resource.index);
                        report(std::string(a.what) + ": " + kindName(it->second.kind) + " index " +
                               std::to_string(a.resource.index) +
                               " is used while another resource has its memory (aliasing): an aliasing barrier on it "
                               "(RHI_BARRIER_ALIASING) must come first (RHI-019b)");
                    }
                }
                for (const common::ListLayouts::Edge& e : v->layouts().edges()) {
                    auto it = m_truth.find(e.index);
                    if (it == m_truth.end() || it->second.generation != e.generation) continue;
                    const size_t i = size_t(e.layer) * it->second.mips + e.mip;
                    if (i >= it->second.layouts.size()) continue;
                    if (!e.noEntry && it->second.layouts[i] != e.entry) {
                        static const char* names[] = {"Undefined", "General", "ShaderRead", "ColorTarget", "DepthTarget",
                                                      "CopySrc",   "CopyDst", "Present",    "Common"};
                        report("submit: a command list assumed texture index " + std::to_string(e.index) + " (mip " +
                               std::to_string(e.mip) + ", layer " + std::to_string(e.layer) + ") was in " +
                               names[size_t(e.entry)] + " at its start, but it is in " +
                               names[size_t(it->second.layouts[i])] +
                               " (an earlier list kept it there, or `from` was wrong): state `from` = what it is");
                    }
                    it->second.layouts[i] = e.exit;
                }
                for (const auto& [r, written] : v->touched())
                    if (written && value) m_lastWrite[r.index] = {r.generation, queue, value};
                for (TimestampHeapHandle th : v->writtenHeaps())
                    m_heapWrites[th.index] = {queue, value};
                forget(static_cast<ValidationCommandList*>(cl));
            }
            // RHI-043: a list begun long ago and still open holds back the
            // reclamation of everything destroyed since (RHI-042).
            ++m_submits;
            for (auto& l : m_lists)
                if (!l->reportedOpen && m_submits - l->begunAt > kOpenListSubmissions) {
                    l->reportedOpen = true;
                    ++openTooLong;
                }
        }
        if (openTooLong)
            report("submit: " + std::to_string(openTooLong) + " command list(s) begun more than " +
                   std::to_string(kOpenListSubmissions) +
                   " submissions ago are still open; submit or discard every begun list "
                   "(rhiDiscardCommandList): an open list holds back the reuse of everything destroyed since");
        if (!increased) report("submit: backend returned a timeline value that did not increase");
        return value;
    }

    TimelineValue completedValue(QueueType queue) const override { return validQueue(queue) ? m_inner->completedValue(queue) : 0; }

    void wait(QueueType queue, TimelineValue value) override {
        if (!validQueue(queue)) return;  // RHI-061
        Call c(*this);
        if (value > lastSubmitted(queue))
            report("wait: value " + std::to_string(value) + " was never submitted on this queue (would deadlock)");
        m_inner->wait(queue, value);
        readChecks();
    }
    void waitIdle() override {
        Call c(*this);
        // "Alone" in the threading contract: nothing else may be in progress.
        if (m_calls.load() > 1) report("waitIdle: another call on this device is in progress on another thread");
        m_inner->waitIdle();
        readChecks();
    }

    std::optional<Error> lost() const override { return m_inner->lost(); }
    MemoryStats memoryStats() const override {
        MemoryStats s = m_inner->memoryStats();
        // RHI-057: the bounds checks' tables are librhi's own (they are in
        // the Upload blocks counted above, as resources).
        if (m_checkSizes)
            s.kinds[size_t(MemoryKind::Upload)].internalBytes +=
                uint64_t(m_checkReport.words[1]) * 8 + (4 + kCheckRecords * kCheckRecordWords) * 4;
        return s;
    }
    Result<MemoryBudget> memoryBudget() const override { return m_inner->memoryBudget(); }  // RHI-019c
    void simulateLoss() override {
        Call c(*this);
        m_inner->simulateLoss();
    }

    // ---- native interop (RHI-063): checked by the C boundary; passed on ------
    NativeHandles nativeHandles() const override { return m_inner->nativeHandles(); }
    Result<TextureHandle> importNativeTexture(const NativeTextureDesc& d) override {
        Call c(*this);
        const uint32_t need = supportNeeded(d.usage), have = m_inner->formatSupport(d.format);
        if ((have & need) != need) report("importNativeTexture: the format does not support the texture's usage");
        auto r = m_inner->importNativeTexture(d);
        if (!r) return r;
        std::unique_lock lock(m_mutex);
        Tracked t{r->generation, Kind::Texture, d.usage, 1, 1, {}};
        t.home = d.homeLayout;
        t.width = d.width;
        t.height = d.height;
        t.format = d.format;
        m_resources[r->index] = std::move(t);
        m_truth[r->index] = {r->generation, 1, {d.homeLayout}};  // brought home before its first use
        return r;
    }
    Result<void> addNextSubmitWait(QueueType q, void* semaphore, uint32_t stages) override {
        Call c(*this);
        return m_inner->addNextSubmitWait(q, semaphore, stages);
    }
    TimelineValue signalQueue(QueueType q, void* semaphore) override {
        Call c(*this);
        std::lock_guard order(m_submitOrder[size_t(q)]);
        const TimelineValue value = m_inner->signalQueue(q, semaphore);
        std::unique_lock lock(m_mutex);
        TimelineValue& last = m_lastSubmitted[size_t(q)];
        if (value > last) last = value;
        return value;
    }
    TimelineValue runQueueLocked(QueueType q, void (*fn)(void*, void*), void* user) override {
        return m_inner->runQueueLocked(q, fn, user);
    }
    TimelineValue submittedValue(QueueType q) const override { return m_inner->submittedValue(q); }
    uint32_t unretiredCount() const override { return m_inner->unretiredCount(); }
    uint64_t refusedSubmitCount() const override { return m_inner->refusedSubmitCount(); }
    std::string lostReport() const override { return m_inner->lostReport(); }
    uint32_t nativeFormat(Format f) const override { return m_inner->nativeFormat(f); }
    void reportValidation(std::string_view message) override {
        Call c(*this);
        report(std::string(message));
    }
    void reportLost() override {
        Call c(*this);
        m_inner->reportLost();
    }

private:
    using Table = std::unordered_map<uint32_t, Tracked>;

    // Counts calls in progress, so the "alone" calls can see a race.
    struct Call {
        explicit Call(ValidationDevice& d) : dev(d) { dev.m_calls.fetch_add(1); }
        ~Call() { dev.m_calls.fetch_sub(1); }
        ValidationDevice& dev;
    };

    // What a buffer handle names: a buffer or a buffer view (RHI-034).
    Kind kindOf(RawHandle h) {
        std::shared_lock lock(m_mutex);
        auto it = m_resources.find(h.index);
        return it != m_resources.end() && it->second.kind == Kind::BufferView ? Kind::BufferView : Kind::Buffer;
    }

    Table& tableFor(Kind k) {
        return k == Kind::QueryHeap ? m_queryHeaps
               : k == Kind::Sampler         ? m_samplers
               : k == Kind::Pipeline      ? m_pipelines
               : k == Kind::TimestampHeap ? m_timestampHeaps
               : k == Kind::MemoryBlock   ? m_blocks
                                          : m_resources;
    }

    TimelineValue lastSubmitted(QueueType q) {
        std::shared_lock lock(m_mutex);
        return m_lastSubmitted[size_t(q)];
    }

    void track(RawHandle h, Kind kind, uint32_t usage) {
        std::unique_lock lock(m_mutex);
        tableFor(kind)[h.index] = {h.generation, kind, usage, 0, 0, {}};
    }

    template <class F>
    void untrack(RawHandle h, Kind kind, F&& destroyInner) {
        Call c(*this);
        if (!check(h, kind, "destroy")) return;
        bool misuse = false;
        {
            std::unique_lock lock(m_mutex);
            Table& table = tableFor(kind);
            auto it = table.find(h.index);
            if (it == table.end() || it->second.generation != h.generation) return;  // lost a destroy race
            if (kind == Kind::Texture) {
                for (uint32_t v : it->second.storage) table.erase(v);
                m_truth.erase(h.index);  // RHI-041: under the lock (found by threading_metal)
            }
            if (kind == Kind::TimestampHeap) m_heapWrites.erase(h.index);
            if (it->second.wasteful) --m_wasteful;
            if (const RawHandle b = it->second.block; b.index != kInvalidIndex) {  // RHI-019a
                auto bl = m_blocks.find(b.index);
                if (bl != m_blocks.end() && bl->second.generation == b.generation && bl->second.placed)
                    --bl->second.placed;
            }
            table.erase(it);
            // RHI-042: a destroy while a list still being recorded uses it.
            // The contract forbids it (RHI-007); the backends keep it safe
            // (the memory outlives that list), and this says where.
            for (auto& l : m_lists)
                if (l->uses(h, kind)) {
                    misuse = true;
                    break;
                }
        }
        if (misuse)
            report(std::string("destroy: ") + kindName(kind) + " index " + std::to_string(h.index) +
                   " is used by a command list that is still being recorded; submit that list before destroying "
                   "what it uses (RHI-007). librhi keeps the memory alive for it, but commands recorded after the "
                   "destroy skip it");
        destroyInner();
    }

    // ---- RHI-031: shader bounds checks ----------------------------------------
    // Shaders compiled with RHI_CHECKED (shaders/rhi/bindless.slang) read a
    // size table at heap index 0 and record failures in a report at index 1.
    // Both are made here, first, so they hold those indices; host-visible, so
    // the table is written and the report read without a copy.
    static constexpr uint32_t kCheckRecords = 64, kCheckRecordWords = 8, kCheckMagic = 0x31494852;
    static constexpr uint32_t kCheckOn = 0x4B434852;  // "RHCK": RHI_CHECK_ON in bindless.slang
    struct CheckBuffer {
        BufferHandle handle{};
        uint32_t* words = nullptr;
        explicit operator bool() const { return words != nullptr; }
    };

    CheckBuffer makeCheckBuffer(uint64_t bytes, BufferWriter writer, const char* name) {
        auto b = m_inner->createBuffer({.size = bytes, .usage = BufferUsage_Storage, .memory = MemoryKind::Upload,
                                        .debugName = name, .writer = writer});
        if (!b) return {};
        auto* words = static_cast<uint32_t*>(m_inner->mappedPointer(*b));
        if (!words || m_inner->bufferShaderRange(*b) < bytes) {  // no shader view of host memory here
            m_inner->destroy(*b);
            return {};
        }
        return {*b, words};
    }

    void initChecks() {
        const uint32_t slots = capabilities().maxResourceDescriptors;
        m_checkSizes = makeCheckBuffer(uint64_t(slots) * 8, BufferWriter::Graphics, "rhi bounds-check sizes (RHI-031)");
        m_checkReport = makeCheckBuffer((4 + kCheckRecords * kCheckRecordWords) * 4, BufferWriter::Any,
                                        "rhi bounds-check report (RHI-031)");
        const bool placed = m_checkSizes && m_checkReport && m_checkSizes.handle.index == 0 && m_checkReport.handle.index == 1;
        if (!placed) {  // not misuse: checked shaders just cannot be used on this device
            if (m_checkSizes) m_inner->destroy(m_checkSizes.handle);
            if (m_checkReport) m_inner->destroy(m_checkReport.handle);
            m_checkSizes = m_checkReport = {};
            std::fprintf(stderr, "rhi validation: shader bounds checks (RHI-031) are unavailable on this device\n");
            return;
        }
        std::memset(m_checkSizes.words, 0, size_t(slots) * 8);
        std::memset(m_checkReport.words, 0, (4 + kCheckRecords * kCheckRecordWords) * 4);
        m_checkReport.words[1] = slots;
        m_checkReport.words[2] = kCheckOn;  // checked shaders check only when they see this
        m_inner->flushBuffer(m_checkSizes.handle, 0, uint64_t(slots) * 8);
        m_inner->flushBuffer(m_checkReport.handle, 0, 16);
    }

    // One slot's entry: a buffer's bytes and 0, or a storage mip's width and height.
    void checkEntry(uint32_t index, uint32_t x, uint32_t y) {
        if (!m_checkSizes || index >= m_checkReport.words[1]) return;
        m_checkSizes.words[2 * size_t(index)] = x;
        m_checkSizes.words[2 * size_t(index) + 1] = y;
        m_inner->flushBuffer(m_checkSizes.handle, uint64_t(index) * 8, 8);
    }
    // The bytes a shader reaches through the index (a buffer's first
    // maxStorageBufferRange, a view's own range); offsets are 32-bit there.
    void checkBufferEntry(BufferHandle h) {
        checkEntry(h.index, uint32_t(std::min<uint64_t>(m_inner->bufferShaderRange(h), UINT32_MAX)), 0);
    }

    // Reports what checked shaders recorded since the last look. Called after
    // the CPU waits, so the records of the work waited for are complete.
    void readChecks() {
        if (!m_checkReport) return;
        std::vector<std::string> found;
        {
            std::lock_guard lock(m_checkMutex);
            m_inner->invalidateBuffer(m_checkReport.handle, 0, (4 + kCheckRecords * kCheckRecordWords) * 4);
            const uint32_t count = m_checkReport.words[0];
            static const char* kinds[] = {"", "load", "store", "atomic", "image atomic", "image load", "image store"};
            while (m_checkSeen < std::min(count, kCheckRecords)) {
                const uint32_t* r = m_checkReport.words + 4 + m_checkSeen * kCheckRecordWords;
                if (r[0] != kCheckMagic) break;  // still being written by work not waited for
                const uint32_t kind = r[1] < 7 ? r[1] : 0, index = r[2], a = r[3], b = r[4], x = r[5], y = r[6];
                std::string what;
                if (y == 0xFFFFFFFFu)
                    what = "index " + std::to_string(index) + " is past the end of the heap";
                else if (kind >= 4)
                    what = "pixel (" + std::to_string(a) + ", " + std::to_string(b) + ") of storage texture index " +
                           std::to_string(index) +
                           (y ? ", which is " + std::to_string(x) + " x " + std::to_string(y) : ", which holds no storage texture");
                else if (y != 0)
                    what = "buffer index " + std::to_string(index) + " is a storage texture";
                else
                    what = "element " + std::to_string(a) + " (" + std::to_string(b) + " bytes each, byte offset " +
                           std::to_string(uint64_t(a) * b) + ") of buffer index " + std::to_string(index) +
                           (x ? ", which holds " + std::to_string(x) + " bytes" : ", which holds no buffer");
                found.push_back(std::string("shader bounds check: a ") + kinds[kind] + " of " + what +
                                " (RHI-031; nothing was read or written)");
                ++m_checkSeen;
            }
            if (count > kCheckRecords && !m_checkOverflowReported) {
                m_checkOverflowReported = true;
                found.push_back("shader bounds check: " + std::to_string(count - kCheckRecords) +
                                " more failures were counted but not recorded (RHI-031)");
            }
        }
        for (const std::string& f : found) report(f);  // outside the lock: the callback may call back in
    }

    void forget(ValidationCommandList* cl) {  // m_mutex held
        for (auto& p : m_lists)
            if (p.get() == cl) {
                p = std::move(m_lists.back());
                m_lists.pop_back();
                return;
            }
    }

    std::unique_ptr<Device> m_inner;
    CheckBuffer m_checkSizes, m_checkReport;  // RHI-031
    std::mutex m_checkMutex;
    uint32_t m_checkSeen = 0;  // records already reported
    bool m_checkOverflowReported = false;
    ValidationCallback m_cb;
    void* m_user;
    std::shared_mutex m_mutex;  // the tables, m_lastSubmitted, m_lists
    Table m_resources, m_samplers, m_pipelines, m_timestampHeaps, m_blocks, m_queryHeaps;  // m_queryHeaps: RHI-020
    std::unordered_map<uint32_t, QueueWait> m_heapWrites;  // heap index -> the submit that writes it
    QueueValues m_lastSubmitted{};
    std::vector<std::unique_ptr<ValidationCommandList>> m_lists;
    uint64_t m_submits = 0;  // RHI-043: submissions so far (lists left open)
    std::atomic<int> m_calls{0};
    std::mutex m_submitOrder[kQueueTypeCount];
    // RHI-041: where each texture really is between lists, in submission
    // order (validation only), to check every list's assumptions.
    struct Truth {
        uint32_t generation, mips;
        std::vector<Layout> layouts;  // index: layer * mips + mip
    };
    std::unordered_map<uint32_t, Truth> m_truth;
    struct LastWrite {
        uint32_t generation;
        QueueType queue;
        TimelineValue value;
    };
    std::unordered_map<uint32_t, LastWrite> m_lastWrite;  // under m_mutex
    // RHI-040: live buffers that are mostly alignment, and the one warning.
    static constexpr uint32_t kWastefulBuffers = 1000;
    uint32_t m_wasteful = 0;  // under m_mutex
    bool m_warnedWasteful = false;
};

ValidationCommandList::Recording::Recording(ValidationCommandList& l) : list(l) {
    if (list.m_busy.exchange(true))
        list.m_dev.report("command list: two threads are recording into the same command list at once "
                          "(the second call is dropped, not passed to the backend, where it would be a data race)");
    else
        owner = true;
}

void ValidationCommandList::writeTimestamp(TimestampHeapHandle heap, uint32_t index) {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    if (use(raw(heap), Kind::TimestampHeap, 0, "writeTimestamp")) {
        const uint32_t slots = m_dev.heapSlots(heap);
        if (index >= slots)
            m_dev.report("writeTimestamp: slot " + std::to_string(index) + " is outside a heap of " +
                         std::to_string(slots));
        // Portable rules: D3D12's copy queue needs its own query heap type and
        // Vulkan cannot reset a query on a transfer queue; and Vulkan needs a
        // slot reset between writes, which the backend does once per list.
        if (m_queue == QueueType::Copy)
            m_dev.report("writeTimestamp: timestamps are written on the graphics and compute queues, not copy");
        for (auto [h, slot] : m_writtenSlots)
            if (h == heap.index && slot == index)
                m_dev.report("writeTimestamp: slot " + std::to_string(index) +
                             " is written twice in one command list; use another slot");
        m_writtenSlots.emplace_back(heap.index, index);
        m_writtenHeaps.push_back(heap);
    }
    m_inner->writeTimestamp(heap, index);
}

bool ValidationCommandList::use(RawHandle h, Kind kind, uint32_t requiredUsage, const char* what) {
    if (!m_dev.check(h, kind, what, requiredUsage)) return false;
    if ((kind == Kind::Buffer || kind == Kind::Texture) && m_dev.placed(h)) m_alias.push_back({h, false, what});  // RHI-019b
    std::lock_guard lock(m_usedMutex);  // RHI-042: a destroy on another thread reads it
    m_used.push_back({h, kind});
    return true;
}

// A mip/layer range against the texture's extent.
static void checkRange(ValidationDevice& dev, TextureHandle t, uint32_t baseMip, uint32_t mipCount, uint32_t baseLayer,
                       uint32_t layerCount, const char* what) {
    uint32_t tm = 0, tl = 0;
    if (!dev.textureExtent(t, tm, tl)) return;
    const bool badMips = baseMip >= tm || (mipCount && mipCount > tm - baseMip);
    const bool badLayers = baseLayer >= tl || (layerCount && layerCount > tl - baseLayer);
    if (badMips) {
        const uint64_t end = uint64_t(baseMip) + (mipCount ? mipCount : (baseMip < tm ? tm - baseMip : 1));
        dev.report(std::string(what) + ": mips [" + std::to_string(baseMip) + ", " + std::to_string(end) +
                   ") are outside a texture with " + std::to_string(tm) + " mips");
    }
    if (badLayers) {
        const uint64_t end = uint64_t(baseLayer) + (layerCount ? layerCount : (baseLayer < tl ? tl - baseLayer : 1));
        dev.report(std::string(what) + ": layers [" + std::to_string(baseLayer) + ", " + std::to_string(end) +
                   ") are outside a texture with " + std::to_string(tl) + " layers");
    }
}

static std::string stageNames(uint32_t s) {
    if (s == Stage_All) return "all stages";
    static const std::pair<uint32_t, const char*> names[] = {
        {Stage_Copy, "copy"},           {Stage_Compute, "compute"},          {Stage_Indirect, "indirect"},
        {Stage_Vertex, "vertex"},       {Stage_Fragment, "fragment"},        {Stage_DepthStencil, "depth"},
        {Stage_ColorOutput, "color output"}, {Stage_AccelBuild, "acceleration build"}};
    std::string out;
    for (auto [bit, name] : names)
        if (s & bit) out += std::string(out.empty() ? "" : "|") + name;
    return out.empty() ? "no stage" : out;
}

// RHI-035: a barrier (or transition) makes the pending writes of its source
// stages visible to its destination stages; a scoped one only for its resource.
// Barriers chain, as on every backend: one whose source stages include stages
// a write was already made visible to carries the write on.
void ValidationCommandList::cover(uint32_t srcStages, uint32_t dstStages, RawHandle scope) {
    for (Pending& w : m_writes) {
        uint32_t reached = w.visible;
        for (auto [index, st] : w.scoped)
            if (index == scope.index) reached |= st;
        const bool chained = reached == Stage_All || (srcStages & reached);
        if (srcStages != Stage_All && (srcStages & w.stages) != w.stages && !chained) continue;
        const bool global = scope.index == kInvalidIndex;
        if (global) {
            w.visible |= dstStages;
        } else if (w.resource.index == kInvalidIndex || w.resource.index == scope.index) {
            if (w.resource.index == scope.index)
                w.visible |= dstStages;
            else
                w.scoped.emplace_back(scope.index, dstStages);
        }
    }
}

// A resource the RHI sees used (a copy, an attachment, indirect arguments):
// a write to it still pending for these stages is a missing barrier. Buffers
// are tracked by byte range, so copies into disjoint ranges are not hazards.
// A compute shader may have written any storage buffer: that counts for
// reads only (copy sources, indirect arguments), the reads of results that
// a missing barrier breaks; checking writes against it would flag every
// copy after any dispatch.
void ValidationCommandList::access(RawHandle r, Kind kind, uint32_t stages, bool write, const char* what,
                                   uint64_t begin, uint64_t end) {
    if (r.index == kInvalidIndex) return;
    const uint32_t usage = m_dev.usageOf(r);
    const bool shaderWritable = kind == Kind::Buffer ? (usage & BufferUsage_Storage) != 0
                                                     : (usage & TextureUsage_Storage) != 0;
    for (Pending& w : m_writes) {
        const bool overlaps = w.resource.index == kInvalidIndex
                                  ? (!write && shaderWritable)
                                  : w.resource.index == r.index && w.kind == kind && w.begin < end && begin < w.end;
        if (!overlaps || w.reported) continue;
        uint32_t visible = w.visible;
        for (auto [index, st] : w.scoped)
            if (index == r.index) visible |= st;
        if (visible == Stage_All || (visible & stages) == stages) continue;
        w.reported = w.resource.index != kInvalidIndex;
        if (!once(r.index, what)) continue;
        m_dev.report(std::string(what) + ": " + (kind == Kind::Buffer ? "buffer" : "texture") + " index " +
                     std::to_string(r.index) + " may have been written by earlier " + stageNames(w.stages) +
                     " work in this list" + (w.resource.index == kInvalidIndex ? " (a shader, through the heap)" : "") +
                     ", with no barrier making that visible to " + stageNames(stages) + " (missing barrier)");
    }
    if (write && kind == Kind::Buffer) checkWriter(r, what);
    if (write) m_writes.push_back({stages, r, kind, begin, end});
    m_touched.emplace_back(r, write);
}

// RHI-040: a buffer is written by the queue it declared (or any, if it said
// so). D3D12 keeps small buffers of one writing queue together, and two
// queues may not write one D3D12 resource at once.
void ValidationCommandList::checkWriter(RawHandle r, const char* what) {
    const BufferWriter w = m_dev.writerOf(r);
    if (w == BufferWriter::Any || uint8_t(w) == uint8_t(m_queue) || !once(r.index, "writer")) return;
    static constexpr const char* kNames[] = {"graphics", "compute", "copy"};
    m_dev.report(std::string(what) + ": buffer index " + std::to_string(r.index) + " is written on the " +
                 kNames[size_t(m_queue)] + " queue, but its writer is the " + kNames[size_t(w)] +
                 " queue (BufferDesc.writer). Declare the queue that writes it, or Any if several do (RHI-040)");
}

// A dispatch or draw: a shader may read what a copy wrote to anything a
// shader can see (an upload not yet made visible). A dispatch may also write
// any storage resource; a draw's possible writes are not tracked (inside a
// pass no barrier could order them anyway).
void ValidationCommandList::shaderWork(uint32_t stages, const char* what) {
    for (Pending& w : m_writes) {
        if (w.resource.index == kInvalidIndex || w.reported || !(w.stages & Stage_Copy)) continue;
        const uint32_t usage = m_dev.usageOf(w.resource);
        const bool shaderVisible = w.kind == Kind::Buffer ? (usage & BufferUsage_Storage) != 0
                                                          : (usage & (TextureUsage_Sampled | TextureUsage_Storage)) != 0;
        if (!shaderVisible) continue;
        uint32_t visible = w.visible;
        for (auto [index, st] : w.scoped)
            if (index == w.resource.index) visible |= st;
        if (visible == Stage_All || (visible & stages)) continue;
        w.reported = true;
        if (!once(w.resource.index, what)) continue;
        m_dev.report(std::string(what) + ": resource index " + std::to_string(w.resource.index) + " was written by " +
                     stageNames(w.stages) + " work earlier in this list and a shader here may read it, with no "
                     "barrier making that visible to " + stageNames(stages) + " (missing barrier)");
    }
    if (stages == Stage_Compute) m_writes.push_back({stages, RawHandle{}, Kind::Buffer});
}

// RHI-058: a texture copy's rows fit their pitch, and the bytes it spans
// (rowPitch per block row, the last row only its own bytes) fit the buffer.
// False (after reporting) when they do not: the copy is not recorded.
bool ValidationCommandList::textureCopyFits(TextureHandle t, const TextureRegion& r, RawHandle buffer, uint64_t offset,
                                            uint32_t rowPitch, const char* what) {
    uint32_t tw = 0, th = 0;
    Format f = Format::Unknown;
    if (!m_dev.textureSize(t, tw, th, f)) return true;  // reported elsewhere (a stale texture)
    const uint32_t w = r.width, h = r.height;
    const FormatInfo fi = formatInfo(f);
    const uint64_t rowBytes = uint64_t((w + fi.blockWidth - 1) / fi.blockWidth) * fi.bytesPerBlock;
    const uint64_t rows = (h + fi.blockHeight - 1) / fi.blockHeight;
    if (rowPitch < rowBytes) {
        m_dev.report(std::string(what) + ": rowPitch " + std::to_string(rowPitch) + " is less than one row's " +
                     std::to_string(rowBytes) + " bytes; not recorded");
        return false;
    }
    if (rowPitch % fi.bytesPerBlock) {  // RHI-059: Vulkan converts the pitch to whole blocks
        m_dev.report(std::string(what) + ": rowPitch " + std::to_string(rowPitch) + " is not a whole number of " +
                     std::to_string(fi.bytesPerBlock) + "-byte blocks; not recorded");
        return false;
    }
    // ABI 0.36: every image (slice or layer) rowPitch * rows apart; each
    // layer's bytes a multiple of 512 (D3D12 places a layer's footprint).
    const uint64_t layers = std::max(r.layerCount, 1u), depth = std::max(r.depth, 1u);
    if (layers > 1 && (uint64_t(rowPitch) * rows * depth) % 512) {
        m_dev.report(std::string(what) + ": with " + std::to_string(layers) + " layers each layer's " +
                     std::to_string(uint64_t(rowPitch) * rows * depth) +
                     " bytes must be a multiple of 512 (where D3D12 places the next layer); not recorded");
        return false;
    }
    const uint64_t span = rows ? uint64_t(rowPitch) * rows * (layers * depth - 1) + uint64_t(rowPitch) * (rows - 1) + rowBytes : 0;
    const uint64_t bytes = m_dev.bufferBytes(buffer);
    if (bytes != UINT64_MAX && (offset > bytes || span > bytes - offset)) {
        m_dev.report(std::string(what) + ": the copy spans " + std::to_string(span) + " bytes from offset " +
                     std::to_string(offset) + ", past the buffer's " + std::to_string(bytes) + "; not recorded");
        return false;
    }
    return true;
}

bool ValidationCommandList::bufferRangeFits(RawHandle buffer, uint64_t offset, uint64_t bytes, const char* what) {
    const uint64_t size = m_dev.bufferBytes(buffer);
    if (bytes <= UINT64_MAX - offset && (size == UINT64_MAX || (offset <= size && bytes <= size - offset))) return true;
    m_dev.report(std::string(what) + ": range of " + std::to_string(bytes) + " bytes from offset " +
                 std::to_string(offset) + " is outside a buffer of " + std::to_string(size) + " bytes; not recorded");
    return false;
}

uint64_t ValidationCommandList::textureCopyBytes(TextureHandle t, const TextureRegion& r, uint32_t rowPitch) {
    uint32_t w = 0, h = 0;
    Format f = Format::Unknown;
    if (!m_dev.textureSize(t, w, h, f)) return UINT64_MAX;
    const FormatInfo fi = formatInfo(f);
    const uint64_t rows = (r.height + fi.blockHeight - 1) / fi.blockHeight;
    return rows ? uint64_t(rowPitch) * rows * std::max(r.depth, 1u) * std::max(r.layerCount, 1u) : 0;
}

// The layout a texture has at this point of the list must be one of these.
std::optional<TextureRegion> ValidationCommandList::region(TextureHandle t, const TextureRegion& r, const char* what) {
    uint32_t w = 0, h = 0;
    Format f = Format::Unknown;
    const auto shape = m_dev.textureShape(t);
    // A texture validation does not size (a swapchain image) goes through as
    // asked: the backend resolves it. A stale one: use() reported it.
    if (!shape || !m_dev.textureSize(t, w, h, f)) return r;
    TextureRegion out;
    if (Message why = regionProblem(f, w, h, shape->mips, shape->layers, r, out, m_dev.textureDepth(t))) {
        m_dev.report(std::string(what) + ": " + why.c_str() + "; not recorded");
        return std::nullopt;
    }
    return out;
}

void ValidationCommandList::checkLayout(TextureHandle t, std::initializer_list<Layout> allowed, const char* what,
                                        uint32_t mip, uint32_t layer, uint32_t layerCount) {
    const auto shape = m_dev.textureShape(t);
    if (!shape) return;
    // ABI 0.36: every layer a copy touches (the backends use the first's).
    for (uint32_t i = 0; i < std::max(layerCount, 1u); ++i) {
        const Layout l = m_layouts.current(t.index, *shape, mip, layer + i);
        bool ok = false;
        for (Layout a : allowed) ok = ok || l == a;
        if (ok && i + 1 < std::max(layerCount, 1u) && l != m_layouts.current(t.index, *shape, mip, layer)) ok = false;
        if (ok) continue;
        reportLayout(l, what);
        return;
    }
}

void ValidationCommandList::reportLayout(Layout l, const char* what) {
    static const char* names[] = {"Undefined", "General", "ShaderRead", "ColorTarget", "DepthTarget",
                                  "CopySrc",   "CopyDst", "Present",    "Common"};
    m_dev.report(std::string(what) + ": the texture is in " + names[size_t(l)] +
                 " here; transition it first (rhiCmdTransition)");
}

// RHI-061: a command the C API could not convert (and so skipped).
void ValidationCommandList::refused(Message why) { m_dev.report(std::string(why.view())); }

void ValidationCommandList::barrier(std::span<const Barrier> barriers) {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    for (const Barrier& b : barriers) {
        if (b.reservedNonZero) m_dev.report("barrier: RhiBarrier.reserved must be zero (rhi.h, ABI rules)");
        if (b.aliasing) {  // RHI-019b
            const RawHandle taker = b.buffer.valid() ? raw(b.buffer) : raw(b.texture);
            if (b.buffer.valid() == b.texture.valid())
                m_dev.report("barrier: an aliasing barrier names exactly one buffer or texture (the one taking the memory over)");
            else if (!m_dev.placed(taker))
                m_dev.report("barrier: an aliasing barrier on a resource not placed in a memory block (nothing to alias)");
            else {
                if (b.baseMip || b.mipCount || b.baseLayer || b.layerCount)
                    m_dev.report("barrier: an aliasing barrier covers the whole texture; leave the mip and layer range zero");
                m_alias.push_back({taker, true, "barrier"});
                common::takeOver(m_layouts, taker, m_dev.placementOf(taker),
                                 [&](RawHandle h) { return m_dev.placementOf(h); });
                if (b.texture.valid())
                    if (const auto shape = m_dev.textureShape(b.texture)) m_layouts.activate(b.texture.index, *shape);
            }
            if (b.buffer.valid()) use(raw(b.buffer), Kind::Buffer, 0, "barrier");
            if (b.texture.valid()) use(raw(b.texture), Kind::Texture, 0, "barrier");
            cover(b.srcStages, b.dstStages, taker);
            m_trailingBarrier = true;
            continue;
        }
        if (b.buffer.valid() && b.texture.valid()) m_dev.report("barrier: names both a buffer and a texture");
        // Colour and depth access belongs to a texture's layout: D3D12 refuses
        // it in a global barrier (debug layer, found by RHI-045), so it is
        // reported on every backend.
        constexpr uint32_t kTargetAccess = Access_ColorWrite | Access_DepthRead | Access_DepthWrite;
        if (!b.buffer.valid() && !b.texture.valid() && ((b.srcAccess | b.dstAccess) & kTargetAccess))
            m_dev.report("barrier: colour or depth access in a global barrier; scope it to the texture (D3D12 has no "
                         "global form of it)");
        if (b.buffer.valid()) use(raw(b.buffer), Kind::Buffer, 0, "barrier");
        if (b.buffer.valid() && (b.dstAccess & (Access_ShaderWrite | Access_CopyWrite)))
            checkWriter(raw(b.buffer), "barrier");  // RHI-040: a barrier into a write declares one
        if (b.texture.valid() && use(raw(b.texture), Kind::Texture, 0, "barrier"))
            checkRange(m_dev, b.texture, b.baseMip, b.mipCount, b.baseLayer, b.layerCount, "barrier");
        if (!b.texture.valid() && (b.baseMip || b.mipCount || b.baseLayer || b.layerCount))
            m_dev.report("barrier: a mip or layer range needs a texture");
        if (b.texture.valid())  // the backend reads its layout here too
            if (const auto shape = m_dev.textureShape(b.texture))
                (void)m_layouts.change(b.texture.index, *shape, b.baseMip, b.mipCount, b.baseLayer, b.layerCount,
                                       std::nullopt);
        cover(b.srcStages, b.dstStages,
              b.buffer.valid() ? raw(b.buffer) : b.texture.valid() ? raw(b.texture) : RawHandle{});
        // A barrier orders earlier work against LATER work in the same list
        // (rhi.h). One whose only purpose is CPU visibility is the exception:
        // waiting on the timeline already gives that, on every backend.
        if ((b.dstAccess & ~uint32_t(Access_HostRead)) || (b.dstAccess == Access_None && b.dstStages != Stage_None))
            m_trailingBarrier = true;
    }
    m_inner->barrier(barriers);
}

// RHI-035: the old layout is the RHI's; validation keeps the same record.
void ValidationCommandList::transition(std::span<const Transition> transitions) {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    // RHI-061: a layout outside Layout is reported and the command skipped,
    // as the C boundary does (each backend skips that transition too).
    for (const Transition& t : transitions)
        if (!validLayout(t.layout) || !validLayout(t.from))
            return m_dev.report("transition: layout or from is not a known Layout");
    for (const Transition& t : transitions) {
        if (t.reservedNonZero) m_dev.report("transition: RhiTransition.reserved must be zero (rhi.h, ABI rules)");
        if (!use(raw(t.texture), Kind::Texture, 0, "transition")) continue;
        checkRange(m_dev, t.texture, t.baseMip, t.mipCount, t.baseLayer, t.layerCount, "transition");
        const uint32_t usage = m_dev.usageOf(raw(t.texture));
        if (t.layout == Layout::ColorTarget && !(usage & TextureUsage_RenderTarget))
            m_dev.report("transition: ColorTarget needs a texture created with RenderTarget usage");
        if (t.layout == Layout::DepthTarget && !(usage & TextureUsage_DepthStencil))
            m_dev.report("transition: DepthTarget needs a texture created with DepthStencil usage");
        if (t.layout == Layout::General && !(usage & TextureUsage_Storage))
            m_dev.report("transition: General (storage) needs a texture created with Storage usage");
        const auto shape = m_dev.textureShape(t.texture);
        if (!shape) continue;
        // RHI-041: a stated `from` must match what this list already knows
        // (the list's start is checked at submit, in submission order).
        if (t.from != Layout::Undefined)
            if (const auto known = m_layouts.tracked(t.texture.index, shape->generation, t.baseMip, t.baseLayer);
                known && *known != t.from)
                m_dev.report("transition: `from` differs from the layout this list left the texture in");
        if (t.keep && m_queue == QueueType::Copy)
            m_dev.report("transition: `keep` on the copy queue, which cannot change layouts");
        const auto& runs = m_layouts.change(t.texture.index, *shape, t.baseMip, t.mipCount, t.baseLayer, t.layerCount,
                                           t.layout, t.from, t.keep);
        uint32_t src = 0;
        for (const common::LayoutRun& r : runs) {
            src |= layoutSync(r.from).stages;
            // D3D12's copy queue cannot change a texture's layout; there,
            // textures are copied in Common, brought there on another queue.
            if (m_queue == QueueType::Copy && r.from != t.layout)
                m_dev.report("transition: the copy queue cannot change a texture's layout; transition it to Common "
                             "on the graphics or compute queue (copies on the copy queue use Common)");
        }
        cover(src ? src : Stage_All, layoutSync(t.layout).stages, raw(t.texture));
        m_touched.emplace_back(raw(t.texture), true);
    }
    work();  // a layout change is work: it gives a barrier before it something to order
    m_inner->transition(transitions);
}

void ValidationCommandList::setPipeline(PipelineHandle p) {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    if (use(raw(p), Kind::Pipeline, 0, "setPipeline")) {
        m_pipelineSet = true;
        const uint32_t kind = m_dev.pipelineKind(p);
        if (kind != kPipelineCompute) {
            m_graphicsKind = kind;
            m_boundSamples = m_dev.pipelineSamples(p);  // RHI-013
        }
    }
    m_inner->setPipeline(p);
}

void ValidationCommandList::setStencilReference(uint32_t reference) {
    Recording rec(*this);
    if (!rec.owner) return;
    if (m_queue != QueueType::Graphics) m_dev.report("setStencilReference: only a graphics-queue list draws");
    if (reference > 0xFF)
        m_dev.report("setStencilReference: " + std::to_string(reference) +
                     " has bits above the low 8, which every stencil format ignores");
    m_inner->setStencilReference(reference);
}

void ValidationCommandList::setRootConstants(uint32_t firstWord, std::span<const uint32_t> words) {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    if (firstWord <= kDrawIdRootWord && !words.empty())
        m_dev.report("setRootConstants: word 0 is reserved for the draw ID (rhi/indirect.h)");
    if (firstWord + words.size() > kRootConstantWords)
        m_dev.report("setRootConstants: writes past the root-constant block");
    for (size_t i = 0; i < words.size() && firstWord + i < kRootConstantWords; ++i) m_root[firstWord + i] = words[i];
    m_inner->setRootConstants(firstWord, words);
}

void ValidationCommandList::dispatch(uint32_t x, uint32_t y, uint32_t z) {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    work();
    if (!m_pipelineSet) m_dev.report("dispatch: no pipeline set");
    if (m_rendering) m_dev.report("dispatch: inside beginRendering");
    // 65535 groups per dimension is D3D12's hard limit and Vulkan's guaranteed
    // minimum; Metal allows more, which is how a non-portable dispatch passed
    // every Metal test until the Vulkan lane ran (2026-10-13).
    constexpr uint32_t kMaxGroups = 65535;
    if (x > kMaxGroups || y > kMaxGroups || z > kMaxGroups)
        m_dev.report("dispatch: " + std::to_string(x) + " x " + std::to_string(y) + " x " + std::to_string(z) +
                     " groups exceeds the portable limit of 65535 per dimension (D3D12, Vulkan)");
    shaderWork(Stage_Compute, "dispatch");
    m_inner->dispatch(x, y, z);
}

void ValidationCommandList::dispatchIndirect(BufferHandle args, uint64_t offset) {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    work();
    if (!m_pipelineSet) m_dev.report("dispatchIndirect: no pipeline set");
    if (m_rendering) m_dev.report("dispatchIndirect: inside beginRendering");
    if (offset % 4) m_dev.report("dispatchIndirect: offset is not 4-byte aligned");
    use(raw(args), Kind::Buffer, BufferUsage_Indirect, "dispatchIndirect args");
    access(raw(args), Kind::Buffer, Stage_Indirect, false, "dispatchIndirect args", offset, offset + 12);
    shaderWork(Stage_Compute, "dispatchIndirect");
    m_inner->dispatchIndirect(args, offset);
}

// RHI-064: a texture's subresources as hazard ranges, mip-major so that one
// mip's run of layers is one range. A whole-texture access is [0, max).
static uint64_t subresourceKey(uint32_t mip, uint32_t layer) { return (uint64_t(mip) << 32) | layer; }

// RHI-065: an in-pass clear of one attachment of the open pass.
void ValidationCommandList::clearAttachment(uint32_t attachment, uint32_t x, uint32_t y, uint32_t width,
                                            uint32_t height, const float color[4], float depth, uint8_t stencil) {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    work();
    Format f = Format::Unknown;
    if (m_rendering) {
        const TextureHandle t = attachment < 8 ? (attachment < m_pass.colorCount ? m_pass.colors[attachment].texture
                                                                                 : TextureHandle{})
                                               : m_pass.depth;
        if (t.valid())
            if (const auto facts = m_dev.textureFacts(t)) f = facts->format;
    }
    if (Message why = clearAttachmentProblem(m_rendering, attachment, f, x, y, width, height, m_passWidth, m_passHeight)) {
        m_dev.report(why.c_str());
        return;  // not passed on: every backend would skip it
    }
    m_passDrew = true;  // a write, as a draw is
    m_inner->clearAttachment(attachment, x, y, width, height, color, depth, stencil);
}

void ValidationCommandList::attachment(TextureHandle t, uint32_t usage, Layout layout, uint32_t stages,
                                       const char* what) {
    if (auto v = m_dev.viewTarget(t)) {
        if (!use(raw(t), Kind::TextureView, usage, what)) return;
        checkLayout(v->texture, {layout}, what, v->mip, v->layer);
        access(raw(v->texture), Kind::Texture, stages, true, what, subresourceKey(v->mip, v->layer),
               subresourceKey(v->mip, v->layer) + 1);
        return;
    }
    if (!use(raw(t), Kind::Texture, usage, what)) return;
    checkLayout(t, {layout}, what);
    access(raw(t), Kind::Texture, stages, true, what, subresourceKey(0, 0), subresourceKey(0, 0) + 1);
}

void ValidationCommandList::beginRendering(const RenderingDesc& d) {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    work();
    if (m_rendering) m_dev.report("beginRendering: already rendering");
    m_passQueries = d.occlusionQueries;  // RHI-020
    if (d.occlusionQueries.valid() && use(raw(d.occlusionQueries), Kind::QueryHeap, 0, "beginRendering occlusion_queries") &&
        m_dev.queryHeap(d.occlusionQueries).second == QueryType::PipelineStatistics)
        m_dev.report("beginRendering: occlusion_queries names a pipeline-statistics heap");
    if (d.colorCount > 8) m_dev.report("beginRendering: more than 8 color attachments");
    for (uint32_t i = 0; i < d.colorCount && i < 8; ++i)
        if (d.colors[i].reservedNonZero)
            m_dev.report("beginRendering: RhiColorAttachment.reserved must be zero (rhi.h, ABI rules)");
    for (uint32_t i = 0; i < d.colorCount && i < 8; ++i)
        attachment(d.colors[i].texture, TextureUsage_RenderTarget, Layout::ColorTarget, Stage_ColorOutput,
                   "beginRendering color");
    if (d.depth.valid())
        attachment(d.depth, TextureUsage_DepthStencil, Layout::DepthTarget, Stage_DepthStencil, "beginRendering depth");
    m_pass = d;             // RHI-065
    m_passWidth = d.width;  // RHI-012: scissors are checked against it
    m_passHeight = d.height;
    // RHI-013: one sample count per pass; resolves into matching textures.
    m_passSamples = 0;
    auto samplesOf = [&](TextureHandle t, const char* what) {
        const auto f = m_dev.textureFacts(t);
        if (!f) return;
        if (m_passSamples && f->samples != m_passSamples)
            m_dev.report(std::string("beginRendering: ") + what + " has " + std::to_string(f->samples) +
                         " samples, another attachment " + std::to_string(m_passSamples));
        m_passSamples = f->samples;
    };
    for (uint32_t i = 0; i < d.colorCount && i < 8; ++i) samplesOf(d.colors[i].texture, "a colour attachment");
    if (d.depth.valid()) samplesOf(d.depth, "the depth attachment");
    for (uint32_t i = 0; i < d.colorCount && i < 8; ++i) {
        if (!d.colors[i].resolve.valid()) continue;
        const auto src = m_dev.textureFacts(d.colors[i].texture);
        if (m_dev.viewTarget(d.colors[i].resolve)) {  // RHI-064: D3D12 resolves whole textures
            m_dev.report("beginRendering: a resolve target is a texture, not a texture view");
            continue;
        }
        if (!use(raw(d.colors[i].resolve), Kind::Texture, TextureUsage_RenderTarget, "beginRendering resolve target") || !src)
            continue;
        const auto dst = m_dev.textureFacts(d.colors[i].resolve);
        if (src->samples == 1) m_dev.report("beginRendering: a resolve target on a single-sample attachment");
        if (dst->samples != 1) m_dev.report("beginRendering: a resolve target must have one sample");
        if (dst->format != src->format) m_dev.report("beginRendering: a resolve target must have its attachment's format");
        if (dst->width != src->width || dst->height != src->height)
            m_dev.report("beginRendering: a resolve target must have its attachment's size");
        checkLayout(d.colors[i].resolve, {Layout::ColorTarget}, "beginRendering resolve target");
        access(raw(d.colors[i].resolve), Kind::Texture, Stage_ColorOutput, true, "beginRendering resolve target");
    }
    // RHI-068: a depth resolve, into a texture (not a view), like a colour one.
    if (d.depthResolve.valid() || d.depthResolveMode != RenderingDesc::DepthResolve::None) {
        const auto src = d.depth.valid() ? m_dev.textureFacts(d.depth) : std::nullopt;
        if (!m_dev.capabilities().has(Feature::DepthResolve))
            m_dev.report("beginRendering: depth_resolve needs RHI_FEATURE_DEPTH_RESOLVE");
        else if (!d.depthResolve.valid() || d.depthResolveMode == RenderingDesc::DepthResolve::None)
            m_dev.report("beginRendering: depth_resolve and depth_resolve_mode are set together (MIN or MAX)");
        else if (!src)
            m_dev.report("beginRendering: depth_resolve without a depth attachment");
        else if (m_dev.viewTarget(d.depthResolve))
            m_dev.report("beginRendering: a depth resolve target is a texture, not a texture view");
        else if (use(raw(d.depthResolve), Kind::Texture, TextureUsage_DepthStencil, "beginRendering depth resolve")) {
            const auto dst = m_dev.textureFacts(d.depthResolve);
            if (src->samples == 1) m_dev.report("beginRendering: a depth resolve of a single-sample depth attachment");
            if (dst->samples != 1) m_dev.report("beginRendering: a depth resolve target must have one sample");
            if (dst->format != src->format)
                m_dev.report("beginRendering: a depth resolve target must have the depth attachment's format");
            if (dst->width != src->width || dst->height != src->height)
                m_dev.report("beginRendering: a depth resolve target must have the depth attachment's size");
            checkLayout(d.depthResolve, {Layout::DepthTarget}, "beginRendering depth resolve");
            access(raw(d.depthResolve), Kind::Texture, Stage_DepthStencil, true, "beginRendering depth resolve");
        }
    }
    if (!m_passSamples) m_passSamples = 1;
    m_rendering = true;
    m_passDrew = false;
    m_passDiscardsAll = !(d.depth.valid() && d.storeDepth);
    for (uint32_t i = 0; i < d.colorCount && i < 8; ++i) m_passDiscardsAll = m_passDiscardsAll && !d.colors[i].store;
    m_inner->beginRendering(d);
}

// ---- queries (RHI-020) --------------------------------------------------------------
void ValidationCommandList::beginQuery(QueryHeapHandle heap, uint32_t index) {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    if (!use(raw(heap), Kind::QueryHeap, 0, "beginQuery")) return;
    const auto [n, type] = m_dev.queryHeap(heap);
    if (index >= n) {
        m_dev.report("beginQuery: query " + std::to_string(index) + " is outside a heap of " + std::to_string(n) +
                     "; not recorded");
        return;
    }
    if (type != QueryType::PipelineStatistics) {
        if (!m_rendering || !(m_passQueries == heap)) {
            m_dev.report("beginQuery: an occlusion query is begun inside a render pass whose desc names its heap "
                         "(RhiRenderingDesc.occlusion_queries); not recorded");
            return;
        }
    }
    for (auto [h, i] : m_usedQueries)
        if (h == heap.index && i == index) {
            m_dev.report("beginQuery: query " + std::to_string(index) + " is used twice in one command list; not recorded");
            return;
        }
    for (const OpenQuery& q : m_openQueries)
        if (q.heap == heap.index && type != QueryType::PipelineStatistics) {
            m_dev.report("beginQuery: an occlusion query of this heap is already open; not recorded");
            return;
        }
    m_usedQueries.emplace_back(heap.index, index);
    m_openQueries.push_back({heap.index, index, m_rendering});
    m_inner->beginQuery(heap, index);
}

void ValidationCommandList::endQuery(QueryHeapHandle heap, uint32_t index) {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    auto it = std::find_if(m_openQueries.begin(), m_openQueries.end(),
                           [&](const OpenQuery& q) { return q.heap == heap.index && q.index == index; });
    if (it == m_openQueries.end()) {
        m_dev.report("endQuery: query " + std::to_string(index) + " is not open in this list; not recorded");
        return;
    }
    if (it->inPass != m_rendering)
        m_dev.report(it->inPass ? "endQuery: the query was begun inside the render pass; end it before endRendering"
                                : "endQuery: the query was begun outside the render pass; end it after endRendering");
    m_openQueries.erase(it);
    m_inner->endQuery(heap, index);
}

void ValidationCommandList::resolveQueries(QueryHeapHandle heap, uint32_t first, uint32_t count, BufferHandle dst,
                                           uint64_t offset) {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    work();
    if (m_rendering) m_dev.report("resolveQueries: inside beginRendering");
    if (!use(raw(heap), Kind::QueryHeap, 0, "resolveQueries")) return;
    const auto [n, type] = m_dev.queryHeap(heap);
    if (type == QueryType::PipelineStatistics) {
        m_dev.report("resolveQueries: statistics are read on the CPU (rhiReadQueries); not recorded");
        return;
    }
    if (!rangeInside(first, count, n) || offset % 8) {
        m_dev.report("resolveQueries: the queries are outside the heap, or the offset is not a multiple of 8; "
                     "not recorded");
        return;
    }
    const uint64_t bytes = m_dev.bufferBytes(raw(dst));
    if (bytes != UINT64_MAX && (offset > bytes || uint64_t(count) * 8 > bytes - offset)) {
        m_dev.report("resolveQueries: the results run past the buffer; not recorded");
        return;
    }
    for (const OpenQuery& q : m_openQueries)
        if (q.heap == heap.index && q.index >= first && q.index - first < count)
            m_dev.report("resolveQueries: a query in the range is still open");
    use(raw(dst), Kind::Buffer, BufferUsage_CopyDst, "resolveQueries");
    access(raw(dst), Kind::Buffer, Stage_Copy, true, "resolveQueries", offset, offset + uint64_t(count) * 8);
    m_inner->resolveQueries(heap, first, count, dst, offset);
}

// RHI-022: a build is work at Stage_AccelBuild; one on a device without ray
// queries is reported and not passed on.
void ValidationCommandList::buildAccelStruct(const AccelBuildDesc& d) {
    Recording rec(*this);
    if (!rec.owner) return;
    if (!m_dev.capabilities().has(Feature::RayQuery)) {
        m_dev.report("buildAccelStruct: this device has no ray queries (Feature::RayQuery)");
        return;
    }
    if (!d.dst.valid()) {
        m_dev.report("buildAccelStruct: dst is not an acceleration structure");
        return;
    }
    work();
    m_inner->buildAccelStruct(d);
}

void ValidationCommandList::beginLabel(const char* name, const float* color) {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    if (!name) m_dev.report("beginLabel: the name is NULL");
    m_labels.push_back(m_rendering);
    m_inner->beginLabel(name ? name : "", color);
}

void ValidationCommandList::endLabel() {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    if (m_labels.empty()) {
        m_dev.report("endLabel: no label is open in this list; not recorded");
        return;
    }
    if (m_labels.back() != m_rendering)
        m_dev.report(m_rendering ? "endLabel: the label was begun outside this render pass; end it after endRendering"
                                 : "endLabel: the label was begun inside a render pass; end it before endRendering");
    m_labels.pop_back();
    m_inner->endLabel();
}

void ValidationCommandList::insertLabel(const char* name, const float* color) {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    if (!name) m_dev.report("insertLabel: the name is NULL");
    m_inner->insertLabel(name ? name : "", color);
}

void ValidationCommandList::endRendering() {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    if (!m_rendering) m_dev.report("endRendering: no beginRendering");
    if (!m_labels.empty() && m_labels.back())
        m_dev.report("endRendering: a label begun inside the pass is still open (rhiCmdEndLabel first)");
    for (const OpenQuery& q : m_openQueries)
        if (q.inPass) m_dev.report("endRendering: a query begun inside the pass is still open (rhiCmdEndQuery first)");
    m_passQueries = {};
    if (m_rendering && !m_passDrew && m_passDiscardsAll)
        m_dev.report("endRendering: the pass draws nothing and discards every attachment, so it has no effect "
                     "(Metal's validation rejects such an encoder)");
    m_rendering = false;
    m_inner->endRendering();
}

void ValidationCommandList::drawIndexedIndirectCount(BufferHandle indexBuffer, BufferHandle args, uint64_t argsOffset,
                                                     BufferHandle count, uint64_t countOffset, uint32_t maxDraws) {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    work();
    if (!m_rendering) m_dev.report("drawIndexedIndirectCount: outside beginRendering");
    m_passDrew = true;
    if (!m_pipelineSet) m_dev.report("drawIndexedIndirectCount: no pipeline set");
    if (m_graphicsKind == kPipelineMesh)
        m_dev.report("drawIndexedIndirectCount: the bound pipeline is a mesh pipeline; use drawMeshTasksIndirectCount");
    if (argsOffset % 4 || countOffset % 4) m_dev.report("drawIndexedIndirectCount: offsets must be 4-byte aligned");
    use(raw(indexBuffer), Kind::Buffer, BufferUsage_Index, "drawIndexedIndirectCount index buffer");
    use(raw(args), Kind::Buffer, BufferUsage_Indirect, "drawIndexedIndirectCount args");
    use(raw(count), Kind::Buffer, BufferUsage_Indirect, "drawIndexedIndirectCount count");
    if (!bufferRangeFits(raw(args), argsOffset, uint64_t(maxDraws) * sizeof(DrawIndexedIndirect),
                         "drawIndexedIndirectCount args") ||
        !bufferRangeFits(raw(count), countOffset, 4, "drawIndexedIndirectCount count"))
        return;
    access(raw(indexBuffer), Kind::Buffer, Stage_Vertex, false, "drawIndexedIndirectCount index buffer");
    access(raw(args), Kind::Buffer, Stage_Indirect, false, "drawIndexedIndirectCount args", argsOffset);
    access(raw(count), Kind::Buffer, Stage_Indirect, false, "drawIndexedIndirectCount count", countOffset,
           countOffset + 4);
    shaderWork(Stage_Vertex | Stage_Fragment, "drawIndexedIndirectCount");
    m_inner->drawIndexedIndirectCount(indexBuffer, args, argsOffset, count, countOffset, maxDraws);
}

// One rule set for both mesh draws (Feature::MeshShaders).
static void meshDrawChecks(ValidationDevice& dev, bool rendering, bool pipelineSet, uint32_t kind, const char* what) {
    if (!dev.capabilities().has(Feature::MeshShaders)) dev.report(std::string(what) + ": no Feature::MeshShaders");
    if (!rendering) dev.report(std::string(what) + ": outside beginRendering");
    if (!pipelineSet) dev.report(std::string(what) + ": no pipeline set");
    else if (kind != kPipelineMesh) dev.report(std::string(what) + ": the bound pipeline is not a mesh pipeline");
}

void ValidationCommandList::drawMeshTasks(uint32_t x, uint32_t y, uint32_t z, uint32_t drawId) {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    work();
    meshDrawChecks(m_dev, m_rendering, m_pipelineSet, m_graphicsKind, "drawMeshTasks");
    m_passDrew = true;
    // The portable group limit (D3D12's and Vulkan's guaranteed minimum).
    if (x > 65535 || y > 65535 || z > 65535) m_dev.report("drawMeshTasks: at most 65535 groups per dimension");
    shaderWork(Stage_Vertex | Stage_Fragment, "drawMeshTasks");
    m_inner->drawMeshTasks(x, y, z, drawId);
}

void ValidationCommandList::drawMeshTasksIndirectCount(BufferHandle args, uint64_t argsOffset, BufferHandle count,
                                                       uint64_t countOffset, uint32_t maxDraws) {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    work();
    meshDrawChecks(m_dev, m_rendering, m_pipelineSet, m_graphicsKind, "drawMeshTasksIndirectCount");
    m_passDrew = true;
    if (argsOffset % 4 || countOffset % 4) m_dev.report("drawMeshTasksIndirectCount: offsets must be 4-byte aligned");
    use(raw(args), Kind::Buffer, BufferUsage_Indirect, "drawMeshTasksIndirectCount args");
    use(raw(count), Kind::Buffer, BufferUsage_Indirect, "drawMeshTasksIndirectCount count");
    if (!bufferRangeFits(raw(args), argsOffset, uint64_t(maxDraws) * sizeof(DispatchMeshIndirect),
                         "drawMeshTasksIndirectCount args") ||
        !bufferRangeFits(raw(count), countOffset, 4, "drawMeshTasksIndirectCount count"))
        return;
    access(raw(args), Kind::Buffer, Stage_Indirect, false, "drawMeshTasksIndirectCount args", argsOffset);
    access(raw(count), Kind::Buffer, Stage_Indirect, false, "drawMeshTasksIndirectCount count", countOffset,
           countOffset + 4);
    shaderWork(Stage_Vertex | Stage_Fragment, "drawMeshTasksIndirectCount");
    m_inner->drawMeshTasksIndirectCount(args, argsOffset, count, countOffset, maxDraws);
}

// RHI-038 (DR-0020). prepare: outside a pass, after the records and count
// are visible to Stage_Indirect (Metal reads them here).
IndirectSet ValidationCommandList::prepareIndirect(const IndirectDesc& d) {
    Recording rec(*this);
    if (!rec.owner) return {};  // another thread is inside this list: reported, not passed on (it would race)
    work();
    const bool mesh = d.kind == IndirectKind::DrawMesh, plain = d.kind == IndirectKind::Draw;
    if (d.kind != IndirectKind::DrawIndexed && !mesh && !plain) m_dev.report("prepareIndirect: unknown kind");
    if (m_rendering)
        m_dev.report("prepareIndirect: inside beginRendering; prepare before the pass (on Metal a prepare inside "
                     "a pass splits it, storing and reloading every attachment)");
    if (m_queue == QueueType::Copy) m_dev.report("prepareIndirect: on the copy queue");
    if (mesh && !m_dev.capabilities().has(Feature::MeshShaders)) m_dev.report("prepareIndirect: no Feature::MeshShaders");
    if (use(raw(d.pipeline), Kind::Pipeline, 0, "prepareIndirect pipeline")) {
        const uint32_t kind = m_dev.pipelineKind(d.pipeline);
        if (kind != (mesh ? kPipelineMesh : kPipelineVertex))
            m_dev.report(mesh    ? "prepareIndirect: DrawMesh needs a mesh pipeline"
                         : plain ? "prepareIndirect: Draw needs a vertex pipeline"
                                 : "prepareIndirect: DrawIndexed needs a vertex pipeline");
    }
    if (d.maxDraws == 0) m_dev.report("prepareIndirect: maxDraws is 0");
    if (d.argsOffset % 4 || d.countOffset % 4) m_dev.report("prepareIndirect: offsets must be 4-byte aligned");
    if (d.kind == IndirectKind::DrawIndexed)
        use(raw(d.indexBuffer), Kind::Buffer, BufferUsage_Index, "prepareIndirect index buffer");
    use(raw(d.args), Kind::Buffer, BufferUsage_Indirect, "prepareIndirect args");
    const bool counted = !plain || d.count.valid();  // Draw: no count means maxDraws records
    if (counted) use(raw(d.count), Kind::Buffer, BufferUsage_Indirect, "prepareIndirect count");
    const uint64_t record = mesh ? sizeof(DispatchMeshIndirect) : plain ? sizeof(DrawIndirect) : sizeof(DrawIndexedIndirect);
    const uint64_t recordsBytes = record * uint64_t(d.maxDraws);
    if (!bufferRangeFits(raw(d.args), d.argsOffset, recordsBytes, "prepareIndirect args")) return {};
    if (counted && !bufferRangeFits(raw(d.count), d.countOffset, 4, "prepareIndirect count")) return {};
    access(raw(d.args), Kind::Buffer, Stage_Indirect, false, "prepareIndirect args", d.argsOffset,
           d.argsOffset + recordsBytes);
    if (counted)
        access(raw(d.count), Kind::Buffer, Stage_Indirect, false, "prepareIndirect count", d.countOffset,
               d.countOffset + 4);
    const IndirectSet set = m_inner->prepareIndirect(d);
    Prepared p{set, d, {}, m_writes.size()};
    std::memcpy(p.root, m_root, sizeof m_root);
    m_prepared.push_back(p);
    return set;
}

// execute: inside a pass; binds the prepared pipeline and draws.
void ValidationCommandList::executeIndirect(IndirectSet set) {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    work();
    if (!m_rendering) m_dev.report("executeIndirect: outside beginRendering");
    m_passDrew = true;
    const Prepared* p = nullptr;
    for (const Prepared& q : m_prepared)
        if (set.valid() && q.set == set) p = &q;
    if (!p) {
        m_dev.report("executeIndirect: the set was not prepared in this command list (a set lives in the list "
                     "that prepared it, until that list is submitted)");
        m_inner->executeIndirect(set);
        return;
    }
    const IndirectDesc& d = p->desc;
    // Word 0 is the draw ID, which every draw sets; the rest must be as prepared.
    for (uint32_t w = 1; w < kRootConstantWords; ++w)
        if (m_root[w] != p->root[w]) {
            m_dev.report("executeIndirect: root constant word " + std::to_string(w) +
                         " changed since prepareIndirect (the draws see the words set at prepare)");
            break;
        }
    for (size_t i = p->writes; i < m_writes.size(); ++i) {
        const Pending& w = m_writes[i];
        if (w.kind != Kind::Buffer || w.resource.index == kInvalidIndex) continue;  // a shader's: not tracked
        for (BufferHandle b : {d.args, d.count, d.indexBuffer})
            if (b.valid() && w.resource.index == b.index) {
                m_dev.report("executeIndirect: buffer index " + std::to_string(b.index) +
                             " was written between prepareIndirect and executeIndirect (Metal read it at prepare; "
                             "the backends would draw different things)");
                break;
            }
    }
    if (use(raw(d.pipeline), Kind::Pipeline, 0, "executeIndirect pipeline")) {
        m_pipelineSet = true;
        m_graphicsKind = m_dev.pipelineKind(d.pipeline);
    }
    if (d.kind == IndirectKind::DrawIndexed)
        access(raw(d.indexBuffer), Kind::Buffer, Stage_Vertex, false, "executeIndirect index buffer");
    shaderWork(Stage_Vertex | Stage_Fragment, "executeIndirect");
    m_inner->executeIndirect(set);
}

// The rules every vertex-pipeline draw shares.
bool ValidationCommandList::vertexDrawChecks(const char* what) {
    work();
    if (!m_rendering) m_dev.report(std::string(what) + ": outside beginRendering");
    m_passDrew = true;
    if (!m_pipelineSet) m_dev.report(std::string(what) + ": no pipeline set");
    if (m_graphicsKind == kPipelineMesh)
        m_dev.report(std::string(what) + ": the bound pipeline is a mesh pipeline; use drawMeshTasks");
    if (m_rendering && m_pipelineSet && m_boundSamples != m_passSamples)  // RHI-013
        m_dev.report(std::string(what) + ": the pipeline's sample_count is " + std::to_string(m_boundSamples) +
                     ", the pass's attachments have " + std::to_string(m_passSamples));
    return true;
}

void ValidationCommandList::drawInstanced(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex,
                                          uint32_t firstInstance, uint32_t drawId) {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    vertexDrawChecks("draw");
    shaderWork(Stage_Vertex | Stage_Fragment, "draw");
    m_inner->drawInstanced(vertexCount, instanceCount, firstVertex, firstInstance, drawId);
}

// RHI-012.
void ValidationCommandList::drawIndexed(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex,
                                        int32_t vertexOffset, uint32_t firstInstance, uint32_t drawId) {
    Recording rec(*this);
    if (!rec.owner) return;
    vertexDrawChecks("drawIndexed");
    if (m_indexBuffer.index == kInvalidIndex) {
        m_dev.report("drawIndexed: no index buffer set (setIndexBuffer)");
        return;  // nothing to draw from
    }
    access(m_indexBuffer, Kind::Buffer, Stage_Vertex, false, "drawIndexed index buffer");
    shaderWork(Stage_Vertex | Stage_Fragment, "drawIndexed");
    m_inner->drawIndexed(indexCount, instanceCount, firstIndex, vertexOffset, firstInstance, drawId);
}

void ValidationCommandList::drawIndirect(BufferHandle args, uint64_t argsOffset, uint32_t drawCount) {
    Recording rec(*this);
    if (!rec.owner) return;
    vertexDrawChecks("drawIndirect");
    if (argsOffset % 4) m_dev.report("drawIndirect: args_offset must be 4-byte aligned");
    use(raw(args), Kind::Buffer, BufferUsage_Indirect, "drawIndirect args");
    const uint64_t bytes = uint64_t(drawCount) * sizeof(DrawIndirect);
    if (!bufferRangeFits(raw(args), argsOffset, bytes, "drawIndirect args")) return;
    access(raw(args), Kind::Buffer, Stage_Indirect, false, "drawIndirect args", argsOffset,
           argsOffset + bytes);
    shaderWork(Stage_Vertex | Stage_Fragment, "drawIndirect");
    m_inner->drawIndirect(args, argsOffset, drawCount);
}

void ValidationCommandList::drawIndexedIndirect(BufferHandle args, uint64_t argsOffset, uint32_t drawCount) {
    Recording rec(*this);
    if (!rec.owner) return;
    vertexDrawChecks("drawIndexedIndirect");
    if (m_indexBuffer.index == kInvalidIndex) {
        m_dev.report("drawIndexedIndirect: no index buffer set (setIndexBuffer)");
        return;
    }
    if (argsOffset % 4) m_dev.report("drawIndexedIndirect: args_offset must be 4-byte aligned");
    use(raw(args), Kind::Buffer, BufferUsage_Indirect, "drawIndexedIndirect args");
    const uint64_t bytes = uint64_t(drawCount) * sizeof(DrawIndexedIndirect);
    if (!bufferRangeFits(raw(args), argsOffset, bytes, "drawIndexedIndirect args")) return;
    access(m_indexBuffer, Kind::Buffer, Stage_Vertex, false, "drawIndexedIndirect index buffer");
    access(raw(args), Kind::Buffer, Stage_Indirect, false, "drawIndexedIndirect args", argsOffset,
           argsOffset + bytes);
    shaderWork(Stage_Vertex | Stage_Fragment, "drawIndexedIndirect");
    m_inner->drawIndexedIndirect(args, argsOffset, drawCount);
}

void ValidationCommandList::setViewport(const Viewport& v) {
    Recording rec(*this);
    if (!rec.owner) return;
    if (!m_rendering) m_dev.report("setViewport: outside beginRendering (beginRendering sets it to the whole pass)");
    if (!(v.width > 0) || !(v.height > 0)) m_dev.report("setViewport: width and height must be positive");
    if (!(v.minDepth >= 0 && v.minDepth <= 1 && v.maxDepth >= 0 && v.maxDepth <= 1))
        m_dev.report("setViewport: min_depth and max_depth must lie in [0, 1]");
    m_inner->setViewport(v);
}

void ValidationCommandList::setScissor(uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    Recording rec(*this);
    if (!rec.owner) return;
    if (!m_rendering) m_dev.report("setScissor: outside beginRendering (beginRendering sets it to the whole pass)");
    else if (uint64_t(x) + width > m_passWidth || uint64_t(y) + height > m_passHeight)
        m_dev.report("setScissor: the rectangle reaches past the pass (" + std::to_string(m_passWidth) + " x " +
                     std::to_string(m_passHeight) + "); Metal refuses that");
    m_inner->setScissor(x, y, width, height);
}

void ValidationCommandList::setBlendConstants(const float rgba[4]) {
    Recording rec(*this);
    if (!rec.owner) return;
    if (m_queue != QueueType::Graphics) m_dev.report("setBlendConstants: only a graphics-queue list draws");
    m_inner->setBlendConstants(rgba);
}

void ValidationCommandList::setIndexBuffer(BufferHandle buffer, uint64_t offset, IndexType type) {
    Recording rec(*this);
    if (!rec.owner) return;
    if (m_queue != QueueType::Graphics) m_dev.report("setIndexBuffer: only a graphics-queue list draws");
    if (offset % (type == IndexType::Uint16 ? 2 : 4)) m_dev.report("setIndexBuffer: offset is not a multiple of the index size");
    if (use(raw(buffer), Kind::Buffer, BufferUsage_Index, "setIndexBuffer")) m_indexBuffer = raw(buffer);
    m_inner->setIndexBuffer(buffer, offset, type);
}

void ValidationCommandList::copyBufferToTexture(TextureHandle dst, const TextureRegion& wanted, BufferHandle src,
                                                uint64_t srcOffset, uint32_t rowPitch) {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    work();
    if (m_rendering) m_dev.report("copyBufferToTexture: inside beginRendering");
    if (rowPitch == 0) m_dev.report("copyBufferToTexture: rowPitch is zero");
    // D3D12's footprint rules, kept on every backend so a copy that works on
    // one works on all (D3D12_TEXTURE_DATA_PITCH/PLACEMENT_ALIGNMENT).
    if (rowPitch % 256) m_dev.report("copyBufferToTexture: rowPitch must be a multiple of 256 bytes");
    if (srcOffset % 512) m_dev.report("copyBufferToTexture: the buffer offset must be a multiple of 512 bytes");
    use(raw(dst), Kind::Texture, TextureUsage_CopyDst, "copyBufferToTexture dst");
    const auto r = region(dst, wanted, "copyBufferToTexture");
    if (!r) return;
    if (!textureCopyFits(dst, *r, raw(src), srcOffset, rowPitch, "copyBufferToTexture")) return;  // RHI-058: not recorded
    checkLayout(dst, {Layout::CopyDst, Layout::Common, Layout::General}, "copyBufferToTexture dst", r->mip, r->layer,
                r->layerCount);
    use(raw(src), Kind::Buffer, BufferUsage_CopySrc, "copyBufferToTexture src");
    access(raw(src), Kind::Buffer, Stage_Copy, false, "copyBufferToTexture src", srcOffset);
    access(raw(dst), Kind::Texture, Stage_Copy, true, "copyBufferToTexture dst", subresourceKey(r->mip, r->layer),
           subresourceKey(r->mip, r->layer + r->layerCount));
    m_inner->copyBufferToTexture(dst, *r, src, srcOffset, rowPitch);
}

void ValidationCommandList::copyTextureToBuffer(BufferHandle dst, uint64_t dstOffset, uint32_t rowPitch,
                                                TextureHandle src, const TextureRegion& wanted) {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    work();
    if (m_rendering) m_dev.report("copyTextureToBuffer: inside beginRendering");
    if (rowPitch == 0) m_dev.report("copyTextureToBuffer: rowPitch is zero");
    // D3D12's footprint rules, kept on every backend so a copy that works on
    // one works on all (D3D12_TEXTURE_DATA_PITCH/PLACEMENT_ALIGNMENT).
    if (rowPitch % 256) m_dev.report("copyTextureToBuffer: rowPitch must be a multiple of 256 bytes");
    if (dstOffset % 512) m_dev.report("copyTextureToBuffer: the buffer offset must be a multiple of 512 bytes");
    use(raw(src), Kind::Texture, 0, "copyTextureToBuffer src");
    const auto r = region(src, wanted, "copyTextureToBuffer");
    if (!r) return;
    if (!textureCopyFits(src, *r, raw(dst), dstOffset, rowPitch, "copyTextureToBuffer")) return;  // RHI-058: not recorded
    use(raw(dst), Kind::Buffer, BufferUsage_CopyDst, "copyTextureToBuffer dst");
    checkLayout(src, {Layout::CopySrc, Layout::Common, Layout::General}, "copyTextureToBuffer src", r->mip, r->layer,
                r->layerCount);
    access(raw(src), Kind::Texture, Stage_Copy, false, "copyTextureToBuffer src", subresourceKey(r->mip, r->layer),
           subresourceKey(r->mip, r->layer + r->layerCount));
    access(raw(dst), Kind::Buffer, Stage_Copy, true, "copyTextureToBuffer dst", dstOffset,
           dstOffset + textureCopyBytes(src, *r, rowPitch));
    m_inner->copyTextureToBuffer(dst, dstOffset, rowPitch, src, *r);
}

void ValidationCommandList::copyTexture(TextureHandle dst, const TextureRegion& dstWanted, TextureHandle src,
                                        const TextureRegion& srcWanted) {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    work();
    if (m_rendering) m_dev.report("copyTexture: inside beginRendering");
    use(raw(src), Kind::Texture, 0, "copyTexture src");
    use(raw(dst), Kind::Texture, TextureUsage_CopyDst, "copyTexture dst");
    uint32_t sw = 0, sh = 0, dw = 0, dh = 0;
    Format sf = Format::Unknown, df = Format::Unknown;
    const bool sized = m_dev.textureSize(src, sw, sh, sf) && m_dev.textureSize(dst, dw, dh, df);
    if (sized && sf != df) {
        m_dev.report("copyTexture: the two textures' formats differ; not recorded");
        return;
    }
    const auto s = region(src, srcWanted, "copyTexture src");
    if (!s) return;
    // The destination's extent is the source's.
    TextureRegion at = dstWanted;
    at.width = s->width;
    at.height = s->height;
    at.depth = s->depth;
    at.layerCount = s->layerCount;
    const auto d = region(dst, at, "copyTexture dst");
    if (!d) return;
    if (d->width != s->width || d->height != s->height) {  // only a zero extent can differ: it never is here
        m_dev.report("copyTexture: the source region does not fit the destination; not recorded");
        return;
    }
    // ABI 0.36: ranges of layers (or a 3D texture's slices) that overlap.
    const bool layersMeet = s->layer < d->layer + d->layerCount && d->layer < s->layer + s->layerCount;
    const bool slicesMeet = s->z < d->z + d->depth && d->z < s->z + s->depth;
    if (src == dst && s->mip == d->mip && layersMeet && slicesMeet) {
        m_dev.report("copyTexture: source and destination overlap in one subresource; not recorded");
        return;
    }
    checkLayout(src, {Layout::CopySrc, Layout::Common, Layout::General}, "copyTexture src", s->mip, s->layer, s->layerCount);
    checkLayout(dst, {Layout::CopyDst, Layout::Common, Layout::General}, "copyTexture dst", d->mip, d->layer, d->layerCount);
    access(raw(src), Kind::Texture, Stage_Copy, false, "copyTexture src", subresourceKey(s->mip, s->layer),
           subresourceKey(s->mip, s->layer + s->layerCount));
    access(raw(dst), Kind::Texture, Stage_Copy, true, "copyTexture dst", subresourceKey(d->mip, d->layer),
           subresourceKey(d->mip, d->layer + d->layerCount));
    m_inner->copyTexture(dst, *d, src, *s);
}

void ValidationCommandList::clearBuffer(BufferHandle buffer, uint64_t offset, uint64_t size, uint32_t value) {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    work();
    if (m_rendering) m_dev.report("clearBuffer: inside beginRendering");
    if (size == 0) m_dev.report("clearBuffer: size is zero");
    if (offset % 4 || size % 4) {
        m_dev.report("clearBuffer: offset and size must be multiples of 4; not recorded");
        return;
    }
    const uint64_t bytes = m_dev.bufferBytes(raw(buffer));
    if (bytes != UINT64_MAX && (offset > bytes || size > bytes - offset)) {
        m_dev.report("clearBuffer: [offset, offset + size) is outside the buffer; not recorded");
        return;
    }
    use(raw(buffer), Kind::Buffer, BufferUsage_CopyDst, "clearBuffer");
    access(raw(buffer), Kind::Buffer, Stage_Copy, true, "clearBuffer", offset, offset + size);
    m_inner->clearBuffer(buffer, offset, size, value);
}

void ValidationCommandList::clearTexture(TextureHandle texture, uint32_t mip, uint32_t layer, const float color[4],
                                         float depth, uint8_t stencil) {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    work();
    if (m_rendering) m_dev.report("clearTexture: inside beginRendering (clear an attachment with its load op)");
    use(raw(texture), Kind::Texture, 0, "clearTexture");
    uint32_t w = 0, h = 0;
    Format f = Format::Unknown;
    if (!m_dev.textureSize(texture, w, h, f)) {  // a swapchain image (or a stale handle, reported): as asked
        m_inner->clearTexture(texture, mip, layer, color, depth, stencil);
        return;
    }
    const bool depthFormat = (formatInfo(f).flags & FormatFlag_Depth) != 0;
    if (!use(raw(texture), Kind::Texture, depthFormat ? TextureUsage_DepthStencil : TextureUsage_RenderTarget,
             "clearTexture"))
        return;
    TextureRegion whole{.mip = mip, .layer = layer};
    if (!region(texture, whole, "clearTexture")) return;
    checkLayout(texture, {depthFormat ? Layout::DepthTarget : Layout::ColorTarget}, "clearTexture",
                mip, layer);
    access(raw(texture), Kind::Texture, depthFormat ? Stage_DepthStencil : Stage_ColorOutput, true, "clearTexture",
           subresourceKey(mip, layer), subresourceKey(mip, layer) + 1);
    m_inner->clearTexture(texture, mip, layer, color, depth, stencil);
}

void ValidationCommandList::copyBuffer(BufferHandle dst, uint64_t dstOffset, BufferHandle src, uint64_t srcOffset,
                                       uint64_t size) {
    Recording rec(*this);
    if (!rec.owner) return;  // another thread is inside this list: reported, not passed on (it would race)
    work();
    if (m_rendering) m_dev.report("copyBuffer: inside beginRendering");
    // RHI-058: ranges inside both buffers, with no sum that wraps; a copy
    // outside them is reported and not recorded (it would fault the GPU).
    if (size == 0) m_dev.report("copyBuffer: size is zero");
    const uint64_t dstBytes = m_dev.bufferBytes(raw(dst)), srcBytes = m_dev.bufferBytes(raw(src));
    const bool dstOut = dstBytes != UINT64_MAX && (dstOffset > dstBytes || size > dstBytes - dstOffset);
    const bool srcOut = srcBytes != UINT64_MAX && (srcOffset > srcBytes || size > srcBytes - srcOffset);
    if (dstOut) m_dev.report("copyBuffer: [dstOffset, dstOffset + size) is outside the destination buffer; not recorded");
    if (srcOut) m_dev.report("copyBuffer: [srcOffset, srcOffset + size) is outside the source buffer; not recorded");
    if (dstOut || srcOut) return;
    use(raw(dst), Kind::Buffer, BufferUsage_CopyDst, "copyBuffer dst");
    use(raw(src), Kind::Buffer, BufferUsage_CopySrc, "copyBuffer src");
    access(raw(src), Kind::Buffer, Stage_Copy, false, "copyBuffer src", srcOffset, srcOffset + size);
    access(raw(dst), Kind::Buffer, Stage_Copy, true, "copyBuffer dst", dstOffset, dstOffset + size);
    m_inner->copyBuffer(dst, dstOffset, src, srcOffset, size);
}

}  // namespace

std::unique_ptr<Device> wrapWithValidation(std::unique_ptr<Device> inner, ValidationCallback cb, void* user) {
    return std::make_unique<ValidationDevice>(std::move(inner), cb, user);
}

}  // namespace rhi::core::detail
