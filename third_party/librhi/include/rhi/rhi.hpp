// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// rhi.hpp — the C++ wrapper over the C ABI (include/rhi/rhi.h).
//
// Header-only and built ONLY on rhi.h, so it costs no ABI of its own: it
// compiles into the caller, against whichever librhi binary is linked.
// Device and CommandList are the C objects themselves viewed as
// C++ classes (no allocation, no extra indirection). Every descriptor's
// default is the C struct's zero, so a default C++ description and a zeroed C
// one give the same result (tests/wrapper_defaults_test.cpp checks it).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <iterator>
#include <memory>
#include <new>
#include <span>
#include <type_traits>
#include <string>
#include <string_view>
#include <vector>

#include "rhi/rhi.h"

namespace rhi {

// ---- basic types ---------------------------------------------------------------

enum class Backend : uint32_t { Auto = RHI_BACKEND_AUTO, Null = RHI_BACKEND_NULL, D3D12 = RHI_BACKEND_D3D12, Vulkan = RHI_BACKEND_VULKAN, Metal = RHI_BACKEND_METAL };

inline std::string_view backendName(Backend b) {
    switch (b) {
        case Backend::Auto: return "Auto";
        case Backend::Null: return "Null";
        case Backend::D3D12: return "D3D12";
        case Backend::Vulkan: return "Vulkan 1.3";
        case Backend::Metal: return "Metal 4";
    }
    return "?";
}

enum class ErrorCode : uint32_t {
    BackendNotBuilt = RHI_ERROR_BACKEND_NOT_BUILT,
    MissingCapability = RHI_ERROR_MISSING_CAPABILITY,
    OutOfDescriptors = RHI_ERROR_OUT_OF_DESCRIPTORS,
    OutOfMemory = RHI_ERROR_OUT_OF_MEMORY,
    InvalidArgument = RHI_ERROR_INVALID_ARGUMENT,
    StaleHandle = RHI_ERROR_STALE_HANDLE,
    AbiMismatch = RHI_ERROR_ABI_MISMATCH,
    DeviceLost = RHI_ERROR_DEVICE_LOST,
    SurfaceLost = RHI_ERROR_SURFACE_LOST,
    NotReady = RHI_ERROR_NOT_READY,  // RHI-058
};

struct Error {
    ErrorCode code;
    std::string_view message;  // static storage
};

template <class T>
using Result = std::expected<T, Error>;

inline std::unexpected<Error> lastError(RhiResult r) {
    return std::unexpected(Error{ErrorCode(r), rhiGetLastErrorMessage()});
}

// RHI-062: a C object, owned by its C++ object. Without the memory for that,
// the C object is destroyed and the creation fails as out of memory.
template <class T, class C>
Result<std::unique_ptr<T>> own(C* c, void (*destroy)(C*)) {
    std::unique_ptr<T> p(new (std::nothrow) T(c));
    if (!p) {
        destroy(c);
        return std::unexpected(Error{ErrorCode::OutOfMemory, "out of memory: the C++ object for a librhi object"});
    }
    return p;
}

// Handles: zero means "none" (rhi.h); `index` is the bindless index.
template <class C>
struct Handle {
    uint32_t index = 0;
    uint32_t generation = 0;
    constexpr bool valid() const { return generation != 0; }
    friend constexpr bool operator==(Handle, Handle) = default;
    C c() const { return {index, generation}; }
    static Handle from(C h) { return {h.index, h.generation}; }
};
using BufferHandle = Handle<RhiBuffer>;
using TextureHandle = Handle<RhiTexture>;
using SamplerHandle = Handle<RhiSampler>;
using PipelineHandle = Handle<RhiPipeline>;
using TimestampHeapHandle = Handle<RhiTimestampHeap>;
using QueryHeapHandle = Handle<RhiQueryHeap>;  // RHI-020
using AccelStructHandle = Handle<RhiAccelStruct>;  // RHI-022: a TLAS's index is its shader index
// RHI-015; ABI 0.36: a box of one mip. Zero width, height or depth reach the
// edge; zero layerCount is one (rhi.h, RhiTextureRegion).
struct TextureRegion {
    uint32_t mip = 0, layer = 0;
    uint32_t x = 0, y = 0;
    uint32_t width = 0, height = 0;
    uint32_t z = 0, depth = 0, layerCount = 0;
    RhiTextureRegion c() const { return {sizeof(RhiTextureRegion), mip, layer, x, y, width, height, z, depth, layerCount}; }
};
using MemoryBlockHandle = Handle<RhiMemoryBlock>;  // RHI-019a

enum class QueueType : uint32_t { Graphics = RHI_QUEUE_GRAPHICS, Compute = RHI_QUEUE_COMPUTE, Copy = RHI_QUEUE_COPY };
using TimelineValue = RhiTimelineValue;

// A GPU-side wait on another queue's timeline (RHI-004).
struct QueueWait {
    QueueType queue = QueueType::Graphics;
    TimelineValue value = 0;
};

enum class Feature : uint32_t {
    MeshShaders = RHI_FEATURE_MESH_SHADERS,
    RayQuery = RHI_FEATURE_RAY_QUERY,
    Atomic64 = RHI_FEATURE_ATOMIC64,
    WaveOps = RHI_FEATURE_WAVE_OPS,
    WorkGraphs = RHI_FEATURE_WORK_GRAPHS,
    BufferPointers = RHI_FEATURE_BUFFER_POINTERS,
    Timestamps = RHI_FEATURE_TIMESTAMPS,
    SpecializationConstants = RHI_FEATURE_SPECIALIZATION_CONSTANTS,
    SubgroupSizeControl = RHI_FEATURE_SUBGROUP_SIZE_CONTROL,
    ExternalMemory = RHI_FEATURE_EXTERNAL_MEMORY,
    ExternalTimeline = RHI_FEATURE_EXTERNAL_TIMELINE,
    UnifiedLayouts = RHI_FEATURE_UNIFIED_LAYOUTS,
    Wireframe = RHI_FEATURE_WIREFRAME,                    // RHI-011
    ConservativeRaster = RHI_FEATURE_CONSERVATIVE_RASTER,
    DepthClamp = RHI_FEATURE_DEPTH_CLAMP,
    SampleMask = RHI_FEATURE_SAMPLE_MASK,  // RHI-013
    PipelineStatistics = RHI_FEATURE_PIPELINE_STATISTICS,  // RHI-020
    CrashEvidence = RHI_FEATURE_CRASH_EVIDENCE,            // RHI-017
    SamplerReduction = RHI_FEATURE_SAMPLER_REDUCTION,      // RHI-066
    DepthResolve = RHI_FEATURE_DEPTH_RESOLVE,              // RHI-068
    DualSourceBlend = RHI_FEATURE_DUAL_SOURCE_BLEND,       // RHI-069
    ShaderFloat64 = RHI_FEATURE_SHADER_FLOAT64,            // RHI-070
};

struct Capabilities {
    uint32_t features = 0;
    uint32_t maxResourceDescriptors = 0, maxSamplerDescriptors = 0;
    bool unifiedMemory = false;
    uint64_t maxStorageBufferRange = 0;  // bytes of one buffer reachable through the heap
    uint32_t minSubgroupSize = 0, maxSubgroupSize = 0;  // RHI-039
    uint32_t maxSharedMemoryBytes = 0;
    bool hostCoherent = true;  // flushBuffer / invalidateBuffer are no-ops
    uint64_t minBufferGranularity = 0;  // RHI-040: what a buffer of its own is aligned to
    uint32_t accelInstanceBytes = 0;    // RHI-022: one TLAS instance record (0 without RayQuery)
    bool has(Feature f) const { return (features & uint32_t(f)) != 0; }
};

enum class MemoryKind : uint32_t { DeviceLocal = RHI_MEMORY_DEVICE_LOCAL, Upload = RHI_MEMORY_UPLOAD, Readback = RHI_MEMORY_READBACK };
// RHI-040: the one queue that writes a buffer; any queue may read it.
enum class BufferWriter : uint32_t {
    Graphics = RHI_BUFFER_WRITER_GRAPHICS,
    Compute = RHI_BUFFER_WRITER_COMPUTE,
    Copy = RHI_BUFFER_WRITER_COPY,
    Any = RHI_BUFFER_WRITER_ANY,
};

inline constexpr uint32_t BufferUsage_Storage = RHI_BUFFER_USAGE_STORAGE, BufferUsage_Indirect = RHI_BUFFER_USAGE_INDIRECT,
                          BufferUsage_Index = RHI_BUFFER_USAGE_INDEX, BufferUsage_CopySrc = RHI_BUFFER_USAGE_COPY_SRC,
                          BufferUsage_CopyDst = RHI_BUFFER_USAGE_COPY_DST,
                          BufferUsage_AccelStructure = RHI_BUFFER_USAGE_ACCEL_STRUCTURE;
inline constexpr uint32_t TextureUsage_Sampled = RHI_TEXTURE_USAGE_SAMPLED, TextureUsage_Storage = RHI_TEXTURE_USAGE_STORAGE,
                          TextureUsage_RenderTarget = RHI_TEXTURE_USAGE_RENDER_TARGET,
                          TextureUsage_DepthStencil = RHI_TEXTURE_USAGE_DEPTH_STENCIL,
                          TextureUsage_CopyDst = RHI_TEXTURE_USAGE_COPY_DST,
                          TextureUsage_FormatViews = RHI_TEXTURE_USAGE_FORMAT_VIEWS;  // RHI-064

enum class Format : uint32_t {
    Unknown = RHI_FORMAT_UNKNOWN,
    RGBA8Unorm = RHI_FORMAT_RGBA8_UNORM,
    RGBA8Srgb = RHI_FORMAT_RGBA8_SRGB,
    BGRA8Unorm = RHI_FORMAT_BGRA8_UNORM,
    BGRA8Srgb = RHI_FORMAT_BGRA8_SRGB,
    RGBA16Float = RHI_FORMAT_RGBA16_FLOAT,
    RGBA32Float = RHI_FORMAT_RGBA32_FLOAT,
    R32Uint = RHI_FORMAT_R32_UINT,
    R32Float = RHI_FORMAT_R32_FLOAT,
    RG32Uint = RHI_FORMAT_RG32_UINT,
    D32Float = RHI_FORMAT_D32_FLOAT,
    BC7Unorm = RHI_FORMAT_BC7_UNORM,
    BC7Srgb = RHI_FORMAT_BC7_SRGB,
    BC1Unorm = RHI_FORMAT_BC1_UNORM,
    BC1Srgb = RHI_FORMAT_BC1_SRGB,
    BC2Unorm = RHI_FORMAT_BC2_UNORM,
    BC2Srgb = RHI_FORMAT_BC2_SRGB,
    BC3Unorm = RHI_FORMAT_BC3_UNORM,
    BC3Srgb = RHI_FORMAT_BC3_SRGB,
    BC4Unorm = RHI_FORMAT_BC4_UNORM,
    BC4Snorm = RHI_FORMAT_BC4_SNORM,
    BC5Unorm = RHI_FORMAT_BC5_UNORM,
    BC5Snorm = RHI_FORMAT_BC5_SNORM,
    R8Unorm = RHI_FORMAT_R8_UNORM,
    RG8Unorm = RHI_FORMAT_RG8_UNORM,
    R16Float = RHI_FORMAT_R16_FLOAT,
    RG16Float = RHI_FORMAT_RG16_FLOAT,
    D24UnormS8Uint = RHI_FORMAT_D24_UNORM_S8_UINT,
    D32FloatS8Uint = RHI_FORMAT_D32_FLOAT_S8_UINT,
    R64Uint = RHI_FORMAT_R64_UINT,  // 64-bit storage atomics (Feature::Atomic64)
    // ABI 0.33 (RHI-014)
    R8Uint = RHI_FORMAT_R8_UINT,
    R16Uint = RHI_FORMAT_R16_UINT,
    R16Unorm = RHI_FORMAT_R16_UNORM,
    RG16Unorm = RHI_FORMAT_RG16_UNORM,
    RGBA16Unorm = RHI_FORMAT_RGBA16_UNORM,
    RG32Float = RHI_FORMAT_RG32_FLOAT,
    RGB10A2Unorm = RHI_FORMAT_RGB10A2_UNORM,
    RG11B10Float = RHI_FORMAT_RG11B10_FLOAT,
    D16Unorm = RHI_FORMAT_D16_UNORM,
    BC6HUfloat = RHI_FORMAT_BC6H_UFLOAT,
    BC6HSfloat = RHI_FORMAT_BC6H_SFLOAT,
    R8Snorm = RHI_FORMAT_R8_SNORM,  // RHI-067
    RG8Snorm = RHI_FORMAT_RG8_SNORM,  // RHI-067
    RGBA8Snorm = RHI_FORMAT_RGBA8_SNORM,  // RHI-067
    R16Snorm = RHI_FORMAT_R16_SNORM,  // RHI-067
    RG16Snorm = RHI_FORMAT_RG16_SNORM,  // RHI-067
    RGBA16Snorm = RHI_FORMAT_RGBA16_SNORM,  // RHI-067
    R8Sint = RHI_FORMAT_R8_SINT,  // RHI-067
    RG8Uint = RHI_FORMAT_RG8_UINT,  // RHI-067
    RG8Sint = RHI_FORMAT_RG8_SINT,  // RHI-067
    RGBA8Uint = RHI_FORMAT_RGBA8_UINT,  // RHI-067
    RGBA8Sint = RHI_FORMAT_RGBA8_SINT,  // RHI-067
    R16Sint = RHI_FORMAT_R16_SINT,  // RHI-067
    RG16Uint = RHI_FORMAT_RG16_UINT,  // RHI-067
    RG16Sint = RHI_FORMAT_RG16_SINT,  // RHI-067
    RGBA16Uint = RHI_FORMAT_RGBA16_UINT,  // RHI-067
    RGBA16Sint = RHI_FORMAT_RGBA16_SINT,  // RHI-067
    R32Sint = RHI_FORMAT_R32_SINT,  // RHI-067
    RG32Sint = RHI_FORMAT_RG32_SINT,  // RHI-067
    RGBA32Uint = RHI_FORMAT_RGBA32_UINT,  // RHI-067
    RGBA32Sint = RHI_FORMAT_RGBA32_SINT,  // RHI-067
};

// RHI-008: what a format is (any device), and what a device can do with it.
inline constexpr uint32_t FormatFlag_Compressed = RHI_FORMAT_FLAG_COMPRESSED, FormatFlag_Depth = RHI_FORMAT_FLAG_DEPTH,
                          FormatFlag_Stencil = RHI_FORMAT_FLAG_STENCIL, FormatFlag_Srgb = RHI_FORMAT_FLAG_SRGB,
                          FormatFlag_Signed = RHI_FORMAT_FLAG_SIGNED, FormatFlag_Integer = RHI_FORMAT_FLAG_INTEGER;
inline constexpr uint32_t FormatSupport_Sampled = RHI_FORMAT_SUPPORT_SAMPLED,
                          FormatSupport_Storage = RHI_FORMAT_SUPPORT_STORAGE,
                          FormatSupport_RenderTarget = RHI_FORMAT_SUPPORT_RENDER_TARGET,
                          FormatSupport_Blend = RHI_FORMAT_SUPPORT_BLEND,
                          FormatSupport_DepthStencil = RHI_FORMAT_SUPPORT_DEPTH_STENCIL,
                          FormatSupport_Msaa2 = RHI_FORMAT_SUPPORT_MSAA_2, FormatSupport_Msaa4 = RHI_FORMAT_SUPPORT_MSAA_4,
                          FormatSupport_Msaa8 = RHI_FORMAT_SUPPORT_MSAA_8,  // RHI-013
                          FormatSupport_StorageWrite = RHI_FORMAT_SUPPORT_STORAGE_WRITE;  // RHI-014

struct FormatInfo {
    uint32_t blockWidth = 0, blockHeight = 0, bytesPerBlock = 0, flags = 0;
    const char* name = "";
    bool has(uint32_t flag) const { return (flags & flag) != 0; }
};

inline FormatInfo formatInfo(Format f) {
    RhiFormatInfo i{};
    i.struct_size = sizeof i;
    if (rhiGetFormatInfo(RhiFormat(f), &i) != RHI_SUCCESS) return {};
    return {i.block_width, i.block_height, i.bytes_per_block, i.flags, i.name};
}

enum class TextureDimension : uint32_t { Tex2D = RHI_TEXTURE_2D, Tex3D = RHI_TEXTURE_3D, Cube = RHI_TEXTURE_CUBE };
// RHI-064 (DR-0026).
enum class TextureViewType : uint32_t {
    Same = RHI_TEXTURE_VIEW_SAME,
    Tex2D = RHI_TEXTURE_VIEW_2D,
    Tex2DArray = RHI_TEXTURE_VIEW_2D_ARRAY,
    Cube = RHI_TEXTURE_VIEW_CUBE,
    Tex3D = RHI_TEXTURE_VIEW_3D
};
enum class Filter : uint32_t { Linear = RHI_FILTER_LINEAR, Nearest = RHI_FILTER_NEAREST };
enum class AddressMode : uint32_t {
    Repeat = RHI_ADDRESS_REPEAT,
    Clamp = RHI_ADDRESS_CLAMP,
    Mirror = RHI_ADDRESS_MIRROR,
    ClampToBorder = RHI_ADDRESS_CLAMP_TO_BORDER
};
// RHI-066.
enum class BorderColor : uint32_t {
    TransparentBlack = RHI_BORDER_TRANSPARENT_BLACK,
    OpaqueBlack = RHI_BORDER_OPAQUE_BLACK,
    OpaqueWhite = RHI_BORDER_OPAQUE_WHITE
};
enum class SamplerReduction : uint32_t { Average = RHI_REDUCTION_AVERAGE, Min = RHI_REDUCTION_MIN, Max = RHI_REDUCTION_MAX };
enum class CullMode : uint32_t { Back = RHI_CULL_BACK, None = RHI_CULL_NONE, Front = RHI_CULL_FRONT };
enum class BlendMode : uint32_t { Opaque = RHI_BLEND_OPAQUE, Alpha = RHI_BLEND_ALPHA, Additive = RHI_BLEND_ADDITIVE };
// RHI-011: zero is each enum's earlier behaviour (see rhi.h).
enum class Topology : uint32_t {
    TriangleList = RHI_TOPOLOGY_TRIANGLE_LIST, TriangleStrip = RHI_TOPOLOGY_TRIANGLE_STRIP,
    LineList = RHI_TOPOLOGY_LINE_LIST, LineStrip = RHI_TOPOLOGY_LINE_STRIP, PointList = RHI_TOPOLOGY_POINT_LIST,
};
enum class CompareOp : uint32_t {
    Default = RHI_COMPARE_DEFAULT, Never = RHI_COMPARE_NEVER, Less = RHI_COMPARE_LESS, Equal = RHI_COMPARE_EQUAL,
    LessEqual = RHI_COMPARE_LESS_EQUAL, Greater = RHI_COMPARE_GREATER, NotEqual = RHI_COMPARE_NOT_EQUAL,
    GreaterEqual = RHI_COMPARE_GREATER_EQUAL, Always = RHI_COMPARE_ALWAYS,
};
enum class StencilOp : uint32_t {
    Keep = RHI_STENCIL_KEEP, Zero = RHI_STENCIL_ZERO, Replace = RHI_STENCIL_REPLACE,
    IncrementClamp = RHI_STENCIL_INCREMENT_CLAMP, DecrementClamp = RHI_STENCIL_DECREMENT_CLAMP,
    Invert = RHI_STENCIL_INVERT, IncrementWrap = RHI_STENCIL_INCREMENT_WRAP, DecrementWrap = RHI_STENCIL_DECREMENT_WRAP,
};
enum class FillMode : uint32_t { Solid = RHI_FILL_SOLID, Wireframe = RHI_FILL_WIREFRAME };
enum class FrontFace : uint32_t { Clockwise = RHI_FRONT_FACE_CLOCKWISE, CounterClockwise = RHI_FRONT_FACE_COUNTER_CLOCKWISE };
enum class BlendFactor : uint32_t {
    Default = RHI_BLEND_FACTOR_DEFAULT, Zero = RHI_BLEND_FACTOR_ZERO, One = RHI_BLEND_FACTOR_ONE,
    SrcColor = RHI_BLEND_FACTOR_SRC_COLOR, OneMinusSrcColor = RHI_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
    SrcAlpha = RHI_BLEND_FACTOR_SRC_ALPHA, OneMinusSrcAlpha = RHI_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
    DstColor = RHI_BLEND_FACTOR_DST_COLOR, OneMinusDstColor = RHI_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
    DstAlpha = RHI_BLEND_FACTOR_DST_ALPHA, OneMinusDstAlpha = RHI_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
    SrcAlphaSaturate = RHI_BLEND_FACTOR_SRC_ALPHA_SATURATE,
    Constant = RHI_BLEND_FACTOR_CONSTANT, OneMinusConstant = RHI_BLEND_FACTOR_ONE_MINUS_CONSTANT,  // RHI-012
    Src1Color = RHI_BLEND_FACTOR_SRC1_COLOR, OneMinusSrc1Color = RHI_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR,  // RHI-069
    Src1Alpha = RHI_BLEND_FACTOR_SRC1_ALPHA, OneMinusSrc1Alpha = RHI_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA,
};
enum class IndexType : uint32_t { Uint32 = RHI_INDEX_UINT32, Uint16 = RHI_INDEX_UINT16 };  // RHI-012
// ABI 0.36: the C struct starts with struct_size; this fills it.
struct Viewport {
    float x = 0, y = 0, width = 0, height = 0;
    float min_depth = 0, max_depth = 1;
    RhiViewport c() const { return {sizeof(RhiViewport), x, y, width, height, min_depth, max_depth}; }
};
using DrawIndirect = RhiDrawIndirect;
enum class BlendOp : uint32_t {
    Add = RHI_BLEND_OP_ADD, Subtract = RHI_BLEND_OP_SUBTRACT, ReverseSubtract = RHI_BLEND_OP_REVERSE_SUBTRACT,
    Min = RHI_BLEND_OP_MIN, Max = RHI_BLEND_OP_MAX,
};
inline constexpr uint32_t ColorWriteOff_R = RHI_COLOR_WRITE_OFF_R, ColorWriteOff_G = RHI_COLOR_WRITE_OFF_G,
                          ColorWriteOff_B = RHI_COLOR_WRITE_OFF_B, ColorWriteOff_A = RHI_COLOR_WRITE_OFF_A;

struct StencilFace {
    StencilOp fail = StencilOp::Keep, depthFail = StencilOp::Keep, pass = StencilOp::Keep;
    CompareOp compare = CompareOp::Default;  // Always
    RhiStencilFace c() const {
        return {RhiStencilOp(fail), RhiStencilOp(depthFail), RhiStencilOp(pass), RhiCompareOp(compare), {0, 0}};
    }
};

struct ColorTargetBlend {
    bool enable = false;
    BlendFactor srcColor = BlendFactor::Default, dstColor = BlendFactor::Default;
    BlendOp colorOp = BlendOp::Add;
    BlendFactor srcAlpha = BlendFactor::Default, dstAlpha = BlendFactor::Default;
    BlendOp alphaOp = BlendOp::Add;
    uint32_t writeOff = 0;  // ColorWriteOff_* bits
    RhiColorTargetBlend c() const {
        return {enable, RhiBlendFactor(srcColor), RhiBlendFactor(dstColor), RhiBlendOp(colorOp),
                RhiBlendFactor(srcAlpha), RhiBlendFactor(dstAlpha), RhiBlendOp(alphaOp), writeOff, {0, 0}};
    }
};
// The BlendMode presets, as one target's blend (outside the struct: GCC
// refuses to brace-initialise a struct that builds itself in its own body).
inline constexpr ColorTargetBlend blendAlpha() {
    return {true, BlendFactor::SrcAlpha, BlendFactor::OneMinusSrcAlpha, BlendOp::Add, BlendFactor::One,
            BlendFactor::OneMinusSrcAlpha, BlendOp::Add, 0};
}
inline constexpr ColorTargetBlend blendAdditive() {
    return {true, BlendFactor::SrcAlpha, BlendFactor::One, BlendOp::Add, BlendFactor::One,
            BlendFactor::OneMinusSrcAlpha, BlendOp::Add, 0};
}

inline constexpr uint32_t Stage_None = RHI_STAGE_NONE, Stage_Copy = RHI_STAGE_COPY, Stage_Compute = RHI_STAGE_COMPUTE,
                          Stage_Indirect = RHI_STAGE_INDIRECT, Stage_Vertex = RHI_STAGE_VERTEX,
                          Stage_Fragment = RHI_STAGE_FRAGMENT, Stage_DepthStencil = RHI_STAGE_DEPTH_STENCIL,
                          Stage_ColorOutput = RHI_STAGE_COLOR_OUTPUT, Stage_AccelBuild = RHI_STAGE_ACCEL_BUILD,
                          Stage_All = RHI_STAGE_ALL;
inline constexpr uint32_t Access_None = RHI_ACCESS_NONE, Access_ShaderRead = RHI_ACCESS_SHADER_READ,
                          Access_ShaderWrite = RHI_ACCESS_SHADER_WRITE, Access_IndirectRead = RHI_ACCESS_INDIRECT_READ,
                          Access_CopyRead = RHI_ACCESS_COPY_READ, Access_CopyWrite = RHI_ACCESS_COPY_WRITE,
                          Access_ColorWrite = RHI_ACCESS_COLOR_WRITE, Access_DepthRead = RHI_ACCESS_DEPTH_READ,
                          Access_DepthWrite = RHI_ACCESS_DEPTH_WRITE, Access_HostRead = RHI_ACCESS_HOST_READ,
                          Access_AccelRead = RHI_ACCESS_ACCEL_READ, Access_AccelWrite = RHI_ACCESS_ACCEL_WRITE;  // RHI-022

enum class Layout : uint32_t {
    Undefined = RHI_LAYOUT_UNDEFINED,
    General = RHI_LAYOUT_GENERAL,
    ShaderRead = RHI_LAYOUT_SHADER_READ,
    ColorTarget = RHI_LAYOUT_COLOR_TARGET,
    DepthTarget = RHI_LAYOUT_DEPTH_TARGET,
    CopySrc = RHI_LAYOUT_COPY_SRC,
    CopyDst = RHI_LAYOUT_COPY_DST,
    Present = RHI_LAYOUT_PRESENT,
    Common = RHI_LAYOUT_COMMON,  // every queue: copies (the copy queue's only one) and sampling
};

inline constexpr uint32_t kRootConstantWords = RHI_ROOT_CONSTANT_WORDS;
inline constexpr uint32_t kDrawIdRootWord = RHI_DRAW_ID_ROOT_WORD;
using DrawIndexedIndirect = RhiDrawIndexedIndirect;
using DispatchMeshIndirect = RhiDispatchMeshIndirect;
using DispatchIndirect = RhiDispatchIndirect;

// ---- descriptors (defaults are ZERO, exactly as in C; converted at the call) -------

struct BufferDesc {
    uint64_t size = 0;
    uint32_t usage = 0;  // 0: storage
    MemoryKind memory = MemoryKind::DeviceLocal;
    const char* debugName = nullptr;
    bool allowPartialShaderRange = false;  // RHI-034
    bool exportable = false;               // RHI-039: Feature::ExternalMemory, DeviceLocal
    BufferWriter writer = BufferWriter::Graphics;  // RHI-040
    MemoryBlockHandle block{};                     // RHI-019a: none: librhi's allocator
    uint64_t blockOffset = 0;
    RhiBufferDesc c() const {
        return {sizeof(RhiBufferDesc), usage, size, RhiMemory(memory), debugName, allowPartialShaderRange, exportable,
                RhiBufferWriter(writer), block.c(), blockOffset};
    }
};

struct TextureDesc {
    TextureDimension dimension = TextureDimension::Tex2D;
    Format format = Format::Unknown;            // required
    uint32_t width = 0, height = 0;             // required
    uint32_t depthOrLayers = 0, mipLevels = 0;  // 0: 1
    uint32_t usage = 0;                         // 0: sampled
    const char* debugName = nullptr;
    Layout homeLayout = Layout::Undefined;      // RHI-041: between lists; Undefined: from the usage
    uint32_t sampleCount = 0;                   // RHI-013: 0 or 1, or 2, 4, 8
    MemoryBlockHandle block{};                  // RHI-019a: a DeviceLocal block; none: librhi's allocator
    uint64_t blockOffset = 0;
    RhiTextureDesc c() const {
        return {sizeof(RhiTextureDesc), RhiTextureDimension(dimension), RhiFormat(format), width, height,
                depthOrLayers, mipLevels, usage, debugName, RhiLayout(homeLayout), sampleCount, block.c(), blockOffset};
    }
};

// RHI-064 (DR-0026): a second bindless index over part of a texture (rhi.h).
struct TextureViewDesc {
    TextureHandle texture{};
    TextureViewType type = TextureViewType::Same;
    Format format = Format::Unknown;  // Unknown: the texture's
    uint32_t usage = 0;               // one TextureUsage_ bit; 0: sampled
    uint32_t baseMip = 0, mipCount = 0;      // a count of 0: to the last
    uint32_t baseLayer = 0, layerCount = 0;  // a count of 0: to the last
    const char* debugName = nullptr;
    RhiTextureViewDesc c() const {
        return {sizeof(RhiTextureViewDesc), texture.c(), RhiTextureViewType(type), RhiFormat(format), usage,
                baseMip,  mipCount,  baseLayer, layerCount, debugName};
    }
};

// RHI-019a (DR-0025): memory the caller owns.
inline constexpr uint32_t MemoryBlock_Msaa = RHI_MEMORY_BLOCK_MSAA;
inline constexpr uint32_t Barrier_Aliasing = RHI_BARRIER_ALIASING;  // RHI-019b
struct MemoryBlockDesc {
    uint64_t size = 0;
    MemoryKind memory = MemoryKind::DeviceLocal;
    uint32_t flags = 0;  // MemoryBlock_*
    const char* debugName = nullptr;
    RhiMemoryBlockDesc c() const { return {sizeof(RhiMemoryBlockDesc), RhiMemory(memory), size, flags, debugName}; }
};
struct MemoryRequirements {
    uint64_t size = 0, alignment = 0;
    uint32_t blockFlags = 0;
};

struct SamplerDesc {
    Filter minMag = Filter::Linear;
    Filter mip = Filter::Linear;
    AddressMode address = AddressMode::Repeat;  // every axis, unless perAxisAddress
    float maxAnisotropy = 0.0f;  // 0: 1
    bool compareLessEqual = false;  // the same as compare = LessEqual
    // RHI-066 (ABI 0.46).
    CompareOp compare = CompareOp::Default;  // Default: not a comparison sampler
    bool perAxisAddress = false;             // address is U, these V and W
    AddressMode addressV = AddressMode::Repeat, addressW = AddressMode::Repeat;
    BorderColor borderColor = BorderColor::TransparentBlack;
    SamplerReduction reduction = SamplerReduction::Average;  // Min, Max: Feature::SamplerReduction
    float lodBias = 0.0f;
    bool lodClamp = false;  // set: levels within [minLod, maxLod]
    float minLod = 0.0f, maxLod = 0.0f;
    RhiSamplerDesc c() const {
        return {sizeof(RhiSamplerDesc), RhiFilter(minMag),  RhiFilter(mip),        RhiAddressMode(address),
                maxAnisotropy,          compareLessEqual,   RhiCompareOp(compare), perAxisAddress,
                RhiAddressMode(addressV), RhiAddressMode(addressW), RhiBorderColor(borderColor),
                RhiSamplerReduction(reduction), lodBias,     lodClamp,              minLod,
                maxLod};
    }
};

struct ShaderBytes {
    std::span<const std::byte> code;
    const char* entryPoint = nullptr;  // nullptr: "main"
    RhiShaderBytes c() const { return {code.data(), code.size(), entryPoint, {0, 0}}; }
};

using SpecConstant = RhiSpecConstant;  // RHI-039: {id, 32-bit value}

struct ComputePipelineDesc {
    ShaderBytes compute;
    uint32_t threadsPerGroup[3] = {0, 0, 0};  // all 0: the shader's (a bare metallib needs it given; RHI-037)
    const char* debugName = nullptr;
    std::span<const SpecConstant> specialization{};  // RHI-039
    uint32_t requiredSubgroupSize = 0;
    bool fullSubgroups = false;
    RhiPipelineCache* cache = nullptr;  // RHI-018: PipelineCache::c(); optional
    RhiComputePipelineDesc c() const {
        return {sizeof(RhiComputePipelineDesc), compute.c(), {threadsPerGroup[0], threadsPerGroup[1], threadsPerGroup[2]},
                debugName, specialization.data(), uint32_t(specialization.size()), requiredSubgroupSize,
                fullSubgroups, cache};
    }
};

struct GraphicsPipelineDesc {
    ShaderBytes vertex;
    ShaderBytes fragment;
    ShaderBytes mesh;
    Format colorFormats[8] = {};
    uint32_t colorCount = 0;
    Format depthFormat = Format::Unknown;
    CullMode cull = CullMode::Back;
    BlendMode blend = BlendMode::Opaque;
    bool disableDepthWrite = false;
    const char* debugName = nullptr;
    // Mesh pipelines (Feature::MeshShaders): an optional task shader, and both
    // shaders' [numthreads]; 0s mean the shaders' own (RHI-037).
    ShaderBytes task;
    uint32_t threadsPerMeshGroup[3] = {};
    uint32_t threadsPerTaskGroup[3] = {};
    std::span<const SpecConstant> specialization{};  // RHI-039: every stage
    // RHI-011 (ABI 0.24): zero keeps every earlier default.
    Topology topology = Topology::TriangleList;
    bool disableDepthTest = false;
    CompareOp depthCompare = CompareOp::Default;  // GreaterEqual (reversed-Z)
    bool depthClamp = false;                      // Feature::DepthClamp
    bool stencilEnable = false;
    StencilFace stencilFront{}, stencilBack{};
    bool stencilMasksSet = false;  // unset: both masks are 0xFF
    uint32_t stencilReadMask = 0, stencilWriteMask = 0;
    int32_t depthBias = 0;  // in units of the depth format's smallest step
    float depthBiasSlope = 0, depthBiasClamp = 0;
    FillMode fill = FillMode::Solid;  // Wireframe: Feature::Wireframe
    FrontFace frontFace = FrontFace::Clockwise;
    bool perTargetBlend = false;  // unset: `blend` applies to every target
    ColorTargetBlend targets[8];  // no "= {}": GCC then refuses `{}` for the whole struct; the elements' defaults apply
    bool conservativeRaster = false;  // Feature::ConservativeRaster
    // RHI-013
    uint32_t sampleCount = 0;  // 0 or 1: one
    bool alphaToCoverage = false;
    bool sampleMaskSet = false;  // unset: every sample
    uint32_t sampleMask = 0;
    RhiPipelineCache* cache = nullptr;  // RHI-018: PipelineCache::c(); optional
    RhiGraphicsPipelineDesc c() const {
        RhiGraphicsPipelineDesc d{};
        d.struct_size = sizeof d;
        d.vertex = vertex.c();
        d.fragment = fragment.c();
        d.mesh = mesh.c();
        for (int i = 0; i < 8; ++i) d.color_formats[i] = RhiFormat(colorFormats[i]);
        d.color_count = colorCount;
        d.depth_format = RhiFormat(depthFormat);
        d.cull = RhiCullMode(cull);
        d.blend = RhiBlendMode(blend);
        d.disable_depth_write = disableDepthWrite;
        d.debug_name = debugName;
        d.task = task.c();
        for (int i = 0; i < 3; ++i) {
            d.threads_per_mesh_group[i] = threadsPerMeshGroup[i];
            d.threads_per_task_group[i] = threadsPerTaskGroup[i];
        }
        d.spec_constants = specialization.data();
        d.spec_constant_count = uint32_t(specialization.size());
        d.topology = RhiTopology(topology);
        d.disable_depth_test = disableDepthTest;
        d.depth_compare = RhiCompareOp(depthCompare);
        d.depth_clamp = depthClamp;
        d.stencil_enable = stencilEnable;
        d.stencil_front = stencilFront.c();
        d.stencil_back = stencilBack.c();
        d.stencil_masks_set = stencilMasksSet;
        d.stencil_read_mask = stencilReadMask;
        d.stencil_write_mask = stencilWriteMask;
        d.depth_bias = depthBias;
        d.depth_bias_slope = depthBiasSlope;
        d.depth_bias_clamp = depthBiasClamp;
        d.fill = RhiFillMode(fill);
        d.front_face = RhiFrontFace(frontFace);
        d.per_target_blend = perTargetBlend;
        for (int i = 0; i < 8; ++i) d.targets[i] = targets[i].c();
        d.conservative_raster = conservativeRaster;
        d.sample_count = sampleCount;
        d.alpha_to_coverage = alphaToCoverage;
        d.sample_mask_set = sampleMaskSet;
        d.sample_mask = sampleMask;
        d.cache = cache;
        return d;
    }
};

// Orders memory; global unless it names a buffer or texture (RHI-035).
struct Barrier {
    uint32_t srcStages = Stage_None, dstStages = Stage_None;
    uint32_t srcAccess = Access_None, dstAccess = Access_None;
    BufferHandle buffer{};
    TextureHandle texture{};
    uint32_t baseMip = 0, mipCount = 0;  // count 0: to the end
    uint32_t baseLayer = 0, layerCount = 0;
    uint32_t flags = 0;  // RHI-019b: Barrier_Aliasing
    RhiBarrier c() const {
        return {srcStages, dstStages, srcAccess, dstAccess, buffer.c(), texture.c(), baseMip, mipCount, baseLayer,
                layerCount, flags, {}};
    }
};

// A texture into a new layout; the old one is tracked (RHI-035).
struct Transition {
    TextureHandle texture{};
    Layout layout = Layout::Undefined;
    uint32_t baseMip = 0, mipCount = 0;  // count 0: to the end
    uint32_t baseLayer = 0, layerCount = 0;
    bool discard = false;  // old contents not needed
    // RHI-041: the old layout, from a caller that knows (Undefined: tracked
    // from the texture's home), and whether it stays past the list's end.
    Layout from = Layout::Undefined;
    bool keep = false;
    RhiTransition c() const {
        return {texture.c(), RhiLayout(layout), baseMip, mipCount, baseLayer, layerCount, discard, RhiLayout(from), keep, {}};
    }
};

// RHI-038: a GPU-driven draw in two steps (CommandList::prepareIndirect).
enum class IndirectKind : uint32_t {
    DrawIndexed = RHI_INDIRECT_DRAW_INDEXED, DrawMesh = RHI_INDIRECT_DRAW_MESH,
    Draw = RHI_INDIRECT_DRAW,  // ABI 0.35: non-indexed (DrawIndirect records); the count may be none
};
struct IndirectDesc {
    IndirectKind kind = IndirectKind::DrawIndexed;
    PipelineHandle pipeline{};
    BufferHandle indexBuffer{};  // DrawIndexed
    BufferHandle args{};
    uint64_t argsOffset = 0;
    BufferHandle count{};
    uint64_t countOffset = 0;
    uint32_t maxDraws = 0;
    RhiIndirectDesc c() const {
        return {sizeof(RhiIndirectDesc), RhiIndirectKind(kind), pipeline.c(), indexBuffer.c(), args.c(), argsOffset,
                count.c(), countOffset, maxDraws};
    }
};
struct IndirectSet {
    RhiIndirectSet set{};
    IndirectSet() = default;
    explicit IndirectSet(RhiIndirectSet s) : set(s) {}
    bool valid() const { return set.list != 0; }
    RhiIndirectSet c() const { return set; }
};

struct ColorAttachment {
    TextureHandle texture;
    bool clear = true;
    float clearColor[4] = {0, 0, 0, 0};
    bool discard = false;  // true: contents not needed after the pass (RHI_STORE_DISCARD)
    TextureHandle resolve{};  // RHI-013: resolved into when the pass ends
};

struct RenderingDesc {
    ColorAttachment colors[8];
    uint32_t colorCount = 0;
    TextureHandle depth{};
    bool clearDepth = true;
    float clearDepthValue = 0.0f;  // reversed-Z
    uint32_t width = 0, height = 0;
    bool discardDepth = false;  // true: depth not needed after the pass
    QueryHeapHandle occlusionQueries{};  // RHI-020
    // RHI-068: the depth attachment resolved into this when the pass ends.
    TextureHandle depthResolve{};
    enum class DepthResolveMode : uint32_t { None = RHI_DEPTH_RESOLVE_NONE, Min = RHI_DEPTH_RESOLVE_MIN, Max = RHI_DEPTH_RESOLVE_MAX };
    DepthResolveMode depthResolveMode = DepthResolveMode::None;
    RhiRenderingDesc c() const {
        RhiRenderingDesc d{};
        d.struct_size = sizeof d;
        for (int i = 0; i < 8; ++i) {
            d.colors[i].texture = colors[i].texture.c();
            d.colors[i].load = colors[i].clear ? RHI_LOAD_CLEAR : RHI_LOAD_LOAD;
            for (int k = 0; k < 4; ++k) d.colors[i].clear_color[k] = colors[i].clearColor[k];
            d.colors[i].store = colors[i].discard ? RHI_STORE_DISCARD : RHI_STORE_STORE;
            d.colors[i].resolve_target = colors[i].resolve.c();
        }
        d.color_count = colorCount;
        d.depth = depth.c();
        d.depth_load = clearDepth ? RHI_LOAD_CLEAR : RHI_LOAD_LOAD;
        d.clear_depth = clearDepthValue;
        d.width = width;
        d.height = height;
        d.depth_store = discardDepth ? RHI_STORE_DISCARD : RHI_STORE_STORE;
        d.occlusion_queries = occlusionQueries.c();
        d.depth_resolve = depthResolve.c();
        d.depth_resolve_mode = RhiDepthResolveMode(depthResolveMode);
        return d;
    }
};

using ValidationCallback = RhiValidationCallback;  // (const char*, size_t, void*)

struct DeviceDesc {
    Backend backend = Backend::Auto;  // Auto: the platform's backend order
    bool disableValidation = false;
    ValidationCallback onValidationError = nullptr;  // nullptr: print and abort
    void* validationUser = nullptr;
    bool placedOnly = false;  // RHI-019a: every buffer and texture in a caller's block
    // RHI-019c: the most librhi's own blocks grow to (0: 64 MB / 16 MB), and
    // its CPU memory's allocator (null: the C++ heap; copied at creation).
    uint64_t deviceBlockBytes = 0, hostBlockBytes = 0;
    const RhiAllocationCallbacks* cpuAllocator = nullptr;
    uint32_t maxResources = 0;  // RHI-057: live resource handles at most (0: the backend's most)
    // RHI-063: Vulkan extensions a layer needs besides librhi's (where offered).
    std::span<const char* const> vulkanInstanceExtensions{}, vulkanDeviceExtensions{};
};

// ---- objects -------------------------------------------------------------------
// RHI-062: each C++ object holds its C pointer; none is a C object seen as
// C++ (a member called through a pointer to an object that does not exist is
// undefined behaviour). Device and SharedTimeline are owned
// through unique_ptr (one small allocation when each is created, never per
// frame). CommandList is a value: one pointer, copied in a register; `->`
// works on it as on the pointer it replaced, and a refused begin tests false.

class CommandList {
public:
    CommandList() = default;
    CommandList(std::nullptr_t) {}  // as a pointer is: `CommandList cl = nullptr`, `cl == nullptr`
    explicit CommandList(RhiCommandList* c) : m_c(c) {}
    explicit operator bool() const { return m_c != nullptr; }
    CommandList* operator->() { return this; }
    friend bool operator==(CommandList a, CommandList b) { return a.m_c == b.m_c; }

