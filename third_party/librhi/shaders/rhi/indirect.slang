// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// rhi/indirect.slang — the shader half of include/rhi/indirect.h.
//
// One root-constant block for every pipeline on every backend (DR-0014 §3):
// D3D12 root constants, Vulkan push constants, Metal's argument-table buffer.
// Word 0 is the draw ID the backend writes for each indirect draw; shaders
// read it here and nowhere else, so the per-backend delivery can change
// without touching a shader.
module rhi_indirect;

public static const uint kRootConstantWords = 16;

// Stored as uint4s: an HLSL constant buffer gives each element of a uint
// array its own 16-byte register, so `uint w[16]` would not be 16
// consecutive words on D3D12 (found on WARP: every shader read word 0's
// neighbours as zero). uint4 arrays are 16-byte strided on every target.
public struct RootConstants
{
    public uint4 words[kRootConstantWords / 4];  // word 0 is the draw ID
    // Words 16-17 belong to the Vulkan backend (design-api §4.6f). A Vulkan
    // indirect draw cannot set word 0 per draw, as D3D12's command signature
    // and Metal's indirect command buffer do, so the backend says where the
    // records are and rhi_drawId() reads its own record's drawId.
    //
    // D3D12 and Metal use the same two words for the draw's base vertex and
    // base instance (DR-0024): their backends give the API draw zero bases,
    // so SV_VertexID and SV_InstanceID arrive local, and rhi_vertexIndex()
    // and rhi_instanceIndex() add these.
    uint backend0;  // Vulkan: 0, or (records' buffer index + 1) | (record words << 24). Else: base vertex
    uint backend1;  // Vulkan: the first record's drawId, in 32-bit words. Else: base instance
};

// register(b0): Metal's argument-table buffer 0 (design-api §4.8). Vulkan
// ignores it (push constant); D3D12 maps it to the root constants.
[[vk::push_constant]]
public ConstantBuffer<RootConstants> rhi_root : register(b0);

// The stages that have a draw ID. Calling this from any other stage's entry
// point is a compile error on every target.
[require(vertex)]
[require(mesh)]
[require(amplification)]
void rhi_drawStagesOnly() {}

// Which draw of a multi-draw this is: SPIR-V's DrawIndex (core 1.1's
// shaderDrawParameters), 0 for a direct draw.
uint rhi_spirvDrawIndex()
{
    return spirv_asm { OpCapability DrawParameters; result:$$uint = OpLoad builtin(DrawIndex:uint); };
}

// Vulkan, inside an indirect draw: word `w` of this draw's record. Records
// are DrawIndexedIndirect (8 words) or DispatchMeshIndirect (4 words,
// rhi/indirect.h); the stride rides in the top byte of backend0.
uint rhi_spirvRecordWord(uint w)
{
    const uint buffer = (rhi_root.backend0 & 0xFFFFFF) - 1, stride = rhi_root.backend0 >> 24;
    RWStructuredBuffer<uint> records = DescriptorHandle<RWStructuredBuffer<uint>>(uint2(buffer, 0));
    return records[rhi_root.backend1 + rhi_spirvDrawIndex() * stride + w];
}

// The draw ID: the CPU draw's `drawId`, or the indirect record's. Vertex,
// mesh and task shaders only, on every backend: Vulkan has no draw index in
// a fragment shader, so a fragment shader that needs the ID receives it from
// the vertex shader (`nointerpolation`). Calling it from a fragment shader
// is a compile error rather than a Vulkan-only surprise.
public uint rhi_drawId()
{
    rhi_drawStagesOnly();
    __target_switch
    {
    case spirv:
        if (rhi_root.backend0 != 0)
            return rhi_spirvRecordWord(0);
        return rhi_root.words[0].x;
    default:
        return rhi_root.words[0].x;
    }
}

public uint rhi_userWord(uint i)
{
    uint w = i + 1;
    return rhi_root.words[w / 4][w % 4];
}

// The user words as one struct, from user word `first`: the shader side of
// CommandList::setUserConstants(value, first). T's fields are 32-bit (uint,
// int, float, or vectors of them), at most 15 - first words, the same struct
// on both sides; no index arithmetic to get wrong. The fields are packed, a
// word per component, with no padding (a float3 is three words; RHI-062,
// measured by gpu_test's testUserConstantLayout), and a bool is one word: on
// the CPU it is a uint32_t, never a C++ bool.
//   struct Push { uint target; float scale; uint count; };
//   let p = rhi_userConstants<Push>();
public struct RhiUserWords { public uint w[15]; }
public T rhi_userConstants<T>(uint first = 0)
{
    RhiUserWords u;
    [unroll] for (uint i = 0; i < 15; ++i)
        u.w[i] = i + first < 15 ? rhi_userWord(i + first) : 0;
    return reinterpret<T>(u);
}

// The vertex stage only: a vertex and instance index exist nowhere else.
[require(vertex)]
void rhi_vertexStageOnly() {}

