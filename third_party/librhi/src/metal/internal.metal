// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// internal.metal — the Metal backend's own kernels, compiled at build time and
// embedded as bytes (the RHI never compiles shaders at runtime; design-api.md
// §4.5).
//
// rhi_translate_draws: Metal has no count-buffer draw (open decision 9). One
// thread per DrawIndexedIndirect record encodes an indirect-command-buffer
// draw with its own root-constant block (word 0 = the record's drawId) and
// both heaps bound exactly as the fixed layout binds them (design-api.md §4.8).
// Thread 0 writes the execution range {base, min(count, maxDraws)}, so the
// count never goes back to the CPU.
#include <metal_stdlib>
using namespace metal;

struct DrawRecord {  // include/rhi/indirect.h, DrawIndexedIndirect
    uint drawId;
    int vertexOffset;
    uint firstInstance;
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    uint reserved[2];
};

struct Root {  // metal_device.mm, kMetalRootWords: 16 words, then the bases
    uint words[20];
};

struct TranslateParams {
    device const DrawRecord* records;
    device const uint* count;
    device const uint* indices;
    device Root* roots;  // one block per draw, written here
    device uint* range;  // MTLIndirectCommandBufferExecutionRange
    device uchar* resourceHeap;
    device uchar* samplerHeap;
    uint maxDraws;
    uint icbBase;
    Root root;  // the command list's root constants at the time of the draw
    uint primitive;  // RHI-011: the pipeline's primitive type (MTLPrimitiveType's values)
    uint mode;       // RHI-012: 0 uint32 indices, 1 uint16 indices, 2 not indexed (DrawIndirect records)
};

struct ICBHolder {
    command_buffer commands;
};

kernel void rhi_translate_draws(constant TranslateParams& p [[buffer(0)]],
                                device ICBHolder& icb [[buffer(1)]],
                                uint i [[thread_position_in_grid]]) {
    const uint n = min(*p.count, p.maxDraws);
    if (i == 0) {
        p.range[0] = p.icbBase;
        p.range[1] = n;
    }
    if (i >= n) return;  // outside the range; never executed

    const DrawRecord r = p.records[i];
    Root root = p.root;
    root.words[0] = r.drawId;
    // The bases go to the shader (DR-0024); the draw itself starts from 0, so
    // [[vertex_id]] and [[instance_id]] are local and rhi_vertexIndex() adds them.
    root.words[16] = uint(r.vertexOffset);
    root.words[17] = r.firstInstance;
    p.roots[i] = root;

    render_command cmd(icb.commands, p.icbBase + i);
    cmd.set_vertex_buffer(p.roots + i, 0);
    cmd.set_vertex_buffer(p.resourceHeap, 1);
    cmd.set_vertex_buffer(p.samplerHeap, 2);
    cmd.set_vertex_buffer(p.samplerHeap, 3);  // RHI-066: as comparison samplers
    cmd.set_fragment_buffer(p.roots + i, 0);
    cmd.set_fragment_buffer(p.resourceHeap, 1);
    cmd.set_fragment_buffer(p.samplerHeap, 2);
    cmd.set_fragment_buffer(p.samplerHeap, 3);  // RHI-066: as comparison samplers
    // RHI-012: DrawIndirect records have the same words, as vertex counts.
    if (p.mode == 2)
        cmd.draw_primitives(primitive_type(p.primitive), 0, r.indexCount, r.instanceCount, 0);
    else if (p.mode == 1)
        cmd.draw_indexed_primitives(primitive_type(p.primitive), r.indexCount,
                                    (device const ushort*)p.indices + r.firstIndex, r.instanceCount, 0, 0);
    else
        cmd.draw_indexed_primitives(primitive_type(p.primitive), r.indexCount, p.indices + r.firstIndex,
                                    r.instanceCount, 0, 0);
}

// rhi_translate_mesh_draws: the same for mesh draws (DispatchMeshIndirect
// records, include/rhi/indirect.h): one indirect-command-buffer mesh draw per
// record, its own root block, the heaps bound for the object, mesh and
// fragment stages, and the pipeline's threadgroup sizes, which Metal takes at
// every mesh draw.
struct MeshRecord {
    uint drawId;
    uint groupsX, groupsY, groupsZ;
};

struct MeshTranslateParams {
    device const MeshRecord* records;
    device const uint* count;
    device Root* roots;
    device uint* range;
    device uchar* resourceHeap;
    device uchar* samplerHeap;
    uint maxDraws;
    uint icbBase;
    uint objectThreads[3];
    uint meshThreads[3];
    Root root;
};

