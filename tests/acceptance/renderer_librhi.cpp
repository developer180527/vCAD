/// The librhi renderer (ADR 0012), while it is being built: what it promises at each phase.
///
/// It is not offered to anyone until it does everything bgfx does, and asked for on purpose it comes
/// up, takes the scene's uploads and draws the part. Its pictures are held to the goldens in
/// renderer_conformance.cpp.

#include "cad/app/Controller.h"
#include "cad/render/Renderer.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdlib>
#include <string>

using namespace cad;

namespace {

bool built() {
    const auto all = render::renderers();
    return std::any_of(all.begin(), all.end(), [](const auto& f) { return std::string(f.id) == "librhi"; });
}

void setEnv(const char* k, const char* v) {
#if defined(_WIN32)
    _putenv_s(k, v ? v : "");
#else
    if (v) setenv(k, v, 1);
    else unsetenv(k);
#endif
}

/// $CAD_LIBRHI_INCOMPLETE for one scope, restored after.
struct Incomplete {
    explicit Incomplete(const char* v) {
        if (const char* old = std::getenv("CAD_LIBRHI_INCOMPLETE")) was = old, had = true;
        setEnv("CAD_LIBRHI_INCOMPLETE", v);
    }
    ~Incomplete() { setEnv("CAD_LIBRHI_INCOMPLETE", had ? was.c_str() : nullptr); }
    std::string was;
    bool had = false;
};

}  // namespace

TEST_CASE("librhi is not offered while it draws less than bgfx", "[render][librhi]") {
    if (!built()) SKIP("this build has no librhi renderer (CAD_RENDERER_LIBRHI, or no slangc)");
    Incomplete off(nullptr);

    // Not in the automatic choice: bgfx outranks it, and it says why it would be skipped anyway.
    const auto all = render::renderers();
    const auto librhi = std::find_if(all.begin(), all.end(), [](const auto& f) { return std::string(f.id) == "librhi"; });
    const auto bgfx = std::find_if(all.begin(), all.end(), [](const auto& f) { return std::string(f.id) == "bgfx"; });
    REQUIRE(bgfx != all.end());
    CHECK(librhi->priority < bgfx->priority);
    std::string why;
    CHECK_FALSE(librhi->available(&why));
    // It says why, and how to opt in: phase 6, not completeness, is what holds it back now.
    CHECK(why.find("CAD_LIBRHI_INCOMPLETE") != std::string::npos);

    // Asked for by name, it is that refusal -- not bgfx in its place.
    render::RendererConfig config;
    config.viewport = {64, 48, 1.0f};
    auto r = render::createRenderer(config, "librhi");
    REQUIRE_FALSE(r.ok());
    CHECK(r.error().detail.find("CAD_LIBRHI_INCOMPLETE") != std::string::npos);
}

TEST_CASE("librhi, asked for, comes up and draws the part", "[render][librhi][gpu]") {
    if (!built()) SKIP("this build has no librhi renderer (CAD_RENDERER_LIBRHI, or no slangc)");
    Incomplete on("1");

    app::Controller c;
    c.setPreferredRenderer("librhi");
    if (auto r = c.attachRenderer(64, 48); !r)
        SKIP("librhi cannot start here: " << r.error().message << " (" << r.error().detail << ")");
    REQUIRE(c.renderer() != nullptr);
    CHECK(c.renderer()->info().id == "librhi");
    CHECK(c.rendererName().find("Metal") != std::string::npos);   // the only backend on this platform today

    // A document with a part in it, in view: its meshes are uploaded on every change.
    for (const auto& cmd : c.commands())
        if (cmd.id == "feature.box") cmd.invoke();
    c.refresh();
    REQUIRE(c.selection().size() == 1);
    c.fitView();
    c.setViewportBackground(0, 255, 0);

    auto frame = c.renderFrame();
    REQUIRE(frame.ok());
    REQUIRE(frame.value().pixels.size() == std::size_t(64) * 48 * 4);
    const auto& px = frame.value().pixels;
    const auto isBackground = [&](std::size_t x, std::size_t y) {
        const std::size_t i = (y * 64 + x) * 4;
        return px[i] == 0 && px[i + 1] == 255 && px[i + 2] == 0;
    };
    // The part at the centre, the background in the corner. Whether it is the RIGHT picture is the
    // goldens' business (renderer_conformance.cpp, "librhi, while it is built, ...").
    CHECK_FALSE(isBackground(32, 24));
    CHECK(isBackground(0, 0));
    CHECK(c.renderer()->handle().frames->lastFrameStats().drawCalls > 0);

    // Uploads went to the GPU, and are counted.
    CHECK(c.renderer()->handle().resources->residentBytes() > 0);
    // And librhi's validation found nothing wrong with any of it.
    CHECK(c.renderer()->info().validationErrors == 0);
}

namespace {

/// One triangle across the middle of the frame, coloured and selected or not, drawn through the
/// renderer's own seam (no Controller: its offscreen path reads every frame back, which waits for
/// each, and so never has a frame in flight).
struct Triangle {
    render::IRenderer& renderer;
    render::Backend gpu;
    render::BufferId vertices, indices;
    render::DrawRange range{0, 1};