    void barrier(std::span<const Barrier> barriers) {
        RhiBarrier local[16];
        for (size_t start = 0; start < barriers.size(); start += 16) {
            size_t n = barriers.size() - start < 16 ? barriers.size() - start : 16;
            for (size_t i = 0; i < n; ++i) local[i] = barriers[start + i].c();
            rhiCmdBarrier(c(), local, uint32_t(n));
        }
    }
    void transition(std::span<const Transition> transitions) {
        RhiTransition local[16];
        for (size_t start = 0; start < transitions.size(); start += 16) {
            size_t n = transitions.size() - start < 16 ? transitions.size() - start : 16;
            for (size_t i = 0; i < n; ++i) local[i] = transitions[start + i].c();
            rhiCmdTransition(c(), local, uint32_t(n));
        }
    }
    void transition(const Transition& t) { transition({&t, 1}); }
    void setPipeline(PipelineHandle p) { rhiCmdSetPipeline(c(), p.c()); }
    void setRootConstants(uint32_t firstWord, std::span<const uint32_t> words) {
        rhiCmdSetRootConstants(c(), firstWord, words.data(), uint32_t(words.size()));
    }
    // A struct of 32-bit fields as the user words from `firstUserWord` (root
    // word 0 is the draw ID): the CPU side of Slang's rhi_userConstants<T>().
    // RHI-062, the layout rule (measured by gpu_test's testUserConstantLayout
    // on every backend): Slang reads the fields PACKED, one after another, a
    // word per component, with no padding: a float3 is three words and the
    // next field follows at once, a float2 after a uint starts at the second
    // word. So T on the CPU is the same fields in the same order, as
    // uint32_t, int32_t and float (arrays for vectors), and a Slang `bool` is
    // a uint32_t here (a word, nonzero is true): a C++ bool is one byte and
    // would shift every field after it. Assert the offsets where a struct is
    // shared: static_assert(offsetof(T, field) == 4 * word).
    template <class T>
    void setUserConstants(const T& value, uint32_t firstUserWord = 0) {
        static_assert(std::is_trivially_copyable_v<T>, "user constants are copied as bytes");
        static_assert(sizeof(T) % 4 == 0, "user constants are whole 32-bit words");
        static_assert(alignof(T) == 4, "user constants are 32-bit fields (no 64-bit ones; a lone small one pads)");
        static_assert(sizeof(T) <= 4 * (RHI_ROOT_CONSTANT_WORDS - 1), "at most 15 user words");
        uint32_t words[RHI_ROOT_CONSTANT_WORDS - 1];
        std::memcpy(words, &value, sizeof(T));
        setRootConstants(1 + firstUserWord, std::span<const uint32_t>(words, sizeof(T) / 4));
    }
    void setStencilReference(uint32_t reference) { rhiCmdSetStencilReference(c(), reference); }  // RHI-011
    // RHI-012
    void setViewport(const Viewport& v) {
        const RhiViewport r = v.c();
        rhiCmdSetViewport(c(), &r);
    }
    void setScissor(uint32_t x, uint32_t y, uint32_t w, uint32_t h) { rhiCmdSetScissor(c(), x, y, w, h); }
    void setBlendConstants(const float (&rgba)[4]) { rhiCmdSetBlendConstants(c(), rgba); }
    void setIndexBuffer(BufferHandle b, uint64_t offset, IndexType t) { rhiCmdSetIndexBuffer(c(), b.c(), offset, RhiIndexType(t)); }
    void drawInstanced(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance,
                       uint32_t drawId) {
        rhiCmdDraw(c(), vertexCount, instanceCount, firstVertex, firstInstance, drawId);
    }
    void drawIndexed(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset,
                     uint32_t firstInstance, uint32_t drawId) {
        rhiCmdDrawIndexed(c(), indexCount, instanceCount, firstIndex, vertexOffset, firstInstance, drawId);
    }
    void drawIndirect(BufferHandle args, uint64_t offset, uint32_t count) { rhiCmdDrawIndirect(c(), args.c(), offset, count); }
    void drawIndexedIndirect(BufferHandle args, uint64_t offset, uint32_t count) {
        rhiCmdDrawIndexedIndirect(c(), args.c(), offset, count);
    }
    void dispatch(uint32_t x, uint32_t y, uint32_t z) { rhiCmdDispatch(c(), x, y, z); }
    void dispatchIndirect(BufferHandle args, uint64_t offset) { rhiCmdDispatchIndirect(c(), args.c(), offset); }
    void beginRendering(const RenderingDesc& d) {
        RhiRenderingDesc r = d.c();
        rhiCmdBeginRendering(c(), &r);
    }
    void endRendering() { rhiCmdEndRendering(c()); }
    void draw(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t drawId) {
        rhiCmdDraw(c(), vertexCount, instanceCount, firstVertex, 0, drawId);
    }
    void drawIndexedIndirectCount(BufferHandle indexBuffer, BufferHandle args, uint64_t argsOffset, BufferHandle count,
                                  uint64_t countOffset, uint32_t maxDraws) {
        rhiCmdDrawIndexedIndirectCount(c(), indexBuffer.c(), args.c(), argsOffset, count.c(), countOffset, maxDraws);
    }
    void drawMeshTasks(uint32_t x, uint32_t y, uint32_t z, uint32_t drawId) { rhiCmdDrawMeshTasks(c(), x, y, z, drawId); }
    void drawMeshTasksIndirectCount(BufferHandle args, uint64_t argsOffset, BufferHandle count, uint64_t countOffset,
                                    uint32_t maxDraws) {
        rhiCmdDrawMeshTasksIndirectCount(c(), args.c(), argsOffset, count.c(), countOffset, maxDraws);
    }
    // RHI-038: prepare outside the pass, execute inside it (rhi.h).
    IndirectSet prepareIndirect(const IndirectDesc& d) {
        RhiIndirectDesc r = d.c();
        return IndirectSet(rhiCmdPrepareIndirect(c(), &r));
    }
    void executeIndirect(IndirectSet s) { rhiCmdExecuteIndirect(c(), s.c()); }
    void copyBuffer(BufferHandle dst, uint64_t dstOffset, BufferHandle src, uint64_t srcOffset, uint64_t size) {
        rhiCmdCopyBuffer(c(), dst.c(), dstOffset, src.c(), srcOffset, size);
    }
    void copyBufferToTexture(TextureHandle dst, BufferHandle src, uint64_t srcOffset, uint32_t rowPitch) {
        rhiCmdCopyBufferToTexture(c(), dst.c(), nullptr, src.c(), srcOffset, rowPitch);  // all of mip 0, layer 0
    }
    void writeTimestamp(TimestampHeapHandle heap, uint32_t index) { rhiCmdWriteTimestamp(c(), heap.c(), index); }
    // RHI-020 (ABI 0.34): queries.
    void beginQuery(QueryHeapHandle h, uint32_t index) { rhiCmdBeginQuery(c(), h.c(), index); }
    void endQuery(QueryHeapHandle h, uint32_t index) { rhiCmdEndQuery(c(), h.c(), index); }
    void resolveQueries(QueryHeapHandle h, uint32_t first, uint32_t count, BufferHandle dst, uint64_t offset) {
        rhiCmdResolveQueries(c(), h.c(), first, count, dst.c(), offset);
    }
    // RHI-016 (ABI 0.34): debug labels.
    void beginLabel(const char* name, const float* rgba = nullptr) { rhiCmdBeginLabel(c(), name, rgba); }
    // RHI-022: a build (src none) or an update of src into dst; rhi.h has the rules.
    void buildAccelStruct(AccelStructHandle dst, const RhiAccelBuildInputs& inputs, BufferHandle scratch,
                          uint64_t scratchOffset = 0, AccelStructHandle src = {}) {
        RhiAccelBuildDesc d{};
        d.struct_size = sizeof d;
        d.dst = dst.c();
        d.src = src.c();
        d.scratch = scratch.c();
        d.scratch_offset = scratchOffset;
        d.inputs = &inputs;
        rhiCmdBuildAccelStruct(c(), &d);
    }
    void endLabel() { rhiCmdEndLabel(c()); }
    void insertLabel(const char* name, const float* rgba = nullptr) { rhiCmdInsertLabel(c(), name, rgba); }
    // RHI-015 (ABI 0.32): regions (TextureRegion), texture-to-texture copies, clears.
    void copyBufferToTexture(TextureHandle dst, const TextureRegion& region, BufferHandle src, uint64_t srcOffset,
                             uint32_t rowPitch) {
        const RhiTextureRegion r = region.c();
        rhiCmdCopyBufferToTexture(c(), dst.c(), &r, src.c(), srcOffset, rowPitch);
    }
    void copyTextureToBuffer(BufferHandle dst, uint64_t dstOffset, uint32_t rowPitch, TextureHandle src,
                             const TextureRegion& region) {
        const RhiTextureRegion r = region.c();
        rhiCmdCopyTextureToBuffer(c(), dst.c(), dstOffset, rowPitch, src.c(), &r);
    }
    void copyTexture(TextureHandle dst, const TextureRegion& dstAt, TextureHandle src, const TextureRegion& srcRegion) {
        const RhiTextureRegion d = dstAt.c(), s = srcRegion.c();
        rhiCmdCopyTexture(c(), dst.c(), &d, src.c(), &s);
    }
    void clearBuffer(BufferHandle buffer, uint64_t offset, uint64_t size, uint32_t value = 0) {
        rhiCmdClearBuffer(c(), buffer.c(), offset, size, value);
    }
    void clearTexture(TextureHandle texture, const float (&color)[4], uint32_t mip = 0, uint32_t layer = 0) {
        rhiCmdClearTexture(c(), texture.c(), mip, layer, color, 0.0f, 0);
    }
    // RHI-065: a rectangle of the current pass's colour attachment `index`,
    // or of its depth (and stencil) attachment, cleared inside the pass.
    void clearAttachment(uint32_t index, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                         const float (&color)[4]) {
        rhiCmdClearAttachment(c(), index, x, y, width, height, color, 0.0f, 0);
    }
    void clearDepthAttachment(uint32_t x, uint32_t y, uint32_t width, uint32_t height, float depth, uint8_t stencil = 0) {
        rhiCmdClearAttachment(c(), RHI_ATTACHMENT_DEPTH_STENCIL, x, y, width, height, nullptr, depth, stencil);
    }
    void clearDepth(TextureHandle texture, float depth, uint8_t stencil = 0, uint32_t mip = 0, uint32_t layer = 0) {
        rhiCmdClearTexture(c(), texture.c(), mip, layer, nullptr, depth, stencil);
    }
    void copyTextureToBuffer(BufferHandle dst, uint64_t dstOffset, uint32_t rowPitch, TextureHandle src) {
        rhiCmdCopyTextureToBuffer(c(), dst.c(), dstOffset, rowPitch, src.c(), nullptr);  // all of mip 0, layer 0
    }

