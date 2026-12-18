// vCAD's interface pass, held to libgui's own reference renderer (ADR 0012, step 6b).
//
// render/shaders/ui/ is a hand port of libgui's shader, and a hand port is NEARLY right: a corner a
// shade off, glyphs half a pixel up, a triangle edge drawn twice. libgui ships a CPU renderer that
// evaluates the same shader per pixel and a gallery of scenes covering every primitive, so each scene
// is drawn both ways -- through the renderer vCAD is running, read back, and by the reference -- and
// compared. A failure names the scene, and the scene names the primitive.
//
// Its own program rather than part of cad_tests because only shell_libgui may link libgui
// (tools/check_layering.py). Exit status is the number of scenes that differ beyond tolerance; 77,
// ctest's "skipped", when no GPU renderer can start.

#include "gui/Gui.h"

#include "cad/render/Renderer.h"

#include <libgui.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <string>
#include <vector>

extern "C" const unsigned char cad_libgui_font[];
extern "C" const unsigned long cad_libgui_font_size;

namespace render = cad::render;
namespace gui = cad::shell_libgui::gui;

namespace {

/// Per channel, over every pixel of a scene: the mean of |vCAD - reference|, and the share of pixels
/// whose worst channel is more than kPixelTolerance off. Anti-aliased edges are allowed to disagree a
/// little, since bgfx filters in hardware and the reference by hand; a wrong primitive is not, and it
/// moves both numbers. Set from measurement (18 Dec 2026, bgfx on Metal): every scene agrees to
/// within 1 of 255 at 1x and 2x, mean at most 0.04, no pixel off. Dashes turned solid moved a 1x
/// scene by under 1% of its pixels, so the share is 0.1%, not the 1% first guessed, which missed it.
constexpr int kPixelTolerance = 24;
constexpr double kMeanLimit = 0.25;      // in 0..255 units, averaged over RGBA
constexpr double kOffShareLimit = 0.001; // 0.1% of pixels

/// Premultiplied, like the reference. vCAD's target holds what the pass wrote, which is premultiplied
/// too, over an opaque clear: equal bytes mean equal pictures.
struct Diff {
    double mean = 0;
    double offShare = 0;
    int worst = 0;
};

Diff compare(const std::uint8_t* got, const std::uint8_t* want, std::size_t pixels) {
    Diff d;
    double sum = 0;
    std::size_t off = 0;
    for (std::size_t i = 0; i < pixels; ++i) {
        int pixelWorst = 0;
        for (std::size_t c = 0; c < 4; ++c) {
            const int e = std::abs(int(got[i * 4 + c]) - int(want[i * 4 + c]));
            sum += e;
            pixelWorst = std::max(pixelWorst, e);
        }
        d.worst = std::max(d.worst, pixelWorst);
        if (pixelWorst > kPixelTolerance) ++off;
    }
    d.mean = sum / double(pixels * 4);
    d.offShare = double(off) / double(pixels);
    return d;
}

void writePpm(const std::string& path, const std::uint8_t* rgba, std::uint32_t w, std::uint32_t h) {
    if (FILE* f = std::fopen(path.c_str(), "wb")) {
        std::fprintf(f, "P6\n%u %u\n255\n", w, h);
        for (std::size_t i = 0; i < std::size_t(w) * h; ++i) std::fwrite(rgba + i * 4, 1, 3, f);
        std::fclose(f);
    }
}

}  // namespace

int main(int argc, char** argv) {
    // Optional: a folder to write each scene's two images into, for a person to look at.
    const char* dump = argc > 1 ? argv[1] : std::getenv("VCAD_UI_CONFORMANCE_DUMP");

#if defined(CAD_SHADER_DIR)
    render::setShaderDirectory(CAD_SHADER_DIR);
#endif
    render::RendererConfig config;
    config.offscreen = true;
    config.viewport = {64, 64, 1.0f};
    std::vector<render::RendererAttempt> attempts;
    auto renderer = render::createRenderer(config, {}, &attempts);
    if (!renderer) {
        std::printf("SKIP: no GPU renderer can start here: %s (%s)\n", renderer.error().message.c_str(),
                    renderer.error().detail.c_str());
        return 77;
    }
    const std::string rid = renderer.value()->info().id;

    auto surface = gui::Surface::create({cad_libgui_font, cad_libgui_font_size});
    if (!surface) {
        std::printf("FAIL: libgui did not start: %s\n", gui::Surface::lastError().c_str());
        return 1;
    }
    auto pass = renderer.value()->createUiPass(gui::Surface::vertexLayout(), gui::Surface::vertexStride());
    if (!pass) {
        std::printf("FAIL: renderer '%s' has no interface pass: %s\n", rid.c_str(), pass.error().message.c_str());
        return 1;
    }
    libgui_enable_reference_render(surface->raw(), 1);

    int failed = 0, compared = 0, skipped = 0;
    for (const float scale : {1.0f, 2.0f}) {
        for (std::uint32_t i = 0; i < libgui_conformance_scene_count(); ++i) {
            const std::string name = libgui_conformance_scene_name(i) ? libgui_conformance_scene_name(i) : "?";
            if (libgui_conformance_scene_needs_input(i)) {
                ++skipped;
                continue;
            }
            float w = 0, h = 0;
            libgui_conformance_scene_size(i, &w, &h);
            // Layout settles on the second pass, as libgui's recipe says.
            bool ok = true;
            for (int settle = 0; settle < 2; ++settle)
                ok = surface->frame(w, h, scale, 1.0f, [&](LibguiUi* ui) { libgui_conformance_build(ui, i); });
            if (!ok) {
                std::printf("FAIL %-28s @%gx: libgui refused the frame: %s\n", name.c_str(), double(scale),
                            gui::Surface::lastError().c_str());
                ++failed;
                continue;
            }
            std::uint32_t rw = 0, rh = 0;
            const std::uint8_t* want = libgui_reference_pixels(surface->raw(), &rw, &rh);
            if (want == nullptr || rw == 0 || rh == 0) {
                std::printf("FAIL %-28s @%gx: no reference image\n", name.c_str(), double(scale));
                ++failed;
                continue;
            }
            auto got = pass.value()->capture(surface->output(), rw, rh);
            if (!got) {
                std::printf("FAIL %-28s @%gx: %s\n", name.c_str(), double(scale), got.error().message.c_str());
                ++failed;
                continue;
            }
            const Diff d = compare(got.value().data(), want, std::size_t(rw) * rh);
            ++compared;
            const bool bad = d.mean > kMeanLimit || d.offShare > kOffShareLimit;
            failed += bad ? 1 : 0;
            std::printf("%s %-28s @%gx  %4ux%-4u mean %5.2f  off %5.2f%%  worst %3d\n", bad ? "FAIL" : "ok  ",
                        name.c_str(), double(scale), rw, rh, d.mean, d.offShare * 100.0, d.worst);
            if (dump != nullptr) {
                const std::string base = std::string(dump) + "/" + name + "@" + std::to_string(int(scale));
                writePpm(base + "-vcad.ppm", got.value().data(), rw, rh);
                writePpm(base + "-reference.ppm", want, rw, rh);
            }
        }
    }
    std::printf("\nrenderer '%s': %d compared, %d differ, %d skipped (need input)\n", rid.c_str(), compared,
                failed, skipped);
    // A gallery that compared nothing has checked nothing.
    if (compared == 0) {
        std::printf("FAIL: no scene was compared\n");
        return 1;
    }
    return failed;
}
