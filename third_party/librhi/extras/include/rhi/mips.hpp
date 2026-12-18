// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// rhi::generateMips — mips 1 to n - 1 of a texture from its mip 0, in compute
// (RHI-015). Header-only, over the public C++ API; the shader half is
// shaders/rhi/mips.slang (`rhi_mip_box`).
//
//   PipelineHandle mipBox = *dev.createComputePipeline({.compute = <rhi_mip_box>, .threadsPerGroup = {8, 8, 1}});
//   rhi::generateMips(dev, cl, mipBox, texture, width, height, mips);
//
// The texture: Sampled and Storage usage, a format storage can write (not an
// sRGB one), mip 0 already written. Before: mip 0 in ShaderRead (the call
// transitions the rest, discarding them). After: every mip in ShaderRead.
// One dispatch and one transition per level, on a graphics or compute list.
#pragma once

#include <algorithm>
#include <cstdint>

#include "rhi/rhi.hpp"

namespace rhi {

inline void generateMips(Device& dev, CommandList cl, PipelineHandle mipBox, TextureHandle texture, uint32_t width,
                         uint32_t height, uint32_t mips) {
    if (mips < 2) return;
    const Transition toWrite{.texture = texture, .layout = Layout::General, .baseMip = 1, .mipCount = mips - 1,
                             .discard = true};
    cl->transition(toWrite);
    cl->setPipeline(mipBox);
    for (uint32_t m = 0; m + 1 < mips; ++m) {
        const uint32_t w = std::max(1u, width >> (m + 1)), h = std::max(1u, height >> (m + 1));
        const auto target = dev.storageIndex(texture, m + 1);
        if (!target) return;
        struct Step {
            uint32_t source, mip, target, width, height;
        };
        cl->setUserConstants(Step{texture.index, m, *target, w, h});
        cl->dispatch((w + 7) / 8, (h + 7) / 8, 1);
        // Mip m + 1, written, is read by the next level (and by whatever
        // samples the texture after): to ShaderRead.
        const Transition done{.texture = texture, .layout = Layout::ShaderRead, .baseMip = m + 1, .mipCount = 1};
        cl->transition(done);
    }
}

}  // namespace rhi
