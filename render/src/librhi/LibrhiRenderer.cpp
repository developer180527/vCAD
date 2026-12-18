// The librhi renderer, phase 1: a device, resources, a frame that clears to the background, and a
// capture. Compiled as C++23 (librhi's C++ wrapper uses std::expected); see LibrhiRenderer.h.

#include "LibrhiRenderer.h"

#include "cad/log/Log.h"

#include "rhi/rhi.hpp"
#include "rhi/rhi_present.hpp"

#if defined(__APPLE__)
#include "../MetalSurface.h"
#endif

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string_view>
#include <unordered_map>

namespace cad::render {

using kernel::Error;
using kernel::ErrorCode;

namespace {

std::string text(std::string_view v) { return std::string(v.data(), v.size()); }

/// librhi's own error, as ours: its message names the call and the reason.
Error fromRhi(const char* what, const rhi::Error& e) {
    return Error{ErrorCode::Internal, std::string("The librhi renderer could not ") + what + ".", text(e.message)};
}

const char* apiName(rhi::Backend b) {
    switch (b) {
    case rhi::Backend::Metal: return "Metal 4";
    case rhi::Backend::Vulkan: return "Vulkan 1.3";
    case rhi::Backend::D3D12: return "Direct3D 12";
    case rhi::Backend::Null: return "Null";
    default: return "unknown";
    }
}

/// A validation error is a bug in this renderer, and is logged loudly -- but never by aborting,
/// which is librhi's default: in vCAD that would take the user's document down with it.
void onValidation(const char* message, size_t length, void* user) {
    ++*static_cast<std::uint64_t*>(user);
    CAD_ERROR(cad::log::Category::Render) << "librhi validation: " << std::string_view(message, length);
}

/// projection * view, in Mat4's layout (element column c, row r is m[c * 4 + r]), returned as the
/// four ROWS the shader dots the position with. Rows, not a matrix: nothing for a shader compiler
/// to read in the other order (render/shaders/common.sh has that story).
void viewProjRows(const Camera& cam, float rows[4][4]) {
    const float* a = cam.projection.m;
    const float* b = cam.view.m;
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            float sum = 0;
            for (int k = 0; k < 4; ++k) sum += a[k * 4 + r] * b[c * 4 + k];
            rows[r][c] = sum;
        }
}

/// The frame's buffer, as render/shaders/librhi/scene.slang reads it (FrameWords there).
struct FrameWords {
    float viewProj[4][4];
    float section[4];
    float ambient, edgeBias, width, height;
    std::uint32_t highlights, highlightCount, pad0, pad1;
};
static_assert(sizeof(FrameWords) == 7 * 16);

/// The root words of one draw (scene.slang's header).
struct DrawWords {
    std::uint32_t frame, vertices, instances, edgeColour;
    float offsetX = 0, offsetY = 0;
    std::uint32_t highlightOnly = 0;
    float opacity = 1.0f;   // faces: written as alpha (Batch::blended)
};

// D3D12 copies rows at a 256-byte pitch; every backend accepts it, so one rule for all.
constexpr std::uint32_t kRowAlign = 256;
std::uint32_t alignedPitch(std::uint32_t width) { return (width * 4 + kRowAlign - 1) / kRowAlign * kRowAlign; }

}  // namespace

// ── resources ─────────────────────────────────────────────────────────────────────────────────────

/// One librhi buffer per upload. librhi places every buffer in a range of a few large driver
/// allocations (its DR-0017), so the arenas bgfx needs -- it runs out of handles at 4096 -- are not
/// needed here. Each buffer's index is its bindless shader index, which phase 2's shaders pull from.
class LibrhiResources final : public IGpuResources {
public:
    explicit LibrhiResources(rhi::Device& dev) : dev_(dev) {}
    ~LibrhiResources() override { releaseAll(); }

    BufferId uploadVertices(const kernel::ShapeHash& h, std::span<const CadVertex> v) override {
        return intern(h, 0, v.data(), v.size_bytes(), 0);
    }
    BufferId uploadIndices(const kernel::ShapeHash& h, std::span<const std::uint32_t> i) override {
        return intern(h, 1, i.data(), i.size_bytes(), rhi::BufferUsage_Index);
    }
    BufferId uploadEdgeVertices(const kernel::ShapeHash& h, std::span<const EdgeVertex> e) override {
        return intern(h, 2, e.data(), e.size_bytes(), 0);
    }
    BufferId uploadInstances(std::uint64_t key, std::uint64_t revision, std::span<const Instance> d) override {
        return keyed(0, key, revision, d.data(), d.size_bytes(), 0);
    }
    BufferId uploadDynamicEdgeVertices(std::uint64_t key, std::uint64_t revision,
                                       std::span<const EdgeVertex> d) override {
        return keyed(1, key, revision, d.data(), d.size_bytes(), 0);
    }
    BufferId uploadDynamicVertices(std::uint64_t key, std::uint64_t revision, std::span<const CadVertex> d) override {
        return keyed(2, key, revision, d.data(), d.size_bytes(), 0);
    }
    BufferId uploadDynamicIndices(std::uint64_t key, std::uint64_t revision,
                                  std::span<const std::uint32_t> d) override {
        return keyed(3, key, revision, d.data(), d.size_bytes(), rhi::BufferUsage_Index);
    }

    void release(BufferId id) override {
        const auto it = entries_.find(static_cast<std::uint64_t>(id));
        if (it == entries_.end()) return;
        drop(it->second);
        std::erase_if(byContent_, [&](const auto& kv) { return kv.second == id; });
        std::erase_if(byKey_, [&](const auto& kv) { return kv.second.id == id; });
        entries_.erase(it);
    }

    [[nodiscard]] std::uint64_t residentBytes() const override { return resident_; }

    /// The buffer behind an id, for drawing: invalid for an id this never issued. Noted as used by
    /// the frame being recorded, which stamps it with its timeline value when submitted (stamp).
    [[nodiscard]] rhi::BufferHandle buffer(BufferId id) {
        const auto it = entries_.find(static_cast<std::uint64_t>(id));
        if (it == entries_.end()) return {};
        recorded_.push_back(it->first);
        return it->second.buffer;
    }

    /// Every buffer drawn from since the last stamp was submitted as `value`: the GPU may read it
    /// until the queue completes that value, and the CPU must not write it before then.
    void stamp(rhi::TimelineValue value) {
        for (const std::uint64_t id : recorded_)
            if (const auto it = entries_.find(id); it != entries_.end()) it->second.lastUse = value;
        recorded_.clear();
    }

    void releaseAll() {
        for (auto& [id, e] : entries_) drop(e);
        entries_.clear();
        byContent_.clear();
        byKey_.clear();
    }

private:
    struct Entry {
        rhi::BufferHandle buffer;
        std::uint64_t bytes = 0;
        rhi::TimelineValue lastUse = 0;   ///< the last submission that read it (stamp)
    };
    struct Slot {
        BufferId id = BufferId::None;
        std::uint64_t revision = 0;
        std::uint64_t capacity = 0;
    };

    /// Upload memory: CPU-written, GPU-read. Right for phase 1; whether meshes move to device-local
    /// memory through a staging copy is decided by measuring, in phase 2.
    /// `capacity` bytes, the first `bytes` of them filled from `data`.
    rhi::BufferHandle make(const void* data, std::uint64_t bytes, std::uint64_t capacity, std::uint32_t usage) {
        auto b = dev_.createBuffer({.size = capacity, .usage = rhi::BufferUsage_Storage | usage,
                                    .memory = rhi::MemoryKind::Upload});
        if (!b) {
            CAD_ERROR(cad::log::Category::Render) << "librhi: a " << capacity << "-byte buffer was refused: "
                                                  << std::string_view(b.error().message);
            return {};
        }
        std::memcpy(dev_.mappedPointer(*b), data, bytes);
        return *b;
    }

    BufferId add(rhi::BufferHandle b, std::uint64_t bytes) {
        const BufferId id{next_++};
        entries_.emplace(static_cast<std::uint64_t>(id), Entry{b, bytes});
        resident_ += bytes;
        return id;
    }

    void drop(Entry& e) {
        // Safe with frames in flight: librhi defers the destroy until every queue has finished the
        // work submitted before it (rhi.h, rhiDestroyBuffer).
        if (e.buffer.valid()) dev_.destroy(e.buffer);
        resident_ -= e.bytes;
        e = {};
    }

