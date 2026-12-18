#pragma once
// What a renderer may differ by and still be drawing the same picture: one definition, shared by the
// conformance test that applies it and the test that proves it separates the right things
// (renderer_tolerance.cpp). Measured 18 Dec 2026 on the committed goldens; ADR 0012 records it.

#include "imgdiff/imgdiff.hpp"

namespace cad::testing {

inline ImgdiffOptions sceneTolerance() {
    ImgdiffOptions o = imgdiff::defaults();
    o.pixel_threshold = 12.0 / 255;    // a channel off by more than 12 steps "differs"
    // Edges may move: a half-pixel shift, a second renderer's anti-aliasing, changes ~1.2-1.7%.
    o.max_different_fraction = 0.03;
    // Structure may not. A half-pixel shift keeps SSIM at 0.978; a whole-pixel offset, the classic
    // half-pixel-convention bug, drops it to 0.933.
    o.min_ssim = 0.96;
    // And nothing solid may differ: what survives two erosions is a shape, not an edge. Two, because
    // the selection outline is about 3 px wide and a sub-pixel shift changes all of it. A missing
    // 10x10 patch leaves 64 solid pixels; renderer noise leaves 0.
    o.solid_erosion = 2;
    o.max_solid_region_pixels = 4;
    o.ignore_alpha = 1;                // the readback's alpha is not part of the picture
    return o;
}

}  // namespace cad::testing