    RhiCommandList* c() const { return m_c; }

private:
    RhiCommandList* m_c = nullptr;
};
static_assert(sizeof(CommandList) == sizeof(RhiCommandList*) && std::is_trivially_copyable_v<CommandList>);

// RHI-039 (DR-0021): interop. An OS handle the caller owns once exported.
using ExternalHandle = RhiExternalHandle;
inline void closeExternalHandle(const ExternalHandle& h) { rhiCloseExternalHandle(&h); }

struct ImportBufferDesc {
    ExternalHandle handle{};
    uint64_t size = 0;
    uint32_t usage = 0;  // 0: storage
    const char* debugName = nullptr;
    RhiImportBufferDesc c() const { return {sizeof(RhiImportBufferDesc), usage, handle, size, debugName}; }
};

// A timeline shared with other devices and processes. Destroy it only after
// the submissions that use it have completed.
class SharedTimeline {
public:
    explicit SharedTimeline(RhiSharedTimeline* c) : m_c(c) {}
    ~SharedTimeline() { rhiDestroySharedTimeline(m_c); }
    SharedTimeline(const SharedTimeline&) = delete;
    SharedTimeline& operator=(const SharedTimeline&) = delete;
    uint64_t value() { return rhiGetSharedTimelineValue(c()); }
    void signal(uint64_t v) { rhiSignalSharedTimeline(c(), v); }
    bool wait(uint64_t v, uint64_t timeoutNs = UINT64_MAX) { return rhiWaitSharedTimeline(c(), v, timeoutNs) != 0; }
    Result<ExternalHandle> exportHandle() {
        ExternalHandle h{};
        if (RhiResult r = rhiExportSharedTimeline(c(), &h); r != RHI_SUCCESS) return lastError(r);
        return h;
    }
    RhiSharedTimeline* c() const { return m_c; }

private:
    RhiSharedTimeline* m_c;
};
using SharedTimelinePtr = std::unique_ptr<SharedTimeline>;
struct TimelinePoint {
    SharedTimeline* timeline;
    uint64_t value;
    uint64_t reserved[2] = {};  // RhiTimelinePoint's layout (ABI 0.22): zero
};

// RHI-018: a pipeline cache (rhi.h). Owned through PipelineCachePtr; outlive
// it only with pipelines (they do not keep it).
class PipelineCache {
public:
    PipelineCache(RhiDevice* d, RhiPipelineCache* c) : m_dev(d), m_c(c) {}
    ~PipelineCache() { rhiDestroyPipelineCache(m_dev, m_c); }
    PipelineCache(const PipelineCache&) = delete;
    PipelineCache& operator=(const PipelineCache&) = delete;
    bool loaded() const { return rhiPipelineCacheLoaded(m_c) != 0; }  // the blob was accepted
    Result<std::vector<std::byte>> data() const {
        size_t n = 0;
        if (RhiResult r = rhiGetPipelineCacheData(m_dev, m_c, nullptr, &n); r != RHI_SUCCESS) return lastError(r);
        std::vector<std::byte> out(n);
        if (RhiResult r = rhiGetPipelineCacheData(m_dev, m_c, out.data(), &n); r != RHI_SUCCESS) return lastError(r);
        out.resize(n);
        return out;
    }
    RhiPipelineCache* c() const { return m_c; }

private:
    RhiDevice* m_dev;
    RhiPipelineCache* m_c;
};
using PipelineCachePtr = std::unique_ptr<PipelineCache>;

class Device {
public:
    explicit Device(RhiDevice* c) : m_c(c) {}
    ~Device() { rhiDestroyDevice(m_c); }
    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;
    Backend backend() const { return Backend(rhiGetBackend(c())); }
    uint32_t formatSupport(Format f) const { return rhiGetFormatSupport(c(), RhiFormat(f)); }
    Capabilities capabilities() const {
        RhiCapabilities k{};
        k.struct_size = sizeof k;
        rhiGetCapabilities(c(), &k);
        return {k.features, k.max_resource_descriptors, k.max_sampler_descriptors, k.unified_memory != 0,
                k.max_storage_buffer_range, k.min_subgroup_size, k.max_subgroup_size, k.max_shared_memory_bytes,
                k.host_coherent != 0, k.min_buffer_granularity, k.accel_instance_bytes};
    }