    BufferId intern(const kernel::ShapeHash& hash, int kind, const void* data, std::uint64_t bytes,
                    std::uint32_t usage) {
        if (bytes == 0) return BufferId::None;
        // Kind is part of the key (a mesh's vertices and indices share one hash), and an unhashable
        // shape is never deduped: every one of them has the same hex. See BgfxResources::intern.
        std::string key;
        if (hash.ok()) {
            key = hash.hex();
            key.push_back(static_cast<char>('0' + kind));
            if (const auto it = byContent_.find(key); it != byContent_.end()) return it->second;
        }
        const rhi::BufferHandle b = make(data, bytes, bytes, usage);
        if (!b.valid()) return BufferId::None;
        const BufferId id = add(b, bytes);
        if (hash.ok()) byContent_.emplace(std::move(key), id);
        return id;
    }

    BufferId keyed(int kind, std::uint64_t key, std::uint64_t revision, const void* data, std::uint64_t bytes,
                   std::uint32_t usage) {
        if (bytes == 0) return BufferId::None;
        Slot& slot = byKey_[{kind, key}];
        if (slot.id != BufferId::None && slot.revision == revision) return slot.id;   // unchanged: nothing sent
        auto it = entries_.find(static_cast<std::uint64_t>(slot.id));
        // In place only when no frame still in flight reads it: the GPU would see half the old
        // contents and half the new. Otherwise a fresh buffer, and the old one's destroy waits for
        // the GPU (drop). Frames run at most two ahead, so dragging in a sketch alternates two.
        const bool idle = it != entries_.end() &&
                          it->second.lastUse <= dev_.completedValue(rhi::QueueType::Graphics);
        if (it != entries_.end() && slot.capacity >= bytes && idle) {
            // In place: an editing session keeps one buffer however long it runs.
            std::memcpy(dev_.mappedPointer(it->second.buffer), data, bytes);
            slot.revision = revision;
            return slot.id;
        }
        if (it != entries_.end()) {
            drop(it->second);
            entries_.erase(it);
        }
        // Room to grow, so a sketch gaining a line per click does not reallocate per click.
        const std::uint64_t capacity = std::max<std::uint64_t>(bytes + bytes / 2, 256);
        const rhi::BufferHandle b = make(data, bytes, capacity, usage);
        if (!b.valid()) {
            slot = {};
            return BufferId::None;
        }
        slot = {add(b, capacity), revision, capacity};
        return slot.id;
    }

    struct KeyHash {
        std::size_t operator()(const std::pair<int, std::uint64_t>& k) const noexcept {
            return std::hash<std::uint64_t>{}(k.second * 31 + std::uint64_t(k.first));
        }
    };

    rhi::Device& dev_;
    std::unordered_map<std::uint64_t, Entry> entries_;
    std::unordered_map<std::string, BufferId> byContent_;
    std::unordered_map<std::pair<int, std::uint64_t>, Slot, KeyHash> byKey_;
    std::uint64_t next_ = 1;
    std::uint64_t resident_ = 0;
    std::vector<std::uint64_t> recorded_;   ///< ids drawn from since the last stamp
};

// ── the renderer ──────────────────────────────────────────────────────────────────────────────────

struct LibrhiRenderer::Impl {
    rhi::DevicePtr device;
    std::uint64_t validationErrors = 0;
    std::unique_ptr<LibrhiResources> resources;
    std::unique_ptr<IFrameSink> sink;
    std::unique_ptr<IPicker> picker;
    RendererConfig config;

    rhi::TextureHandle colour, depth;
    rhi::BufferHandle readback;
    std::uint32_t width = 0, height = 0;

    // The scene's pipelines. Shaded: [blended][onTop]; edges: [onTop]. Depth is FORWARD-Z (Less,
    // cleared to 1), set explicitly: librhi's default is reversed-Z, and vCAD's camera is not.
    std::vector<std::byte> shaderBytes;
    rhi::PipelineHandle shaded[2][2], edges[2];
    // The id pass: the same geometry into an R32Uint target (vcad_pick_fs).
    rhi::PipelineHandle pickShaded[2][2], pickEdges[2];
    rhi::TextureHandle ids;
    rhi::BufferHandle idReadback;
    // What the CPU writes every frame, one set per frame in flight: a frame's constants and its
    // highlight table are read by the GPU until that frame completes, and the next frame is recorded
    // meanwhile. Used in turn; a set is waited for only if the GPU is still on the frame before last.
    static constexpr std::size_t kFramesInFlight = 2;
    struct FrameSlot {
        rhi::BufferHandle words;
        rhi::BufferHandle highlights;
        std::uint64_t highlightCapacity = 0;
        std::vector<std::uint8_t> highlightUploaded;
        rhi::TimelineValue lastUse = 0;   ///< the submission that last read this set
    };
    FrameSlot slots[kFramesInFlight];
    std::uint64_t slotCount = 0;
    FrameSlot* slot = &slots[0];   // the set the frame being recorded uses
    bool highlightsActive = false;

    // Presenting (phase 4). The layer is made on the shell's view, as the bgfx renderer makes its
    // own, and the swapchain is librhi_present's on it. Null when offscreen.
    void* layer = nullptr;
    rhi::SwapchainPtr swapchain;
    rhi::PipelineHandle presentPipeline;
    std::uint32_t surfaceWidth = 0, surfaceHeight = 0;   // the window's pixels
    /// The scene goes to the window: the surface IS the viewport. In sceneToTexture mode the window
    /// is the interface's to fill (phase 5), and the scene is a texture it samples.
    bool presentsScene() const { return swapchain && !config.sceneToTexture; }

    /// In sceneToTexture mode, the window's image for this frame, acquired by the interface pass
    /// that fills it and presented when the frame ends. Invalid in every other frame.
    rhi::TextureHandle windowImage;
    /// Buffers made for one frame (the interface's instances, upload staging): destroyed once that
    /// frame is SUBMITTED, which librhi then defers until the GPU has finished it.
    std::vector<rhi::BufferHandle> retireAfterSubmit;

    rhi::CommandList open{};   // the frame being recorded: between IFrameSink::submit and present
    bool frameOpen = false;
    rhi::TimelineValue lastFrame = 0;
    IFrameSink::Stats stats;

    kernel::Result<void> createTargets(std::uint32_t w, std::uint32_t h) {
        releaseTargets();
        width = std::max(w, 1u);
        height = std::max(h, 1u);
        auto c = device->createTexture({.format = rhi::Format::RGBA8Unorm, .width = width, .height = height,
                                        .usage = rhi::TextureUsage_RenderTarget | rhi::TextureUsage_Sampled,
                                        .debugName = "vcad scene colour"});
        if (!c) return fromRhi("create the scene's colour target", c.error());
        colour = *c;
        // Depth now, though phase 1 draws nothing that tests it: the pass is the one phase 2 fills.
        auto d = device->createTexture({.format = rhi::Format::D32Float, .width = width, .height = height,
                                        .usage = rhi::TextureUsage_DepthStencil, .debugName = "vcad scene depth"});
        if (!d) return fromRhi("create the scene's depth target", d.error());
        depth = *d;
        auto t = device->createTexture({.format = rhi::Format::R32Uint, .width = width, .height = height,
                                        .usage = rhi::TextureUsage_RenderTarget, .debugName = "vcad pick ids"});
        if (!t) return fromRhi("create the pick target", t.error());
        ids = *t;
        auto ir = device->createBuffer({.size = std::uint64_t(alignedPitch(width)) * height,
                                        .usage = rhi::BufferUsage_CopyDst, .memory = rhi::MemoryKind::Readback,
                                        .debugName = "vcad pick readback"});
        if (!ir) return fromRhi("create the pick readback buffer", ir.error());
        idReadback = *ir;
        auto r = device->createBuffer({.size = std::uint64_t(alignedPitch(width)) * height,
                                       .usage = rhi::BufferUsage_CopyDst, .memory = rhi::MemoryKind::Readback,
                                       .debugName = "vcad capture"});
        if (!r) return fromRhi("create the capture buffer", r.error());
        readback = *r;
        return {};
    }