int rhi_spirvBuiltinVertexIndex() { return spirv_asm { result:$$int = OpLoad builtin(VertexIndex:int); }; }
int rhi_spirvBuiltinBaseVertex()
{
    return spirv_asm { OpCapability DrawParameters; result:$$int = OpLoad builtin(BaseVertex:int); };
}
int rhi_spirvBuiltinInstanceIndex() { return spirv_asm { result:$$int = OpLoad builtin(InstanceIndex:int); }; }
int rhi_spirvBuiltinBaseInstance()
{
    return spirv_asm { OpCapability DrawParameters; result:$$int = OpLoad builtin(BaseInstance:int); };
}

// RHI-043 (DR-0024): the vertex index, the same on every backend, as in
// WebGPU: first_vertex + i for rhiCmdDraw, the index plus the record's
// vertex_offset for an indexed draw. Pass the entry point's SV_VertexID.
// Slang lowers SV_VertexID differently per target (with or without the
// base), so portable shaders read it only through here.
public uint rhi_vertexIndex(uint vertexId)
{
    rhi_vertexStageOnly();
    __target_switch
    {
    case spirv:
        // Local from the builtins themselves, whatever Slang's lowering; the
        // base from the record (indirect: the draw's own base vertex is the
        // record's reserved word) or the draw (direct).
        const int local = rhi_spirvBuiltinVertexIndex() - rhi_spirvBuiltinBaseVertex();
        const int base = rhi_root.backend0 != 0 ? int(rhi_spirvRecordWord(1)) : rhi_spirvBuiltinBaseVertex();
        return uint(local + base);
    default:
        return vertexId + rhi_root.backend0;  // the backend drew with base 0
    }
}

// The instance index: first_instance + i (0 + i for rhiCmdDraw). Pass the
// entry point's SV_InstanceID.
public uint rhi_instanceIndex(uint instanceId)
{
    rhi_vertexStageOnly();
    __target_switch
    {
    case spirv:
        const int local = rhi_spirvBuiltinInstanceIndex() - rhi_spirvBuiltinBaseInstance();
        const int base = rhi_root.backend0 != 0 ? int(rhi_spirvRecordWord(2)) : rhi_spirvBuiltinBaseInstance();
        return uint(local + base);
    default:
        return instanceId + rhi_root.backend1;
    }
}

// ---- indirect records, as a GPU culling or counting shader writes them ----
// The shader twins of rhi.h's records, field for field, with constructors
// that zero what must be zero (the reserved words D3D12 and Vulkan read as
// their own bases). Write whole records, never words by offset:
//   rhi_buffer<RhiDrawIndirect>(args)[0] = rhi_drawRecord(count * 6);
//   cl->drawIndirect(args, 0, 1);   // offset in bytes: record i at i * 32

public struct RhiDrawIndirect  // 32 bytes: rhiCmdDrawIndirect
{
    public uint drawId, firstVertex, firstInstance, vertexCount, instanceCount;
    public uint reserved0, reserved1, reserved2;
}
public struct RhiDrawIndexedIndirect  // 32 bytes: rhiCmdDrawIndexedIndirect(Count), indirect sets
{
    public uint drawId;
    public int vertexOffset;
    public uint firstInstance, indexCount, instanceCount, firstIndex;
    public uint reserved0, reserved1;
}
public struct RhiDispatchMeshIndirect  // 16 bytes: rhiCmdDrawMeshTasksIndirect(Count)
{
    public uint drawId, groupsX, groupsY, groupsZ;
}
public struct RhiDispatchIndirect  // 12 bytes: rhiCmdDispatchIndirect
{
    public uint groupsX, groupsY, groupsZ;
}

public RhiDrawIndirect rhi_drawRecord(uint vertexCount, uint instanceCount = 1, uint firstVertex = 0,
                                      uint firstInstance = 0, uint drawId = 0)
{
    RhiDrawIndirect r;
    r.drawId = drawId;
    r.firstVertex = firstVertex;
    r.firstInstance = firstInstance;
    r.vertexCount = vertexCount;
    r.instanceCount = instanceCount;
    r.reserved0 = 0;
    r.reserved1 = 0;
    r.reserved2 = 0;
    return r;
}
public RhiDrawIndexedIndirect rhi_drawIndexedRecord(uint indexCount, uint instanceCount = 1, uint firstIndex = 0,
                                                    int vertexOffset = 0, uint firstInstance = 0, uint drawId = 0)
{
    RhiDrawIndexedIndirect r;
    r.drawId = drawId;
    r.vertexOffset = vertexOffset;
    r.firstInstance = firstInstance;
    r.indexCount = indexCount;
    r.instanceCount = instanceCount;
    r.firstIndex = firstIndex;
    r.reserved0 = 0;
    r.reserved1 = 0;
    return r;
}
public RhiDispatchMeshIndirect rhi_meshRecord(uint groupsX, uint groupsY = 1, uint groupsZ = 1, uint drawId = 0)
{
    RhiDispatchMeshIndirect r;
    r.drawId = drawId;
    r.groupsX = groupsX;
    r.groupsY = groupsY;
    r.groupsZ = groupsZ;
    return r;
}
public RhiDispatchIndirect rhi_dispatchRecord(uint groupsX, uint groupsY = 1, uint groupsZ = 1)
{
    RhiDispatchIndirect r;
    r.groupsX = groupsX;
    r.groupsY = groupsY;
    r.groupsZ = groupsZ;
    return r;
}
