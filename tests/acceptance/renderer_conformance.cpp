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
#include "cad/sketch/Sketch.h"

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

/// $CAD_LIBRHI_INCOMPLETE=1 for one test, and whatever was there before restored after it -- not
/// unset. Unsetting it ended the opt-in of a caller who had set it for the whole run (the Vulkan CI
/// job runs every librhi test in one process), so a later test skipped or passed by test order.
struct LibrhiOptIn {
    LibrhiOptIn() {
        if (const char* v = std::getenv("CAD_LIBRHI_INCOMPLETE")) was = v, had = true;
        set("1");
    }
    ~LibrhiOptIn() { set(had ? was.c_str() : nullptr); }
    static void set(const char* v) {
#if defined(_WIN32)
        _putenv_s("CAD_LIBRHI_INCOMPLETE", v ? v : "");
#else
        if (v) setenv("CAD_LIBRHI_INCOMPLETE", v, 1);
        else unsetenv("CAD_LIBRHI_INCOMPLETE");
#endif
    }
    std::string was;
    bool had = false;
};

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

/// The scenes beyond the plain and selected box: what the scene puts in batches no box ever reaches.
/// Run on a Controller that setUp() brought up, with the box in view.
///
///   sketch          the sketch being edited, a closed rectangle: its profile's fill is BLENDED and
///                   drawn ON TOP, its outline on top, and the sketch's own edges are the overlay
///   sketch-preview  a line placed and the pointer elsewhere: the dashed preview edges, on top
///   section         a cylinder sketched on through its middle with Slice on: the SECTION plane,
///                   which cuts away everything between the camera and the plane
///
/// Each was a path no picture checked: a renderer could draw all three wrongly and pass the rest.
std::map<std::string, imgdiff::Image> sketchScenes(Controller& app, cad::document::ObjectId box) {
    std::map<std::string, imgdiff::Image> out;
    REQUIRE(app.beginSketchOn(cad::sketch::Plane::XY) != cad::document::ObjectId{});
    app.setSketchTool(Controller::SketchTool::Rectangle);
    app.sketchClickAt(100, 80);
    app.sketchClickAt(220, 160);
    out.insert_or_assign("sketch", capture(app));

    app.setSketchTool(Controller::SketchTool::Line);
    app.sketchClickAt(60, 200);
    app.sketchHoverAt(260, 50);
    out.insert_or_assign("sketch-preview", capture(app));
    app.cancelSketch();

    // A part of its own for the section: the box's sketch planes lie on its faces, where a cut takes
    // all of it or none. The cylinder stands on the origin, so XZ cuts it in half. The box is selected
    // HERE: entering a sketch clears the selection, so one made before this call is gone by now.
    app.select(box, false);
    REQUIRE(app.selection() == std::vector<cad::document::ObjectId>{box});
    for (const auto& c : app.commands())
        if (c.id == "edit.delete") c.invoke();
    for (const auto& c : app.commands())
        if (c.id == "feature.cylinder") c.invoke();
    app.refresh();
    app.clearSelection();
    app.fitView();
    REQUIRE(app.beginSketchOn(cad::sketch::Plane::XZ) != cad::document::ObjectId{});
    app.setSliceEnabled(true);
    REQUIRE(app.sliceEnabled());
    out.insert_or_assign("section", capture(app));
    app.cancelSketch();
    return out;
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

        app.clearSelection();
        const auto cleared = capture(app);
        ImgdiffOptions exact = imgdiff::defaults();
        exact.ignore_alpha = 1;
        const auto back = imgdiff::compare(plain, cleared, exact);
        INFO("plain against cleared: " << imgdiff::describe(back));
        CHECK(back.passed);   // the same renderer, the same scene: identical
    }

    SECTION("the sketch, its preview and a section match their goldens") {
        for (const auto& [name, img] : sketchScenes(app, box)) checkGolden(img, name, id);
    }

}

