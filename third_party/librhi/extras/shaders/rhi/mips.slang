// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// rhi/mips.slang — mip generation, a compute recipe (RHI-015): not an API
// call, because the three backends' copy engines have no portable filtered
// blit. include/rhi/mips.hpp records it; docs/writing-shaders.md explains it.
//
// Each level is one dispatch: every texel of mip m + 1 is the box average of
// the 2 x 2 texels of mip m it covers (clamped at an odd edge). Mip m is
// read through the texture's sampled view (ShaderRead), mip m + 1 written
// through its storage view (General), so no format needs storage reads.
module rhi_mips;

import rhi.indirect;
import rhi.bindless;

// Texel `p` of mip `mip + 1` of the texture whose sampled index is `source`.
public float4 rhi_mipBox(uint source, uint mip, uint2 p)
{
    Texture2D t = rhi_texture(source);
    uint w, h, levels;
    t.GetDimensions(mip, w, h, levels);
    const int2 a = int2(min(p * 2, uint2(w - 1, h - 1)));
    const int2 b = int2(min(p * 2 + 1, uint2(w - 1, h - 1)));
    return 0.25f * (t.Load(int3(a.x, a.y, int(mip))) + t.Load(int3(b.x, a.y, int(mip))) +
                    t.Load(int3(a.x, b.y, int(mip))) + t.Load(int3(b.x, b.y, int(mip))));
}

// The words mips.hpp sets: the source's sampled index, the mip read, the
// next mip's storage index and its size.
public struct RhiMipStep { public uint source, mip, target, width, height; }

// The kernel generateMips dispatches (8 x 8 threads a group). Compile it
// from this file, or call rhi_mipBox from a kernel of your own.
[shader("compute")]
[numthreads(8, 8, 1)]
void rhi_mip_box(uint3 tid : SV_DispatchThreadID)
{
    const RhiMipStep s = rhi_userConstants<RhiMipStep>();
    if (tid.x >= s.width || tid.y >= s.height) return;
    rhi_image<float4>(s.target)[tid.xy] = rhi_mipBox(s.source, s.mip, tid.xy);
}