    void releaseTargets() {
        if (!device) return;
        (void)device->waitIdle();   // nothing in flight may still be writing them
        if (colour.valid()) device->destroy(colour);
        if (depth.valid()) device->destroy(depth);
        if (readback.valid()) device->destroy(readback);
        if (ids.valid()) device->destroy(ids);
        if (idReadback.valid()) device->destroy(idReadback);
        ids = {};
        idReadback = {};
        colour = {};
        depth = {};
        readback = {};
    }

    /// Where the compiled shaders are: $CAD_SHADER_DIR, the configuration's, the process default.
    std::string shaderBase() const {
        const char* env = std::getenv("CAD_SHADER_DIR");
        return env != nullptr && *env != '\0'      ? std::string(env)
               : !config.shaderDirectory.empty() ? config.shaderDirectory
               : !shaderDirectory().empty()      ? shaderDirectory()
                                                 : std::string("shaders");
    }

    /// One of the compiled shader files, in the form this device runs: a metallib on Metal, SPIR-V on
    /// Vulkan (render/CMakeLists.txt builds both). D3D12 has none built yet, and says so by name.
    kernel::Result<std::vector<std::byte>> shaderFile(const std::string& name) const {
        std::string ext;
        switch (device->backend()) {
            case rhi::Backend::Metal: ext = ".metallib"; break;
            case rhi::Backend::Vulkan: ext = ".spv"; break;
            default:
                return Error{ErrorCode::Unsupported, "The librhi renderer has no shaders for this graphics API yet.",
                             std::string("this device is ") + apiName(device->backend()) +
                                 "; shaders are built for Metal and Vulkan"};
        }
        const std::string path = shaderBase() + "/librhi/" + name + ext;
        std::ifstream in(path, std::ios::binary);
        const std::vector<char> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (raw.empty())
            return Error{ErrorCode::Unsupported, "The renderer's shaders could not be loaded.",
                         "expected the compiled librhi shaders at " + path};
        std::vector<std::byte> bytes(raw.size());
        std::memcpy(bytes.data(), raw.data(), raw.size());
        return bytes;
    }

    kernel::Result<void> createPipelines() {
        auto loaded = shaderFile("scene");
        if (!loaded) return loaded.error();
        shaderBytes = std::move(loaded.value());

        // The scene and the id pass are the same geometry under the same depth rules; only the
        // fragment shader and the target's format differ.
        const auto faces = [&](const char* fragment, rhi::Format format, bool blended, bool onTop)
            -> rhi::Result<rhi::PipelineHandle> {
            rhi::GraphicsPipelineDesc d{.vertex = {shaderBytes, "vcad_shaded_vs"},
                                        .fragment = {shaderBytes, fragment},
                                        .colorCount = 1,
                                        .depthFormat = rhi::Format::D32Float,
                                        // No culling: imported CAD mixes windings, and both sides are
                                        // lit (BgfxBackend's submitBatches).
                                        .cull = rhi::CullMode::None,
                                        // Translucent: blends and writes no depth. Never blended into
                                        // the id target, where an average is no id at all.
                                        .blend = blended && format != rhi::Format::R32Uint ? rhi::BlendMode::Alpha
                                                                                           : rhi::BlendMode::Opaque,
                                        .disableDepthWrite = blended,
                                        .debugName = "vcad faces"};
            d.colorFormats[0] = format;
            d.depthCompare = onTop ? rhi::CompareOp::Always : rhi::CompareOp::Less;
            return device->createGraphicsPipeline(d);
        };
        const auto lines = [&](const char* fragment, rhi::Format format, bool onTop, bool writeDepth)
            -> rhi::Result<rhi::PipelineHandle> {
            rhi::GraphicsPipelineDesc d{.vertex = {shaderBytes, "vcad_edge_vs"},
                                        .fragment = {shaderBytes, fragment},
                                        .colorCount = 1,
                                        .depthFormat = rhi::Format::D32Float,
                                        .cull = rhi::CullMode::None,
                                        // On screen, edges must not occlude each other, and depth
                                        // written from a biased primitive corrupts what is drawn
                                        // after. The id pass writes it, so an edge on its face wins.
                                        .disableDepthWrite = !writeDepth,
                                        .debugName = "vcad edges"};
            d.colorFormats[0] = format;
            d.topology = rhi::Topology::LineList;   // a list: a strip would join unrelated edges
            // On top: the sketch being edited lies on, or inside, the body it is drawn on.
            d.depthCompare = onTop ? rhi::CompareOp::Always : rhi::CompareOp::LessEqual;
            return device->createGraphicsPipeline(d);
        };
        for (int blended = 0; blended < 2; ++blended)
            for (int onTop = 0; onTop < 2; ++onTop) {
                auto made = faces("vcad_shaded_fs", rhi::Format::RGBA8Unorm, blended, onTop);
                if (!made) return fromRhi("build the shaded pipeline", made.error());
                shaded[blended][onTop] = *made;
                auto pick = faces("vcad_pick_fs", rhi::Format::R32Uint, blended, onTop);
                if (!pick) return fromRhi("build the pick pipeline", pick.error());
                pickShaded[blended][onTop] = *pick;
            }
        for (int onTop = 0; onTop < 2; ++onTop) {
            auto made = lines("vcad_edge_fs", rhi::Format::RGBA8Unorm, onTop, false);
            if (!made) return fromRhi("build the edge pipeline", made.error());
            edges[onTop] = *made;
            auto pick = lines("vcad_pick_fs", rhi::Format::R32Uint, onTop, true);
            if (!pick) return fromRhi("build the edge pick pipeline", pick.error());
            pickEdges[onTop] = *pick;
        }
        if (swapchain) {
            // Into the swapchain's own format, whatever the layer was given (BGRA8 by default).
            rhi::GraphicsPipelineDesc d{.vertex = {shaderBytes, "vcad_present_vs"},
                                        .fragment = {shaderBytes, "vcad_present_fs"},
                                        .colorCount = 1,
                                        .cull = rhi::CullMode::None,
                                        .debugName = "vcad present"};
            d.colorFormats[0] = swapchain->format();
            auto made = device->createGraphicsPipeline(d);
            if (!made) return fromRhi("build the present pipeline", made.error());
            presentPipeline = *made;
        }
        for (FrameSlot& f : slots) {
            auto fb = device->createBuffer({.size = sizeof(FrameWords), .usage = rhi::BufferUsage_Storage,
                                            .memory = rhi::MemoryKind::Upload, .debugName = "vcad frame"});
            if (!fb) return fromRhi("create the frame's buffer", fb.error());
            f.words = *fb;
        }
        return {};
    }

    void releasePipelines() {
        for (auto* set : {&shaded, &pickShaded})
            for (auto& row : *set)
                for (auto& p : row)
                    if (p.valid()) device->destroy(p), p = {};
        for (auto* set : {&edges, &pickEdges})
            for (auto& p : *set)
                if (p.valid()) device->destroy(p), p = {};
        if (presentPipeline.valid()) device->destroy(presentPipeline), presentPipeline = {};
        for (FrameSlot& f : slots) {
            if (f.words.valid()) device->destroy(f.words);
            if (f.highlights.valid()) device->destroy(f.highlights);
            f = FrameSlot{};
        }
    }

    /// One byte per element slot, the same table bgfx keeps in a texture: here a storage buffer,
    /// read by word. Grown, never shrunk, and rewritten only when it changed.
    std::uint32_t syncHighlights(std::span<const Highlight> highlights) {
        highlightsActive = std::any_of(highlights.begin(), highlights.end(), [](Highlight h) {
            // Selection, not hover, earns the thickened edges (BgfxBackend::syncHighlights).
            return h == Highlight::Selected || h == Highlight::Error;
        });
        if (highlights.empty()) return 0;
        std::vector<std::uint8_t> bytes((highlights.size() + 3) / 4 * 4, 0);
        for (std::size_t i = 0; i < highlights.size(); ++i) bytes[i] = static_cast<std::uint8_t>(highlights[i]);
        FrameSlot& f = *slot;   // this frame's set: nothing in flight reads it (nextSlot waited)
        if (!f.highlights.valid() || bytes.size() > f.highlightCapacity) {
            if (f.highlights.valid()) device->destroy(f.highlights);   // deferred until the GPU is done
            f.highlightCapacity = std::max<std::uint64_t>(bytes.size() * 2, 1024);
            auto b = device->createBuffer({.size = f.highlightCapacity, .usage = rhi::BufferUsage_Storage,
                                           .memory = rhi::MemoryKind::Upload, .debugName = "vcad highlights"});
            if (!b) {
                f.highlights = {};
                return 0;
            }
            f.highlights = *b;
            f.highlightUploaded.clear();
        }
        if (bytes != f.highlightUploaded) {
            std::memcpy(device->mappedPointer(f.highlights), bytes.data(), bytes.size());
            f.highlightUploaded = std::move(bytes);
        }
        return static_cast<std::uint32_t>(highlights.size());
    }

