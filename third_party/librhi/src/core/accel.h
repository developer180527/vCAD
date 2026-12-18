// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// accel.h — RHI-022: acceleration structures for inline ray queries.
//
// A BLAS holds triangle geometry; a TLAS holds instances of BLASes, and its
// handle's index is its shader index (rhi.raytracing's rhi_tlas). Sizes come
// first (accelStructSizes), the caller creates the structure at that size and
// gives the build a scratch buffer: a build allocates nothing.
#pragma once

#include <cstdint>
#include <span>

#include "core/types.h"

namespace rhi::core {

using AccelStructHandle = Handle<struct AccelStructTag>;

enum class AccelType : uint8_t { Bottom, Top };
inline constexpr bool validAccelType(AccelType t) { return uint8_t(t) <= uint8_t(AccelType::Top); }

enum AccelBuildFlags : uint32_t {
    AccelBuild_PreferFastTrace = 1u << 0,
    AccelBuild_PreferFastBuild = 1u << 1,
    AccelBuild_AllowUpdate = 1u << 2,
    AccelBuild_AllowCompaction = 1u << 3,
};

// One triangle geometry of a BLAS: float3 positions, optional indices.
struct AccelTriangles {
    BufferHandle vertices;
    uint64_t vertexOffset = 0;
    uint32_t vertexStride = 12;
    uint32_t vertexCount = 0;
    BufferHandle indices;  // none: non-indexed, vertexCount / 3 triangles
    uint64_t indexOffset = 0;
    bool index16 = false;  // 16-bit indices (else 32-bit)
    uint32_t indexCount = 0;
    bool opaque = true;
};

struct AccelBuildInputs {
    AccelType type = AccelType::Bottom;
    uint32_t flags = AccelBuild_PreferFastTrace;
    std::span<const AccelTriangles> geometries;  // Bottom
    BufferHandle instances;                      // Top: records (writeAccelInstances, rhi_accelInstance)
    uint64_t instanceOffset = 0;
    uint32_t instanceCount = 0;
};

struct AccelSizes {
    uint64_t size = 0, buildScratch = 0, updateScratch = 0;
};

struct AccelStructDesc {
    AccelType type = AccelType::Bottom;
    uint64_t size = 0;  // from accelStructSizes
    const char* debugName = nullptr;
};

struct AccelBuildDesc {
    AccelStructHandle dst;
    AccelStructHandle src;  // valid: an update (refit) of src into dst (they may be the same)
    BufferHandle scratch;
    uint64_t scratchOffset = 0;
    AccelBuildInputs inputs;
};

// An instance of a BLAS in a TLAS, as the caller gives it; written into
// each backend's own record layout by writeAccelInstances.
struct AccelInstance {
    float transform[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};  // row-major 3x4
    uint32_t id = 0;     // 24 bits: CommittedInstanceID() in shaders
    uint32_t mask = 0xFF;
    bool opaque = true;
    bool cullDisable = false;
    AccelStructHandle blas;
};

}  // namespace rhi::core