    Result<BufferHandle> createBuffer(const BufferDesc& d) { return make<BufferHandle>(rhiCreateBuffer, d.c()); }
    Result<TextureHandle> createTexture(const TextureDesc& d) { return make<TextureHandle>(rhiCreateTexture, d.c()); }
    // RHI-064: destroyed with destroy(TextureHandle), before its texture.
    Result<TextureHandle> createTextureView(const TextureViewDesc& d) {
        return make<TextureHandle>(rhiCreateTextureView, d.c());
    }
    Result<SamplerHandle> createSampler(const SamplerDesc& d) { return make<SamplerHandle>(rhiCreateSampler, d.c()); }
    Result<PipelineHandle> createComputePipeline(const ComputePipelineDesc& d) {
        return make<PipelineHandle>(rhiCreateComputePipeline, d.c());
    }
    Result<PipelineHandle> createGraphicsPipeline(const GraphicsPipelineDesc& d) {
        return make<PipelineHandle>(rhiCreateGraphicsPipeline, d.c());
    }
    void destroy(BufferHandle h) { rhiDestroyBuffer(c(), h.c()); }
    void destroy(TextureHandle h) { rhiDestroyTexture(c(), h.c()); }
    void destroy(SamplerHandle h) { rhiDestroySampler(c(), h.c()); }
    void destroy(PipelineHandle h) { rhiDestroyPipeline(c(), h.c()); }
    void* mappedPointer(BufferHandle h) { return rhiMapBuffer(c(), h.c()); }
    // RHI-039: coherence for mapped memory (rhi.h); no-ops where coherent.
    void flushBuffer(BufferHandle h, uint64_t offset = 0, uint64_t size = UINT64_MAX) {
        rhiFlushBuffer(c(), h.c(), offset, size);
    }
    void invalidateBuffer(BufferHandle h, uint64_t offset = 0, uint64_t size = UINT64_MAX) {
        rhiInvalidateBuffer(c(), h.c(), offset, size);
    }
    // RHI-034: a heap index over part of a buffer; its range; GPU addresses.
    Result<BufferHandle> createBufferView(BufferHandle b, uint64_t offset, uint64_t size) {
        RhiBuffer out{};
        if (RhiResult r = rhiCreateBufferView(c(), b.c(), offset, size, &out); r != RHI_SUCCESS) return lastError(r);
        return BufferHandle::from(out);
    }
    uint64_t bufferShaderRange(BufferHandle b) { return rhiGetBufferShaderRange(c(), b.c()); }
    uint64_t bufferAddress(BufferHandle b) { return rhiGetBufferAddress(c(), b.c()); }