    void drawBatches(const SceneFrame& frame, bool pick = false) {
        for (const Batch& batch : frame.batches) {
            if (batch.indexCount == 0 || batch.instances == BufferId::None) continue;
            const rhi::BufferHandle vb = resources->buffer(batch.vertices), ib = resources->buffer(batch.indices),
                                    inst = resources->buffer(batch.instances);
            if (!vb.valid() || !ib.valid() || !inst.valid()) {
                ++stats.skippedBatches;   // geometry the scene thinks is visible, counted
                continue;
            }
            open->setPipeline((pick ? pickShaded : shaded)[batch.blended ? 1 : 0][batch.onTop ? 1 : 0]);
            open->setIndexBuffer(ib, 0, rhi::IndexType::Uint32);
            open->setUserConstants(DrawWords{slot->words.index, vb.index, inst.index, 0, 0, 0, 0,
                                             batch.blended ? kTranslucentOpacity : 1.0f});
            for (const DrawRange& range : batch.ranges) {
                if (range.instanceCount == 0) continue;
                stats.instancesRequested += range.instanceCount;
                open->drawIndexed(batch.indexCount, range.instanceCount, batch.indexOffset, 0, range.instanceOffset, 0);
                ++stats.drawCalls;
                stats.instances += range.instanceCount;
                stats.triangles += (batch.indexCount / 3) * range.instanceCount;
            }
        }
    }

    void drawEdges(const SceneFrame& frame, float offsetX, float offsetY, bool highlightOnly, bool pick = false) {
        for (const EdgeBatch& batch : frame.edgeBatches) {
            if (batch.vertexCount == 0 || batch.instances == BufferId::None) continue;
            const rhi::BufferHandle vb = resources->buffer(batch.vertices), inst = resources->buffer(batch.instances);
            if (!vb.valid() || !inst.valid()) {
                ++stats.skippedBatches;
                continue;
            }
            const std::uint32_t rgba = std::uint32_t(batch.colour[0]) | std::uint32_t(batch.colour[1]) << 8 |
                                       std::uint32_t(batch.colour[2]) << 16 | 0xFF000000u;
            open->setPipeline((pick ? pickEdges : edges)[batch.onTop ? 1 : 0]);
            open->setUserConstants(
                DrawWords{slot->words.index, vb.index, inst.index, rgba, offsetX, offsetY, highlightOnly ? 1u : 0u});
            for (const DrawRange& range : batch.ranges) {
                if (range.instanceCount == 0) continue;
                open->drawInstanced(batch.vertexCount, range.instanceCount, batch.vertexOffset, range.instanceOffset, 0);
                ++stats.drawCalls;
                stats.lines += (batch.vertexCount / 2) * range.instanceCount;
            }
        }
    }

    /// What every draw of a frame shares. Written before the list is submitted, and the previous frame
    /// has been waited for, so the GPU never reads it half-written.
    void writeFrameWords(const SceneFrame& frame) {
        FrameWords fw{};
        viewProjRows(frame.camera, fw.viewProj);
        if (!frame.sections.empty()) {
            const SectionPlane& plane = frame.sections.front();
            fw.section[0] = plane.normal[0];
            fw.section[1] = plane.normal[1];
            fw.section[2] = plane.normal[2];
            fw.section[3] = plane.offset;
        }
        fw.ambient = config.ambient;
        fw.edgeBias = config.edgeDepthBias;
        fw.width = float(width);
        fw.height = float(height);
        fw.highlightCount = syncHighlights(frame.highlights);
        fw.highlights = fw.highlightCount != 0 ? slot->highlights.index : 0;
        std::memcpy(device->mappedPointer(slot->words), &fw, sizeof fw);
    }

    /// The next set of per-frame buffers, once the GPU has finished the frame that last used it.
    /// With two sets that is the frame before last, so the CPU runs at most one frame ahead of the
    /// GPU here; the swapchain's acquire paces presenting the same way.
    void nextSlot() {
        slot = &slots[slotCount++ % kFramesInFlight];
        if (slot->lastUse != 0 && device->completedValue(rhi::QueueType::Graphics) < slot->lastUse)
            (void)device->wait(rhi::QueueType::Graphics, slot->lastUse);
    }

    /// A recorded command list submitted: everything it read is stamped with its value.
    rhi::TimelineValue submitRecorded() {
        const rhi::TimelineValue v = device->submit(rhi::QueueType::Graphics, open);
        open = {};
        slot->lastUse = v;
        resources->stamp(v);
        // Submitted now, so a destroy from here on waits for it (rhi.h, rhiDestroyBuffer).
        for (const rhi::BufferHandle b : retireAfterSubmit) device->destroy(b);
        retireAfterSubmit.clear();
        return v;
    }

    /// A frame to record into: the scene's, or a new one if the interface comes first or alone.
    bool ensureOpen() {
        if (frameOpen) return true;
        open = device->beginCommandList(rhi::QueueType::Graphics);
        if (!open) return false;
        nextSlot();
        frameOpen = true;
        return true;
    }

    /// The window's image for this frame, in sceneToTexture mode: acquired once, presented by
    /// present(). Invalid when there is none this frame (the window resizing, or hidden).
    rhi::TextureHandle acquireWindow() {
        if (windowImage.valid()) return windowImage;
        if (!swapchain || !config.sceneToTexture) return {};
        auto image = swapchain->acquire();
        if (!image) {
            if (image.error().code != rhi::ErrorCode::NotReady) {
                CAD_WARN(cad::log::Category::Render) << "librhi: no window image: " << std::string_view(image.error().message);
            }
            return {};
        }
        windowImage = *image;
        return windowImage;
    }

    void submit(const SceneFrame& frame) {
        if (frameOpen) present();   // a second submit ends the first frame rather than losing it
        open = device->beginCommandList(rhi::QueueType::Graphics);
        if (!open) {
            CAD_ERROR(cad::log::Category::Render) << "librhi: the frame's command list was refused";
            return;
        }
        // The colour target is sampled too (by the interface, when the scene is a widget), so its home
        // layout is ShaderRead: it has to be made a target for the pass. Its old contents are not
        // needed -- the pass clears it. librhi's validation caught this the first time it ran.
        open->transition(rhi::Transition{.texture = colour, .layout = rhi::Layout::ColorTarget, .discard = true});
        rhi::RenderingDesc pass{.colorCount = 1, .depth = depth, .clearDepth = true, .clearDepthValue = 1.0f,
                                .width = width, .height = height};
        pass.colors[0] = {.texture = colour, .clear = true};
        std::copy(std::begin(frame.background), std::end(frame.background), pass.colors[0].clearColor);
        stats = {};
        nextSlot();
        writeFrameWords(frame);

        open->beginRendering(pass);
        open->setViewport({.x = 0, .y = 0, .width = float(width), .height = float(height)});
        open->setScissor(0, 0, width, height);
        if (frame.showShaded) drawBatches(frame);
        if (frame.showEdges) {
            drawEdges(frame, 0, 0, false);
            // A selected edge is THICK, not only recoloured: the edges again, offset round a ring of
            // eight, keeping only highlighted fragments (BgfxFrameSink::submit has the reasons).
            if (highlightsActive) {
                static constexpr float kRing[8][2]{{1, 0}, {-1, 0}, {0, 1}, {0, -1}, {1, 1}, {-1, 1}, {1, -1}, {-1, -1}};
                const float spread = 1.5f * std::max(1.0f, config.viewport.devicePixelRatio);
                for (const auto& o : kRing) drawEdges(frame, o[0] * spread, o[1] * spread, true);
            }
        }
        open->endRendering();
        frameOpen = true;
    }

