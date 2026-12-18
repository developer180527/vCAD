// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// formats.h — what every format IS, independent of any device (RHI-008).
//
// Block size and bytes per block are what copies need (a BC texture's rows
// are 4-texel block rows); the flags and the name are what validation and
// callers need. What a DEVICE can do with a format is Device::formatSupport.
#pragma once

#include <algorithm>
#include <cstdint>

#include "core/resources.h"

namespace rhi::core {

enum FormatFlag : uint32_t {
    FormatFlag_Compressed = 1u << 0,
    FormatFlag_Depth = 1u << 1,
    FormatFlag_Stencil = 1u << 2,
    FormatFlag_Srgb = 1u << 3,
    FormatFlag_Signed = 1u << 4,   // snorm / sint
    FormatFlag_Integer = 1u << 5,  // uint / sint: not filterable
};

struct FormatInfo {
    const char* name;
    uint8_t blockWidth, blockHeight;  // 1x1 for uncompressed
    uint8_t bytesPerBlock;            // bytes per texel when uncompressed
    uint32_t flags;
};

constexpr FormatInfo formatInfo(Format f) {
    switch (f) {
        case Format::Unknown: return {"Unknown", 0, 0, 0, 0};
        case Format::RGBA8Unorm: return {"RGBA8Unorm", 1, 1, 4, 0};
        case Format::RGBA8Srgb: return {"RGBA8Srgb", 1, 1, 4, FormatFlag_Srgb};
        case Format::BGRA8Unorm: return {"BGRA8Unorm", 1, 1, 4, 0};
        case Format::BGRA8Srgb: return {"BGRA8Srgb", 1, 1, 4, FormatFlag_Srgb};
        case Format::RGBA16Float: return {"RGBA16Float", 1, 1, 8, 0};
        case Format::RGBA32Float: return {"RGBA32Float", 1, 1, 16, 0};
        case Format::R32Uint: return {"R32Uint", 1, 1, 4, FormatFlag_Integer};
        case Format::R32Float: return {"R32Float", 1, 1, 4, 0};
        case Format::RG32Uint: return {"RG32Uint", 1, 1, 8, FormatFlag_Integer};
        case Format::D32Float: return {"D32Float", 1, 1, 4, FormatFlag_Depth};
        case Format::BC7Unorm: return {"BC7Unorm", 4, 4, 16, FormatFlag_Compressed};
        case Format::BC7Srgb: return {"BC7Srgb", 4, 4, 16, FormatFlag_Compressed | FormatFlag_Srgb};
        case Format::BC1Unorm: return {"BC1Unorm", 4, 4, 8, FormatFlag_Compressed};
        case Format::BC1Srgb: return {"BC1Srgb", 4, 4, 8, FormatFlag_Compressed | FormatFlag_Srgb};
        case Format::BC2Unorm: return {"BC2Unorm", 4, 4, 16, FormatFlag_Compressed};
        case Format::BC2Srgb: return {"BC2Srgb", 4, 4, 16, FormatFlag_Compressed | FormatFlag_Srgb};
        case Format::BC3Unorm: return {"BC3Unorm", 4, 4, 16, FormatFlag_Compressed};
        case Format::BC3Srgb: return {"BC3Srgb", 4, 4, 16, FormatFlag_Compressed | FormatFlag_Srgb};
        case Format::BC4Unorm: return {"BC4Unorm", 4, 4, 8, FormatFlag_Compressed};
        case Format::BC4Snorm: return {"BC4Snorm", 4, 4, 8, FormatFlag_Compressed | FormatFlag_Signed};
        case Format::BC5Unorm: return {"BC5Unorm", 4, 4, 16, FormatFlag_Compressed};
        case Format::BC5Snorm: return {"BC5Snorm", 4, 4, 16, FormatFlag_Compressed | FormatFlag_Signed};
        case Format::R8Unorm: return {"R8Unorm", 1, 1, 1, 0};
        case Format::RG8Unorm: return {"RG8Unorm", 1, 1, 2, 0};
        case Format::R16Float: return {"R16Float", 1, 1, 2, 0};
        case Format::RG16Float: return {"RG16Float", 1, 1, 4, 0};
        case Format::D24UnormS8Uint: return {"D24UnormS8Uint", 1, 1, 4, FormatFlag_Depth | FormatFlag_Stencil};
        case Format::D32FloatS8Uint: return {"D32FloatS8Uint", 1, 1, 8, FormatFlag_Depth | FormatFlag_Stencil};
        case Format::R64Uint: return {"R64Uint", 1, 1, 8, FormatFlag_Integer};
        case Format::R8Uint: return {"R8Uint", 1, 1, 1, FormatFlag_Integer};
        case Format::R16Uint: return {"R16Uint", 1, 1, 2, FormatFlag_Integer};
        case Format::R16Unorm: return {"R16Unorm", 1, 1, 2, 0};
        case Format::RG16Unorm: return {"RG16Unorm", 1, 1, 4, 0};
        case Format::RGBA16Unorm: return {"RGBA16Unorm", 1, 1, 8, 0};
        case Format::RG32Float: return {"RG32Float", 1, 1, 8, 0};
        case Format::RGB10A2Unorm: return {"RGB10A2Unorm", 1, 1, 4, 0};
        case Format::RG11B10Float: return {"RG11B10Float", 1, 1, 4, 0};
        case Format::D16Unorm: return {"D16Unorm", 1, 1, 2, FormatFlag_Depth};
        case Format::BC6HUfloat: return {"BC6HUfloat", 4, 4, 16, FormatFlag_Compressed};
        case Format::BC6HSfloat: return {"BC6HSfloat", 4, 4, 16, FormatFlag_Compressed | FormatFlag_Signed};
        case Format::R8Snorm: return {"R8Snorm", 1, 1, 1, FormatFlag_Signed};
        case Format::RG8Snorm: return {"RG8Snorm", 1, 1, 2, FormatFlag_Signed};
        case Format::RGBA8Snorm: return {"RGBA8Snorm", 1, 1, 4, FormatFlag_Signed};
        case Format::R16Snorm: return {"R16Snorm", 1, 1, 2, FormatFlag_Signed};
        case Format::RG16Snorm: return {"RG16Snorm", 1, 1, 4, FormatFlag_Signed};
        case Format::RGBA16Snorm: return {"RGBA16Snorm", 1, 1, 8, FormatFlag_Signed};
        case Format::R8Sint: return {"R8Sint", 1, 1, 1, FormatFlag_Integer | FormatFlag_Signed};
        case Format::RG8Uint: return {"RG8Uint", 1, 1, 2, FormatFlag_Integer};
        case Format::RG8Sint: return {"RG8Sint", 1, 1, 2, FormatFlag_Integer | FormatFlag_Signed};
        case Format::RGBA8Uint: return {"RGBA8Uint", 1, 1, 4, FormatFlag_Integer};
        case Format::RGBA8Sint: return {"RGBA8Sint", 1, 1, 4, FormatFlag_Integer | FormatFlag_Signed};
        case Format::R16Sint: return {"R16Sint", 1, 1, 2, FormatFlag_Integer | FormatFlag_Signed};
        case Format::RG16Uint: return {"RG16Uint", 1, 1, 4, FormatFlag_Integer};
        case Format::RG16Sint: return {"RG16Sint", 1, 1, 4, FormatFlag_Integer | FormatFlag_Signed};
        case Format::RGBA16Uint: return {"RGBA16Uint", 1, 1, 8, FormatFlag_Integer};
        case Format::RGBA16Sint: return {"RGBA16Sint", 1, 1, 8, FormatFlag_Integer | FormatFlag_Signed};
        case Format::R32Sint: return {"R32Sint", 1, 1, 4, FormatFlag_Integer | FormatFlag_Signed};
        case Format::RG32Sint: return {"RG32Sint", 1, 1, 8, FormatFlag_Integer | FormatFlag_Signed};
        case Format::RGBA32Uint: return {"RGBA32Uint", 1, 1, 16, FormatFlag_Integer};
        case Format::RGBA32Sint: return {"RGBA32Sint", 1, 1, 16, FormatFlag_Integer | FormatFlag_Signed};
    }
    return {"?", 0, 0, 0, 0};
}

// What a device can do with a format (Device::formatSupport).
enum FormatSupport : uint32_t {
    FormatSupport_Sampled = 1u << 0,
    FormatSupport_Storage = 1u << 1,  // read and written from shaders (implies StorageWrite)
    FormatSupport_RenderTarget = 1u << 2,
    FormatSupport_Blend = 1u << 3,
    FormatSupport_DepthStencil = 1u << 4,
    // RHI-013: a render target or depth texture with this many samples (and,
    // for colour, a resolve from it).
    FormatSupport_Msaa2 = 1u << 5,
    FormatSupport_Msaa4 = 1u << 6,
    FormatSupport_Msaa8 = 1u << 7,
    // RHI-014: written from shaders, read only where Storage is set too
    // (Storage implies it). Storage usage needs this.
    FormatSupport_StorageWrite = 1u << 8,
};
constexpr uint32_t msaaSupportBit(uint32_t samples) {
    return samples == 2 ? uint32_t(FormatSupport_Msaa2) : samples == 4 ? uint32_t(FormatSupport_Msaa4) : samples == 8 ? uint32_t(FormatSupport_Msaa8) : 0u;
}

// The support a usage needs: what createTexture checks.
constexpr uint32_t supportNeeded(uint32_t usage) {
    uint32_t s = 0;
    if (usage & TextureUsage_Sampled) s |= FormatSupport_Sampled;
    if (usage & TextureUsage_Storage) s |= FormatSupport_StorageWrite;  // RHI-014: reads need Storage too
    if (usage & TextureUsage_RenderTarget) s |= FormatSupport_RenderTarget;
    if (usage & TextureUsage_DepthStencil) s |= FormatSupport_DepthStencil;
    return s;
}

// RHI-059 (review 2026-10-17): what every backend refuses before recording
// a copy, in every build (a compare or two each): a range outside a buffer
// (no sum that wraps), and a texture copy whose pitch is zero, not a whole
// number of blocks (Vulkan converts it to blocks), shorter than a row, or
// whose rows run past the buffer. The validation device reports the same;
// without it the copy is skipped silently, never recorded.
inline Message bufferRangeProblem(uint64_t bytes, uint64_t offset, uint64_t size) {
    if (offset > bytes || size > bytes - offset) return "copy: a range outside its buffer";
    return {};
}
// ABI 0.36: `depth` slices of a 3D texture, or `layers` layers, each image
// rowPitch * rows apart; a layer's images (one for a 2D texture) start a
// whole number of 512 bytes apart, D3D12's placement rule.
inline Message textureCopyProblem(Format f, uint32_t width, uint32_t height, uint32_t rowPitch, uint64_t offset,
                                  uint64_t bufferBytes, uint32_t depth = 1, uint32_t layers = 1) {
    const FormatInfo fi = formatInfo(f);
    if (!fi.bytesPerBlock) return {};  // unknown here: nothing to check against
    if (rowPitch == 0) return "texture copy: rowPitch is zero";
    if (rowPitch % fi.bytesPerBlock) return "texture copy: rowPitch is not a whole number of blocks";
    const uint64_t rowBytes = uint64_t((width + fi.blockWidth - 1) / fi.blockWidth) * fi.bytesPerBlock;
    const uint64_t rows = (height + fi.blockHeight - 1) / fi.blockHeight;
    if (rowPitch < rowBytes) return "texture copy: rowPitch is shorter than one row of blocks";
    const uint64_t imageBytes = uint64_t(rowPitch) * rows;
    const uint64_t images = uint64_t(std::max(depth, 1u)) * std::max(layers, 1u);
    if (layers > 1 && (imageBytes * std::max(depth, 1u)) % 512)
        return "texture copy: a layer's bytes (row_pitch * rows * depth) are not a multiple of 512, so the next layer "
               "would start off D3D12's placement alignment";
    const uint64_t span = rows ? imageBytes * (images - 1) + uint64_t(rowPitch) * (rows - 1) + rowBytes : 0;
    if (offset > bufferBytes || span > bufferBytes - offset) return "texture copy: its rows run past the buffer";
    return {};
}

// RHI-015: a box of one mip: layers [layer, layer + layerCount) of an array
// or cube, or slices [z, z + depth) of a 3D texture (ABI 0.36). A zero
// width, height or depth reaches the edge from the offset; a zero layerCount
// is one. Offsets, and extents that stop short of the edge, are whole blocks.
inline constexpr uint32_t kRegionStructSizeUnset = UINT32_MAX;  // the C layer's mark (c_api.cpp)
struct TextureRegion {
    uint32_t mip = 0, layer = 0;
    uint32_t x = 0, y = 0;
    uint32_t width = 0, height = 0;
    uint32_t z = 0, depth = 0, layerCount = 0;
};

// The region with its extent filled in, or why it is not inside the texture.
// `texDepth`: a 3D texture's depth at mip 0, 1 for any other texture (its
// layers are `layers`; a 3D texture has one).
inline Message regionProblem(Format f, uint32_t texWidth, uint32_t texHeight, uint32_t mips, uint32_t layers,
                             const TextureRegion& r, TextureRegion& out, uint32_t texDepth = 1) {
    if (r.mip == kRegionStructSizeUnset) return "texture region: struct_size is not set (ABI 0.36)";
    // A count of 0 is one (a swapchain image is registered without counts).
    if (r.mip >= std::max(mips, 1u)) return "texture region: mip is past the texture's mips";
    const uint32_t n = std::max(layers, 1u), count = r.layerCount ? r.layerCount : 1;
    if (r.layer >= n) return "texture region: layer is past the texture's layers";
    if (count > n - r.layer) return "texture region: layer_count runs past the texture's layers";
    const uint32_t w = std::max(1u, texWidth >> r.mip), h = std::max(1u, texHeight >> r.mip);
    const uint32_t d = std::max(1u, std::max(texDepth, 1u) >> r.mip);
    if (r.x >= w || r.y >= h) return "texture region: the offset is outside the subresource";
    if (r.z >= d) return "texture region: z is past the depth (0 for a texture that is not 3D)";
    out = r;
    out.width = r.width ? r.width : w - r.x;
    out.height = r.height ? r.height : h - r.y;
    out.depth = r.depth ? r.depth : d - r.z;
    out.layerCount = count;
    if (out.width > w - r.x || out.height > h - r.y) return "texture region: the extent runs past the subresource";
    if (out.depth > d - r.z) return "texture region: depth runs past the texture (1 for a texture that is not 3D)";
    const FormatInfo fi = formatInfo(f);
    if (fi.blockWidth > 1 || fi.blockHeight > 1) {
        if (r.x % fi.blockWidth || r.y % fi.blockHeight) return "texture region: the offset is not on a block boundary";
        if ((out.width % fi.blockWidth && r.x + out.width != w) || (out.height % fi.blockHeight && r.y + out.height != h))
            return "texture region: the extent is not whole blocks and stops short of the edge";
    }
    return {};
}

// RHI-058: a stated home the usage cannot have (Present among them), refused
// by every backend as validation reports it.
inline Message textureHomeProblem(const TextureDesc& d) {
    if (d.homeLayout != Layout::Undefined && !homeAllowed(d.usage, d.homeLayout))
        return "home_layout: one this texture's usage cannot have (Present is a swapchain image's only)";
    return {};
}

// RHI-065: what every backend skips (and validation reports) in an in-pass
// clear. `format`: the attachment's (Unknown: no such attachment).
inline Message clearAttachmentProblem(bool inPass, uint32_t attachment, Format format, uint32_t x, uint32_t y,
                                      uint32_t width, uint32_t height, uint32_t passWidth, uint32_t passHeight) {
    if (!inPass) return "clearAttachment: outside a render pass (clearTexture clears a whole subresource there)";
    if (attachment > 8) return "clearAttachment: attachment is a colour index (0-7) or RHI_ATTACHMENT_DEPTH_STENCIL";
    if (format == Format::Unknown) return "clearAttachment: the pass has no such attachment";
    if (attachment < 8 && (formatInfo(format).flags & FormatFlag_Integer))
        return "clearAttachment: an integer colour attachment (clear it with its load op or clearTexture)";
    if (x > passWidth || y > passHeight || width > passWidth - x || height > passHeight - y)
        return "clearAttachment: the rectangle runs outside the pass";
    return {};
}

// RHI-064 (DR-0026): a format's sRGB or linear twin, the one other format a
// view may use (Unknown: none).
inline Format srgbTwin(Format f) {
    switch (f) {
        case Format::RGBA8Unorm: return Format::RGBA8Srgb;
        case Format::RGBA8Srgb: return Format::RGBA8Unorm;
        case Format::BGRA8Unorm: return Format::BGRA8Srgb;
        case Format::BGRA8Srgb: return Format::BGRA8Unorm;
        case Format::BC1Unorm: return Format::BC1Srgb;
        case Format::BC1Srgb: return Format::BC1Unorm;
        case Format::BC2Unorm: return Format::BC2Srgb;
        case Format::BC2Srgb: return Format::BC2Unorm;
        case Format::BC3Unorm: return Format::BC3Srgb;
        case Format::BC3Srgb: return Format::BC3Unorm;
        case Format::BC7Unorm: return Format::BC7Srgb;
        case Format::BC7Srgb: return Format::BC7Unorm;
        default: return Format::Unknown;
    }
}

// RHI-064: FORMAT_VIEWS on a format with no twin, refused by every backend.
inline Message textureFormatViewsProblem(const TextureDesc& d) {
    if ((d.usage & TextureUsage_FormatViews) && srgbTwin(d.format) == Format::Unknown)
        return "RHI_TEXTURE_USAGE_FORMAT_VIEWS: the format has no sRGB or linear twin (RGBA8, BGRA8, BC1, BC2, BC3, BC7)";
    return {};
}

// RHI-064: what a view's texture was created as, and the view made concrete
// (its type, format and counts filled in).
struct ViewParent {
    TextureDimension dimension = TextureDimension::Tex2D;
    Format format = Format::Unknown;
    uint32_t usage = 0, mips = 1, layers = 1, samples = 1;  // a cube: 6 layers; a 3D texture: 1
};
struct ResolvedView {
    TextureViewType type = TextureViewType::Tex2D;
    Format format = Format::Unknown;
    uint32_t usage = TextureUsage_Sampled;
    uint32_t baseMip = 0, mipCount = 1, baseLayer = 0, layerCount = 1;
};
inline ViewParent viewParent(const TextureDesc& d) {
    return {d.dimension, d.format, d.usage, std::max(1u, d.mipLevels),
            d.dimension == TextureDimension::Cube    ? 6u
            : d.dimension == TextureDimension::Tex3D ? 1u
                                                     : std::max(1u, d.depthOrLayers),
            d.sampleCount};
}

// RHI-064 (DR-0026): what every backend refuses before making a view.
inline Message textureViewProblem(const ViewParent& p, const TextureViewDesc& d, ResolvedView& out) {
    const bool target = d.usage == TextureUsage_RenderTarget || d.usage == TextureUsage_DepthStencil;
    if (d.usage != TextureUsage_Sampled && d.usage != TextureUsage_Storage && !target)
        return "texture view: usage is one of SAMPLED, STORAGE, RENDER_TARGET or DEPTH_STENCIL";
    if (!(p.usage & d.usage)) return "texture view: the texture was not created with the view's usage";
    if (p.samples > 1) return "texture view: no views of a multisampled texture";
    if (d.baseMip >= p.mips) return "texture view: base_mip is past the texture's mips";
    const uint32_t mips = d.mipCount ? d.mipCount : p.mips - d.baseMip;
    if (mips > p.mips - d.baseMip) return "texture view: mip_count runs past the texture's mips";
    if (d.baseLayer >= p.layers) return "texture view: base_layer is past the texture's layers";
    const uint32_t layers = d.layerCount ? d.layerCount : p.layers - d.baseLayer;
    if (layers > p.layers - d.baseLayer) return "texture view: layer_count runs past the texture's layers";
    TextureViewType type = d.type;
    if (type == TextureViewType::Same)
        type = p.dimension == TextureDimension::Cube    ? TextureViewType::Cube
               : p.dimension == TextureDimension::Tex3D ? TextureViewType::Tex3D
               : p.layers > 1                           ? TextureViewType::Tex2DArray
                                                        : TextureViewType::Tex2D;
    switch (type) {
        case TextureViewType::Tex2D:
            // D3D12's 2D views name no layer: one layer of an array or a cube
            // is a 2D_ARRAY view of it, on every backend alike.
            if (p.dimension != TextureDimension::Tex2D || p.layers != 1)
                return "texture view: a 2D view is of a one-layer 2D texture; one layer of an array or cube is a 2D_ARRAY "
                       "view of that layer";
            break;
        case TextureViewType::Tex2DArray:
            if (p.dimension == TextureDimension::Tex3D) return "texture view: no 2D_ARRAY views of a 3D texture";
            break;
        case TextureViewType::Cube:
            if (p.dimension != TextureDimension::Cube) return "texture view: a CUBE view is of a cube texture";
            if (d.baseLayer != 0 || layers != 6) return "texture view: a CUBE view covers layers 0 to 5";
            break;
        case TextureViewType::Tex3D:
            if (p.dimension != TextureDimension::Tex3D) return "texture view: a 3D view is of a 3D texture";
            break;
        default: return "texture view: type is not a known view type";
    }
    const Format f = d.format == Format::Unknown ? p.format : d.format;
    if (f != p.format) {
        if (f != srgbTwin(p.format))
            return "texture view: format is the texture's or its sRGB or linear twin (RGBA8, BGRA8, BC1, BC2, BC3, BC7)";
        if (!(p.usage & TextureUsage_FormatViews))
            return "texture view: another format needs RHI_TEXTURE_USAGE_FORMAT_VIEWS on the texture";
    }
    if (target) {  // RHI-064 phase 2: an attachment
        if (mips != 1 || layers != 1) return "texture view: an attachment view is one mip and one layer";
        if (type != TextureViewType::Tex2D && type != TextureViewType::Tex2DArray)
            return "texture view: an attachment view is 2D or 2D_ARRAY (no 3D slices)";
        if (d.usage == TextureUsage_DepthStencil && f != p.format) return "texture view: a depth view has the texture's format";
    }
    if (d.usage == TextureUsage_Storage) {
        if (mips != 1) return "texture view: a STORAGE view is one mip";
        if (type == TextureViewType::Cube) return "texture view: no STORAGE cube views (a 2D_ARRAY of its faces)";
        if (formatInfo(f).flags & FormatFlag_Srgb) return "texture view: a STORAGE view is never sRGB";
    }
    out = {type, f, d.usage, d.baseMip, mips, d.baseLayer, layers};
    return {};
}

// RHI-013: what every backend refuses before creating a texture with samples.
inline Message textureSampleProblem(const TextureDesc& d, uint32_t support) {
    if (d.sampleCount == 1) return {};
    if (d.sampleCount != 2 && d.sampleCount != 4 && d.sampleCount != 8) return "sample_count: 1, 2, 4 or 8";
    if (d.dimension != TextureDimension::Tex2D || d.mipLevels != 1 || d.depthOrLayers != 1)
        return "sample_count: a multisampled texture is 2D, with one mip and one layer";
    if (!(d.usage & (TextureUsage_RenderTarget | TextureUsage_DepthStencil)) || (d.usage & TextureUsage_Storage))
        return "sample_count: a multisampled texture is a render target or depth texture, never storage";
    if (!(support & msaaSupportBit(d.sampleCount)))
        return "sample_count: this format does not support that many samples here (RHI_FORMAT_SUPPORT_MSAA_*)";
    return {};
}

// RHI-011: what every backend refuses before building a pipeline, so no
// field is ignored silently on a device that cannot honour it. The
// validation device reports the same cases first, in more words.
inline Message pipelineStateProblem(const GraphicsPipelineDesc& d, uint32_t features) {
    if (!d.mesh.code.empty() && d.topology != Topology::TriangleList)
        return "topology: a mesh pipeline's output is triangles; leave it at the default";
    if (d.fill == FillMode::Wireframe && !(features & uint32_t(Feature::Wireframe)))
        return "fill: wireframe needs Feature::Wireframe";
    if (d.conservative && !(features & uint32_t(Feature::ConservativeRaster)))
        return "conservative_raster needs Feature::ConservativeRaster";
    if (d.depthClamp && !(features & uint32_t(Feature::DepthClamp))) return "depth_clamp needs Feature::DepthClamp";
    if (d.stencil && !(formatInfo(d.depthFormat).flags & FormatFlag_Stencil))
        return "stencil_enable needs a depth format with stencil (D32FloatS8Uint)";
    if (d.sampleCount != 1 && d.sampleCount != 2 && d.sampleCount != 4 && d.sampleCount != 8)
        return "sample_count: 1, 2, 4 or 8";
    if (d.sampleMask != 0xFFFFFFFFu && !(features & uint32_t(Feature::SampleMask)))
        return "sample_mask needs Feature::SampleMask (Metal has no pipeline sample mask)";
    // RHI-069: a second source blends into colour target 0 alone.
    bool src1 = false;
    for (uint32_t i = 0; d.perTargetBlend && i < d.colorCount && i < 8; ++i) {
        const ColorTargetBlend& t = d.targets[i];
        for (BlendFactor f : {t.srcColor, t.dstColor, t.srcAlpha, t.dstAlpha})
            src1 = src1 || (t.enable && f >= BlendFactor::Src1Color);
    }
    if (src1 && !(features & uint32_t(Feature::DualSourceBlend)))
        return "a SRC1 blend factor needs Feature::DualSourceBlend";
    if (src1 && d.colorCount != 1) return "a SRC1 blend factor (dual-source blending) is for exactly one colour target";
    return {};
}

// RHI-019a (DR-0025): what every backend refuses before placing a resource
// in a caller's block. `req` is the resource's requirements on this device.
inline Message placementProblem(const MemoryBlockDesc& block, const MemoryRequirements& req, uint64_t offset,
                                MemoryKind memory, bool texture) {
    if (texture && block.memory != MemoryKind::DeviceLocal) return "placement: a texture needs a DeviceLocal block";
    if (!texture && block.memory != memory) return "placement: the buffer's memory kind is not its block's";
    if (req.alignment && offset % req.alignment)
        return "placement: block_offset is not a multiple of the requirements' alignment";
    if (offset > block.size || req.size > block.size - offset) return "placement: the resource runs past the block's end";
    if ((req.blockFlags & block.flags) != req.blockFlags)
        return "placement: the block lacks a flag the resource needs (RHI_MEMORY_BLOCK_MSAA for a multisampled texture)";
    return {};
}
inline Message memoryBlockProblem(const MemoryBlockDesc& d) {
    if (d.size == 0) return "memory block: size is zero";
    if (uint8_t(d.memory) > uint8_t(MemoryKind::Readback)) return "memory block: not a known memory kind";
    if (d.flags & ~uint32_t(MemoryBlockFlag_Msaa)) return "memory block: unknown flags";
    if ((d.flags & MemoryBlockFlag_Msaa) && d.memory != MemoryKind::DeviceLocal)
        return "memory block: RHI_MEMORY_BLOCK_MSAA needs DeviceLocal memory";
    return {};
}
inline constexpr Message kPlacedOnly = "placed_only: this device places every buffer and texture in a caller's memory block";

}  // namespace rhi::core