    // RHI-006: GPU timestamps.
    Result<TimestampHeapHandle> createTimestampHeap(uint32_t count) {
        RhiTimestampHeap out{};
        if (RhiResult r = rhiCreateTimestampHeap(c(), count, &out); r != RHI_SUCCESS) return lastError(r);
        return TimestampHeapHandle::from(out);
    }
    void destroy(TimestampHeapHandle h) { rhiDestroyTimestampHeap(c(), h.c()); }
    // RHI-020
    // RHI-022: acceleration structures (rhi.h). Inputs are the C struct,
    // with struct_size set (accelInputs() does it).
    static RhiAccelBuildInputs accelInputs(RhiAccelType type) {
        RhiAccelBuildInputs in{};
        in.struct_size = sizeof in;
        in.type = type;
        in.flags = RHI_ACCEL_PREFER_FAST_TRACE;
        return in;
    }
    Result<RhiAccelSizes> accelStructSizes(const RhiAccelBuildInputs& in) {
        RhiAccelSizes s{};
        s.struct_size = sizeof s;
        if (RhiResult r = rhiGetAccelStructSizes(c(), &in, &s); r != RHI_SUCCESS) return lastError(r);
        return s;
    }
    Result<AccelStructHandle> createAccelStruct(RhiAccelType type, uint64_t size, const char* debugName = nullptr) {
        RhiAccelStructDesc d{};
        d.struct_size = sizeof d;
        d.type = type;
        d.size = size;
        d.debug_name = debugName;
        RhiAccelStruct out{};
        if (RhiResult r = rhiCreateAccelStruct(c(), &d, &out); r != RHI_SUCCESS) return lastError(r);
        return AccelStructHandle::from(out);
    }
    void destroy(AccelStructHandle a) { rhiDestroyAccelStruct(c(), a.c()); }
    Result<void> writeAccelInstances(std::span<const RhiAccelInstance> instances, void* dst) {
        return check(rhiWriteAccelInstances(c(), instances.data(), uint32_t(instances.size()), dst));
    }
    uint64_t accelStructReference(AccelStructHandle blas) { return rhiGetAccelStructReference(c(), blas.c()); }
    // RHI-018: from a blob a previous run saved (PipelineCache::data), or empty.
    Result<PipelineCachePtr> createPipelineCache(std::span<const std::byte> blob = {}, const char* debugName = nullptr) {
        RhiPipelineCacheDesc d{};
        d.struct_size = sizeof d;
        d.data = blob.data();
        d.size = blob.size();
        d.debug_name = debugName;
        RhiPipelineCache* out = nullptr;
        if (RhiResult r = rhiCreatePipelineCache(c(), &d, &out); r != RHI_SUCCESS) return lastError(r);
        PipelineCachePtr p(new (std::nothrow) PipelineCache(c(), out));
        if (!p) {
            rhiDestroyPipelineCache(c(), out);
            return std::unexpected(Error{ErrorCode::OutOfMemory, "out of memory: the C++ object for a pipeline cache"});
        }
        return p;
    }
    Result<QueryHeapHandle> createQueryHeap(RhiQueryType type, uint32_t count) {
        RhiQueryHeap out{};
        if (RhiResult r = rhiCreateQueryHeap(c(), type, count, &out); r != RHI_SUCCESS) return lastError(r);
        return QueryHeapHandle::from(out);
    }
    void destroy(QueryHeapHandle h) { rhiDestroyQueryHeap(c(), h.c()); }
    // queryWords per query: 1 for occlusion, 6 (RhiPipelineStatistics) for statistics.
    Result<void> readQueries(QueryHeapHandle h, uint32_t first, uint32_t count, uint64_t* results) {
        return check(rhiReadQueries(c(), h.c(), first, count, results));
    }