    /// The ids under a rectangle of the viewport, clipped to it: row-major, dense, 0 where nothing is.
    /// Every early return is said out loud -- an empty answer is indistinguishable from "nothing is
    /// there", which is how GPU picking was once broken with nobody noticing (BgfxPicker::readIds).
    void readIds(const SceneFrame& frame, std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h,
                 std::vector<std::uint32_t>& out) {
        out.clear();
        if (!device || !ids.valid()) {
            CAD_WARN(cad::log::Category::Render) << "pick: the librhi renderer is not running";
            return;
        }
        if (frameOpen) {
            // Before the pass is recorded: its draws would otherwise land beside the caller's frame.
            CAD_WARN(cad::log::Category::Render) << "pick refused: a frame is open (submit without present)";
            return;
        }
        if (x >= width || y >= height || w == 0 || h == 0) return;
        w = std::min(w, width - x);
        h = std::min(h, height - y);

        nextSlot();
        writeFrameWords(frame);
        open = device->beginCommandList(rhi::QueueType::Graphics);
        if (!open) {
            CAD_WARN(cad::log::Category::Render) << "pick: the command list was refused";
            return;
        }
        open->transition(rhi::Transition{.texture = ids, .layout = rhi::Layout::ColorTarget, .discard = true});
        rhi::RenderingDesc pass{.colorCount = 1, .depth = depth, .clearDepth = true, .clearDepthValue = 1.0f,
                                .width = width, .height = height};
        pass.colors[0] = {.texture = ids, .clear = true};   // 0: nothing here
        open->beginRendering(pass);
        open->setViewport({.x = 0, .y = 0, .width = float(width), .height = float(height)});
        open->setScissor(0, 0, width, height);
        const IFrameSink::Stats kept = stats;   // the pick is not the frame the stats describe
        drawBatches(frame, true);
        // Edges too, after the faces with LessEqual and depth written, so an edge lying on its face
        // wins the pixel: without them an edge could never be picked (BgfxPicker::readIds).
        drawEdges(frame, 0, 0, false, true);
        stats = kept;
        open->endRendering();
        // Only the rectangle comes back.
        open->transition(rhi::Transition{.texture = ids, .layout = rhi::Layout::CopySrc});
        const std::uint32_t pitch = alignedPitch(w);
        open->copyTextureToBuffer(idReadback, 0, pitch, ids, rhi::TextureRegion{.x = x, .y = y, .width = w, .height = h});
        const rhi::TimelineValue v = submitRecorded();
        if (auto r = device->wait(rhi::QueueType::Graphics, v); !r) {
            CAD_WARN(cad::log::Category::Render) << "pick: reading the ids back failed: " << std::string_view(r.error().message);
            return;
        }
        const auto* src = static_cast<const std::uint8_t*>(device->mappedPointer(idReadback));
        out.resize(std::size_t(w) * h);
        for (std::uint32_t row = 0; row < h; ++row)
            std::memcpy(out.data() + std::size_t(row) * w, src + std::size_t(row) * pitch, std::size_t(w) * 4);
    }

    void resizeSurface(std::uint32_t w, std::uint32_t h) {
        if (!swapchain || w == 0 || h == 0 || (w == surfaceWidth && h == surfaceHeight)) return;
        surfaceWidth = w;
        surfaceHeight = h;
#if defined(__APPLE__)
        // The layer first: its drawable size is what the next acquire is made at.
        resizeMetalLayer(layer, w, h, config.surface.scale);
#endif
        swapchain->resize(w, h);
    }

    /// Records the scene's colour into the window's next image, at the end of the open frame. False
    /// when there is no image this frame (the window is resizing, or hidden): the frame still runs,
    /// and is not shown.
    bool recordPresent() {
        auto image = swapchain->acquire();
        if (!image) {
            // NotReady is a frame with nowhere to go, not a failure; anything else is said once a frame.
            if (image.error().code != rhi::ErrorCode::NotReady) {
                CAD_WARN(cad::log::Category::Render) << "librhi: no window image: " << std::string_view(image.error().message);
            }
            return false;
        }
        open->transition(rhi::Transition{.texture = colour, .layout = rhi::Layout::ShaderRead});
        open->transition(rhi::Transition{.texture = *image, .layout = rhi::Layout::ColorTarget, .discard = true});
        const std::uint32_t w = swapchain->width(), h = swapchain->height();
        rhi::RenderingDesc pass{.colorCount = 1, .width = w, .height = h};
        pass.colors[0] = {.texture = *image, .clear = false};
        open->beginRendering(pass);
        open->setViewport({.x = 0, .y = 0, .width = float(w), .height = float(h)});
        open->setScissor(0, 0, w, h);
        open->setPipeline(presentPipeline);
        open->setUserConstants(DrawWords{colour.index, 0, 0, 0});
        open->drawInstanced(3, 1, 0, 0, 0);
        open->endRendering();
        open->transition(rhi::Transition{.texture = *image, .layout = rhi::Layout::Present});
        return true;
    }

    void present() {
        if (!frameOpen) return;
        frameOpen = false;
        bool shown = presentsScene() && recordPresent();
        if (windowImage.valid()) {   // filled by the interface pass (sceneToTexture mode)
            open->transition(rhi::Transition{.texture = windowImage, .layout = rhi::Layout::Present});
            windowImage = {};
            shown = true;
        }
        lastFrame = submitRecorded();
        if (shown) {
            if (auto r = swapchain->present(); !r) {
                CAD_WARN(cad::log::Category::Render) << "librhi: present failed: " << std::string_view(r.error().message);
            }
        }
        // Not waited for: the next frame is recorded while this one draws. What the CPU writes per
        // frame is in two sets (nextSlot), buffers rewritten in place wait for the GPU (keyed), and
        // destroys are deferred by librhi. A readback (capture, pick) waits for its own submission,
        // which the queue orders after every frame before it.
    }
};

class LibrhiFrameSink final : public IFrameSink {
public:
    explicit LibrhiFrameSink(LibrhiRenderer::Impl& impl) : impl_(impl) {}
    void resize(const Viewport& v) override {
        impl_.config.viewport = v;
        // Presenting the scene directly, the window IS the viewport: the layer, then the swapchain.
        if (impl_.presentsScene()) impl_.resizeSurface(v.width, v.height);
        if (v.width == impl_.width && v.height == impl_.height) return;
        if (auto r = impl_.createTargets(v.width, v.height); !r) {
            CAD_ERROR(cad::log::Category::Render) << r.error().message << " (" << r.error().detail << ")";
        }
    }
    void submit(const SceneFrame& frame) override { impl_.submit(frame); }
    void present() override { impl_.present(); }
    [[nodiscard]] Stats lastFrameStats() const override { return impl_.stats; }

private:
    LibrhiRenderer::Impl& impl_;
};

/// Picking, the bgfx picker's rules over librhi's id pass (Impl::readIds).
class LibrhiPicker final : public IPicker {
public:
    explicit LibrhiPicker(LibrhiRenderer::Impl& impl) : impl_(impl) {}

    Hit pick(const SceneFrame& frame, std::uint32_t x, std::uint32_t y) override {
        std::vector<std::uint32_t> hits;
        impl_.readIds(frame, x, y, 1, 1, hits);
        Hit hit;
        if (!hits.empty() && hits.front() != 0) {
            hit.element = hits.front() - 1;   // 0 means "nothing here"
            hit.valid = true;
        }
        return hit;
    }

    void pickRect(const SceneFrame& frame, std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h,
                  std::vector<std::uint32_t>& out) override {
        std::vector<std::uint32_t> found;
        impl_.readIds(frame, x, y, w, h, found);
        out.clear();
        for (const std::uint32_t id : found)
            if (id != 0) out.push_back(id - 1);
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
    }

