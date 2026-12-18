// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// rhi/sync.h — barriers and layout transitions (RHI-035, DR-0019).
//
// Two separate things, as every backend can implement them exactly:
//   Barrier     producer stages to consumer stages, plus the access classes
//               to make visible. Global by default (Vulkan VkMemoryBarrier2,
//               a D3D12 global barrier, a Metal stage barrier); naming one
//               buffer or texture narrows it on Vulkan and D3D12, a
//               precision tool, never needed for correctness.
//   Transition  a texture (or a range of it) into a new layout. The RHI tracks
//               the old one and derives the synchronisation from the two
//               layouts (layoutSync), on every backend: Metal has no layouts
//               but still orders the work.
//
// The engine renderer never calls these; rhi-graph derives them (axiom 4,
// re-scoped by DR-0014 §4). They exist for compute-only consumers.
#pragma once

#include <cstdint>

#include "core/types.h"

namespace rhi::core {

enum Stage : uint32_t {
    Stage_None = 0,
    Stage_Copy = 1u << 0,
    Stage_Compute = 1u << 1,
    Stage_Indirect = 1u << 2,  // reading indirect args / counts
    Stage_Vertex = 1u << 3,    // vertex, amplification and mesh
    Stage_Fragment = 1u << 4,
    Stage_DepthStencil = 1u << 5,
    Stage_ColorOutput = 1u << 6,
    Stage_AccelBuild = 1u << 7,
    Stage_All = 0xFFFFFFFFu,
};

enum Access : uint32_t {
    Access_None = 0,
    Access_ShaderRead = 1u << 0,
    Access_ShaderWrite = 1u << 1,
    Access_IndirectRead = 1u << 2,
    Access_CopyRead = 1u << 3,
    Access_CopyWrite = 1u << 4,
    Access_ColorWrite = 1u << 5,
    Access_DepthRead = 1u << 6,
    Access_DepthWrite = 1u << 7,
    Access_HostRead = 1u << 8,
    Access_AccelRead = 1u << 9,   // RHI-022: a build reading a BLAS (into a TLAS) or the source of an update
    Access_AccelWrite = 1u << 10, // RHI-022: a build writing its structure
};

enum class Layout : uint8_t {
    Undefined,  // contents may be discarded
    General,    // storage / UAV access
    ShaderRead,
    ColorTarget,
    DepthTarget,
    CopySrc,
    CopyDst,
    Present,
    Common,  // every queue's copies and sampling; the copy queue's only layout (rhi.h)
};
// RHI-061: a value inside Layout. Each backend's conversion of any other
// value is UNDEFINED (contents discarded), so one is refused where it enters.
inline constexpr bool validLayout(Layout l) { return uint8_t(l) <= uint8_t(Layout::Common); }

// A global (memory) barrier when both handles are invalid; otherwise scoped to
// one buffer or one texture. No layout: layouts change through Transition.
struct Barrier {
    uint32_t srcStages = Stage_None, dstStages = Stage_None;
    uint32_t srcAccess = Access_None, dstAccess = Access_None;
    BufferHandle buffer{};
    TextureHandle texture{};
    // Textures only: a subresource range (RHI-005). A count of 0 means "to the
    // end", so a zeroed barrier covers the whole texture. Metal ignores the
    // range (its barriers are stage-only); D3D12 and Vulkan use it.
    uint32_t baseMip = 0, mipCount = 0;
    uint32_t baseLayer = 0, layerCount = 0;
    // RHI-044: the C caller left the struct's reserved words non-zero. The
    // validation device reports it; the backends ignore it.
    bool reservedNonZero = false;
    // RHI-019b: `buffer` or `texture` takes over the memory it shares with
    // other placed resources (RHI_BARRIER_ALIASING, rhi.h).
    bool aliasing = false;
};

// A texture's subresources into `layout`, after everything earlier in the
// list that used them and before everything later. The old layout is the
// list's to know (RHI-041): every list starts with each texture at its home
// layout and ends with it back there, unless the transition says `keep`.
struct Transition {
    TextureHandle texture{};
    Layout layout = Layout::Undefined;
    uint32_t baseMip = 0, mipCount = 0;      // 0 count: to the end
    uint32_t baseLayer = 0, layerCount = 0;
    // The old contents are not needed (a pass that clears, a full overwrite):
    // the transition still waits for the earlier work but may discard, which
    // saves a load on tile GPUs and initialises placed targets on D3D12.
    bool discard = false;
    // RHI-041 (DR-0022). The layout the texture is in before this transition,
    // stated by a caller that knows (a render graph); Undefined means "the
    // list's own tracking" (from the texture's home at the list's start).
    // Trusted as given; the validation device checks it.
    Layout from = Layout::Undefined;
    // Leave the texture in this layout when the list ends, instead of
    // returning it home. The next list to touch it must state `from`.
    bool keep = false;
    bool reservedNonZero = false;  // RHI-044: see Barrier
};

// What a layout implies: the stages and accesses of the work that uses a
// texture in it. A transition waits for the old layout's work and blocks the
// new layout's, so callers never write stage masks for textures.
struct LayoutSync {
    uint32_t stages, access;
};
inline constexpr uint32_t Stage_Shaders = Stage_Compute | Stage_Vertex | Stage_Fragment;
inline LayoutSync layoutSync(Layout l) {
    switch (l) {
        case Layout::Undefined: return {Stage_None, Access_None};
        case Layout::General: return {Stage_Shaders, Access_ShaderRead | Access_ShaderWrite};
        case Layout::ShaderRead: return {Stage_Shaders, Access_ShaderRead};
        case Layout::ColorTarget: return {Stage_ColorOutput, Access_ColorWrite};
        case Layout::DepthTarget: return {Stage_DepthStencil, Access_DepthRead | Access_DepthWrite};
        case Layout::CopySrc: return {Stage_Copy, Access_CopyRead};
        case Layout::CopyDst: return {Stage_Copy, Access_CopyWrite};
        case Layout::Present: return {Stage_None, Access_None};
        case Layout::Common:
            return {Stage_Copy | Stage_Shaders, Access_CopyRead | Access_CopyWrite | Access_ShaderRead};
    }
    return {Stage_None, Access_None};
}

}  // namespace rhi::core
