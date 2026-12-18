/// Every renderer this build contains, held to the same pictures (ADR 0012, step 6).
///
/// "Swappable" is not a property of the headers. A renderer that compiles against the seam and draws
/// the part a shade off, mirrored, or not at all would satisfy every interface and still be wrong,
/// and the counters this project used to trust (draw calls, instances) would not notice: they were
/// once internally consistent while one box was drawn for eight. So each renderer renders the same
/// scenes through the same Controller, and the PIXELS are checked three ways:
///
/// 1. **What the scene means**: background where nothing is, the part where it is, a pick at the
///    centre returning it, selection changing its colour. These need no reference and catch gross
///    failures with a reason a person reads at once.
/// 2. **Against a golden** in tests/goldens/renderer/, compared with imgdiff (MAE, RMSE, PSNR, SSIM,
///    differing pixels and the regions they form). Blessed from bgfx; `IMGDIFF_BLESS=1` to update,
///    refused on CI. A failure leaves expected, actual, a heat-map diff and a JSON report in
///    build/imgdiff-out/.
/// 3. **Against each other**, whenever the build has more than one renderer.
///
/// The tolerance is not "identical": a second renderer, a driver update or a GPU from another vendor
/// rasterises edges differently. It is loose on how many edge pixels move a little, and tight on
/// what a wrong picture does -- structure (SSIM), and any SOLID region of difference, which a
/// missing, moved or recoloured shape leaves and anti-aliasing never does. RenderTolerance.h holds
/// the numbers; renderer_tolerance.cpp proves they separate the two.
///
/// Each renderer that cannot start SKIPS, naming itself and why. CI has no GPU, so there this proves
/// nothing and says so.

#include "cad/app/Controller.h"
#include "cad/render/Renderer.h"

#include "RenderTolerance.h"
#include "imgdiff/imgdiff.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

using cad::app::Controller;
namespace render = cad::render;

namespace {

constexpr std::uint32_t kW = 320;
constexpr std::uint32_t kH = 240;
// Not a colour any shading of a part can produce: pure green, so "is this background" has one answer.
constexpr int kBg[3] = {0, 255, 0};

using cad::testing::sceneTolerance;

imgdiff::Image capture(Controller& app) {
    // Two frames: a renderer may create its targets on the first frame that uses them, and a capture
    // after one reads a texture nothing has drawn into yet.
    (void)app.renderFrame();
    auto frame = app.renderFrame();
    REQUIRE(frame.ok());
    REQUIRE(frame.value().width == kW);
    REQUIRE(frame.value().height == kH);
    REQUIRE(frame.value().pixels.size() == std::size_t(kW) * kH * 4);
    auto img = imgdiff::Image::fromU8(frame.value().pixels.data(), kW, kH, 4);
    REQUIRE(img);
    return img;
}

bool isBackground(const imgdiff::Image& img, std::uint32_t x, std::uint32_t y) {
    const float* p = img.data() + (std::size_t(y) * img.width() + x) * img.channels();
    const auto near = [](float v, int want) { return std::fabs(v * 255.0f - float(want)) <= 3.0f; };
    return near(p[0], kBg[0]) && near(p[1], kBg[1]) && near(p[2], kBg[2]);
}

std::string goldenPath(const std::string& name) { return std::string(CAD_GOLDEN_DIR) + "/renderer/" + name + ".png"; }

/// The golden check, reported in full whether it passes or not: a pass that was nearly a failure is
/// worth seeing before it becomes one (`-s` shows it).
void checkGolden(const imgdiff::Image& img, const std::string& name, const std::string& renderer) {
    ImgdiffResult r{};
    const std::string dir = std::string(CAD_ARTIFACT_DIR) + "/" + renderer;
    const auto status = imgdiff::checkGolden(img, goldenPath(name), sceneTolerance(), &r, dir.c_str());
    INFO("golden '" << name << "' on " << renderer << ": " << imgdiff::describe(r));
    switch (status) {
        case IMGDIFF_GOLDEN_PASSED: SUCCEED(); break;
        case IMGDIFF_GOLDEN_BLESSED: WARN("blessed " << goldenPath(name)); break;
        case IMGDIFF_GOLDEN_MISSING: FAIL("no golden: " << r.reason); break;
        case IMGDIFF_GOLDEN_FAILED: FAIL("differs from its golden; images in " << dir); break;
        case IMGDIFF_GOLDEN_ERROR: FAIL("golden check could not run: " << imgdiff::lastError()); break;
    }
}

/// The renderers' images, for the cross-renderer comparison.
std::map<std::string, std::map<std::string, imgdiff::Image>>& byRenderer() {
    static std::map<std::string, std::map<std::string, imgdiff::Image>> images;
    return images;
}

/// Brings up `id` offscreen with one box in view, or SKIPs saying why. Background is kBg.
cad::document::ObjectId setUp(Controller& app, const std::string& id) {
    render::setShaderDirectory(CAD_SHADER_DIR);
    app.setPreferredRenderer(id);
    if (auto r = app.attachRenderer(kW, kH); !r) {
        SKIP("renderer '" << id << "' cannot start here: " << r.error().message << " (" << r.error().detail << ")");
    }
    app.setViewportBackground(kBg[0], kBg[1], kBg[2]);
    for (const auto& c : app.commands())
        if (c.id == "feature.box") c.invoke();
    app.refresh();
    REQUIRE(app.selection().size() == 1);
    const auto box = app.selection().front();
    app.clearSelection();
    app.fitView();
    return box;
}

}  // namespace