    void pickAperture(const SceneFrame& frame, std::uint32_t x, std::uint32_t y, std::uint32_t radius,
                      std::vector<ApertureHit>& out) override {
        out.clear();
        const std::uint32_t vw = impl_.width, vh = impl_.height;
        if (vw == 0 || vh == 0 || x >= vw || y >= vh) return;
        // Clamped at the edges rather than shifted, so the offsets below are from the point touched.
        const std::uint32_t x0 = x > radius ? x - radius : 0, y0 = y > radius ? y - radius : 0;
        const std::uint32_t x1 = std::min(x + radius, vw - 1), y1 = std::min(y + radius, vh - 1);
        const std::uint32_t w = x1 - x0 + 1, h = y1 - y0 + 1;
        std::vector<std::uint32_t> found;
        impl_.readIds(frame, x0, y0, w, h, found);
        if (found.size() != std::size_t(w) * h) return;
        // The NEAREST pixel of each element, inside a ROUND aperture (BgfxPicker::pickAperture).
        std::vector<std::uint64_t> best;
        for (std::uint32_t row = 0; row < h; ++row)
            for (std::uint32_t col = 0; col < w; ++col) {
                const std::uint32_t id = found[std::size_t(row) * w + col];
                if (id == 0) continue;
                const std::int32_t dx = std::int32_t(x0 + col) - std::int32_t(x);
                const std::int32_t dy = std::int32_t(y0 + row) - std::int32_t(y);
                const std::uint64_t d2 = std::uint64_t(std::int64_t(dx) * dx + std::int64_t(dy) * dy);
                if (d2 > std::uint64_t(radius) * radius) continue;
                const std::uint32_t element = id - 1;
                bool seen = false;
                for (std::size_t i = 0; i < out.size(); ++i) {
                    if (out[i].element != element) continue;
                    seen = true;
                    if (d2 < best[i]) {
                        best[i] = d2;
                        out[i].dx = dx;
                        out[i].dy = dy;
                    }
                    break;
                }
                if (!seen) {
                    out.push_back({element, dx, dy});
                    best.push_back(d2);
                }
            }
    }

private:
    LibrhiRenderer::Impl& impl_;
};


// ── the interface (phase 5) ───────────────────────────────────────────────────────────────────────

namespace {

/// What ui.slang reads as root words (ui.slang's header).
struct UiWords {
    std::uint32_t instances, texture;
    float screenWidth, screenHeight, scale;
};

/// TextureId <-> a librhi texture: the generation above, the index + 1 below, so 0 stays None.
TextureId toTextureId(rhi::TextureHandle t) {
    return t.valid() ? TextureId{(std::uint64_t(t.generation) << 32) | (std::uint64_t(t.index) + 1)} : TextureId::None;
}
rhi::TextureHandle toLibrhiTexture(TextureId id) {
    const auto v = static_cast<std::uint64_t>(id);
    if (v == 0) return {};
    return rhi::TextureHandle{std::uint32_t((v & 0xFFFFFFFFu) - 1), std::uint32_t(v >> 32)};
}

}  // namespace

/// libgui's frame, from its instanced form (ui.slang). Draws into the window's image when the scene
/// is a texture (sceneToTexture), or into an offscreen target for capture().
class LibrhiUiPass final : public IUiPass {
public:
    explicit LibrhiUiPass(LibrhiRenderer::Impl& impl) : r_(impl) {}
    ~LibrhiUiPass() override {
        if (!r_.device) return;
        (void)r_.device->waitIdle();
        for (auto& p : pages_) if (p.texture.valid()) r_.device->destroy(p.texture);
        for (auto& t : images_) r_.device->destroy(t);
        for (auto* p : {&windowPipeline_, &capturePipeline_}) if (p->valid()) r_.device->destroy(*p);
        if (captureTarget_.valid()) r_.device->destroy(captureTarget_);
        if (captureReadback_.valid()) r_.device->destroy(captureReadback_);
    }

    kernel::Result<void> initialise() {
        auto loaded = r_.shaderFile("ui");
        if (!loaded) return loaded.error();
        shader_ = std::move(loaded.value());
        auto c = pipeline(rhi::Format::RGBA8Unorm);
        if (!c) return fromRhi("build the interface's capture pipeline", c.error());
        capturePipeline_ = *c;
        if (r_.swapchain) {
            auto w = pipeline(r_.swapchain->format());
            if (!w) return fromRhi("build the interface's window pipeline", w.error());
            windowPipeline_ = *w;
        }
        return {};
    }

    Geometry wants() const noexcept override { return Geometry::Instances; }

    void submit(const UiFrame& frame, void* surface, std::uint32_t, std::uint32_t) override {
        if (surface != nullptr) {
            // A torn-off window is a swapchain of its own; not built yet. Said once, not every frame.
            if (!warnedSurface_) {
                CAD_WARN(cad::log::Category::Render) << "librhi: the interface pass draws the main window only so far";
            }
            warnedSurface_ = true;
            return;
        }
        if (!r_.ensureOpen()) return;
        const rhi::TextureHandle image = r_.acquireWindow();
        if (!image.valid()) return;   // nothing to show this frame; the scene still ran
        record(frame, image, windowPipeline_, r_.swapchain->width(), r_.swapchain->height(), true);
    }

    void releaseSurface(void*) override {}

    void setHostTextures(HostTextureFn fn, void* user) override {
        host_ = fn;
        hostUser_ = user;
    }

    TextureId createImage(std::span<const std::uint8_t> rgba, std::uint32_t width, std::uint32_t height) override {
        if (width == 0 || height == 0 || rgba.size() != std::size_t(width) * height * 4) return TextureId::None;
        auto t = r_.device->createTexture({.format = rhi::Format::RGBA8Unorm, .width = width, .height = height,
                                           .usage = rhi::TextureUsage_Sampled | rhi::TextureUsage_CopyDst,
                                           .debugName = "vcad interface image"});
        if (!t) return TextureId::None;
        // Uploaded now and waited for: an image is made once, not per frame.
        rhi::CommandList cl = r_.device->beginCommandList(rhi::QueueType::Graphics);
        if (!cl) return TextureId::None;
        upload(cl, *t, rgba.data(), width, height, 4);
        const auto v = r_.device->submit(rhi::QueueType::Graphics, cl);
        (void)r_.device->wait(rhi::QueueType::Graphics, v);
        for (const rhi::BufferHandle b : staging_) r_.device->destroy(b);
        staging_.clear();
        images_.push_back(*t);
        return toTextureId(*t);
    }

    kernel::Result<std::vector<std::uint8_t>> capture(const UiFrame& frame, std::uint32_t width,
                                                      std::uint32_t height) override {
        if (r_.frameOpen)
            return Error{ErrorCode::InvalidInput, "A frame is open: present it before reading the interface back.",
                         "IUiPass::capture between IFrameSink::submit and present"};
        if (width == 0 || height == 0) return Error{ErrorCode::InvalidInput, "Nothing to capture: a zero size."};
        if (width != captureWidth_ || height != captureHeight_) {
            if (captureTarget_.valid()) r_.device->destroy(captureTarget_);
            if (captureReadback_.valid()) r_.device->destroy(captureReadback_);
            auto t = r_.device->createTexture({.format = rhi::Format::RGBA8Unorm, .width = width, .height = height,
                                               .usage = rhi::TextureUsage_RenderTarget, .debugName = "vcad interface capture"});
            if (!t) return fromRhi("create the interface's capture target", t.error());
            captureTarget_ = *t;
            auto b = r_.device->createBuffer({.size = std::uint64_t(alignedPitch(width)) * height,
                                              .usage = rhi::BufferUsage_CopyDst, .memory = rhi::MemoryKind::Readback,
                                              .debugName = "vcad interface readback"});
            if (!b) return fromRhi("create the interface's readback buffer", b.error());
            captureReadback_ = *b;
            captureWidth_ = width;
            captureHeight_ = height;
        }
        if (!r_.ensureOpen()) return Error{ErrorCode::Internal, "The librhi renderer could not record a frame."};
        record(frame, captureTarget_, capturePipeline_, width, height, false);
        r_.open->transition(rhi::Transition{.texture = captureTarget_, .layout = rhi::Layout::CopySrc});
        r_.open->copyTextureToBuffer(captureReadback_, 0, alignedPitch(width), captureTarget_);
        r_.frameOpen = false;
        const auto v = r_.submitRecorded();
        if (auto w = r_.device->wait(rhi::QueueType::Graphics, v); !w) return fromRhi("read the interface back", w.error());
        std::vector<std::uint8_t> out(std::size_t(width) * height * 4);
        const auto* src = static_cast<const std::uint8_t*>(r_.device->mappedPointer(captureReadback_));
        for (std::uint32_t y = 0; y < height; ++y)
            std::memcpy(out.data() + std::size_t(y) * width * 4, src + std::size_t(y) * alignedPitch(width),
                        std::size_t(width) * 4);
        return out;
    }

private:
    rhi::Result<rhi::PipelineHandle> pipeline(rhi::Format format) {
        rhi::GraphicsPipelineDesc d{.vertex = {shader_, "vcad_ui_vs"},
                                    .fragment = {shader_, "vcad_ui_fs"},
                                    .colorCount = 1,
                                    .cull = rhi::CullMode::None,
                                    .disableDepthWrite = true,
                                    .debugName = "vcad interface"};
        d.colorFormats[0] = format;
        // Premultiplied (libgui.h, BLENDING): src ONE, dst ONE_MINUS_SRC_ALPHA, colour and alpha.
        d.perTargetBlend = true;
        d.targets[0].enable = true;
        d.targets[0].srcColor = rhi::BlendFactor::One;
        d.targets[0].dstColor = rhi::BlendFactor::OneMinusSrcAlpha;
        d.targets[0].srcAlpha = rhi::BlendFactor::One;
        d.targets[0].dstAlpha = rhi::BlendFactor::OneMinusSrcAlpha;
        return r_.device->createGraphicsPipeline(d);
    }

