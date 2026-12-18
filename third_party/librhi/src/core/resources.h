// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// rhi/resources.h — resource and pipeline descriptions.
//
// No views, no binding layouts: a created resource is immediately addressable
// by its handle's index. Pipelines are built from cooked bytes, never source
// (design-api.md §4.5).
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "core/pipeline_cache.h"
#include "core/sync.h"
#include "core/types.h"

namespace rhi::core {

enum class MemoryKind : uint8_t {
    DeviceLocal,  // GPU only
    Upload,       // CPU writes, GPU reads (ring buffers, staging)
    Readback,     // GPU writes, CPU reads (oracles, queries)
};

enum BufferUsage : uint32_t {
    BufferUsage_Storage = 1u << 0,   // read/write from shaders by index
    BufferUsage_Indirect = 1u << 1,  // indirect args / count buffers
    BufferUsage_Index = 1u << 2,
    BufferUsage_CopySrc = 1u << 3,
    BufferUsage_CopyDst = 1u << 4,
    BufferUsage_AccelStructure = 1u << 5,  // G7; designed now (design-raytracing.md)
};

// RHI-040: the one queue that may write a buffer (copies, shaders, anything).
// Any queue may read it. Any: several queues write it; it then costs a
// placement of its own on D3D12 (64 KB without tight alignment).
enum class BufferWriter : uint8_t { Graphics = 0, Compute = 1, Copy = 2, Any = 3 };

struct BufferDesc {
    uint64_t size = 0;
    uint32_t usage = BufferUsage_Storage;
    MemoryKind memory = MemoryKind::DeviceLocal;
    const char* debugName = nullptr;
    // RHI-034: a storage buffer larger than one heap index can show a shader
    // (Capabilities::maxStorageBufferRange) is refused unless this is set;
    // then its index shows the first maxStorageBufferRange bytes, and buffer
    // views reach the rest.
    bool allowPartialShaderRange = false;
    // RHI-039 (DR-0021), Feature::ExternalMemory: the buffer may be exported
    // to another device or process. It gets a dedicated allocation.
    bool exportable = false;
    // RHI-040: the queue that writes it. Validation reports a write the RHI
    // sees (a copy, a barrier into a write) from another queue.
    BufferWriter writer = BufferWriter::Graphics;
    // RHI-019a (DR-0025): placed at `blockOffset` in the caller's block, a
    // multiple of the requirements' alignment. The block's memory kind must be
    // `memory`. None: librhi's own allocator places it, as before.
    MemoryBlockHandle block{};
    uint64_t blockOffset = 0;
};

// RHI-019a (DR-0025): one driver allocation the caller creates and owns
// (a VkDeviceMemory, an ID3D12Heap, a placement MTLHeap). Resources are
// placed in it at offsets the caller chooses; librhi allocates nothing for
// them. Textures need a DeviceLocal block.
enum MemoryBlockFlags : uint32_t {
    // It may hold multisampled textures (RHI-013): D3D12 aligns such a heap
    // to 4 MB. A requirement's blockFlags says when a resource needs it.
    MemoryBlockFlag_Msaa = 1u << 0,
};
struct MemoryBlockDesc {
    uint64_t size = 0;
    MemoryKind memory = MemoryKind::DeviceLocal;
    uint32_t flags = 0;  // MemoryBlockFlags
    const char* debugName = nullptr;
};
// RHI-019c: how much memory the OS lets this process use, and how much it
// uses, as the OS counts it (every allocation, librhi's and anyone else's in
// the process). Local is the GPU's own memory (all of it on unified memory);
// non-local, system memory a discrete GPU reaches (0 on unified memory).
struct MemoryBudget {
    bool unified = false;
    uint64_t localBudget = 0, localUsage = 0;
    uint64_t nonlocalBudget = 0, nonlocalUsage = 0;
};
// What a resource needs from a block: its bytes there, the alignment of its
// offset, and the block flags.
struct MemoryRequirements {
    uint64_t size = 0, alignment = 0;
    uint32_t blockFlags = 0;
};

// RHI-039: an OS handle that carries memory or a timeline across devices and
// processes. Each backend has its own kind; an import takes only its own.
enum class ExternalHandleType : uint32_t {
    None = 0,
    VulkanOpaqueFd = 1,      // a file descriptor (Linux, Android)
    VulkanOpaqueWin32 = 2,   // an NT handle (Windows)
    D3D12NtHandle = 3,       // an NT handle from CreateSharedHandle
    MetalSharedMemoryFd = 4, // a file descriptor of shared memory (a buffer)
    MetalSharedEvent = 5,    // a retained MTLSharedEventHandle (crosses processes through XPC)
};
struct ExternalHandle {
    ExternalHandleType type = ExternalHandleType::None;
    uint64_t value = 0;  // the fd, HANDLE or object
    uint64_t size = 0;   // memory: the allocation's bytes, which an import must give back
};
// Closes a handle the caller owns (an export's result). Never needed for one
// passed to an import: imports never take ownership.
void closeExternalHandle(const ExternalHandle& h);

struct ImportBufferDesc {
    ExternalHandle handle;
    uint64_t size = 0;  // the buffer's bytes (at most handle.size)
    uint32_t usage = BufferUsage_Storage;
    const char* debugName = nullptr;
};

// Where a buffer view must start within its buffer (Vulkan's
// minStorageBufferOffsetAlignment is at most 256; D3D12 needs 16, Metal 4).
inline constexpr uint64_t kBufferViewAlignment = 256;

// RHI-034: refuse silent truncation. Returns the message, or null when fine.
inline Message shaderRangeProblem(const BufferDesc& d, uint64_t maxStorageBufferRange) {
    if ((d.usage & BufferUsage_Storage) && d.size > maxStorageBufferRange && !d.allowPartialShaderRange)
        return "the buffer is larger than one heap index shows a shader on this device "
               "(Capabilities::maxStorageBufferRange): set allowPartialShaderRange and reach the rest "
               "through buffer views, or split it";
    return {};
}

// RHI-034: a view's arguments, checked the same way on every backend.
inline Message bufferViewProblem(uint64_t bufferSize, uint64_t offset, uint64_t size, uint64_t maxRange) {
    if (size == 0 || size % 4) return "a buffer view's size must be a non-zero multiple of 4";
    if (offset % kBufferViewAlignment) return "a buffer view's offset must be a multiple of 256";
    if (offset > bufferSize || size > bufferSize - offset) return "a buffer view reaches past the end of its buffer";
    if (size > maxRange) return "a buffer view is larger than one heap index shows a shader on this device";
    return {};
}

enum class Format : uint16_t {
    Unknown,
    RGBA8Unorm,
    RGBA8Srgb,
    BGRA8Unorm,
    BGRA8Srgb,
    RGBA16Float,
    RGBA32Float,
    R32Uint,
    R32Float,
    RG32Uint,  // 64-bit visibility buffer on devices without Atomic64 images
    D32Float,
    BC7Unorm,
    BC7Srgb,
    // RHI-008: appended, so no earlier value moves (rhi.h's numbers).
    BC1Unorm,
    BC1Srgb,
    BC2Unorm,
    BC2Srgb,
    BC3Unorm,
    BC3Srgb,
    BC4Unorm,
    BC4Snorm,
    BC5Unorm,
    BC5Snorm,
    R8Unorm,
    RG8Unorm,
    R16Float,
    RG16Float,
    D24UnormS8Uint,
    D32FloatS8Uint,
    R64Uint,  // 64-bit atomics on storage textures (Feature::Atomic64): the visibility buffer
    // RHI-014 (ABI 0.33), appended.
    R8Uint,
    R16Uint,
    R16Unorm,
    RG16Unorm,
    RGBA16Unorm,
    RG32Float,
    RGB10A2Unorm,
    RG11B10Float,
    D16Unorm,
    BC6HUfloat,
    BC6HSfloat,
    // RHI-067 (ABI 0.47), appended.
    R8Snorm,
    RG8Snorm,
    RGBA8Snorm,
    R16Snorm,
    RG16Snorm,
    RGBA16Snorm,
    R8Sint,
    RG8Uint,
    RG8Sint,
    RGBA8Uint,
    RGBA8Sint,
    R16Sint,
    RG16Uint,
    RG16Sint,
    RGBA16Uint,
    RGBA16Sint,
    R32Sint,
    RG32Sint,
    RGBA32Uint,
    RGBA32Sint,
};

enum TextureUsage : uint32_t {
    TextureUsage_Sampled = 1u << 0,
    TextureUsage_Storage = 1u << 1,
    TextureUsage_RenderTarget = 1u << 2,
    TextureUsage_DepthStencil = 1u << 3,
    TextureUsage_CopyDst = 1u << 4,
    TextureUsage_FormatViews = 1u << 5,  // RHI-064: views may use the sRGB or linear twin
};

enum class TextureDimension : uint8_t { Tex2D, Tex3D, Cube };

// RHI-064 (DR-0026): a second bindless index over part of a texture.
enum class TextureViewType : uint8_t { Same, Tex2D, Tex2DArray, Cube, Tex3D };
struct TextureViewDesc {
    TextureHandle texture{};
    TextureViewType type = TextureViewType::Same;
    Format format = Format::Unknown;  // Unknown: the texture's
    uint32_t usage = TextureUsage_Sampled;
    uint32_t baseMip = 0, mipCount = 0;      // a count of 0: to the last
    uint32_t baseLayer = 0, layerCount = 0;  // a count of 0: to the last
    const char* debugName = nullptr;
};

struct TextureDesc {
    TextureDimension dimension = TextureDimension::Tex2D;
    Format format = Format::RGBA8Unorm;
    uint32_t width = 1, height = 1, depthOrLayers = 1, mipLevels = 1;
    uint32_t usage = TextureUsage_Sampled;
    const char* debugName = nullptr;
    // RHI-041 (DR-0022): the layout the texture is in between command lists.
    // Undefined means "from its usage" (homeLayout below).
    Layout homeLayout = Layout::Undefined;
    // RHI-013: 1, or 2, 4 or 8 for a render target or depth texture the format
    // supports at that count (FormatSupport_Msaa*). One mip, one layer.
    uint32_t sampleCount = 1;
    // RHI-019a (DR-0025): placed in the caller's DeviceLocal block (see
    // BufferDesc). None: librhi's own allocator.
    MemoryBlockHandle block{};
    uint64_t blockOffset = 0;
};

// RHI-041: a texture's home. Given, or from its usage: what it is mostly
// used as between lists, so most lists need no transition for it.
inline Layout homeLayout(uint32_t usage, Layout given) {
    if (given != Layout::Undefined) return given;
    if (usage & TextureUsage_Sampled) return Layout::ShaderRead;
    if (usage & TextureUsage_Storage) return Layout::General;
    if (usage & TextureUsage_RenderTarget) return Layout::ColorTarget;
    if (usage & TextureUsage_DepthStencil) return Layout::DepthTarget;
    return Layout::Common;  // copies only
}

// Whether a texture of this usage may live in `home` (the validation
// device reports one that may not).
inline bool homeAllowed(uint32_t usage, Layout home) {
    if (!validLayout(home)) return false;
    switch (home) {
        case Layout::Undefined: return false;
        case Layout::General: return (usage & TextureUsage_Storage) != 0;
        case Layout::ShaderRead: return (usage & TextureUsage_Sampled) != 0;
        case Layout::ColorTarget: return (usage & TextureUsage_RenderTarget) != 0;
        case Layout::DepthTarget: return (usage & TextureUsage_DepthStencil) != 0;
        // RHI-058 (review S02): Present is a swapchain image's home only, and
        // those are never made by createTexture.
        case Layout::Present: return false;
        // RHI-059 (review 2026-10-17): a copy into a texture needs CopyDst
        // usage, so its home may be CopyDst only with it. A copy source needs
        // no flag.
        case Layout::CopyDst: return (usage & TextureUsage_CopyDst) != 0;
        case Layout::CopySrc: return true;  // a copy source needs no flag
        case Layout::Common: return true;
    }
    // RHI-061 (review 2026-10-19): a value outside Layout is refused, never
    // accepted as a home: each backend's conversion would make it UNDEFINED.
    return false;
}

// RHI-063: the native objects under a device (rhi.h RhiNativeHandles).
struct NativeHandles {
    void* device = nullptr;
    void* queues[3] = {};
    void* vkInstance = nullptr;
    void* vkPhysicalDevice = nullptr;
    uint32_t vkQueueFamilies[3] = {};
    void* vkGetInstanceProc = nullptr;
    std::span<const char* const> vkInstanceExtensions, vkDeviceExtensions;  // every one enabled
};

// RHI-063: a native image as a texture (rhi.h RhiNativeTextureDesc). 2D, one
// mip, one layer, one sample. Its home may be Present, which no created
// texture's may (an image someone presents).
struct NativeTextureDesc {
    void* image = nullptr;
    Format format = Format::Unknown;
    uint32_t width = 0, height = 0;
    uint32_t usage = 0;
    Layout homeLayout = Layout::Undefined;  // Undefined: from usage
    bool undefinedNow = false;              // Vulkan: brought home before its first use
    bool residentElsewhere = false;         // Metal: the caller keeps it resident
    const char* debugName = nullptr;
};
inline bool nativeHomeAllowed(uint32_t usage, Layout home) { return home == Layout::Present || homeAllowed(usage, home); }

enum class Filter : uint8_t { Nearest, Linear };
enum class AddressMode : uint8_t { Repeat, Clamp, Mirror, ClampToBorder };
enum class BorderColor : uint8_t { TransparentBlack, OpaqueBlack, OpaqueWhite };  // RHI-066
enum class SamplerReduction : uint8_t { Average, Min, Max };                     // RHI-066: Min, Max need the feature
enum class CompareOp : uint8_t;

struct SamplerDesc {
    Filter minMag = Filter::Linear;
    Filter mip = Filter::Linear;
    AddressMode address = AddressMode::Repeat;  // U (and V, W unless given below)
    AddressMode addressV = AddressMode::Repeat, addressW = AddressMode::Repeat;
    float maxAnisotropy = 1.0f;
    CompareOp compare{};  // Default: not a comparison sampler (RHI-066: any test)
    BorderColor border = BorderColor::TransparentBlack;
    SamplerReduction reduction = SamplerReduction::Average;
    float lodBias = 0.0f, minLod = 0.0f, maxLod = 1000.0f;  // maxLod 1000: every level
};

// Cooked bytes for exactly one backend: DXIL, SPIR-V or metallib.
struct ShaderBytes {
    std::span<const std::byte> code;
    const char* entryPoint = "main";
};

// RHI-039: one specialisation constant, by its id (Slang [vk::constant_id(N)];
// a Metal function constant index), with 32 bits of value: the bits of a
// uint, int or float, or 0/1 for a bool.
struct SpecConstant {
    uint32_t id;
    uint32_t value;
    uint32_t reserved[2] = {};  // RHI-044: RhiSpecConstant's layout; zero (the C API refuses others)
};

struct ComputePipelineDesc {
    ShaderBytes compute;
    // RHI-037: zero means the shader's [numthreads], read from the SPIR-V,
    // the DXIL, or a sized metallib package (tools/rhi_threads pack); a
    // non-zero size must equal it (refused otherwise). A bare metallib states
    // none, so there it is required.
    uint32_t threadsPerGroup[3] = {0, 0, 0};
    const char* debugName = nullptr;
    // RHI-039 (DR-0021). Feature::SpecializationConstants.
    std::span<const SpecConstant> specialization;
    // Feature::SubgroupSizeControl: 0, or the subgroup (wave, SIMD-group)
    // size the shader must run with; refused where the device cannot.
    uint32_t requiredSubgroupSize = 0;
    // Every subgroup is full: the group's x size must be a multiple of the
    // subgroup size (the required one, or the device's maximum).
    bool fullSubgroups = false;
    PipelineCache* cache = nullptr;  // RHI-018: optional; from Device::createPipelineCache
};

enum class CullMode : uint8_t { None, Back, Front };
enum class BlendMode : uint8_t { Opaque, Alpha, Additive };

// RHI-011. Each enum's first value is today's behaviour, so a zeroed
// description draws as before (triangles, reversed-Z, opaque).
enum class Topology : uint8_t { TriangleList, TriangleStrip, LineList, LineStrip, PointList };
// Default: GreaterEqual for depth (reversed-Z), Always for stencil.
enum class CompareOp : uint8_t { Default, Never, Less, Equal, LessEqual, Greater, NotEqual, GreaterEqual, Always };

// RHI-066: what every backend refuses before making a sampler.
inline Message samplerProblem(const SamplerDesc& d, bool reduction) {
    if (d.reduction != SamplerReduction::Average && !reduction)
        return "sampler: a MIN or MAX reduction needs RHI_FEATURE_SAMPLER_REDUCTION";
    if (d.reduction != SamplerReduction::Average && d.compare != CompareOp::Default)
        return "sampler: a comparison sampler has no MIN or MAX reduction";
    if (!(d.lodBias >= -16.0f && d.lodBias < 16.0f)) return "sampler: lod_bias is -16 to 15.99";
    if (!(d.minLod >= 0.0f && d.minLod <= d.maxLod)) return "sampler: min_lod is at least 0 and at most max_lod";
    if (!(d.maxAnisotropy >= 1.0f && d.maxAnisotropy <= 16.0f)) return "sampler: max_anisotropy is 1 to 16";
    return {};
}
enum class StencilOp : uint8_t { Keep, Zero, Replace, IncrementClamp, DecrementClamp, Invert, IncrementWrap, DecrementWrap };
enum class FillMode : uint8_t { Solid, Wireframe };  // Wireframe: Feature::Wireframe
enum class FrontFace : uint8_t { Clockwise, CounterClockwise };
// Default: One as a source factor, Zero as a destination factor.
enum class BlendFactor : uint8_t {
    Default, Zero, One, SrcColor, OneMinusSrcColor, SrcAlpha, OneMinusSrcAlpha,
    DstColor, OneMinusDstColor, DstAlpha, OneMinusDstAlpha, SrcAlphaSaturate,
    Constant, OneMinusConstant,  // RHI-012: setBlendConstants
    Src1Color, OneMinusSrc1Color, Src1Alpha, OneMinusSrc1Alpha,  // RHI-069: Feature::DualSourceBlend
};
enum class BlendOp : uint8_t { Add, Subtract, ReverseSubtract, Min, Max };
// Channels a target does NOT write (zero writes all).
enum : uint8_t { ColorWriteOff_R = 1, ColorWriteOff_G = 2, ColorWriteOff_B = 4, ColorWriteOff_A = 8 };

struct StencilFace {
    StencilOp fail = StencilOp::Keep, depthFail = StencilOp::Keep, pass = StencilOp::Keep;
    CompareOp compare = CompareOp::Default;  // Always
    bool reservedNonZero = false;            // RHI-044: the C struct's reserved words
};

struct ColorTargetBlend {
    bool enable = false;
    BlendFactor srcColor = BlendFactor::Default, dstColor = BlendFactor::Default;
    BlendOp colorOp = BlendOp::Add;
    BlendFactor srcAlpha = BlendFactor::Default, dstAlpha = BlendFactor::Default;
    BlendOp alphaOp = BlendOp::Add;
    uint8_t writeOff = 0;  // ColorWriteOff_* bits
    bool reservedNonZero = false;
};

// All state is baked into the pipeline (no setState). Vertex data comes from
// buffers by index (axiom 1), so there is no vertex input layout.
struct GraphicsPipelineDesc {
    ShaderBytes vertex;  // or, for a mesh pipeline, none
    ShaderBytes fragment;
    ShaderBytes mesh;  // Feature::MeshShaders only; instead of vertex
    ShaderBytes task;  // optional, ahead of mesh
    Format colorFormats[8] = {};
    uint32_t colorCount = 0;
    Format depthFormat = Format::Unknown;
    CullMode cull = CullMode::Back;
    BlendMode blend = BlendMode::Opaque;
    bool depthWrite = true;
    const char* debugName = nullptr;
    // Mesh pipelines: the shaders' [numthreads], as threadsPerGroup above
    // (zero: read from the shader).
    uint32_t threadsPerMeshGroup[3] = {0, 0, 0};
    uint32_t threadsPerTaskGroup[3] = {0, 0, 0};
    std::span<const SpecConstant> specialization;  // RHI-039: every stage
    // RHI-011. Mesh pipelines take no topology (their output is triangles).
    Topology topology = Topology::TriangleList;
    bool depthTest = true;  // with a depth format
    CompareOp depthCompare = CompareOp::Default;  // GreaterEqual (reversed-Z)
    bool depthClamp = false;  // clamp to the depth range instead of clipping (Feature::DepthClamp)
    bool stencil = false;     // with a stencil format
    StencilFace stencilFront, stencilBack;
    uint8_t stencilReadMask = 0xFF, stencilWriteMask = 0xFF;
    // The depth bias, in units of the depth format's smallest step (an
    // integer: the same meaning on every API), plus slope and clamp.
    int32_t depthBias = 0;
    float depthBiasSlope = 0, depthBiasClamp = 0;
    FillMode fill = FillMode::Solid;
    FrontFace frontFace = FrontFace::Clockwise;
    // Per colour target; when false `blend` above applies to every target.
    bool perTargetBlend = false;
    ColorTargetBlend targets[8];
    bool conservative = false;  // Feature::ConservativeRaster
    // RHI-013: the attachments' sample count; coverage from alpha; and which
    // samples a draw may write (Feature::SampleMask unless all ones).
    uint32_t sampleCount = 1;
    bool alphaToCoverage = false;
    uint32_t sampleMask = 0xFFFFFFFFu;
    PipelineCache* cache = nullptr;  // RHI-018: optional; from Device::createPipelineCache
};


}  // namespace rhi::core