kernel void rhi_translate_mesh_draws(constant MeshTranslateParams& p [[buffer(0)]],
                                     device ICBHolder& icb [[buffer(1)]],
                                     uint i [[thread_position_in_grid]]) {
    const uint n = min(*p.count, p.maxDraws);
    if (i == 0) {
        p.range[0] = p.icbBase;
        p.range[1] = n;
    }
    if (i >= n) return;

    const MeshRecord r = p.records[i];
    Root root = p.root;
    root.words[0] = r.drawId;
    p.roots[i] = root;

    render_command cmd(icb.commands, p.icbBase + i);
    cmd.set_object_buffer(p.roots + i, 0);
    cmd.set_object_buffer(p.resourceHeap, 1);
    cmd.set_object_buffer(p.samplerHeap, 2);
    cmd.set_object_buffer(p.samplerHeap, 3);  // RHI-066: as comparison samplers
    cmd.set_mesh_buffer(p.roots + i, 0);
    cmd.set_mesh_buffer(p.resourceHeap, 1);
    cmd.set_mesh_buffer(p.samplerHeap, 2);
    cmd.set_mesh_buffer(p.samplerHeap, 3);  // RHI-066: as comparison samplers
    cmd.set_fragment_buffer(p.roots + i, 0);
    cmd.set_fragment_buffer(p.resourceHeap, 1);
    cmd.set_fragment_buffer(p.samplerHeap, 2);
    cmd.set_fragment_buffer(p.samplerHeap, 3);  // RHI-066: as comparison samplers
    cmd.draw_mesh_threadgroups(uint3(r.groupsX, r.groupsY, r.groupsZ),
                               uint3(p.objectThreads[0], p.objectThreads[1], p.objectThreads[2]),
                               uint3(p.meshThreads[0], p.meshThreads[1], p.meshThreads[2]));
}

// RHI-065: rhiCmdClearAttachment, which Metal has no command for: one
// triangle over the viewport (set to the rectangle), at the clear depth,
// writing the clear colour to the one target the pipeline enables (function
// constant rhi_clear_target, 0-7) and nothing else. A depth clear's pipeline
// has no fragment function: the depth is the triangle's.
struct ClearParams {
    float4 color;
    float depth;
};
struct ClearVertex {
    float4 position [[position]];
};
vertex ClearVertex rhi_clear_vs(uint vid [[vertex_id]], constant ClearParams& p [[buffer(0)]]) {
    const float2 uv = float2((vid << 1) & 2, vid & 2);
    return {float4(uv * 2.0f - 1.0f, p.depth, 1.0f)};
}
constant int rhi_clear_target [[function_constant(0)]];
constant bool rhi_clear_0 = rhi_clear_target == 0, rhi_clear_1 = rhi_clear_target == 1,
              rhi_clear_2 = rhi_clear_target == 2, rhi_clear_3 = rhi_clear_target == 3,
              rhi_clear_4 = rhi_clear_target == 4, rhi_clear_5 = rhi_clear_target == 5,
              rhi_clear_6 = rhi_clear_target == 6, rhi_clear_7 = rhi_clear_target == 7;
struct ClearColour {
    float4 c0 [[color(0), function_constant(rhi_clear_0)]];
    float4 c1 [[color(1), function_constant(rhi_clear_1)]];
    float4 c2 [[color(2), function_constant(rhi_clear_2)]];
    float4 c3 [[color(3), function_constant(rhi_clear_3)]];
    float4 c4 [[color(4), function_constant(rhi_clear_4)]];
    float4 c5 [[color(5), function_constant(rhi_clear_5)]];
    float4 c6 [[color(6), function_constant(rhi_clear_6)]];
    float4 c7 [[color(7), function_constant(rhi_clear_7)]];
};
fragment ClearColour rhi_clear_fs(constant ClearParams& p [[buffer(0)]]) {
    ClearColour o;
    if (rhi_clear_0) o.c0 = p.color;
    if (rhi_clear_1) o.c1 = p.color;
    if (rhi_clear_2) o.c2 = p.color;
    if (rhi_clear_3) o.c3 = p.color;
    if (rhi_clear_4) o.c4 = p.color;
    if (rhi_clear_5) o.c5 = p.color;
    if (rhi_clear_6) o.c6 = p.color;
    if (rhi_clear_7) o.c7 = p.color;
    return o;
}