    // RHI-019a (DR-0025): memory blocks the caller owns, and what a resource
    // needs from one.
    Result<MemoryBlockHandle> createMemoryBlock(const MemoryBlockDesc& d) {
        return make<MemoryBlockHandle>(rhiCreateMemoryBlock, d.c());
    }
    void destroy(MemoryBlockHandle h) { rhiDestroyMemoryBlock(c(), h.c()); }
    Result<MemoryRequirements> bufferRequirements(const BufferDesc& d) {
        const RhiBufferDesc in = d.c();
        RhiMemoryRequirements out{sizeof out, 0, 0, 0};
        if (RhiResult r = rhiGetBufferRequirements(c(), &in, &out); r != RHI_SUCCESS) return lastError(r);
        return MemoryRequirements{out.size, out.alignment, out.block_flags};
    }
    Result<MemoryRequirements> textureRequirements(const TextureDesc& d) {
        const RhiTextureDesc in = d.c();
        RhiMemoryRequirements out{sizeof out, 0, 0, 0};
        if (RhiResult r = rhiGetTextureRequirements(c(), &in, &out); r != RHI_SUCCESS) return lastError(r);
        return MemoryRequirements{out.size, out.alignment, out.block_flags};
    }
    Result<void> readTimestamps(TimestampHeapHandle h, uint32_t first, std::span<uint64_t> ticks) {
        if (RhiResult r = rhiReadTimestamps(c(), h.c(), first, uint32_t(ticks.size()), ticks.data()); r != RHI_SUCCESS)
            return lastError(r);
        return {};
    }
    uint64_t timestampFrequency() const { return rhiGetTimestampFrequency(c()); }
    // A storage texture's per-mip storage index (RHI-005).
    Result<uint32_t> storageIndex(TextureHandle t, uint32_t mip) {
        uint32_t out = 0;
        if (RhiResult r = rhiGetTextureStorageIndex(c(), t.c(), mip, &out); r != RHI_SUCCESS) return lastError(r);
        return out;
    }