TEST_CASE("every renderer draws the scene it is given", "[render][gpu][conformance]") {
    std::vector<std::string> ids;
    for (const auto& f : render::renderers()) ids.emplace_back(f.id);
    REQUIRE_FALSE(ids.empty());
    const std::string id = GENERATE_COPY(Catch::Generators::from_range(ids));
    INFO("renderer '" << id << "'");

    Controller app;
    const auto box = setUp(app, id);
    const auto plain = capture(app);

    SECTION("the background is where nothing is") {
        // Every corner: a fitted part never reaches them. All four, so a flipped or mirrored image
        // that moved the part into one is caught rather than averaged away.
        CHECK(isBackground(plain, 0, 0));
        CHECK(isBackground(plain, kW - 1, 0));
        CHECK(isBackground(plain, 0, kH - 1));
        CHECK(isBackground(plain, kW - 1, kH - 1));
    }

    SECTION("the part is where it is, and is neither everything nor nothing") {
        CHECK_FALSE(isBackground(plain, kW / 2, kH / 2));
        std::size_t lit = 0;
        for (std::uint32_t y = 0; y < kH; ++y)
            for (std::uint32_t x = 0; x < kW; ++x) lit += isBackground(plain, x, y) ? 0 : 1;
        const double share = double(lit) / double(kW * kH);
        INFO("share of the image that is the part: " << share);
        CHECK(share > 0.05);
        CHECK(share < 0.90);
    }

    SECTION("a pick at the centre is the part, and at a corner is nothing") {
        const auto pick = app.pickAt(kW / 2, kH / 2);
        REQUIRE(pick.hit);
        CHECK(pick.object == box);
        // An id buffer that answers "the part" everywhere would pass the first check.
        CHECK_FALSE(app.pickAt(1, 1).hit);
    }

    SECTION("the unselected scene matches its golden") { checkGolden(plain, "box", id); }

    SECTION("selection changes the part, matches its golden, and clearing it restores the first") {
        app.select(box, false);
        const auto selected = capture(app);
        // Changed, and by a lot: the selection colour, not noise.
        ImgdiffOptions strict = imgdiff::defaults();
        strict.pixel_threshold = 30.0 / 255;
        strict.ignore_alpha = 1;
        const auto change = imgdiff::compare(plain, selected, strict);
        INFO("plain against selected: " << imgdiff::describe(change));
        CHECK(change.different_fraction > 0.05);
        CHECK(isBackground(selected, 0, 0));   // the highlight is the part's, not the frame's
        checkGolden(selected, "box-selected", id);
        byRenderer()[id].insert_or_assign("box-selected", selected);

        app.clearSelection();
        const auto cleared = capture(app);
        ImgdiffOptions exact = imgdiff::defaults();
        exact.ignore_alpha = 1;
        const auto back = imgdiff::compare(plain, cleared, exact);
        INFO("plain against cleared: " << imgdiff::describe(back));
        CHECK(back.passed);   // the same renderer, the same scene: identical
    }

    byRenderer()[id].insert_or_assign("box", plain);
}

TEST_CASE("renderers agree with each other", "[render][gpu][conformance]") {
    const auto& images = byRenderer();
    if (images.size() < 2) {
        SKIP(images.size() << " renderer(s) drew the scenes in this run; agreement needs two");
    }
    const auto& [firstId, first] = *images.begin();
    for (const auto& [id, scenes] : images) {
        if (id == firstId) continue;
        for (const auto& [scene, img] : scenes) {
            const auto it = first.find(scene);
            if (it == first.end()) continue;
            const auto r = imgdiff::compare(it->second, img, sceneTolerance());
            INFO(firstId << " against " << id << ", " << scene << ": " << imgdiff::describe(r));
            CHECK(r.passed);
        }
    }
}

/// The librhi renderer while it is being built (ADR 0012, "The librhi renderer, in phases"). It is
/// not offered yet, so the suite above skips it; this holds it to the same goldens with
/// $CAD_LIBRHI_INCOMPLETE set, from phase 2 -- the scene -- on. Picking is phase 3. When librhi is
/// offered (phase 6) the suite above covers it and this goes.
TEST_CASE("librhi, while it is built, draws the goldens", "[render][gpu][conformance][librhi]") {
    const auto all = render::renderers();
    if (std::none_of(all.begin(), all.end(), [](const auto& f) { return std::string(f.id) == "librhi"; }))
        SKIP("this build has no librhi renderer");
#if defined(_WIN32)
    _putenv_s("CAD_LIBRHI_INCOMPLETE", "1");
#else
    setenv("CAD_LIBRHI_INCOMPLETE", "1", 1);
#endif
    Controller app;
    const auto box = setUp(app, "librhi");
    const auto plain = capture(app);
    checkGolden(plain, "box", "librhi");
    app.select(box, false);
    checkGolden(capture(app), "box-selected", "librhi");
    // Every draw above was accepted by librhi's validation.
    CHECK(app.renderer()->info().validationErrors == 0);
#if defined(_WIN32)
    _putenv_s("CAD_LIBRHI_INCOMPLETE", "");
#else
    unsetenv("CAD_LIBRHI_INCOMPLETE");
#endif
}
