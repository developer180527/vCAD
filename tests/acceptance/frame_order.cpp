/// The frame's order, on a real renderer (ADR 0012, step 4): submit records, present ends, and a
/// readback between the two is refused rather than allowed to end the caller's frame for it.
///
/// The first test in the suite that brings up a GPU renderer. Where none can start -- CI has no
/// GPU -- it SKIPS, saying why, rather than passing: a renderer rule checked against nothing is the
/// failure this project keeps relearning.

#include "cad/render/Renderer.h"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>

using namespace cad;

namespace {

std::unique_ptr<render::IRenderer> offscreen(std::uint32_t w, std::uint32_t h) {
    render::RendererConfig config;
    config.offscreen = true;
    config.viewport = {w, h, 1.0f};
#if defined(CAD_SHADER_DIR)
    config.shaderDirectory = CAD_SHADER_DIR;
#endif
    auto r = render::createRenderer(config);
    return r ? std::move(r.value()) : nullptr;
}

}  // namespace

TEST_CASE("a readback inside an open frame is refused; after present it works", "[render][gpu][frame]") {
    auto renderer = offscreen(64, 48);
    if (!renderer) SKIP("no GPU renderer can start here, so there is no frame to order");

    auto gpu = renderer->handle();
    REQUIRE(gpu.valid());

    render::SceneFrame frame;
    frame.viewport = {64, 48, 1.0f};
    frame.background[0] = 1.0f;   // red: what a correct capture must find
    frame.background[1] = 0.0f;
    frame.background[2] = 0.0f;

    // Two frames first: bgfx creates its framebuffers lazily, on the first frame that uses them.
    for (int i = 0; i < 2; ++i) {
        gpu.frames->submit(frame);
        gpu.frames->present();
    }

    // Open a frame and try to read back inside it. Allowed, this would pump bgfx frames and end the
    // caller's frame early, with whatever else it meant to record not yet in it.
    gpu.frames->submit(frame);
    auto inside = renderer->captureFrame();
    REQUIRE_FALSE(inside.ok());
    CHECK(inside.error().message.find("open frame") != std::string::npos);

    // Ended, the same read works -- and reads the scene's clear colour, so it read the right thing.
    gpu.frames->present();
    auto after = renderer->captureFrame();
    REQUIRE(after.ok());
    REQUIRE(after.value().size() == 64u * 48u * 4u);
    const auto* px = &after.value()[(24u * 64u + 32u) * 4u];
    CHECK(px[0] > 200);
    CHECK(px[1] < 50);
    CHECK(px[2] < 50);
}

TEST_CASE("a renderer started after another has stopped draws and picks through its own state", "[render][gpu][frame]") {
    // The frame sink and picker were function-local statics, bound to the FIRST renderer a process
    // made. Every later one drew and picked through that one's freed state. An application that
    // starts its renderer once never sees it; a fallback chain, a reopened iPad view, or a test that
    // starts two in sequence does.
    {
        auto first = offscreen(32, 32);
        if (!first) SKIP("no GPU renderer can start here");
        first->handle().frames->present();
    }   // the first is gone

    auto second = offscreen(64, 48);
    REQUIRE(second);
    render::SceneFrame frame;
    frame.viewport = {64, 48, 1.0f};
    frame.background[0] = 0.0f;
    frame.background[1] = 0.0f;
    frame.background[2] = 1.0f;   // blue, and a size the first never had
    for (int i = 0; i < 3; ++i) {
        second->handle().frames->submit(frame);
        second->handle().frames->present();
    }
    auto pixels = second->captureFrame();
    REQUIRE(pixels.ok());
    REQUIRE(pixels.value().size() == 64u * 48u * 4u);
    const auto* px = &pixels.value()[(24u * 64u + 32u) * 4u];
    CHECK(px[2] > 200);
    CHECK(px[0] < 50);
}