    // An empty CommandList (false) when refused; rhiGetLastErrorMessage says
    // why. beginCommandListChecked returns that reason as a Result.
    CommandList beginCommandList(QueueType q) { return CommandList(rhiBeginCommandList(c(), RhiQueue(q))); }
    Result<CommandList> beginCommandListChecked(QueueType q) {
        if (CommandList cl = beginCommandList(q)) return cl;
        return lastError(RHI_ERROR_INVALID_ARGUMENT);
    }
    // RHI-043: a begun list ended without running it (rhi.h).
    void discard(CommandList cl) { rhiDiscardCommandList(c(), cl.c()); }
    TimelineValue submit(QueueType q, std::span<const CommandList> lists, std::span<const QueueWait> waits = {},
                         std::span<const TimelinePoint> sharedWaits = {}, std::span<const TimelinePoint> sharedSignals = {}) {
        // The C pointers copied, never the caller's array reinterpreted
        // (RHI-062): a few nanoseconds against a submit's microseconds.
        RhiCommandList* local[8];
        std::vector<RhiCommandList*> many;
        RhiCommandList** cls = local;
        if (lists.size() > std::size(local)) {
            many.resize(lists.size());
            cls = many.data();
        }
        for (size_t i = 0; i < lists.size(); ++i) cls[i] = lists[i].c();
        if (waits.empty() && sharedWaits.empty() && sharedSignals.empty()) {  // no vectors for the common case
            RhiSubmitDesc s{};
            s.struct_size = sizeof s;
            s.queue = RhiQueue(q);
            s.lists = cls;
            s.list_count = uint32_t(lists.size());
            return rhiQueueSubmit(c(), &s);
        }
        std::vector<RhiQueueWait> qw(waits.size());
        for (size_t i = 0; i < waits.size(); ++i) qw[i] = {RhiQueue(waits[i].queue), 0, waits[i].value};
        // reserved passed on as given: the validation device reports non-zero words.
        auto point = [](const TimelinePoint& p) {
            return RhiTimelinePoint{p.timeline ? p.timeline->c() : nullptr, p.value, {p.reserved[0], p.reserved[1]}};
        };
        std::vector<RhiTimelinePoint> points;
        points.reserve(sharedWaits.size() + sharedSignals.size());
        for (const TimelinePoint& p : sharedWaits) points.push_back(point(p));
        for (const TimelinePoint& p : sharedSignals) points.push_back(point(p));
        RhiSubmitDesc s{};
        s.struct_size = sizeof s;
        s.queue = RhiQueue(q);
        s.lists = cls;
        s.list_count = uint32_t(lists.size());
        s.waits = qw.data();
        s.wait_count = uint32_t(qw.size());
        s.shared_waits = points.data();
        s.shared_wait_count = uint32_t(sharedWaits.size());
        s.shared_signals = points.data() + sharedWaits.size();
        s.shared_signal_count = uint32_t(sharedSignals.size());
        return rhiQueueSubmit(c(), &s);
    }
    TimelineValue submit(QueueType q, CommandList cl) { return submit(q, std::span<const CommandList>(&cl, 1)); }
    // RHI-039: interop (rhi.h).
    Result<ExternalHandle> exportBuffer(BufferHandle b) {
        ExternalHandle h{};
        if (RhiResult r = rhiExportBuffer(c(), b.c(), &h); r != RHI_SUCCESS) return lastError(r);
        return h;
    }
    Result<BufferHandle> importBuffer(const ImportBufferDesc& d) { return make<BufferHandle>(rhiImportBuffer, d.c()); }
    Result<SharedTimelinePtr> createSharedTimeline(uint64_t initial = 0) {
        RhiSharedTimeline* t = nullptr;
        if (RhiResult r = rhiCreateSharedTimeline(c(), initial, &t); r != RHI_SUCCESS) return lastError(r);
        return own<SharedTimeline>(t, rhiDestroySharedTimeline);
    }
    Result<SharedTimelinePtr> importSharedTimeline(const ExternalHandle& h) {
        RhiSharedTimeline* t = nullptr;
        if (RhiResult r = rhiImportSharedTimeline(c(), &h, &t); r != RHI_SUCCESS) return lastError(r);
        return own<SharedTimeline>(t, rhiDestroySharedTimeline);
    }
    TimelineValue completedValue(QueueType q) const { return rhiGetCompletedValue(c(), RhiQueue(q)); }
    // DeviceLost if the device is (or becomes) lost; the wait then returns
    // at once (RHI-032).
    Result<void> wait(QueueType q, TimelineValue v) { return check(rhiWait(c(), RhiQueue(q), v)); }
    Result<void> waitIdle() { return check(rhiWaitIdle(c())); }
    // Empty while healthy; DeviceLost and its reason once lost.
    Result<void> status() const { return check(rhiGetDeviceStatus(c())); }
    // Loses the device on purpose, to test the caller's handling of it.
    void simulateLoss() { rhiSimulateDeviceLoss(c()); }
    // RHI-017: the reason and the platform's evidence for a loss, as text
    // (rhiGetDeviceLostReport); empty while the device is healthy.
    Result<std::string> lostReport() const {
        size_t n = 0;
        if (RhiResult r = rhiGetDeviceLostReport(c(), nullptr, &n); r != RHI_SUCCESS) return lastError(r);
        std::string text(n, '\0');
        if (RhiResult r = rhiGetDeviceLostReport(c(), text.data(), &n); r != RHI_SUCCESS) return lastError(r);
        text.resize(n ? n - 1 : 0);  // without the NUL
        return text;
    }
    // RHI-033: the memory blocks behind every resource, per MemoryKind.
    RhiMemoryStats memoryStats() const {
        RhiMemoryStats m{};
        m.struct_size = sizeof m;
        rhiGetMemoryStats(c(), &m);
        return m;
    }
    // RHI-019c: the OS's budget and this process's usage.
    Result<RhiMemoryBudget> memoryBudget() const {
        RhiMemoryBudget b{};
        b.struct_size = sizeof b;
        if (RhiResult r = rhiGetMemoryBudget(c(), &b); r != RHI_SUCCESS) return lastError(r);
        return b;
    }

