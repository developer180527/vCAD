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

#include "imgdiff/imgdiff.hpp"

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

#if defined(CAD_ARTIFACT_DIR)
constexpr const char* kArtifactDir = CAD_ARTIFACT_DIR;
#else
constexpr const char* kArtifactDir = "imgdiff-out";
#endif

/// What vCAD's port may differ from libgui's reference by. Measured 18 Dec 2026 on bgfx/Metal: every
/// scene agrees to within one 8-bit step, MAE at most 0.04 steps, no pixel beyond 2 steps -- bgfx filters
/// glyphs and images in hardware, the reference by hand. So the limits are tight, and each catches
/// a different way a port goes wrong:
inline ImgdiffOptions uiTolerance() {
    ImgdiffOptions o = imgdiff::defaults();
    o.pixel_threshold = 8.0 / 255;     // a channel more than 8 steps off "differs"
    o.max_different_fraction = 0.001;  // 0.1% of pixels: turning dashes solid moves ~1% at 1x
    o.max_mae = 0.5 / 255;             // half a step on average
    o.min_psnr = 40;                   // the port measures 60+
    o.min_ssim = 0.995;
    o.max_solid_region_pixels = 0;     // no solid area may differ at all: a missing glyph is one
    return o;
}

}  // namespace

int main(int argc, char** argv) {
    // Optional: a folder to write every scene's images and report into, for a person to look at.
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
            const auto exp = imgdiff::Image::fromU8(want, rw, rh, 4);
            const auto act = imgdiff::Image::fromU8(got.value().data(), rw, rh, 4);
            const ImgdiffResult r = imgdiff::compare(exp, act, uiTolerance());
            ++compared;
            failed += r.passed ? 0 : 1;
            std::printf("%s %-16s @%gx %4ux%-4u MAE %6.4f  RMSE %6.4f  max %3.0f/255  PSNR %6s  SSIM %.5f  differ %5.2f%%  solid %llu\n",
                        r.passed ? "ok  " : "FAIL", name.c_str(), double(scale), rw, rh, r.mae * 255, r.rmse * 255,
                        r.max_abs_error * 255, std::isinf(r.psnr) ? "inf" : std::to_string(int(r.psnr)).c_str(),
                        r.ssim, r.different_fraction * 100, (unsigned long long)r.largest_solid_region_pixels);
            if (!r.passed) std::printf("     %s\n", r.reason);
            // A failure leaves what a person needs to see it; a folder given on the command line gets
            // every scene, passing or not.
            const std::string scene = name + "@" + std::to_string(int(scale)) + "x";
            if (!r.passed) imgdiff_write_artifacts(exp.raw(), act.raw(), &r, kArtifactDir, scene.c_str());
            if (dump != nullptr) imgdiff_write_artifacts(exp.raw(), act.raw(), &r, dump, scene.c_str());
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
