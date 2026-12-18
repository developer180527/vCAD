// The librhi renderer, phase 1: a device, resources, a frame that clears to the background, and a
// capture. Compiled as C++23 (librhi's C++ wrapper uses std::expected); see LibrhiRenderer.h.

#include "LibrhiRenderer.h"

#include "cad/log/Log.h"

#include "rhi/rhi.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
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

    /// The buffer behind an id, for drawing: invalid for an id this never issued.
    [[nodiscard]] rhi::BufferHandle buffer(BufferId id) const {
        const auto it = entries_.find(static_cast<std::uint64_t>(id));
        return it == entries_.end() ? rhi::BufferHandle{} : it->second.buffer;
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
        // Phase 1 frames are waited for before the next is recorded (LibrhiRenderer::Impl::present),
        // so nothing in flight can still be reading this buffer.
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
        if (it != entries_.end() && slot.capacity >= bytes) {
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
        colour = {};
        depth = {};
        readback = {};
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
        open->beginRendering(pass);
        // Phase 2: the shaded faces and the edges, here.
        open->endRendering();
        stats = {};
        frameOpen = true;
    }

    void present() {
        if (!frameOpen) return;
        frameOpen = false;
        lastFrame = device->submit(rhi::QueueType::Graphics, open);
        open = {};
        // Phase 1 waits for every frame, which keeps resource lifetime trivially safe. Frames in
        // flight (and destruction deferred until the GPU is done) come with presenting, in phase 4.
        (void)device->wait(rhi::QueueType::Graphics, lastFrame);
    }
};

class LibrhiFrameSink final : public IFrameSink {
public:
    explicit LibrhiFrameSink(LibrhiRenderer::Impl& impl) : impl_(impl) {}
    void resize(const Viewport& v) override {
        impl_.config.viewport = v;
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

/// Phase 3. Until then every pick misses, which is what an empty scene would answer -- and the
/// renderer is not offered to anyone until it picks (librhiAvailable).
class LibrhiPicker final : public IPicker {
public:
    Hit pick(const SceneFrame&, std::uint32_t, std::uint32_t) override { return {}; }
    void pickRect(const SceneFrame&, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
                  std::vector<std::uint32_t>& out) override {
        out.clear();
    }
    void pickAperture(const SceneFrame&, std::uint32_t, std::uint32_t, std::uint32_t,
                      std::vector<ApertureHit>& out) override {
        out.clear();
    }
};

LibrhiRenderer::LibrhiRenderer() : impl_(std::make_unique<Impl>()) {}

LibrhiRenderer::~LibrhiRenderer() {
    if (!impl_->device) return;
    if (impl_->frameOpen) impl_->present();
    (void)impl_->device->waitIdle();
    impl_->resources.reset();   // its buffers, before the device that made them
    impl_->releaseTargets();
}

kernel::Result<void> LibrhiRenderer::initialise(const RendererConfig& config) {
    if (impl_->device) return Error{ErrorCode::InvalidInput, "The renderer is already running."};
    // The same refusal, word for word, as every renderer (tests/acceptance/renderer_registry.cpp).
    if (config.sceneToTexture && config.offscreen())
        return Error{ErrorCode::InvalidInput, "The renderer needs a window to draw into.",
                     "sceneToTexture with a null NativeSurface::view"};
    if (!config.offscreen())
        return Error{ErrorCode::Unsupported, "The librhi renderer cannot draw to a window yet.",
                     "presenting is phase 4 of the librhi renderer (ADR 0012)"};
    impl_->config = config;

    rhi::DeviceDesc desc;
    desc.onValidationError = onValidation;
    desc.validationUser = &impl_->validationErrors;
    if (config.api == "metal") desc.backend = rhi::Backend::Metal;
    else if (config.api == "vulkan") desc.backend = rhi::Backend::Vulkan;
    else if (config.api == "d3d12") desc.backend = rhi::Backend::D3D12;
    else if (!config.api.empty())
        return Error{ErrorCode::Unsupported, "The librhi renderer has no '" + config.api + "' API."};

    auto made = rhi::createDevice(desc);
    if (!made) return fromRhi("create a GPU device", made.error());
    impl_->device = std::move(*made);
    // librhi's Null backend validates and draws nothing: the same trap as bgfx's Noop, refused the
    // same way, because a renderer that draws nothing has failed (ADR 0012, Decision 1).
    if (impl_->device->backend() == rhi::Backend::Null) {
        impl_->device.reset();
        return Error{ErrorCode::Unsupported, "No GPU renderer available; the viewport would draw nothing.",
                     "librhi chose its Null backend"};
    }
    impl_->resources = std::make_unique<LibrhiResources>(*impl_->device);
    if (auto r = impl_->createTargets(config.viewport.width, config.viewport.height); !r) return r;
    CAD_INFO(cad::log::Category::Render) << "renderer librhi on " << apiName(impl_->device->backend());
    return {};
}

Backend LibrhiRenderer::handle() noexcept {
    if (!impl_->sink) impl_->sink = std::make_unique<LibrhiFrameSink>(*impl_);
    if (!impl_->picker) impl_->picker = std::make_unique<LibrhiPicker>();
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

TextureId LibrhiRenderer::sceneTexture() const { return TextureId::None; }   // phase 4

void LibrhiRenderer::resizeSurface(std::uint32_t, std::uint32_t) {}   // phase 4: no surface yet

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
    return Error{ErrorCode::Unsupported, "The librhi renderer cannot draw the interface yet.",
                 "the interface pass is phase 5 of the librhi renderer (ADR 0012)"};
}

bool librhiAvailable(std::string* why) {
    if (const char* v = std::getenv("CAD_LIBRHI_INCOMPLETE"); v != nullptr && *v != '\0' && std::strcmp(v, "0") != 0)
        return true;
    if (why != nullptr)
        *why = "incomplete: it draws the background only so far (ADR 0012, librhi phase 1 of 6); set "
               "CAD_LIBRHI_INCOMPLETE=1 to try it";
    return false;
}

}  // namespace cad::render
