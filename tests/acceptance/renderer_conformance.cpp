/// Every renderer this build contains, held to the same pictures (ADR 0012, step 6).
///
/// "Swappable" is not a property of the headers. A second renderer that compiles against the seam and
/// draws the part a shade off, mirrored, or not at all would satisfy every interface and still be
/// wrong, and the counters this project used to trust (draw calls, instances) would not notice: they
/// were once internally consistent while one box was drawn for eight. So each renderer renders the
/// same scene through the same Controller, and the PIXELS are checked.
///
/// # Against what
///
/// Not committed reference images: test images are data this repository does not keep. Each check is
/// what the scene MEANS -- the background where nothing is, the part where it is, the selection colour
/// when selected and gone when not, a pick at the centre returning the part -- and, whenever the build
/// has more than one renderer, every renderer's image against every other's.
///
/// # Where there is no GPU
///
/// Each renderer that cannot start SKIPS, naming itself and why. CI has no GPU, so there it proves
/// nothing, and says so; on a developer's machine it runs for every renderer the build contains.

#include "cad/app/Controller.h"
#include "cad/render/Renderer.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>

#include <cmath>
#include <cstdint>
#include <cstdlib>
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

struct Image {
    std::uint32_t w = 0, h = 0;
    std::vector<std::uint8_t> rgba;
    [[nodiscard]] const std::uint8_t* at(std::uint32_t x, std::uint32_t y) const {
        return &rgba[(std::size_t(y) * w + x) * 4];
    }
};

bool isBackground(const std::uint8_t* p, int tol = 3) {
    return std::abs(p[0] - kBg[0]) <= tol && std::abs(p[1] - kBg[1]) <= tol && std::abs(p[2] - kBg[2]) <= tol;
}

int distance(const std::uint8_t* a, const std::uint8_t* b) {
    return std::abs(a[0] - b[0]) + std::abs(a[1] - b[1]) + std::abs(a[2] - b[2]);
}

Image capture(Controller& app) {
    // Two frames: a renderer may create its targets on the first frame that uses them, and a capture
    // after one reads a texture nothing has drawn into yet.
    (void)app.renderFrame();
    auto frame = app.renderFrame();
    REQUIRE(frame.ok());
    Image img{frame.value().width, frame.value().height, std::move(frame.value().pixels)};
    return img;
}

/// The renderers' images of the unselected scene, for the cross-renderer comparison.
std::map<std::string, Image>& unselectedByRenderer() {
    static std::map<std::string, Image> images;
    return images;
}

/// Brings up `id` offscreen with one box in view, or SKIPs saying why. Background is kBg.
cad::document::ObjectId setUp(Controller& app, const std::string& id) {
#if defined(CAD_SHADER_DIR)
    render::setShaderDirectory(CAD_SHADER_DIR);
#endif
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
    const Image plain = capture(app);

    SECTION("the background is where nothing is") {
        // Every corner: a fitted part never reaches them. All four, so a flipped or mirrored image
        // that moved the part into one would be caught rather than averaged away.
        CHECK(isBackground(plain.at(0, 0)));
        CHECK(isBackground(plain.at(kW - 1, 0)));
        CHECK(isBackground(plain.at(0, kH - 1)));
        CHECK(isBackground(plain.at(kW - 1, kH - 1)));
    }

    SECTION("the part is where it is, and is neither everything nor nothing") {
        CHECK_FALSE(isBackground(plain.at(kW / 2, kH / 2)));
        std::size_t lit = 0;
        for (std::uint32_t y = 0; y < kH; ++y)
            for (std::uint32_t x = 0; x < kW; ++x) lit += isBackground(plain.at(x, y)) ? 0 : 1;
        const double share = double(lit) / double(kW * kH);
        INFO("share of the image that is the part: " << share);
        CHECK(share > 0.05);
        CHECK(share < 0.90);
    }

    SECTION("a pick at the centre is the part") {
        const auto pick = app.pickAt(kW / 2, kH / 2);
        REQUIRE(pick.hit);
        CHECK(pick.object == box);
        // And a pick at a corner is nothing: an id buffer that answers "the part" everywhere would
        // pass the first check.
        CHECK_FALSE(app.pickAt(1, 1).hit);
    }

    SECTION("selection changes the part's colour, and clearing it changes it back") {
        app.select(box, false);
        const Image selected = capture(app);
        CHECK(distance(selected.at(kW / 2, kH / 2), plain.at(kW / 2, kH / 2)) > 30);
        CHECK(isBackground(selected.at(0, 0)));   // the highlight is the part's, not the frame's

        app.clearSelection();
        const Image cleared = capture(app);
        CHECK(distance(cleared.at(kW / 2, kH / 2), plain.at(kW / 2, kH / 2)) <= 3);
    }

    unselectedByRenderer()[id] = plain;
}

TEST_CASE("renderers agree with each other", "[render][gpu][conformance]") {
    const auto& images = unselectedByRenderer();
    if (images.size() < 2) {
        SKIP(images.size() << " renderer(s) drew the scene in this run; agreement needs two");
    }
    // Rasterisers differ on anti-aliased edges, so the comparison is a mean, with a budget for the
    // edges. ADR 0012 leaves the number to measurement: this is the first guess, to be tightened.
    const auto& [firstId, first] = *images.begin();
    for (const auto& [id, img] : images) {
        if (id == firstId) continue;
        double total = 0;
        for (std::size_t i = 0; i < first.rgba.size(); i += 4) total += distance(&first.rgba[i], &img.rgba[i]);
        const double mean = total / double(kW * kH);
        INFO(firstId << " against " << id << ": mean difference " << mean << " per pixel");
        CHECK(mean < 4.0);
    }
}