TEST_CASE("renderers agree with each other", "[render][gpu][conformance]") {
    // Every renderer that starts here draws both scenes IN THIS TEST. They used to be collected by
    // the test above, which only works when both run in one process -- and ctest runs each test
    // case in its own, so under ctest this always skipped and never compared anything.
    std::map<std::string, std::map<std::string, imgdiff::Image>> images;
    std::string cannot;
    for (const auto& f : render::renderers()) {
        render::setShaderDirectory(CAD_SHADER_DIR);
        Controller app;
        app.setPreferredRenderer(f.id);
        if (auto r = app.attachRenderer(kW, kH); !r) {
            cannot += std::string(f.id) + ": " + r.error().message + "; ";
            continue;
        }
        app.setViewportBackground(kBg[0], kBg[1], kBg[2]);
        for (const auto& c : app.commands())
            if (c.id == "feature.box") c.invoke();
        app.refresh();
        REQUIRE(app.selection().size() == 1);
        const auto box = app.selection().front();
        app.clearSelection();
        app.fitView();
        images[f.id].insert_or_assign("box", capture(app));
        app.select(box, false);
        images[f.id].insert_or_assign("box-selected", capture(app));
        for (auto& [name, img] : sketchScenes(app, box)) images[f.id].insert_or_assign(name, std::move(img));
    }
    if (images.size() < 2)
        SKIP(images.size() << " renderer(s) could start here; agreement needs two (" << cannot << ")");
    const auto& [firstId, first] = *images.begin();
    for (const auto& [id, scenes] : images) {
        if (id == firstId) continue;
        for (const auto& [scene, img] : scenes) {
            const auto r = imgdiff::compare(first.at(scene), img, sceneTolerance());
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
    const LibrhiOptIn optIn;
    Controller app;
    const auto box = setUp(app, "librhi");
    const auto plain = capture(app);
    checkGolden(plain, "box", "librhi");
    app.select(box, false);
    checkGolden(capture(app), "box-selected", "librhi");
    // The centre is the part, a corner is nothing.
    app.clearSelection();
    const auto centre = app.pickAt(kW / 2, kH / 2);
    REQUIRE(centre.hit);
    CHECK(centre.object == box);
    CHECK_FALSE(app.pickAt(1, 1).hit);
    // The sketch, its preview and a section: blended, on-top and section batches, overlay edges.
    // Last: it deletes the box for the section's cylinder.
    for (const auto& [name, img] : sketchScenes(app, box)) checkGolden(img, name, "librhi");
    // Every draw above was accepted by librhi's validation.
    CHECK(app.renderer()->info().validationErrors == 0);
}

/// What librhi picks, against what bgfx picks, over the same scene: points across the whole frame,
/// and finger-sized apertures, including on the part's outline where faces and edges meet. Both run
/// here, in one process, so this compares under ctest too.
TEST_CASE("librhi picks what bgfx picks", "[render][gpu][librhi]") {
    const auto all = render::renderers();
    if (std::none_of(all.begin(), all.end(), [](const auto& f) { return std::string(f.id) == "librhi"; }))
        SKIP("this build has no librhi renderer");
    const LibrhiOptIn optIn;
    struct Picks {
        std::vector<std::pair<bool, std::uint32_t>> points;          // hit, slot
        std::vector<std::vector<std::uint32_t>> apertures;           // slots, best first
    };
    // Apertures at the centre, in a corner, and across the part's outline.
    const std::uint32_t spots[][2] = {{kW / 2, kH / 2}, {4, 4}, {kW / 2, kH / 4}, {kW / 4, kH / 2},
                                      {kW * 3 / 4, kH / 2}, {kW / 2, kH * 3 / 4}};
    const auto pickAll = [&](const std::string& id) {
        Controller app;
        setUp(app, id);
        Picks out;
        for (std::uint32_t y = 2; y < kH; y += 12)
            for (std::uint32_t x = 2; x < kW; x += 12) {
                const auto p = app.pickAt(x, y);
                out.points.emplace_back(p.hit, p.hit ? p.slot : 0);
            }
        for (const auto& at : spots) {
            std::vector<std::uint32_t> slots;
            for (const auto& c : app.candidatesAt(at[0], at[1], 12)) slots.push_back(c.slot);
            out.apertures.push_back(std::move(slots));
        }
        CHECK(app.renderer()->info().validationErrors == 0);
        return out;
    };
    const Picks bgfx = pickAll("bgfx");
    const Picks librhi = pickAll("librhi");

    REQUIRE(bgfx.points.size() == librhi.points.size());
    std::size_t hits = 0, differ = 0;
    for (std::size_t i = 0; i < bgfx.points.size(); ++i) {
        hits += bgfx.points[i].first;
        differ += bgfx.points[i] != librhi.points[i];
    }
    INFO(hits << " of " << bgfx.points.size() << " points hit the part on bgfx; " << differ << " differ on librhi");
    CHECK(hits > 20);   // the grid really crosses the part, or agreement means nothing
    CHECK(differ == 0);
    for (std::size_t i = 0; i < std::size(spots); ++i) {
        INFO("aperture at (" << spots[i][0] << ", " << spots[i][1] << ")");
        CHECK(librhi.apertures[i] == bgfx.apertures[i]);
    }
    // Faces AND edges reached the id buffer: some aperture found more than one kind of element.
    CHECK(std::any_of(bgfx.apertures.begin(), bgfx.apertures.end(), [](const auto& a) { return a.size() > 1; }));
}