    /// Copies `rows` of `bytesPerTexel`-wide texels into `t` through a staging buffer, recorded into
    /// `cl`; `t` ends in ShaderRead. The staging buffer is retired after the list is submitted.
    void upload(rhi::CommandList& cl, rhi::TextureHandle t, const std::uint8_t* data, std::uint32_t w, std::uint32_t h,
                std::uint32_t bytesPerTexel) {
        const std::uint32_t row = w * bytesPerTexel;
        const std::uint32_t pitch = (row + 255) / 256 * 256;
        auto b = r_.device->createBuffer({.size = std::uint64_t(pitch) * h, .usage = rhi::BufferUsage_CopySrc,
                                          .memory = rhi::MemoryKind::Upload, .debugName = "vcad interface upload"});
        if (!b) return;
        auto* dst = static_cast<std::uint8_t*>(r_.device->mappedPointer(*b));
        for (std::uint32_t y = 0; y < h; ++y) std::memcpy(dst + std::size_t(y) * pitch, data + std::size_t(y) * row, row);
        cl->transition(rhi::Transition{.texture = t, .layout = rhi::Layout::CopyDst, .discard = true});
        cl->copyBufferToTexture(t, *b, 0, pitch);
        cl->transition(rhi::Transition{.texture = t, .layout = rhi::Layout::ShaderRead});
        staging_.push_back(*b);
    }

    /// Glyph atlas pages, as R8 textures, uploaded into the open frame when their version moved.
    void syncAtlas(std::span<const UiFrame::AtlasPage> pages) {
        if (pages_.size() < pages.size()) pages_.resize(pages.size());
        for (std::size_t i = 0; i < pages.size(); ++i) {
            const auto& src = pages[i];
            Page& p = pages_[i];
            if (src.size == 0 || src.data == nullptr) continue;   // a released slot: never drawn from
            if (p.texture.valid() && p.version == src.version && p.size == src.size) continue;
            if (!p.texture.valid() || p.size != src.size) {
                if (p.texture.valid()) r_.device->destroy(p.texture);   // deferred past work already submitted
                auto t = r_.device->createTexture({.format = rhi::Format::R8Unorm, .width = src.size, .height = src.size,
                                                   .usage = rhi::TextureUsage_Sampled | rhi::TextureUsage_CopyDst,
                                                   .debugName = "vcad glyph atlas"});
                if (!t) {
                    p = {};
                    continue;
                }
                p.texture = *t;
                p.size = src.size;
            }
            upload(r_.open, p.texture, src.data, src.size, src.size, 1);
            p.version = src.version;
        }
    }

    void record(const UiFrame& frame, rhi::TextureHandle target, rhi::PipelineHandle pipe, std::uint32_t w,
                std::uint32_t h, bool window) {
        rhi::CommandList& cl = r_.open;
        syncAtlas(frame.atlasPages);
        for (const rhi::BufferHandle b : staging_) r_.retireAfterSubmit.push_back(b);
        staging_.clear();

        // The instances, for this frame alone: retired once the frame is submitted.
        rhi::BufferHandle instances;
        if (frame.instanceCount != 0) {
            if (frame.instanceStride != kInstanceBytes) {
                // A different instance is a different contract version: refused, not drawn garbled.
                if (!warnedStride_) {
                    CAD_ERROR(cad::log::Category::Render) << "librhi: libgui's instance is " << frame.instanceStride
                                                          << " bytes; ui.slang reads " << kInstanceBytes;
                }
                warnedStride_ = true;
                return;
            }
            auto b = r_.device->createBuffer({.size = frame.instances.size(), .usage = rhi::BufferUsage_Storage,
                                              .memory = rhi::MemoryKind::Upload, .debugName = "vcad interface instances"});
            if (!b) return;
            std::memcpy(r_.device->mappedPointer(*b), frame.instances.data(), frame.instances.size());
            instances = *b;
            r_.retireAfterSubmit.push_back(*b);
        }

        // The scene, when it is the viewport's texture, is sampled: out of its target layout.
        if (window && r_.colour.valid())
            cl->transition(rhi::Transition{.texture = r_.colour, .layout = rhi::Layout::ShaderRead});
        cl->transition(rhi::Transition{.texture = target, .layout = rhi::Layout::ColorTarget, .discard = true});
        rhi::RenderingDesc pass{.colorCount = 1, .width = w, .height = h};
        pass.colors[0] = {.texture = target, .clear = true};
        std::copy(std::begin(frame.clear), std::end(frame.clear), pass.colors[0].clearColor);
        cl->beginRendering(pass);
        cl->setViewport({.x = 0, .y = 0, .width = float(w), .height = float(h)});
        cl->setScissor(0, 0, w, h);
        cl->setPipeline(pipe);
        if (instances.valid()) {
            for (const UiBatch& b : frame.instanceBatches) {
                if (b.indexCount == 0) continue;
                rhi::TextureHandle t;
                if (b.host) {
                    if (host_ != nullptr) t = toLibrhiTexture(host_(b.texture, hostUser_));
                } else if (b.texture < pages_.size()) {
                    t = pages_[b.texture].texture;
                }
                if (!t.valid()) continue;   // a host texture that is gone, or a page never uploaded
                cl->setUserConstants(UiWords{instances.index, t.index, frame.logicalWidth, frame.logicalHeight, frame.scale});
                cl->drawInstanced(6, b.indexCount, 0, b.firstIndex, 0);
            }
        }
        cl->endRendering();
        if (window) cl->transition(rhi::Transition{.texture = target, .layout = rhi::Layout::ColorTarget});
    }

    static constexpr std::uint32_t kInstanceBytes = 96;   // six float4s (ui.slang, Inst)

    struct Page {
        rhi::TextureHandle texture;
        std::uint32_t size = 0;
        std::uint64_t version = 0;
    };

    LibrhiRenderer::Impl& r_;
    std::vector<std::byte> shader_;
    rhi::PipelineHandle windowPipeline_, capturePipeline_;
    std::vector<Page> pages_;
    std::vector<rhi::TextureHandle> images_;
    std::vector<rhi::BufferHandle> staging_;
    HostTextureFn host_ = nullptr;
    void* hostUser_ = nullptr;
    rhi::TextureHandle captureTarget_;
    rhi::BufferHandle captureReadback_;
    std::uint32_t captureWidth_ = 0, captureHeight_ = 0;
    bool warnedSurface_ = false, warnedStride_ = false;
};

LibrhiRenderer::LibrhiRenderer() : impl_(std::make_unique<Impl>()) {}

LibrhiRenderer::~LibrhiRenderer() {
    if (!impl_->device) return;
    if (impl_->frameOpen) impl_->present();
    (void)impl_->device->waitIdle();
    impl_->resources.reset();   // its buffers, before the device that made them
    impl_->releasePipelines();
    impl_->releaseTargets();
    impl_->swapchain.reset();   // every swapchain before its device (rhi_present.h)
    impl_->device.reset();
#if defined(__APPLE__)
    destroyMetalLayer(impl_->layer);   // the view's layer, released after nothing draws to it
#endif
    impl_->layer = nullptr;
}

