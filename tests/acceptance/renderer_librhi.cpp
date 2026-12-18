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
    CHECK(why.find("incomplete") != std::string::npos);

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