    // RHI-063: native interop (rhi.h), for layers built on librhi.
    RhiNativeHandles nativeHandles() const {
        RhiNativeHandles h{};
        h.struct_size = sizeof h;
        rhiGetNativeHandles(c(), &h);
        return h;
    }
    Result<TextureHandle> importNativeTexture(RhiNativeTextureDesc d) {
        d.struct_size = sizeof d;
        return make<TextureHandle>(rhiImportNativeTexture, d);
    }
    Result<void> addNextSubmitWait(QueueType q, void* nativeSemaphore, uint32_t stages = Stage_All) {
        return check(rhiQueueAddNextSubmitWait(c(), RhiQueue(q), nativeSemaphore, stages));
    }
    TimelineValue signal(QueueType q, void* nativeSemaphore = nullptr) { return rhiQueueSignal(c(), RhiQueue(q), nativeSemaphore); }
    // f(void* nativeQueue) while nothing else submits to q; f makes native
    // calls only (a librhi call inside it is refused). Returns q's submitted
    // value read under the lock (0 if refused).
    template <class F>
    TimelineValue runQueueLocked(QueueType q, F&& f) {
        using Fn = std::remove_reference_t<F>;
        return rhiQueueRunLocked(c(), RhiQueue(q), [](void* queue, void* user) { (*static_cast<Fn*>(user))(queue); }, &f);
    }
    TimelineValue submittedValue(QueueType q) const { return rhiGetSubmittedValue(c(), RhiQueue(q)); }
    // ABI 0.43: submissions the platform refused without a loss (rhi.h).
    uint64_t refusedSubmitCount() const { return rhiGetRefusedSubmitCount(c()); }
    void reportLost() { rhiReportDeviceLost(c()); }

    RhiDevice* c() const { return m_c; }

private:
    RhiDevice* m_c;
    static Result<void> check(RhiResult r) {
        if (r != RHI_SUCCESS) return lastError(r);
        return {};
    }
    template <class H, class F, class D>
    Result<H> make(F fn, const D& desc) {
        decltype(H{}.c()) out{};
        if (RhiResult r = fn(c(), &desc, &out); r != RHI_SUCCESS) return lastError(r);
        return H::from(out);
    }
};
using DevicePtr = std::unique_ptr<Device>;

// RHI-062: a begun list that is either submitted (submit()) or, when the
// scope ends without a submission, discarded: never left open, holding the
// reuse of everything destroyed after it was begun (rhi.h, RHI-043). A
// refused submission leaves it open, so it is discarded at the end too.
class ScopedCommandList {
public:
    ScopedCommandList(Device& dev, QueueType q) : m_dev(&dev), m_queue(q), m_cl(dev.beginCommandList(q)) {}
    ~ScopedCommandList() {
        if (m_cl) m_dev->discard(m_cl);
    }
    ScopedCommandList(ScopedCommandList&& o) noexcept : m_dev(o.m_dev), m_queue(o.m_queue), m_cl(o.m_cl) {
        o.m_cl = nullptr;
    }
    ScopedCommandList(const ScopedCommandList&) = delete;
    ScopedCommandList& operator=(const ScopedCommandList&) = delete;
    ScopedCommandList& operator=(ScopedCommandList&&) = delete;

    explicit operator bool() const { return bool(m_cl); }  // false: the begin was refused
    CommandList* operator->() { return &m_cl; }
    CommandList get() const { return m_cl; }
    // 0 when refused (the list stays open, and is discarded at the end).
    TimelineValue submit(std::span<const QueueWait> waits = {}) {
        const TimelineValue v = m_dev->submit(m_queue, std::span<const CommandList>(&m_cl, 1), waits);
        if (v) m_cl = nullptr;
        return v;
    }

private:
    Device* m_dev;
    QueueType m_queue;
    CommandList m_cl;
};

// Checks the linked library speaks this header's ABI before anything else.
inline Result<DevicePtr> createDevice(const DeviceDesc& d) {
    if ((rhiGetAbiVersion() >> 16) != RHI_ABI_VERSION_MAJOR)
        return std::unexpected(Error{ErrorCode::AbiMismatch, "librhi's ABI major version differs from rhi.h"});
    RhiDeviceDesc c{};
    c.struct_size = sizeof c;
    c.abi_version = RHI_ABI_VERSION;
    c.backend = RhiBackend(d.backend);
    c.disable_validation = d.disableValidation;
    c.on_validation = d.onValidationError;
    c.validation_user = d.validationUser;
    c.placed_only = d.placedOnly;
    c.device_block_bytes = d.deviceBlockBytes;
    c.host_block_bytes = d.hostBlockBytes;
    c.cpu_allocator = d.cpuAllocator;
    c.max_resources = d.maxResources;
    c.vulkan_instance_extensions = d.vulkanInstanceExtensions.data();
    c.vulkan_instance_extension_count = uint32_t(d.vulkanInstanceExtensions.size());
    c.vulkan_device_extensions = d.vulkanDeviceExtensions.data();
    c.vulkan_device_extension_count = uint32_t(d.vulkanDeviceExtensions.size());
    RhiDevice* out = nullptr;
    if (RhiResult r = rhiCreateDevice(&c, &out); r != RHI_SUCCESS) return lastError(r);
    return own<Device>(out, rhiDestroyDevice);
}

}  // namespace rhi