kernel::Result<void> LibrhiRenderer::initialise(const RendererConfig& config) {
    if (impl_->device) return Error{ErrorCode::InvalidInput, "The renderer is already running."};
    // The same refusal, word for word, as every renderer (tests/acceptance/renderer_registry.cpp).
    if (config.sceneToTexture && config.offscreen())
        return Error{ErrorCode::InvalidInput, "The renderer needs a window to draw into.",
                     "sceneToTexture with a null NativeSurface::view"};
    impl_->config = config;

    rhi::DeviceDesc desc;
    desc.onValidationError = onValidation;
    desc.validationUser = &impl_->validationErrors;
    if (config.api == "metal") desc.backend = rhi::Backend::Metal;
    else if (config.api == "vulkan") desc.backend = rhi::Backend::Vulkan;
    else if (config.api == "d3d12") desc.backend = rhi::Backend::D3D12;
    else if (!config.api.empty())
        return Error{ErrorCode::Unsupported, "The librhi renderer has no '" + config.api + "' API."};

    // Presenting needs, on Vulkan, the window system's instance extensions: asked for at device
    // creation (rhi_present.h). Harmless elsewhere, and only when there is a window.
    auto made = rhi::createDevice(config.offscreen() ? desc : rhi::presentable(desc));
    if (!made) return fromRhi("create a GPU device", made.error());
    impl_->device = std::move(*made);
    // librhi's Null backend validates and draws nothing: the same trap as bgfx's Noop, refused the
    // same way, because a renderer that draws nothing has failed (ADR 0012, Decision 1).
    if (impl_->device->backend() == rhi::Backend::Null) {
        impl_->device.reset();
        return Error{ErrorCode::Unsupported, "No GPU renderer available; the viewport would draw nothing.",
                     "librhi chose its Null backend"};
    }
    if (!config.offscreen()) {
#if defined(__APPLE__)
        // In sceneToTexture mode the window is its own size; otherwise it is the viewport.
        const std::uint32_t w = config.sceneToTexture ? config.surface.width : config.viewport.width;
        const std::uint32_t h = config.sceneToTexture ? config.surface.height : config.viewport.height;
        impl_->layer = createMetalLayerForView(config.surface.view, w, h, config.surface.scale);
        if (impl_->layer == nullptr)
            return Error{ErrorCode::Unsupported, "The renderer could not attach to the window.",
                         "createMetalLayerForView returned null"};
        auto sc = rhi::createSwapchain(*impl_->device, {.nativeSurface = impl_->layer,
                                                        .width = std::max(w, 1u), .height = std::max(h, 1u)});
        if (!sc) return fromRhi("create the window's swapchain", sc.error());
        impl_->swapchain = std::move(*sc);
        impl_->surfaceWidth = std::max(w, 1u);
        impl_->surfaceHeight = std::max(h, 1u);
#else
        // The window itself is the surface: an HWND on Windows, an X11 window (and its display) on
        // Linux, which is what NativeSurface carries. Wayland would need the wl_surface, which no
        // shell hands over yet.
        const std::uint32_t w = config.sceneToTexture ? config.surface.width : config.viewport.width;
        const std::uint32_t h = config.sceneToTexture ? config.surface.height : config.viewport.height;
        rhi::SwapchainDesc sd{.nativeSurface = config.surface.view, .width = std::max(w, 1u), .height = std::max(h, 1u)};
#if !defined(_WIN32)
        if (config.surface.display == nullptr)
            return Error{ErrorCode::Unsupported, "The renderer could not attach to the window.",
                         "an X11 window needs its Display (NativeSurface::display)"};
        sd.windowSystem = RHI_WINDOW_SYSTEM_XLIB;
        sd.nativeDisplay = config.surface.display;
#endif
        auto sc = rhi::createSwapchain(*impl_->device, sd);
        if (!sc) return fromRhi("create the window's swapchain", sc.error());
        impl_->swapchain = std::move(*sc);
        impl_->surfaceWidth = std::max(w, 1u);
        impl_->surfaceHeight = std::max(h, 1u);
#endif
    }
    impl_->resources = std::make_unique<LibrhiResources>(*impl_->device);
    if (auto r = impl_->createTargets(config.viewport.width, config.viewport.height); !r) return r;
    if (auto r = impl_->createPipelines(); !r) return r;
    CAD_INFO(cad::log::Category::Render) << "renderer librhi on " << apiName(impl_->device->backend());
    return {};
}

Backend LibrhiRenderer::handle() noexcept {
    if (!impl_->sink) impl_->sink = std::make_unique<LibrhiFrameSink>(*impl_);
    if (!impl_->picker) impl_->picker = std::make_unique<LibrhiPicker>(*impl_);
    Backend b;
    b.resources = impl_->resources.get();
    b.frames = impl_->sink.get();
    b.picker = impl_->picker.get();
    b.name = std::string("librhi-") + (impl_->device ? apiName(impl_->device->backend()) : "none");
    return b;
}

RendererInfo LibrhiRenderer::info() const {
    RendererInfo i;
    i.id = "librhi";
    i.api = impl_->device ? apiName(impl_->device->backend()) : "none";
    i.homogeneousDepth = false;   // [0, 1] on Metal, Vulkan and D3D12 alike
    i.validationErrors = impl_->validationErrors;
    return i;
}

TextureId LibrhiRenderer::sceneTexture() const {
    // Only in sceneToTexture mode, as the interface says. Offset by one so index 0 is not None, and
    // the generation kept above it, so a stale id cannot name the texture that replaced it.
    if (!impl_->config.sceneToTexture || !impl_->colour.valid()) return TextureId::None;
    return TextureId{(std::uint64_t(impl_->colour.generation) << 32) | (std::uint64_t(impl_->colour.index) + 1)};
}

void LibrhiRenderer::resizeSurface(std::uint32_t width, std::uint32_t height) {
    // The window and the scene differ in size only in sceneToTexture mode; otherwise the window
    // follows the viewport, through IFrameSink::resize.
    if (impl_->config.sceneToTexture) impl_->resizeSurface(width, height);
}

kernel::Result<std::vector<std::uint8_t>> LibrhiRenderer::captureFrame() {
    Impl& m = *impl_;
    if (!m.device || !m.colour.valid()) return Error{ErrorCode::Unsupported, "The renderer is not running."};
    if (m.frameOpen)
        return Error{ErrorCode::InvalidInput, "A frame is open: present it before reading it back.",
                     "captureFrame between IFrameSink::submit and present"};
    const std::uint32_t pitch = alignedPitch(m.width);
    rhi::CommandList cl = m.device->beginCommandList(rhi::QueueType::Graphics);
    if (!cl) return Error{ErrorCode::Internal, "The librhi renderer could not record a capture."};
    cl->transition(rhi::Transition{.texture = m.colour, .layout = rhi::Layout::CopySrc});
    cl->copyTextureToBuffer(m.readback, 0, pitch, m.colour);
    const rhi::TimelineValue v = m.device->submit(rhi::QueueType::Graphics, cl);
    if (auto w = m.device->wait(rhi::QueueType::Graphics, v); !w) return fromRhi("read the frame back", w.error());

    // Tightly packed RGBA8, top-left origin: the rows as the copy wrote them, without the padding.
    std::vector<std::uint8_t> out(std::size_t(m.width) * m.height * 4);
    const auto* src = static_cast<const std::uint8_t*>(m.device->mappedPointer(m.readback));
    for (std::uint32_t y = 0; y < m.height; ++y)
        std::memcpy(out.data() + std::size_t(y) * m.width * 4, src + std::size_t(y) * pitch, std::size_t(m.width) * 4);
    return out;
}

kernel::Result<std::unique_ptr<IUiPass>> LibrhiRenderer::createUiPass(std::span<const UiAttribute>, std::uint32_t) {
    // The layout describes libgui's MESH form, which this pass does not read: it draws the
    // instances, and checks their size per frame (LibrhiUiPass::record).
    if (!impl_->device) return Error{ErrorCode::InvalidInput, "The renderer is not running."};
    auto pass = std::make_unique<LibrhiUiPass>(*impl_);
    if (auto r = pass->initialise(); !r) return r.error();
    return std::unique_ptr<IUiPass>(std::move(pass));
}

bool librhiAvailable(std::string* why) {
    if (const char* v = std::getenv("CAD_LIBRHI_INCOMPLETE"); v != nullptr && *v != '\0' && std::strcmp(v, "0") != 0)
        return true;
    if (why != nullptr)
        // Keep in step with ADR 0012's phase list: this is the line a user reads when they ask why
        // librhi was not used, and it said "background only" for two phases after that stopped
        // being true.
        *why = "not offered yet: it draws, picks, presents and draws the interface, and is moved above "
               "bgfx only in phase 6 of ADR 0012; set "
               "CAD_LIBRHI_INCOMPLETE=1 to try it";
    return false;
}

}  // namespace cad::render