    explicit Triangle(render::IRenderer& r) : renderer(r), gpu(r.handle()) {
        const render::CadVertex v[3] = {{{-0.6f, -0.6f, 0.5f}, {0, 0, 1}, 0},
                                        {{0.6f, -0.6f, 0.5f}, {0, 0, 1}, 0},
                                        {{0.0f, 0.6f, 0.5f}, {0, 0, 1}, 0}};
        const std::uint32_t i[3] = {0, 1, 2};
        kernel::ShapeHash none;   // unhashable: never deduplicated against anything
        vertices = gpu.resources->uploadVertices(none, v);
        indices = gpu.resources->uploadIndices(none, i);
    }

    /// Records and presents one frame, NOT waited for. `revision` changes the instance buffer.
    void frame(std::uint64_t revision, bool red, bool selected) {
        render::Instance inst{};
        const float identity[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
        std::copy(std::begin(identity), std::end(identity), inst.transform);
        inst.colour[0] = red ? 0.9f : 0.1f;
        inst.colour[1] = 0.2f;
        inst.colour[2] = red ? 0.1f : 0.9f;
        const auto instances = gpu.resources->uploadInstances(7, revision, std::span(&inst, 1));
        render::Batch batch;
        batch.vertices = vertices;
        batch.indices = indices;
        batch.indexCount = 3;
        batch.instances = instances;
        batch.instanceCount = 1;
        batch.ranges = std::span(&range, 1);
        const render::Highlight h = selected ? render::Highlight::Selected : render::Highlight::None;
        render::SceneFrame f;
        f.viewport = {64, 48, 1.0f};
        f.batches = std::span(&batch, 1);
        f.highlights = std::span(&h, 1);
        f.elementCount = 1;
        f.showEdges = false;
        gpu.frames->submit(f);
        gpu.frames->present();
    }
};

std::unique_ptr<render::IRenderer> librhiOffscreen() {
    render::RendererConfig config;
    config.viewport = {64, 48, 1.0f};
#if defined(CAD_SHADER_DIR)
    config.shaderDirectory = CAD_SHADER_DIR;
#endif
    auto r = render::createRenderer(config, "librhi");
    return r ? std::move(r.value()) : nullptr;
}

/// A fresh renderer's picture of one state: what the GPU draws with nothing in flight.
std::vector<std::uint8_t> drawnAlone(std::uint64_t revision, bool red, bool selected) {
    auto r = librhiOffscreen();
    REQUIRE(r);
    Triangle t(*r);
    t.frame(revision, red, selected);
    auto c = r->captureFrame();
    REQUIRE(c.ok());
    return c.value();
}

}  // namespace

TEST_CASE("librhi frames in flight: data rewritten every frame ends as the last frame wrote it",
          "[render][librhi][gpu]") {
    // Frames are not waited for (ADR 0012, librhi phase 4): the next is recorded while the last
    // draws. Every frame here rewrites the instance buffer (a keyed upload, as a dragged part does)
    // and the highlight table (selection), and swaps them -- the CPU writing what the GPU may still be
    // reading, if anything were shared between frames in flight.
    //
    // What this can and cannot see: a torn INTERMEDIATE frame is never read back, because reading
    // back waits, and that is what removes frames in flight. So it holds the end state exact, the
    // validation layer silent, and the path free of crashes and hangs -- not the absence of a race
    // in a frame nobody captured. That rests on nextSlot and keyed() in LibrhiRenderer.cpp.
    if (!built()) SKIP("this build has no librhi renderer (CAD_RENDERER_LIBRHI, or no slangc)");
    Incomplete on("1");
    auto renderer = librhiOffscreen();
    if (!renderer) SKIP("librhi cannot start here");

    Triangle t(*renderer);
    constexpr int kFrames = 120;
    for (int i = 0; i < kFrames; ++i) t.frame(std::uint64_t(i + 1), i % 2 == 0, i % 3 == 0);
    const bool lastRed = (kFrames - 1) % 2 == 0, lastSelected = (kFrames - 1) % 3 == 0;

    auto after = renderer->captureFrame();
    REQUIRE(after.ok());
    CHECK(renderer->info().validationErrors == 0);

    // Counted, not compared whole: a failing == on two images prints 12 KB of bytes.
    const auto differing = [](const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
        if (a.size() != b.size()) return std::max(a.size(), b.size());
        std::size_t n = 0;
        for (std::size_t i = 0; i < a.size(); ++i) n += a[i] != b[i];
        return n;
    };
    const auto expected = drawnAlone(1, lastRed, lastSelected);
    CHECK(differing(after.value(), expected) == 0);
    // And the picture says something: the other colour, or the other selection, is not this one.
    CHECK(differing(drawnAlone(1, !lastRed, lastSelected), expected) > 0);
    CHECK(differing(drawnAlone(1, lastRed, !lastSelected), expected) > 0);
}
