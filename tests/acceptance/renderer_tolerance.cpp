/// The renderer tolerance separates renderer noise from a wrong picture -- proved on the committed
/// goldens, so it runs everywhere, CI included, with no GPU.
///
/// A tolerance chosen by feel is either so loose that a broken renderer passes, or so tight that a
/// second, correct one fails. Each variant here is one or the other, made from the real golden: the
/// ones a correct renderer produces must pass, the ones a broken renderer produces must fail. If the
/// numbers in RenderTolerance.h drift either way, a case here says which.

#include "RenderTolerance.h"

#include "imgdiff/imgdiff.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <random>
#include <string>

namespace {

struct Variant {
    const char* name;
    bool correct;   // what a correct renderer could produce
    std::function<void(const imgdiff::Image&, imgdiff::Image&)> make;
};

float at(const imgdiff::Image& g, std::uint32_t x, std::uint32_t y, std::uint32_t k) {
    return g.data()[(std::size_t(y) * g.width() + x) * g.channels() + k];
}

/// The test background is pure green; anything else is the part.
bool isPart(const imgdiff::Image& g, std::uint32_t x, std::uint32_t y) {
    return !(at(g, x, y, 1) > 0.95f && at(g, x, y, 0) < 0.05f && at(g, x, y, 2) < 0.05f);
}

void shift(const imgdiff::Image& g, imgdiff::Image& v, std::uint32_t by, float weight) {
    for (std::uint32_t y = 0; y < g.height(); ++y)
        for (std::uint32_t x = by; x < g.width(); ++x)
            for (std::uint32_t k = 0; k < g.channels(); ++k)
                v.at(x, y, k) = (1 - weight) * at(g, x, y, k) + weight * at(g, x - by, y, k);
}

const Variant kVariants[] = {
    {"a half-pixel shift: another renderer's anti-aliasing", true,
     [](const imgdiff::Image& g, imgdiff::Image& v) { shift(g, v, 1, 0.5f); }},
    {"noise of +-3 steps: dithering, a different GPU", true,
     [](const imgdiff::Image&, imgdiff::Image& v) {
         std::mt19937 rng(1);
         std::uniform_int_distribution<int> d(-3, 3);
         for (std::uint32_t i = 0; i < v.width() * v.height() * v.channels(); ++i)
             v.data()[i] = std::clamp(v.data()[i] + float(d(rng)) / 255.0f, 0.0f, 1.0f);
     }},
    {"shading 6 steps lighter: a lighting rounding difference", true,
     [](const imgdiff::Image& g, imgdiff::Image& v) {
         for (std::uint32_t y = 0; y < g.height(); ++y)
             for (std::uint32_t x = 0; x < g.width(); ++x)
                 if (isPart(g, x, y))
                     for (std::uint32_t k = 0; k < 3; ++k) v.at(x, y, k) = std::min(1.0f, at(g, x, y, k) + 6 / 255.0f);
     }},
    {"a whole-pixel offset: the half-pixel-convention bug", false,
     [](const imgdiff::Image& g, imgdiff::Image& v) { shift(g, v, 1, 1.0f); }},
    {"mirrored: a handedness bug", false,
     [](const imgdiff::Image& g, imgdiff::Image& v) {
         for (std::uint32_t y = 0; y < g.height(); ++y)
             for (std::uint32_t x = 0; x < g.width(); ++x)
                 for (std::uint32_t k = 0; k < g.channels(); ++k) v.at(x, y, k) = at(g, g.width() - 1 - x, y, k);
     }},
    {"the part 40 steps bluer: wrong colour or lighting", false,
     [](const imgdiff::Image& g, imgdiff::Image& v) {
         for (std::uint32_t y = 0; y < g.height(); ++y)
             for (std::uint32_t x = 0; x < g.width(); ++x)
                 if (isPart(g, x, y)) v.at(x, y, 2) = std::min(1.0f, at(g, x, y, 2) + 40 / 255.0f);
     }},
    {"a 10x10 patch missing: a dropped draw, a hole", false,
     [](const imgdiff::Image&, imgdiff::Image& v) {
         for (std::uint32_t y = 110; y < 120; ++y)
             for (std::uint32_t x = 150; x < 160; ++x) {
                 v.at(x, y, 0) = 0;
                 v.at(x, y, 1) = 1;
                 v.at(x, y, 2) = 0;
             }
     }},
    {"moved 6 pixels: a wrong transform", false,
     [](const imgdiff::Image& g, imgdiff::Image& v) { shift(g, v, 6, 1.0f); }},
};

}  // namespace

TEST_CASE("the renderer tolerance passes renderer noise and fails a wrong picture", "[render][conformance][tolerance]") {
    for (const char* golden : {"box", "box-selected"}) {
        const auto g = imgdiff::Image::load(std::string(CAD_GOLDEN_DIR) + "/renderer/" + golden + ".png");
        INFO("golden " << golden << ": " << imgdiff::lastError());
        REQUIRE(g);
        for (const Variant& variant : kVariants) {
            imgdiff::Image v = g;
            variant.make(g, v);
            const auto r = imgdiff::compare(g, v, cad::testing::sceneTolerance());
            INFO(golden << ", " << variant.name << ": " << imgdiff::describe(r));
            CHECK(bool(r.passed) == variant.correct);
        }
    }
}
