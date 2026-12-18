// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// rhi/raytracing.slang — RHI-022: inline ray queries against a TLAS reached by
// its handle's index, like any bindless resource (rhi.bindless):
//
//   let tlas = rhi_tlas(rhi_userWord(0));
//   RayQuery<RAY_FLAG_FORCE_OPAQUE> q;
//   q.TraceRayInline(tlas, RAY_FLAG_NONE, 0xFF, ray);
//   q.Proceed();
//
// Available where the device reports RHI_FEATURE_RAY_QUERY.
module rhi_raytracing;
import rhi.bindless;

// Slang 2026.19 emits RayDesc in Metal code without declaring it (its own
// RayDesc constructor uses the type); the declaration is supplied here, for
// Metal only. Remove once Slang declares it. The fields are passed to Metal's
// ray one by one, so this layout is never copied as a whole.
void rhi_metalRayDesc()
{
    __target_switch
    {
    case metal: __requirePrelude("struct RayDesc { float3 Origin; float TMin; float3 Direction; float TMax; };");
    default: ;
    }
}

// The TLAS whose RhiAccelStruct index is `index`. Metal and D3D12 keep the
// structure itself in the heap slot. Vulkan reaches a TLAS from its device
// address (Slang lowers the handle with OpConvertUToAccelerationStructureKHR),
// so there the slot is a small buffer holding that address.
public RaytracingAccelerationStructure rhi_tlas(uint index)
{
    rhi_metalRayDesc();
    __target_switch
    {
    case spirv:
        return DescriptorHandle<RaytracingAccelerationStructure>(rhi_buffer<uint2>(index)[0]);
    default:
        return rhi_resource<RaytracingAccelerationStructure>(index);
    }
}
