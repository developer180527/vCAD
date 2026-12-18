// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// rhi/indirect.h — the indirect draw-ID convention (DR-0014 §3, open
// decision 9).
//
// Every indirect draw record carries a 32-bit drawId, and every backend
// delivers it to the shader in root-constant word 0:
//   D3D12   a D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT argument ahead of the draw
//           in the command signature, writing `drawId` into root constant 0;
//   Vulkan  the same record layout, stride sizeof(DrawIndexedIndirect),
//           read from the record's second word; an indirect draw cannot set
//           a push constant per draw, so push-constant words 16-17 locate
//           the records and the vertex shader reads its own record's drawId
//           at its draw index (design-api §4.6f);
//   Metal   encoded into the indirect command buffer per command.
// Shaders read it through rhi_drawId() in shaders/rhi/indirect.slang, in
// vertex, mesh and task shaders only (a fragment shader that needs it gets
// it from the vertex shader; calling it there does not compile). The
// layout below is what a GPU culling shader writes, so it is frozen by the
// static_asserts and must not change without changing that shader.
#pragma once

#include <cstddef>
#include <cstdint>

namespace rhi::core {

// Root/push constants available to every pipeline: one fixed block, nothing
// per pipeline. Word 0 is the draw ID; words 1.. are the caller's.
inline constexpr uint32_t kRootConstantWords = 16;
inline constexpr uint32_t kRootConstantBytes = kRootConstantWords * 4;
inline constexpr uint32_t kDrawIdRootWord = 0;

// RHI-043 (DR-0024): the shader's vertex index is the index plus
// vertexOffset, its instance index firstInstance plus the instance, on every
// backend (rhi_vertexIndex / rhi_instanceIndex). D3D12's SV_VertexID and
// SV_InstanceID leave the bases out, and its command signature can set root
// constants only from a prefix of the record, ahead of the draw: so drawId,
// vertexOffset and firstInstance come first (root words 0, 16 and 17), then
// the draw. `reserved` is where D3D12 and Vulkan read their own base vertex
// and base instance, which librhi does not use: write 0.
struct DrawIndexedIndirect {
    uint32_t drawId;
    int32_t vertexOffset;
    uint32_t firstInstance;
    uint32_t indexCount;
    uint32_t instanceCount;
    uint32_t firstIndex;
    uint32_t reserved[2];
};

// Root words 16-17, after the caller's block: each backend's own. Vulkan:
// where the indirect records are (design-api §4.6f). D3D12 and Metal: the
// draw's base vertex and base instance (DR-0024).
inline constexpr uint32_t kBackendRootWord = kRootConstantWords;
inline constexpr uint32_t kRootBlockWords = kRootConstantWords + 2;

// RHI-012: a non-indexed indirect draw, laid out as DrawIndexedIndirect so
// the same prefix reaches the same root words (and Vulkan's shader reads the
// bases at the same record words): drawId, firstVertex, firstInstance, then
// D3D12's and Vulkan's own draw (counts, and zero bases from `reserved`).
struct DrawIndirect {
    uint32_t drawId;
    uint32_t firstVertex;
    uint32_t firstInstance;
    uint32_t vertexCount;
    uint32_t instanceCount;
    uint32_t reserved[3];
};

struct DispatchIndirect {
    uint32_t groupsX, groupsY, groupsZ;
};

// Mesh draws (drawMeshTasksIndirectCount): drawId first, as above.
struct DispatchMeshIndirect {
    uint32_t drawId;
    uint32_t groupsX, groupsY, groupsZ;
};

static_assert(sizeof(DrawIndexedIndirect) == 32);
static_assert(offsetof(DrawIndexedIndirect, drawId) == 0);
static_assert(offsetof(DrawIndexedIndirect, vertexOffset) == 4);
static_assert(offsetof(DrawIndexedIndirect, firstInstance) == 8);
static_assert(offsetof(DrawIndexedIndirect, indexCount) == 12);
static_assert(offsetof(DrawIndexedIndirect, reserved) == 24);
static_assert(sizeof(DrawIndirect) == 32);
static_assert(offsetof(DrawIndirect, firstVertex) == 4);
static_assert(offsetof(DrawIndirect, firstInstance) == 8);
static_assert(offsetof(DrawIndirect, vertexCount) == 12);
static_assert(offsetof(DrawIndirect, reserved) == 20);
static_assert(sizeof(DispatchIndirect) == 12);
static_assert(sizeof(DispatchMeshIndirect) == 16);

}  // namespace rhi::core
