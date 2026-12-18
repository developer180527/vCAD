// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
/* rhi.h — the librhi C ABI. The ONLY stable boundary of the library
 * (DR-0015). C99; usable from C, C++, Rust, Zig and anything with a C FFI.
 *
 * Tier 2 ("tier L"): explicit, bindless, GPU-driven, over Metal 4, Vulkan 1.3
 * and D3D12. Tier 1 (WebGPU-level) is not built yet; how it is built is open
 * decision 10 (docs/open-decisions.md).
 *
 * ABI rules — what stays stable across versions with the same major number:
 *  - Every descriptor struct starts with `struct_size`; set it to
 *    sizeof(struct) (RHI_INIT does). The library reads only `struct_size`
 *    bytes and treats the rest as zero, so new fields are only ever appended,
 *    and ZERO IS ALWAYS THE DEFAULT for every field: a zeroed struct gives the
 *    same result from C, Rust, Zig and the C++ wrapper (whose defaults ARE
 *    zero). Fields are named so zero is the useful default (back-face culling,
 *    depth writes on, validation on, linear filtering).
 *  - RhiDeviceDesc.abi_version carries the version the caller was built
 *    against (RHI_DEVICE_DESC_INIT sets it), and rhiCreateDevice refuses with
 *    RHI_ERROR_ABI_MISMATCH: an unset (0) version; a different major; before
 *    1.0, a different minor (every 0.x minor may break); from 1.0, a newer
 *    minor than the library's.
 *  - A struct NESTED inside another (RhiShaderBytes, RhiColorAttachment) or
 *    PASSED AS AN ARRAY (RhiBarrier, RhiTransition, RhiSpecConstant,
 *    RhiQueueWait, RhiTimelinePoint) has no struct_size and can never grow:
 *    appending would move every later field, or every later element. Each
 *    carries `reserved` words instead, which MUST BE ZERO (RHI_INIT and `= {0}`
 *    do it); a later minor version may give them a meaning. They are checked:
 *    creation calls refuse non-zero words (RHI_ERROR_INVALID_ARGUMENT), and
 *    the validation device reports them in commands and submissions (ABI
 *    0.22, RHI-044).
 *  - Enum values never change meaning; new values are appended.
 *  - Functions are never removed or changed; new ones are added.
 *  - Handles (RhiBuffer, RhiTexture, ...) are plain values. `index` is the
 *    shader-visible bindless index; `generation` is CPU-side only and starts
 *    at 1, so an all-zero handle never names a resource: ZERO MEANS "NONE".
 *  - Objects (RhiDevice, RhiCommandList, ...) are opaque pointers.
 *  - Every fallible call returns RhiResult; rhiGetLastErrorMessage() says why.
 *    Its string is static and NUL-terminated: valid forever, never freed
 *    (the library builds every such message at compile time). A validation
 *    message is valid only during the callback that receives it.
 *  - MALFORMED INPUT IS REFUSED, NEVER A CRASH (RHI-061), with or without the
 *    validation device. A call that returns a result returns
 *    RHI_ERROR_INVALID_ARGUMENT (0 or NULL from value-returning calls) and
 *    creates nothing, for: an enum value out of range, in an argument or a
 *    descriptor field (never mapped to a default: an unknown backend is not
 *    Null); a count above 0 with a NULL array; a NULL inside an array of
 *    objects (RhiSubmitDesc.lists); a NULL output pointer (checked before any
 *    work); a NULL device or shared timeline. A command (rhiCmd*)
 *    given the same is skipped, and the validation device reports it; one
 *    given a NULL list does nothing. A refused submission submits nothing and
 *    its lists stay open. Bit masks (stages, access, usage) are not
 *    range-checked: unknown bits are ignored. Beyond any check: a pointer
 *    that is neither NULL nor valid, an array shorter than its count, and a
 *    struct_size that is not some version's sizeof.
 * Until 1.0 (RHI_ABI_VERSION_MAJOR == 0) none of this is promised yet.
 *
 * THREADING (RHI-007). What may run concurrently on ONE device:
 *  - Any thread, at the same time as anything below except the "alone" calls:
 *      rhiCreate*, rhiDestroy{Buffer,Texture,Sampler,Pipeline}, rhiMapBuffer,
 *      rhiGetTextureStorageIndex, rhiBeginCommandList, rhiQueueSubmit,
 *      rhiCreateTimestampHeap, rhiDestroyTimestampHeap, rhiReadTimestamps,
 *      rhiCreateMemoryBlock, rhiDestroyMemoryBlock, rhiGet*Requirements,
 *      rhiQueueSubmit, rhiGetCompletedValue, rhiWait, rhiGetBackend,
 *      rhiGetCapabilities.
 *    Cost: create/destroy/submit take an internal lock for their bookkeeping
 *    only (never while the GPU or the driver compiles); rhiWait blocks
 *    without holding it; rhiGetCompletedValue takes none.
 *  - One thread at a time PER COMMAND LIST (rhiCmd*). Different lists record
 *    on different threads in parallel. Recording takes no lock at all:
 *    handle lookups are lock-free (ABI 0.16, RHI-036) and each list tracks
 *    texture layouts on its own (ABI 0.20, RHI-041). A list may be
 *    recorded on one thread and submitted from another if the caller orders
 *    the hand-off (a mutex, a join, a queue).
 *  - ALONE (nothing else on that device in progress): rhiWaitIdle,
 *    rhiDestroyDevice.
 * The validation device reports what it can see of a violation: two threads
 * inside one command list, an "alone" call racing another,
 * and a submit racing the list's recording. The validation callback is
 * called on whichever thread made the offending call, so it must be
 * thread-safe. rhiGetLastErrorMessage is per thread.
 */
#ifndef RHI_H
#define RHI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32)
#  if defined(RHI_BUILDING_SHARED)
#    define RHI_API __declspec(dllexport)
#  elif defined(RHI_USING_SHARED)
#    define RHI_API __declspec(dllimport)
#  else
#    define RHI_API
#  endif
#else
#  define RHI_API __attribute__((visibility("default")))
#endif

#define RHI_ABI_VERSION_MAJOR 0
#define RHI_ABI_VERSION_MINOR 51
#define RHI_ABI_VERSION ((RHI_ABI_VERSION_MAJOR << 16) | RHI_ABI_VERSION_MINOR)

typedef uint32_t RhiBool;
#define RHI_INVALID_INDEX 0xFFFFFFFFu

/* ---- results ------------------------------------------------------------ */

typedef enum RhiResult {
    RHI_SUCCESS = 0,
    RHI_ERROR_BACKEND_NOT_BUILT = 1,
    RHI_ERROR_MISSING_CAPABILITY = 2,
    RHI_ERROR_OUT_OF_DESCRIPTORS = 3,
    RHI_ERROR_OUT_OF_MEMORY = 4,
    RHI_ERROR_INVALID_ARGUMENT = 5,
    RHI_ERROR_STALE_HANDLE = 6,
    RHI_ERROR_ABI_MISMATCH = 7,
    /* ABI 0.13 (RHI-032): */
    RHI_ERROR_DEVICE_LOST = 8,  /* the GPU was removed, hung or faulted; the device stays lost */
    /* Results a layer on librhi returns too (the present module, rhi_present.h): */
    RHI_ERROR_SURFACE_LOST = 9, /* the window's surface is gone; recreate the swapchain */
    /* ABI 0.31 (RHI-058): nothing to hand out now (no drawable: the window
     * hidden or minimized, or every image in use); try again later. */
    RHI_ERROR_NOT_READY = 10,
    RHI_RESULT_MAX_ENUM = 0x7FFFFFFF
} RhiResult;

/* The message for the last failed call on this thread: static storage,
 * NUL-terminated, valid for the life of the process. */
RHI_API const char* rhiGetLastErrorMessage(void);
/* The version the library was built as. Compare its major with
 * RHI_ABI_VERSION_MAJOR before anything else. */
RHI_API uint32_t rhiGetAbiVersion(void);

/* ---- objects and handles -------------------------------------------------- */

typedef struct RhiDevice RhiDevice;
typedef struct RhiCommandList RhiCommandList;
typedef struct RhiSharedTimeline RhiSharedTimeline; /* ABI 0.19 (RHI-039) */

typedef struct RhiBuffer { uint32_t index, generation; } RhiBuffer;
typedef struct RhiTexture { uint32_t index, generation; } RhiTexture;
typedef struct RhiSampler { uint32_t index, generation; } RhiSampler;
typedef struct RhiPipeline { uint32_t index, generation; } RhiPipeline;
typedef struct RhiTimestampHeap { uint32_t index, generation; } RhiTimestampHeap; /* RHI-006 */
typedef struct RhiMemoryBlock { uint32_t index, generation; } RhiMemoryBlock;     /* RHI-019a */
typedef struct RhiQueryHeap { uint32_t index, generation; } RhiQueryHeap;         /* RHI-020 */
/* ABI 0.38 (RHI-022): a TLAS's index is its shader index (rhi.raytracing);
 * a BLAS's is not shader-visible. */
typedef struct RhiAccelStruct { uint32_t index, generation; } RhiAccelStruct;

typedef uint64_t RhiTimelineValue;

/* ---- enums (0 is always the default) -------------------------------------- */
/* Bit flags are uint32_t #defines, not enums: a C enum is an int, and
 * RHI_STAGE_ALL (0xFFFFFFFF) does not fit one. */

typedef enum RhiBackend {
    RHI_BACKEND_AUTO = 0, /* the platform's order: Metal; D3D12 then Vulkan; Vulkan */
    RHI_BACKEND_NULL = 1, /* no GPU; never chosen automatically */
    RHI_BACKEND_D3D12 = 2,
    RHI_BACKEND_VULKAN = 3,
    RHI_BACKEND_METAL = 4,
    RHI_BACKEND_MAX_ENUM = 0x7FFFFFFF
} RhiBackend;

typedef enum RhiQueue {
    RHI_QUEUE_GRAPHICS = 0,
    RHI_QUEUE_COMPUTE = 1,
    RHI_QUEUE_COPY = 2,
    RHI_QUEUE_MAX_ENUM = 0x7FFFFFFF
} RhiQueue;

typedef enum RhiFeature {
    RHI_FEATURE_MESH_SHADERS = 1u << 0,
    RHI_FEATURE_RAY_QUERY = 1u << 1,
    RHI_FEATURE_ATOMIC64 = 1u << 2,
    RHI_FEATURE_WAVE_OPS = 1u << 3,
    RHI_FEATURE_WORK_GRAPHS = 1u << 4,
    RHI_FEATURE_TIMESTAMPS = 1u << 5, /* GPU timestamps (RHI-006) */
    /* ABI 0.15 (RHI-034): buffers by GPU address in shaders (Vulkan, Metal;
     * not D3D12, whose DXIL has no pointers). rhiGetBufferAddress. */
    RHI_FEATURE_BUFFER_POINTERS = 1u << 6,
    /* ABI 0.19 (RHI-039, DR-0021) */
    RHI_FEATURE_SPECIALIZATION_CONSTANTS = 1u << 7, /* Vulkan, Metal; D3D12 compiles variants instead */
    RHI_FEATURE_SUBGROUP_SIZE_CONTROL = 1u << 8,    /* required_subgroup_size within [min, max] */
    RHI_FEATURE_EXTERNAL_MEMORY = 1u << 9,          /* rhiExportBuffer / rhiImportBuffer */
    RHI_FEATURE_EXTERNAL_TIMELINE = 1u << 10,       /* shared timelines (rhiCreateSharedTimeline) */
    /* ABI 0.20 (RHI-041), informational: layouts cost nothing on this device
     * (Vulkan with VK_KHR_unified_image_layouts; Metal has none). */
    RHI_FEATURE_UNIFIED_LAYOUTS = 1u << 11,
    /* ABI 0.24 (RHI-011) */
    RHI_FEATURE_WIREFRAME = 1u << 12,           /* RHI_FILL_WIREFRAME */
    RHI_FEATURE_CONSERVATIVE_RASTER = 1u << 13, /* RhiGraphicsPipelineDesc.conservative_raster */
    RHI_FEATURE_DEPTH_CLAMP = 1u << 14,         /* RhiGraphicsPipelineDesc.depth_clamp */
    /* ABI 0.26 (RHI-013): a sample mask other than all ones (not on Metal) */
    RHI_FEATURE_SAMPLE_MASK = 1u << 15,
    /* ABI 0.34 (RHI-020): pipeline-statistics queries (D3D12, Vulkan; Metal
     * 4's counter heaps offer timestamps only) */
    RHI_FEATURE_PIPELINE_STATISTICS = 1u << 16,
    /* ABI 0.42 (RHI-017): a loss's report has the GPU's own record of what
     * it was doing (D3D12: DRED is on for this process; Vulkan:
     * VK_EXT_device_fault). Metal's command-buffer errors need no feature. */
    RHI_FEATURE_CRASH_EVIDENCE = 1u << 17,
    /* ABI 0.46 (RHI-066): RHI_REDUCTION_MIN and MAX samplers. */
    RHI_FEATURE_SAMPLER_REDUCTION = 1u << 18,
    /* ABI 0.48 (RHI-068): RhiRenderingDesc.depth_resolve, MIN and MAX. */
    RHI_FEATURE_DEPTH_RESOLVE = 1u << 19,
    /* ABI 0.49 (RHI-069): the SRC1 blend factors. */
    RHI_FEATURE_DUAL_SOURCE_BLEND = 1u << 20,
    /* ABI 0.50 (RHI-070): shaders may compute in float64 (double). Never on
     * Metal (Apple GPUs have none); a pipeline whose shader uses it on a
     * device without it is refused (RHI_ERROR_MISSING_CAPABILITY). */
    RHI_FEATURE_SHADER_FLOAT64 = 1u << 21,
    RHI_FEATURE_MAX_ENUM = 0x7FFFFFFF
} RhiFeature;

typedef enum RhiMemory {
    RHI_MEMORY_DEVICE_LOCAL = 0,
    RHI_MEMORY_UPLOAD = 1,
    RHI_MEMORY_READBACK = 2,
    RHI_MEMORY_MAX_ENUM = 0x7FFFFFFF
} RhiMemory;

#define RHI_BUFFER_USAGE_STORAGE (1u << 0)
#define RHI_BUFFER_USAGE_INDIRECT (1u << 1)
#define RHI_BUFFER_USAGE_INDEX (1u << 2)
#define RHI_BUFFER_USAGE_COPY_SRC (1u << 3)
#define RHI_BUFFER_USAGE_COPY_DST (1u << 4)
/* ABI 0.38 (RHI-022): read by an acceleration-structure build (vertices,
 * indices, instance records) or its scratch. */
#define RHI_BUFFER_USAGE_ACCEL_STRUCTURE (1u << 5)

#define RHI_TEXTURE_USAGE_SAMPLED (1u << 0) /* also what usage 0 means */
#define RHI_TEXTURE_USAGE_STORAGE (1u << 1)
#define RHI_TEXTURE_USAGE_RENDER_TARGET (1u << 2)
#define RHI_TEXTURE_USAGE_DEPTH_STENCIL (1u << 3)
#define RHI_TEXTURE_USAGE_COPY_DST (1u << 4)
/* ABI 0.44 (RHI-064, DR-0026): views of it may use its format's sRGB or linear
 * twin (rhiCreateTextureView). Not a use of its own; it can cost compression. */
#define RHI_TEXTURE_USAGE_FORMAT_VIEWS (1u << 5)

typedef enum RhiFormat {
    RHI_FORMAT_UNKNOWN = 0,
    RHI_FORMAT_RGBA8_UNORM = 1,
    RHI_FORMAT_RGBA8_SRGB = 2,
    RHI_FORMAT_BGRA8_UNORM = 3,
    RHI_FORMAT_BGRA8_SRGB = 4,
    RHI_FORMAT_RGBA16_FLOAT = 5,
    RHI_FORMAT_RGBA32_FLOAT = 6,
    RHI_FORMAT_R32_UINT = 7,
    RHI_FORMAT_R32_FLOAT = 8,
    RHI_FORMAT_RG32_UINT = 9,
    RHI_FORMAT_D32_FLOAT = 10,
    RHI_FORMAT_BC7_UNORM = 11,
    RHI_FORMAT_BC7_SRGB = 12,
    /* RHI-008 (ABI 0.6), appended: */
    RHI_FORMAT_BC1_UNORM = 13,
    RHI_FORMAT_BC1_SRGB = 14,
    RHI_FORMAT_BC2_UNORM = 15,
    RHI_FORMAT_BC2_SRGB = 16,
    RHI_FORMAT_BC3_UNORM = 17,
    RHI_FORMAT_BC3_SRGB = 18,
    RHI_FORMAT_BC4_UNORM = 19,
    RHI_FORMAT_BC4_SNORM = 20,
    RHI_FORMAT_BC5_UNORM = 21,
    RHI_FORMAT_BC5_SNORM = 22,
    RHI_FORMAT_R8_UNORM = 23,
    RHI_FORMAT_RG8_UNORM = 24,
    RHI_FORMAT_R16_FLOAT = 25,
    RHI_FORMAT_RG16_FLOAT = 26,
    RHI_FORMAT_D24_UNORM_S8_UINT = 27, /* not on Apple Silicon, nor AMD Vulkan */
    RHI_FORMAT_D32_FLOAT_S8_UINT = 28, /* the portable depth-stencil format */
    /* ABI 0.11: 64-bit atomics on a storage texture (RHI_FEATURE_ATOMIC64), the
     * visibility buffer's format. Shaders: rhi_image64 / rhi_imageAtomicMax64. */
    RHI_FORMAT_R64_UINT = 29,
    /* ABI 0.33 (RHI-014), appended. RGB10A2 is R in the low 10 bits, A in
     * the top 2 (DXGI's R10G10B10A2, Vulkan's A2B10G10R10_PACK32); RG11B10
     * is the packed unsigned float of the same name. BC6H is HDR, UFLOAT or
     * SFLOAT halves. Integer formats are loaded, never filtered. */
    RHI_FORMAT_R8_UINT = 30,
    RHI_FORMAT_R16_UINT = 31,
    RHI_FORMAT_R16_UNORM = 32,
    RHI_FORMAT_RG16_UNORM = 33,
    RHI_FORMAT_RGBA16_UNORM = 34,
    RHI_FORMAT_RG32_FLOAT = 35,
    RHI_FORMAT_RGB10A2_UNORM = 36,
    RHI_FORMAT_RG11B10_FLOAT = 37,
    RHI_FORMAT_D16_UNORM = 38,
    RHI_FORMAT_BC6H_UFLOAT = 39,
    RHI_FORMAT_BC6H_SFLOAT = 40,
    /* ABI 0.47 (RHI-067): SNORM and integer formats (normals, G-buffers, velocity, IDs). */
    RHI_FORMAT_R8_SNORM = 41,
    RHI_FORMAT_RG8_SNORM = 42,
    RHI_FORMAT_RGBA8_SNORM = 43,
    RHI_FORMAT_R16_SNORM = 44,
    RHI_FORMAT_RG16_SNORM = 45,
    RHI_FORMAT_RGBA16_SNORM = 46,
    RHI_FORMAT_R8_SINT = 47,
    RHI_FORMAT_RG8_UINT = 48,
    RHI_FORMAT_RG8_SINT = 49,
    RHI_FORMAT_RGBA8_UINT = 50,
    RHI_FORMAT_RGBA8_SINT = 51,
    RHI_FORMAT_R16_SINT = 52,
    RHI_FORMAT_RG16_UINT = 53,
    RHI_FORMAT_RG16_SINT = 54,
    RHI_FORMAT_RGBA16_UINT = 55,
    RHI_FORMAT_RGBA16_SINT = 56,
    RHI_FORMAT_R32_SINT = 57,
    RHI_FORMAT_RG32_SINT = 58,
    RHI_FORMAT_RGBA32_UINT = 59,
    RHI_FORMAT_RGBA32_SINT = 60,
    RHI_FORMAT_MAX_ENUM = 0x7FFFFFFF
} RhiFormat;

typedef enum RhiTextureDimension {
    RHI_TEXTURE_2D = 0,
    RHI_TEXTURE_3D = 1,
    RHI_TEXTURE_CUBE = 2,
    RHI_TEXTURE_DIMENSION_MAX_ENUM = 0x7FFFFFFF
} RhiTextureDimension;

typedef enum RhiFilter { RHI_FILTER_LINEAR = 0, RHI_FILTER_NEAREST = 1, RHI_FILTER_MAX_ENUM = 0x7FFFFFFF } RhiFilter;
typedef enum RhiAddressMode {
    RHI_ADDRESS_REPEAT = 0,
    RHI_ADDRESS_CLAMP = 1,
    RHI_ADDRESS_MIRROR = 2,
    RHI_ADDRESS_CLAMP_TO_BORDER = 3, /* ABI 0.46: RhiSamplerDesc.border_color outside */
    RHI_ADDRESS_MAX_ENUM = 0x7FFFFFFF
} RhiAddressMode;
typedef enum RhiCompareOp {
    RHI_COMPARE_DEFAULT = 0,
    RHI_COMPARE_NEVER = 1,
    RHI_COMPARE_LESS = 2,
    RHI_COMPARE_EQUAL = 3,
    RHI_COMPARE_LESS_EQUAL = 4,
    RHI_COMPARE_GREATER = 5,
    RHI_COMPARE_NOT_EQUAL = 6,
    RHI_COMPARE_GREATER_EQUAL = 7,
    RHI_COMPARE_ALWAYS = 8,
    RHI_COMPARE_MAX_ENUM = 0x7FFFFFFF
} RhiCompareOp;
/* ABI 0.46 (RHI-066): the border colours every backend has. */
typedef enum RhiBorderColor {
    RHI_BORDER_TRANSPARENT_BLACK = 0,
    RHI_BORDER_OPAQUE_BLACK = 1,
    RHI_BORDER_OPAQUE_WHITE = 2,
    RHI_BORDER_COLOR_MAX_ENUM = 0x7FFFFFFF
} RhiBorderColor;
/* ABI 0.46 (RHI-066): how a filter combines the texels it reads. MIN and MAX
 * (depth pyramids, SSR) need RHI_FEATURE_SAMPLER_REDUCTION. */
typedef enum RhiSamplerReduction {
    RHI_REDUCTION_AVERAGE = 0,
    RHI_REDUCTION_MIN = 1,
    RHI_REDUCTION_MAX = 2,
    RHI_SAMPLER_REDUCTION_MAX_ENUM = 0x7FFFFFFF
} RhiSamplerReduction;
typedef enum RhiCullMode { RHI_CULL_BACK = 0, RHI_CULL_NONE = 1, RHI_CULL_FRONT = 2, RHI_CULL_MAX_ENUM = 0x7FFFFFFF } RhiCullMode;
typedef enum RhiBlendMode {
    RHI_BLEND_OPAQUE = 0,
    RHI_BLEND_ALPHA = 1,
    RHI_BLEND_ADDITIVE = 2,
    RHI_BLEND_MAX_ENUM = 0x7FFFFFFF
} RhiBlendMode;
typedef enum RhiLoadOp { RHI_LOAD_CLEAR = 0, RHI_LOAD_LOAD = 1, RHI_LOAD_MAX_ENUM = 0x7FFFFFFF } RhiLoadOp;
/* DISCARD: the attachment's contents are not needed after the pass (a depth
 * buffer nothing reads later, an MSAA target). On a tile-based GPU (Apple,
 * most mobile) that saves writing the whole attachment back to memory. */
typedef enum RhiStoreOp { RHI_STORE_STORE = 0, RHI_STORE_DISCARD = 1, RHI_STORE_MAX_ENUM = 0x7FFFFFFF } RhiStoreOp;

#define RHI_STAGE_NONE (0u)
#define RHI_STAGE_COPY (1u << 0)
#define RHI_STAGE_COMPUTE (1u << 1)
#define RHI_STAGE_INDIRECT (1u << 2)
#define RHI_STAGE_VERTEX (1u << 3)
#define RHI_STAGE_FRAGMENT (1u << 4)
#define RHI_STAGE_DEPTH_STENCIL (1u << 5)
#define RHI_STAGE_COLOR_OUTPUT (1u << 6)
#define RHI_STAGE_ACCEL_BUILD (1u << 7)
#define RHI_STAGE_ALL (0xFFFFFFFFu)

/* SHADER_READ at RHI_STAGE_VERTEX also covers index buffer reads. */
#define RHI_ACCESS_NONE (0u)
#define RHI_ACCESS_SHADER_READ (1u << 0)
#define RHI_ACCESS_SHADER_WRITE (1u << 1)
#define RHI_ACCESS_INDIRECT_READ (1u << 2)
#define RHI_ACCESS_COPY_READ (1u << 3)
#define RHI_ACCESS_COPY_WRITE (1u << 4)
#define RHI_ACCESS_COLOR_WRITE (1u << 5)
#define RHI_ACCESS_DEPTH_READ (1u << 6)
#define RHI_ACCESS_DEPTH_WRITE (1u << 7)
#define RHI_ACCESS_HOST_READ (1u << 8)
/* ABI 0.38 (RHI-022), at RHI_STAGE_ACCEL_BUILD: a build reading a BLAS (for
 * a TLAS) or an update's source, and a build writing its structure. A ray
 * query reads a TLAS as RHI_ACCESS_SHADER_READ at the stage that runs it. */
#define RHI_ACCESS_ACCEL_READ (1u << 9)
#define RHI_ACCESS_ACCEL_WRITE (1u << 10)

typedef enum RhiLayout {
    RHI_LAYOUT_UNDEFINED = 0,
    RHI_LAYOUT_GENERAL = 1,
    RHI_LAYOUT_SHADER_READ = 2,
    RHI_LAYOUT_COLOR_TARGET = 3,
    RHI_LAYOUT_DEPTH_TARGET = 4,
    RHI_LAYOUT_COPY_SRC = 5,
    RHI_LAYOUT_COPY_DST = 6,
    RHI_LAYOUT_PRESENT = 7,
    /* ABI 0.10: shared by every queue for copies and sampling. On the COPY
     * queue textures are copied in COMMON, and the copy queue never changes a
     * texture's layout (D3D12 cannot): bring a texture into COMMON on the
     * graphics or compute queue first. */
    RHI_LAYOUT_COMMON = 8,
    RHI_LAYOUT_MAX_ENUM = 0x7FFFFFFF
} RhiLayout;

/* ---- formats (RHI-008) -------------------------------------------------- */

/* What a format IS, on every device. */
#define RHI_FORMAT_FLAG_COMPRESSED (1u << 0)
#define RHI_FORMAT_FLAG_DEPTH (1u << 1)
#define RHI_FORMAT_FLAG_STENCIL (1u << 2)
#define RHI_FORMAT_FLAG_SRGB (1u << 3)
#define RHI_FORMAT_FLAG_SIGNED (1u << 4)
#define RHI_FORMAT_FLAG_INTEGER (1u << 5)

typedef struct RhiFormatInfo {
    uint32_t struct_size;
    uint32_t block_width, block_height; /* 1x1 when uncompressed */
    uint32_t bytes_per_block;           /* bytes per texel when uncompressed */
    uint32_t flags;                     /* RHI_FORMAT_FLAG_* */
    const char* name;                   /* static storage, e.g. "BC7Srgb" */
} RhiFormatInfo;

/* Fills at most out->struct_size bytes. RHI_ERROR_INVALID_ARGUMENT for an
 * unknown value. A row of a copy is width / block_width blocks. */
RHI_API RhiResult rhiGetFormatInfo(RhiFormat format, RhiFormatInfo* out);

/* What a DEVICE can do with a format. createTexture refuses a usage the
 * format lacks, never substituting another format. */
#define RHI_FORMAT_SUPPORT_SAMPLED (1u << 0)
/* Read AND written from shaders as a storage texture (implies STORAGE_WRITE). */
#define RHI_FORMAT_SUPPORT_STORAGE (1u << 1)
#define RHI_FORMAT_SUPPORT_RENDER_TARGET (1u << 2)
#define RHI_FORMAT_SUPPORT_BLEND (1u << 3)
#define RHI_FORMAT_SUPPORT_DEPTH_STENCIL (1u << 4)
/* ABI 0.26 (RHI-013): a render target or depth texture with that many samples
 * (and, for colour, resolving it). */
#define RHI_FORMAT_SUPPORT_MSAA_2 (1u << 5)
#define RHI_FORMAT_SUPPORT_MSAA_4 (1u << 6)
#define RHI_FORMAT_SUPPORT_MSAA_8 (1u << 7)
/* ABI 0.33 (RHI-014): written from shaders as a storage texture, but read
 * only where STORAGE is also set (typed loads of R8_UINT, for one, are
 * optional on D3D12 and Vulkan). RHI_TEXTURE_USAGE_STORAGE needs this bit. */
#define RHI_FORMAT_SUPPORT_STORAGE_WRITE (1u << 8)

/* ---- device -------------------------------------------------------------- */

typedef void (*RhiValidationCallback)(const char* message, size_t length, void* user);

/* ABI 0.29 (RHI-019c, DR-0025): librhi's own CPU memory, through the
 * caller's allocator, tagged by what it is for. Covered so far: the handle
 * tables (a segment of slots per 4,096 handles, the bulk of librhi's CPU
 * memory). Not yet: command recording's and validation's small containers,
 * which still use the C++ heap. Both functions or neither; they are called
 * from any thread that calls the API (thread-safe), and `free` gets the size
 * and alignment `alloc` was given. Returning NULL fails the call that needed
 * the memory (RHI_ERROR_OUT_OF_DESCRIPTORS for a handle table). */
typedef enum RhiAllocationTag {
    RHI_ALLOCATION_TAG_OTHER = 0,
    RHI_ALLOCATION_TAG_HANDLES = 1,
    RHI_ALLOCATION_TAG_MAX_ENUM = 0x7FFFFFFF
} RhiAllocationTag;
/* ABI 0.36: struct_size first, so the struct can grow (a reallocate, say). */
typedef struct RhiAllocationCallbacks {
    uint32_t struct_size;
    void* user;
    void* (*alloc)(void* user, size_t size, size_t alignment, RhiAllocationTag tag);
    void (*free)(void* user, void* memory, size_t size, size_t alignment, RhiAllocationTag tag);
} RhiAllocationCallbacks;

typedef struct RhiDeviceDesc {
    uint32_t struct_size;
    uint32_t abi_version; /* set to RHI_ABI_VERSION; a different major is refused */
    RhiBackend backend;
    RhiBool disable_validation; /* validation is ON unless set (dev builds; a
                                   shipping build compiles it out). With it
                                   on, heap indices 0 and 1 hold the shader
                                   bounds checks' size table and report
                                   (RHI-031, shaders/rhi/bindless.slang):
                                   the caller's resources start at 2. */
    RhiValidationCallback on_validation; /* NULL: print and abort */
    void* validation_user;
    /* ABI 0.27 (RHI-019a, DR-0025): every buffer and texture must be placed
     * in a memory block the caller made (`block` in its desc); one without
     * is refused (RHI_ERROR_INVALID_ARGUMENT). Proves librhi allocates no
     * memory for the caller's resources. librhi's own internal memory is not
     * covered: bindless tables and descriptor heaps, command lists' upload
     * rings and scratch, timestamp heaps, and under validation the bounds
     * checks' tables (docs/work/RHI-019 lists them per backend). */
    RhiBool placed_only;
    /* ABI 0.29 (RHI-019c): the most one of librhi's own blocks grows to (0:
     * 64 MB for DEVICE_LOCAL, 16 MB for UPLOAD and READBACK). Blocks start at
     * 4 MB (or the first request) and double, so a small program holds a few
     * MB. A request above half of it gets a block of its own. */
    uint64_t device_block_bytes, host_block_bytes;
    /* NULL: the C++ heap. Copied at creation. */
    const RhiAllocationCallbacks* cpu_allocator;
    /* ABI 0.30 (RHI-057): the most buffer, texture and view handles alive at
     * once, which sizes the bindless table every backend reserves at creation
     * (and, under validation, the bounds checks' size table: 8 bytes each).
     * 0: the backend's most, about 10^6 (8 MB on Metal; about 32 MB of
     * descriptors on D3D12). At least 16; RhiCapabilities.
     * max_resource_descriptors says what the device took. */
    uint32_t max_resources;
    /* ABI 0.40 (RHI-063): Vulkan extensions enabled at creation besides
     * librhi's own (each where the instance or device offers it; a name not
     * offered is skipped; RhiNativeHandles says what was enabled). The
     * present module fills these in (rhiPresentPrepareDeviceDesc,
     * rhi_present.h). Ignored by the other backends. */
    const char* const* vulkan_instance_extensions;
    uint32_t vulkan_instance_extension_count;
    const char* const* vulkan_device_extensions;
    uint32_t vulkan_device_extension_count;
    /* ABI 0.42 (RHI-017): record what the GPU was doing, so a device loss
     * can say where (rhiGetDeviceLostReport). D3D12: DRED auto-breadcrumbs,
     * breadcrumb contexts (debug labels) and page-fault allocations, which
     * cost a few percent of GPU time and some memory, hence the switch.
     * DRED'S SETTINGS ARE THE PROCESS'S, NOT THE DEVICE'S: once one D3D12
     * device is created with this set, every D3D12 device the process
     * creates after it records too, with or without the flag, until the
     * process ends (D3D12 has no way back). RHI_FEATURE_CRASH_EVIDENCE says
     * whether a device has it. Vulkan's VK_EXT_device_fault and Metal's
     * command-buffer errors are recorded either way (they cost nothing). */
    RhiBool crash_evidence;
} RhiDeviceDesc;

typedef struct RhiCapabilities {
    uint32_t struct_size;
    uint32_t features; /* RhiFeature bits */
    uint32_t max_resource_descriptors;
    uint32_t max_sampler_descriptors;
    RhiBool unified_memory;
    /* ABI 0.8: the most bytes of one buffer a shader reaches through its heap
     * index (Vulkan guarantees 128 MB). Larger buffers work; past this range
     * only through copies. */
    uint64_t max_storage_buffer_range;
    /* ABI 0.19 (RHI-039, DR-0021) */
    uint32_t min_subgroup_size; /* lanes; equal to max where the width is fixed */
    uint32_t max_subgroup_size;
    uint32_t max_shared_memory_bytes; /* per compute thread group; larger is refused at creation */
    /* Every mapped memory type the device uses is coherent: rhiFlushBuffer and
     * rhiInvalidateBuffer are no-ops (and still legal: call them anyway). */
    RhiBool host_coherent;
    /* ABI 0.23 (RHI-040): the placement alignment a buffer of its own pays on
     * this device. D3D12 without tight alignment: 64 KB, paid by buffers
     * above 16 KB and by RHI_BUFFER_WRITER_ANY buffers (smaller ones share
     * arenas at 512 bytes). Many tiny buffers belong in one buffer with views
     * (rhiCreateBufferView). */
    uint64_t min_buffer_granularity;
    /* ABI 0.38 (RHI-022): the bytes of one TLAS instance record on this
     * device (rhiWriteAccelInstances, rhi_accelInstance); 0 without
     * RHI_FEATURE_RAY_QUERY. */
    uint32_t accel_instance_bytes;
} RhiCapabilities;

RHI_API RhiResult rhiCreateDevice(const RhiDeviceDesc* desc, RhiDevice** out_device);
RHI_API void rhiDestroyDevice(RhiDevice* device); /* waits for the GPU first */
RHI_API RhiBackend rhiGetBackend(const RhiDevice* device);
/* Fills at most out->struct_size bytes. */
RHI_API void rhiGetCapabilities(const RhiDevice* device, RhiCapabilities* out);
/* RHI_FORMAT_SUPPORT_* bits for this device. */
RHI_API uint32_t rhiGetFormatSupport(const RhiDevice* device, RhiFormat format);
/* ABI 0.13 (RHI-032): RHI_SUCCESS, or RHI_ERROR_DEVICE_LOST with the reason in
 * rhiGetLastErrorMessage. A lost device stays lost: rhiQueueSubmit records nothing
 * and returns 0, waits return at once, presents fail, and every call stays
 * safe. Destroy it and create a new one to recover. Metal has no device loss
 * as such: a command buffer that fails on the GPU counts as one. */
RHI_API RhiResult rhiGetDeviceStatus(const RhiDevice* device);
/* ABI 0.42 (RHI-017): what the platform knows about a device's loss, as
 * UTF-8 text for a log or a crash report: the reason, then the evidence.
 *  - D3D12 with crash_evidence: DRED's breadcrumbs (each command list that
 *    did not finish, its queue, the operation in flight and the debug labels
 *    around it) and, for a page fault, the address and the allocations at or
 *    near it.
 *  - Vulkan with VK_EXT_device_fault: the driver's description, the faulting
 *    addresses and the vendor's fault codes.
 *  - Metal: the queue and submission of the command buffer that failed, and
 *    its error.
 * Two calls: text NULL sets *size to the bytes needed (with the NUL); then
 * text receives at most *size bytes, NUL-terminated. A device that is not
 * lost reports an empty text. */
RHI_API RhiResult rhiGetDeviceLostReport(const RhiDevice* device, char* text, size_t* size);
/* Loses the device on purpose, to test a caller's handling of loss. D3D12
 * removes the real device (ID3D12Device5::RemoveDevice); the other backends
 * mark it lost. */
RHI_API void rhiSimulateDeviceLoss(RhiDevice* device);

/* ABI 0.14 (RHI-033): every buffer and texture is a range of a larger driver
 * allocation (a block); `blocks` counts those allocations, the number
 * Vulkan's maxMemoryAllocationCount limits. Indexed by RhiMemory. */
typedef struct RhiMemoryKindStats {
    uint64_t block_bytes; /* allocated from the driver */
    uint64_t used_bytes;  /* held by resources, padding excluded */
    uint32_t blocks;      /* driver allocations, dedicated ones included */
    uint32_t resources;   /* buffers and textures in them */
    /* ABI 0.23 (RHI-040): live buffers' placements minus their sizes: what
     * alignment costs. Buffers only; textures are not counted. */
    uint64_t alignment_loss_bytes;
    /* ABI 0.30 (RHI-057), in what was a reserved word: the memory librhi
     * holds for itself, not for the caller's resources, that it can count.
     * Indexed by where it lives: bindless tables and descriptor heaps,
     * command lists' upload rings and scratch, timestamp readbacks, and under
     * validation the bounds checks' tables (those sit in the blocks above).
     * Not counted: what the driver allocates out of sight (Vulkan's
     * descriptor pool, query pools, command allocators). */
    uint64_t internal_bytes;
} RhiMemoryKindStats;
typedef struct RhiMemoryStats {
    uint32_t struct_size;
    RhiMemoryKindStats kinds[3];
} RhiMemoryStats;
/* Fills at most out->struct_size bytes. */
RHI_API void rhiGetMemoryStats(const RhiDevice* device, RhiMemoryStats* out);

/* ABI 0.29 (RHI-019c, DR-0025): how much memory the OS lets this process
 * use, and how much it uses, as the OS counts it at the time of the call
 * (DXGI QueryVideoMemoryInfo; VK_EXT_memory_budget, or the heaps' sizes and
 * librhi's own blocks without it; Metal's recommended working set and
 * current allocated size). LOCAL is the GPU's own memory, all of it on a
 * unified-memory device; NONLOCAL is system memory a discrete GPU reaches (0
 * on unified memory). A program that loads more than fits reacts before
 * usage passes the budget: the OS may evict or fail allocations past it.
 * Fills at most out->struct_size bytes. */
typedef struct RhiMemoryBudget {
    uint32_t struct_size;
    RhiBool unified;
    uint64_t local_budget, local_usage;
    uint64_t nonlocal_budget, nonlocal_usage;
} RhiMemoryBudget;
RHI_API RhiResult rhiGetMemoryBudget(const RhiDevice* device, RhiMemoryBudget* out);

/* ---- resources -------------------------------------------------------------- */

/* ABI 0.27 (RHI-019a, DR-0025): memory the caller owns. A block is one driver
 * allocation (an ID3D12Heap, a VkDeviceMemory, a placement MTLHeap); buffers
 * and textures are placed in it at offsets the caller chooses, so the
 * caller's own allocator (arenas, tags, a frame graph's pool) decides where
 * every byte goes. Textures need a DEVICE_LOCAL block. A block counts in
 * rhiGetMemoryStats as one of its kind's blocks.
 * rhiDestroyMemoryBlock is safe at any time: the memory is released once the
 * GPU is done with it AND every resource placed in it is destroyed (the
 * validation device reports a block destroyed before its resources). */
#define RHI_MEMORY_BLOCK_MSAA (1u << 0) /* may hold multisampled textures (D3D12 aligns it to 4 MB) */
typedef struct RhiMemoryBlockDesc {
    uint32_t struct_size;
    RhiMemory memory;
    uint64_t size;
    uint32_t flags; /* RHI_MEMORY_BLOCK_* */
    const char* debug_name;
} RhiMemoryBlockDesc;
RHI_API RhiResult rhiCreateMemoryBlock(RhiDevice* device, const RhiMemoryBlockDesc* desc, RhiMemoryBlock* out);
RHI_API void rhiDestroyMemoryBlock(RhiDevice* device, RhiMemoryBlock block);

/* What a buffer or texture of this description needs from a block: its bytes
 * there, the alignment of its offset, and the RHI_MEMORY_BLOCK_* flags its
 * block must have. The desc's block fields are ignored. Fills at most
 * out->struct_size bytes. */
typedef struct RhiMemoryRequirements {
    uint32_t struct_size;
    uint32_t block_flags;
    uint64_t size;
    uint64_t alignment;
} RhiMemoryRequirements;

/* ABI 0.23 (RHI-040): the one queue that writes a buffer (copies, shaders,
 * anything); every queue may read it. D3D12 keeps small buffers of each
 * writer in arenas, and a resource may be written by one queue at a time, so
 * a write from another queue would be undefined there: the validation device
 * reports the writes it can see (copies, barriers into a write) on every
 * backend. Writes by shaders through the heap are not visible to it. ANY:
 * several queues write it; the buffer is then placed alone (64 KB on D3D12
 * without tight alignment). */
typedef enum RhiBufferWriter {
    RHI_BUFFER_WRITER_GRAPHICS = 0,
    RHI_BUFFER_WRITER_COMPUTE = 1,
    RHI_BUFFER_WRITER_COPY = 2,
    RHI_BUFFER_WRITER_ANY = 3,
    RHI_BUFFER_WRITER_MAX_ENUM = 0x7FFFFFFF
} RhiBufferWriter;

typedef struct RhiBufferDesc {
    uint32_t struct_size;
    uint32_t usage; /* RHI_BUFFER_USAGE_* bits; 0 means STORAGE */
    uint64_t size;
    RhiMemory memory;
    const char* debug_name;
    /* ABI 0.15 (RHI-034): a STORAGE buffer larger than one heap index shows a
     * shader (RhiCapabilities.max_storage_buffer_range) is refused unless
     * this is set; its index then shows the first max_storage_buffer_range
     * bytes, and buffer views reach the rest. */
    RhiBool allow_partial_shader_range;
    /* ABI 0.19 (RHI-039), RHI_FEATURE_EXTERNAL_MEMORY: DeviceLocal only; the
     * buffer may be exported (rhiExportBuffer). It gets its own allocation. */
    RhiBool exportable;
    /* ABI 0.23 (RHI-040): GRAPHICS (0) by default. */
    RhiBufferWriter writer;
    /* ABI 0.27 (RHI-019a, DR-0025): placed at `block_offset` in the caller's
     * memory block, a multiple of rhiGetBufferRequirements' alignment; the
     * block's memory is `memory`. librhi allocates nothing for it. Zero: its
     * own allocator places it. Placements may overlap; the barrier that hands
     * memory from one to another comes with RHI-019b, so until then overlapping
     * resources must not be in use in the same submissions. */
    RhiMemoryBlock block;
    uint64_t block_offset;
} RhiBufferDesc;

typedef struct RhiTextureDesc {
    uint32_t struct_size;
    RhiTextureDimension dimension;
    RhiFormat format;
    uint32_t width, height;
    uint32_t depth_or_layers; /* 0 means 1 */
    uint32_t mip_levels;      /* 0 means 1 */
    uint32_t usage;           /* RHI_TEXTURE_USAGE_* bits; 0 means SAMPLED */
    const char* debug_name;
    /* ABI 0.20 (RHI-041, DR-0022): the layout the texture is in between
     * command lists. Every list starts with it there and the RHI returns it
     * there when the list ends. UNDEFINED (0) means from the usage: SAMPLED
     * gives SHADER_READ, else STORAGE gives GENERAL, else RENDER_TARGET gives
     * COLOR_TARGET, else DEPTH_STENCIL gives DEPTH_TARGET, else COMMON. A
     * texture used on the COPY queue needs COMMON. */
    RhiLayout home_layout;
    /* ABI 0.26 (RHI-013): 0 or 1, or 2, 4 or 8 for a render target or depth
     * texture whose format has RHI_FORMAT_SUPPORT_MSAA_<n>; one mip, one
     * layer. A multisampled SAMPLED texture is read in shaders with
     * rhi_textureMS() (shaders/rhi/bindless.slang). */
    uint32_t sample_count;
    /* ABI 0.27 (RHI-019a): placed in the caller's DEVICE_LOCAL block, as a
     * buffer is (rhiGetTextureRequirements). */
    RhiMemoryBlock block;
    uint64_t block_offset;
} RhiTextureDesc;

/* ABI 0.27 (RHI-019a): see RhiMemoryRequirements. */
RHI_API RhiResult rhiGetBufferRequirements(RhiDevice* device, const RhiBufferDesc* desc, RhiMemoryRequirements* out);
RHI_API RhiResult rhiGetTextureRequirements(RhiDevice* device, const RhiTextureDesc* desc, RhiMemoryRequirements* out);

typedef struct RhiSamplerDesc {
    uint32_t struct_size;
    RhiFilter min_mag, mip;
    RhiAddressMode address;  /* every axis; U alone with per_axis_address */
    float max_anisotropy;    /* 0 means 1; at most 16 */
    RhiBool compare_less_equal; /* the same as compare = LESS_EQUAL */
    /* ABI 0.46 (RHI-066). All zero is the sampler above. */
    /* A comparison sampler (SampleCmp) with this test; DEFAULT: none. Reversed-Z
     * shadow maps use GREATER_EQUAL. Not with a MIN or MAX reduction. */
    RhiCompareOp compare;
    RhiBool per_axis_address; /* set: address is U, and these are V and W */
    RhiAddressMode address_v, address_w;
    RhiBorderColor border_color; /* for RHI_ADDRESS_CLAMP_TO_BORDER */
    RhiSamplerReduction reduction;
    float lod_bias;          /* added to the computed level, -16 to 15.99 */
    RhiBool lod_clamp;       /* set: levels clamped to [min_lod, max_lod]; unset: every level */
    float min_lod, max_lod;
} RhiSamplerDesc;

/* Cooked bytes for exactly one backend: DXIL, SPIR-V or a metallib. Nested in
 * the pipeline descs, so it cannot grow (see the ABI rules above). */
typedef struct RhiShaderBytes {
    const void* code;
    size_t size;
    const char* entry_point; /* NULL means "main" */
    uint64_t reserved[2];    /* zero; a pipeline is refused otherwise */
} RhiShaderBytes;

/* ABI 0.19 (RHI-039): a specialisation constant by id (Slang
 * [vk::constant_id(N)], which is also the Metal function-constant index) and
 * its 32 bits: a uint, an int, a float's bits, or 0/1 for a bool. Ids a stage
 * does not declare are ignored. Needs RHI_FEATURE_SPECIALIZATION_CONSTANTS:
 * D3D12 refuses them (DXIL has none; compile a variant instead). */
typedef struct RhiSpecConstant {
    uint32_t id;
    uint32_t value;
    uint32_t reserved[2]; /* ABI 0.22: zero (room for a 64-bit value) */
} RhiSpecConstant;

/* ABI 0.39 (RHI-018): compiled pipelines kept across runs. A cache is made
 * from a blob an earlier run saved (rhiGetPipelineCacheData), or from nothing,
 * and given to pipeline creation (the descs' `cache`). A blob that is damaged,
 * from another backend, or from another GPU or driver is ignored: the cache
 * starts empty and rhiPipelineCacheLoaded returns false; never an error, and
 * the driver never sees it. Caches are safe to use from several threads at
 * once (pipeline creation is a call any thread may make: THREADING above).
 * Vulkan: VkPipelineCache. D3D12: a pipeline library. Metal: none of its
 * own: the system's shader cache is Metal's pipeline cache, so a cache passes
 * creation through (its blob is the envelope alone). */
typedef struct RhiPipelineCache RhiPipelineCache;
typedef struct RhiPipelineCacheDesc {
    uint32_t struct_size;
    const void* data; /* a saved blob, or NULL */
    size_t size;
    const char* debug_name;
} RhiPipelineCacheDesc;
RHI_API RhiResult rhiCreatePipelineCache(RhiDevice* device, const RhiPipelineCacheDesc* desc, RhiPipelineCache** out);
/* After the pipelines created with it (they do not keep it). */
RHI_API void rhiDestroyPipelineCache(RhiDevice* device, RhiPipelineCache* cache);
/* Whether the blob it was made from was accepted. */
RHI_API RhiBool rhiPipelineCacheLoaded(const RhiPipelineCache* cache);
/* The blob to save: with `data` NULL, `*size` is set to the bytes needed;
 * else at most `*size` bytes are written (RHI_ERROR_INVALID_ARGUMENT when
 * too few) and `*size` is set to the bytes written. */
RHI_API RhiResult rhiGetPipelineCacheData(RhiDevice* device, RhiPipelineCache* cache, void* data, size_t* size);

typedef struct RhiComputePipelineDesc {
    uint32_t struct_size;
    RhiShaderBytes compute;
    /* ABI 0.17 (RHI-037): all 0 means the shader's [numthreads], read from the
     * SPIR-V, the DXIL, or on Metal a sized metallib package (the build makes
     * it: tools/rhi_threads pack); a non-zero size must equal it (refused
     * otherwise). A bare metallib states none: there the size is required. */
    uint32_t threads_per_group[3];
    const char* debug_name;
    /* ABI 0.19 (RHI-039, DR-0021) */
    const RhiSpecConstant* spec_constants;
    uint32_t spec_constant_count;
    /* RHI_FEATURE_SUBGROUP_SIZE_CONTROL: 0, or the subgroup (wave, SIMD-group)
     * size the shader must run with: a power of two within the device's
     * [min, max]. Refused where it cannot be guaranteed. */
    uint32_t required_subgroup_size;
    /* Every subgroup is full: threads_per_group's x must then be a multiple
     * of the subgroup size (the required one, else the device's maximum). */
    RhiBool full_subgroups;
    /* ABI 0.39 (RHI-018): optional. */
    RhiPipelineCache* cache;
} RhiComputePipelineDesc;

/* ABI 0.24 (RHI-011): pipeline state. Each enum's zero is the behaviour
 * before it existed, so a zeroed description still draws triangles, with
 * reversed-Z depth, opaque. */
typedef enum RhiTopology {
    RHI_TOPOLOGY_TRIANGLE_LIST = 0,
    RHI_TOPOLOGY_TRIANGLE_STRIP = 1,
    RHI_TOPOLOGY_LINE_LIST = 2,  /* 1-pixel lines; wider ones are drawn in a shader */
    RHI_TOPOLOGY_LINE_STRIP = 3,
    RHI_TOPOLOGY_POINT_LIST = 4, /* 1-pixel points: the vertex shader writes a point size
                                    of 1 (SV_PointSize; Vulkan and Metal read it) */
    RHI_TOPOLOGY_MAX_ENUM = 0x7FFFFFFF
} RhiTopology;
/* DEFAULT: GREATER_EQUAL as a depth test (reversed-Z), ALWAYS as a stencil test. */
typedef enum RhiStencilOp {
    RHI_STENCIL_KEEP = 0,
    RHI_STENCIL_ZERO = 1,
    RHI_STENCIL_REPLACE = 2, /* with the list's reference (rhiCmdSetStencilReference) */
    RHI_STENCIL_INCREMENT_CLAMP = 3,
    RHI_STENCIL_DECREMENT_CLAMP = 4,
    RHI_STENCIL_INVERT = 5,
    RHI_STENCIL_INCREMENT_WRAP = 6,
    RHI_STENCIL_DECREMENT_WRAP = 7,
    RHI_STENCIL_MAX_ENUM = 0x7FFFFFFF
} RhiStencilOp;
typedef enum RhiFillMode { RHI_FILL_SOLID = 0, RHI_FILL_WIREFRAME = 1, RHI_FILL_MAX_ENUM = 0x7FFFFFFF } RhiFillMode;
typedef enum RhiFrontFace {
    RHI_FRONT_FACE_CLOCKWISE = 0, /* with y up in clip space, on every backend */
    RHI_FRONT_FACE_COUNTER_CLOCKWISE = 1,
    RHI_FRONT_FACE_MAX_ENUM = 0x7FFFFFFF
} RhiFrontFace;
/* DEFAULT: ONE as a source factor, ZERO as a destination factor. */
typedef enum RhiBlendFactor {
    RHI_BLEND_FACTOR_DEFAULT = 0,
    RHI_BLEND_FACTOR_ZERO = 1,
    RHI_BLEND_FACTOR_ONE = 2,
    RHI_BLEND_FACTOR_SRC_COLOR = 3,
    RHI_BLEND_FACTOR_ONE_MINUS_SRC_COLOR = 4,
    RHI_BLEND_FACTOR_SRC_ALPHA = 5,
    RHI_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA = 6,
    RHI_BLEND_FACTOR_DST_COLOR = 7,
    RHI_BLEND_FACTOR_ONE_MINUS_DST_COLOR = 8,
    RHI_BLEND_FACTOR_DST_ALPHA = 9,
    RHI_BLEND_FACTOR_ONE_MINUS_DST_ALPHA = 10,
    RHI_BLEND_FACTOR_SRC_ALPHA_SATURATE = 11,
    RHI_BLEND_FACTOR_CONSTANT = 12,           /* ABI 0.25 (RHI-012): rhiCmdSetBlendConstants */
    RHI_BLEND_FACTOR_ONE_MINUS_CONSTANT = 13,
    /* ABI 0.49 (RHI-069, RHI_FEATURE_DUAL_SOURCE_BLEND): the fragment shader's
     * second output for colour target 0 (Slang: [[vk::location(0),
     * vk::index(1)]] ... : SV_Target1; MSL: [[color(0), index(1)]]). One
     * colour target only, on every backend. */
    RHI_BLEND_FACTOR_SRC1_COLOR = 14,
    RHI_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR = 15,
    RHI_BLEND_FACTOR_SRC1_ALPHA = 16,
    RHI_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA = 17,
    RHI_BLEND_FACTOR_MAX_ENUM = 0x7FFFFFFF
} RhiBlendFactor;
typedef enum RhiBlendOp {
    RHI_BLEND_OP_ADD = 0,
    RHI_BLEND_OP_SUBTRACT = 1,
    RHI_BLEND_OP_REVERSE_SUBTRACT = 2,
    RHI_BLEND_OP_MIN = 3,
    RHI_BLEND_OP_MAX = 4,
    RHI_BLEND_OP_MAX_ENUM = 0x7FFFFFFF
} RhiBlendOp;
/* The channels a colour target does NOT write: zero writes all four. */
enum { RHI_COLOR_WRITE_OFF_R = 1, RHI_COLOR_WRITE_OFF_G = 2, RHI_COLOR_WRITE_OFF_B = 4, RHI_COLOR_WRITE_OFF_A = 8 };

/* Nested in RhiGraphicsPipelineDesc, so it can never grow: `reserved` must
 * be zero (a pipeline is refused otherwise; RHI-044). */
typedef struct RhiStencilFace {
    RhiStencilOp fail;       /* the stencil test fails */
    RhiStencilOp depth_fail; /* it passes, the depth test fails */
    RhiStencilOp pass;       /* both pass */
    RhiCompareOp compare;    /* DEFAULT: ALWAYS */
    uint32_t reserved[2];
} RhiStencilFace;

/* One colour target's blend, in an array nested in RhiGraphicsPipelineDesc:
 * it can never grow, and `reserved` must be zero. */
typedef struct RhiColorTargetBlend {
    RhiBool enable;
    RhiBlendFactor src_color, dst_color;
    RhiBlendOp color_op;
    RhiBlendFactor src_alpha, dst_alpha;
    RhiBlendOp alpha_op;
    uint32_t write_off; /* RHI_COLOR_WRITE_OFF_* bits */
    uint32_t reserved[2];
} RhiColorTargetBlend;

typedef struct RhiGraphicsPipelineDesc {
    uint32_t struct_size;
    RhiShaderBytes vertex;
    RhiShaderBytes fragment;
    RhiShaderBytes mesh; /* RHI_FEATURE_MESH_SHADERS; instead of vertex */
    RhiFormat color_formats[8];
    uint32_t color_count;
    RhiFormat depth_format;
    RhiCullMode cull;
    RhiBlendMode blend;
    RhiBool disable_depth_write; /* depth writes are on unless set */
    const char* debug_name;
    /* ABI 0.12, RHI_FEATURE_MESH_SHADERS: an optional task (amplification)
     * shader ahead of `mesh`, and the two shaders' [numthreads], which Metal
     * needs at every draw. ABI 0.17: all 0 means the shader's, as
     * threads_per_group. Mesh outputs are
     * written as whole structs (Metal's rule). */
    RhiShaderBytes task;
    uint32_t threads_per_mesh_group[3];
    uint32_t threads_per_task_group[3];
    /* ABI 0.19 (RHI-039): applied to every stage */
    const RhiSpecConstant* spec_constants;
    uint32_t spec_constant_count;
    /* ABI 0.24 (RHI-011). Zero keeps every earlier default. */
    RhiTopology topology;          /* a mesh pipeline refuses any but the default */
    RhiBool disable_depth_test;    /* with a depth format the test is on unless set */
    RhiCompareOp depth_compare;    /* DEFAULT: GREATER_EQUAL (reversed-Z) */
    RhiBool depth_clamp;           /* RHI_FEATURE_DEPTH_CLAMP: clamp depth instead of clipping */
    RhiBool stencil_enable;        /* needs a format with stencil (D32_FLOAT_S8_UINT is portable) */
    RhiStencilFace stencil_front, stencil_back;
    RhiBool stencil_masks_set;     /* unset: both masks are 0xFF */
    uint32_t stencil_read_mask;    /* low 8 bits */
    uint32_t stencil_write_mask;   /* low 8 bits; 0 tests without writing */
    /* In units of the depth format's smallest step, the same on every API;
     * then the slope factor and the clamp (0: none). It applies to triangles
     * only (Vulkan never biases lines or points): to draw edges over faces,
     * push the faces back, as the CAD viewer does (RHI-045). */
    int32_t depth_bias;
    float depth_bias_slope;
    float depth_bias_clamp;
    RhiFillMode fill;              /* WIREFRAME: RHI_FEATURE_WIREFRAME */
    RhiFrontFace front_face;
    RhiBool per_target_blend;      /* unset: `blend` applies to every target */
    RhiColorTargetBlend targets[8];
    RhiBool conservative_raster;   /* RHI_FEATURE_CONSERVATIVE_RASTER */
    /* ABI 0.26 (RHI-013): the attachments' sample count (0 or 1: one). */
    uint32_t sample_count;
    RhiBool alpha_to_coverage;
    RhiBool sample_mask_set;       /* unset: every sample */
    uint32_t sample_mask;          /* RHI_FEATURE_SAMPLE_MASK unless all ones */
    /* ABI 0.39 (RHI-018): optional. */
    RhiPipelineCache* cache;
} RhiGraphicsPipelineDesc;

RHI_API RhiResult rhiCreateBuffer(RhiDevice* device, const RhiBufferDesc* desc, RhiBuffer* out);
RHI_API RhiResult rhiCreateTexture(RhiDevice* device, const RhiTextureDesc* desc, RhiTexture* out);
RHI_API RhiResult rhiCreateSampler(RhiDevice* device, const RhiSamplerDesc* desc, RhiSampler* out);
RHI_API RhiResult rhiCreateComputePipeline(RhiDevice* device, const RhiComputePipelineDesc* desc, RhiPipeline* out);
RHI_API RhiResult rhiCreateGraphicsPipeline(RhiDevice* device, const RhiGraphicsPipelineDesc* desc, RhiPipeline* out);

/* Deferred: the handle dies at once; its index is reused only after every
 * queue has finished the work submitted before the destroy. */
RHI_API void rhiDestroyBuffer(RhiDevice* device, RhiBuffer buffer);
RHI_API void rhiDestroyTexture(RhiDevice* device, RhiTexture texture);
RHI_API void rhiDestroySampler(RhiDevice* device, RhiSampler sampler);
RHI_API void rhiDestroyPipeline(RhiDevice* device, RhiPipeline pipeline);

/* ---- timestamps (RHI-006) ------------------------------------------------- */

/* A heap of `count` timestamp slots. Exists on every device; without
 * RHI_FEATURE_TIMESTAMPS writes record nothing and reads give zeros. */
RHI_API RhiResult rhiCreateTimestampHeap(RhiDevice* device, uint32_t count, RhiTimestampHeap* out);
RHI_API void rhiDestroyTimestampHeap(RhiDevice* device, RhiTimestampHeap heap);
/* Ticks for slots [first, first + count), read on the CPU once the
 * submission that wrote them has completed (validation reports an earlier
 * read). Seconds = ticks / rhiGetTimestampFrequency. */
RHI_API RhiResult rhiReadTimestamps(RhiDevice* device, RhiTimestampHeap heap, uint32_t first, uint32_t count,
                                    uint64_t* ticks);
/* Ticks per second; 0 without RHI_FEATURE_TIMESTAMPS. */
RHI_API uint64_t rhiGetTimestampFrequency(const RhiDevice* device);

/* A texture created with RHI_TEXTURE_USAGE_STORAGE has one storage index per
 * mip, allocated with it and freed with it: the bindless index a shader uses to
 * write (or read) that one mip, e.g. to build a depth pyramid. The texture's
 * own handle.index stays the sampled view of every mip. */
RHI_API RhiResult rhiGetTextureStorageIndex(RhiDevice* device, RhiTexture texture, uint32_t mip, uint32_t* out_index);

/* ABI 0.44 (RHI-064, DR-0026): a texture view, a second bindless index over
 * part of a texture, read in shaders as the type it names
 * (rhi_resource<Texture2DArray>(view.index), rhi_texture, rhi_image).
 * A view is used in shaders (SAMPLED, STORAGE) or as a render pass's colour or
 * depth attachment (RENDER_TARGET, DEPTH_STENCIL: one mip and one layer, how
 * a pass renders into a cube face, an array layer or a mip). Copies, clears,
 * barriers, transitions, resolve targets and storage indices take the texture
 * itself. A view has no layout of its own: the texture's layout at the view's
 * mips and layers is the view's (transition the texture there). Destroy
 * it with rhiDestroyTexture, before its texture (a view that outlives its
 * texture reaches freed memory, undefined behaviour; the validation device
 * reports the destroy).
 *  - usage: one bit, which the texture has. A STORAGE view is one mip, never
 *    sRGB. A RENDER_TARGET or DEPTH_STENCIL view is one mip and one layer, 2D
 *    or 2D_ARRAY; a depth view has the texture's format.
 *  - type: SAME is the texture's own. 2D of a one-layer 2D texture; 2D_ARRAY
 *    of an array or cube texture, any layers (a cube's faces are layers 0 to
 *    5), so ONE LAYER of an array or cube is a 2D_ARRAY view of it, read as
 *    Texture2DArray at layer 0 (D3D12 has no 2D view of another layer); CUBE
 *    of a cube; 3D of a 3D texture (mips only). No views of multisampled
 *    textures.
 *  - format: UNKNOWN is the texture's. Its sRGB or linear twin (RGBA8, BGRA8,
 *    BC1, BC2, BC3, BC7) needs RHI_TEXTURE_USAGE_FORMAT_VIEWS on the texture.
 *  - mips and layers: counts of 0 run to the last one.
 * Anything else is refused with RHI_ERROR_INVALID_ARGUMENT. */
typedef enum RhiTextureViewType {
    RHI_TEXTURE_VIEW_SAME = 0,
    RHI_TEXTURE_VIEW_2D = 1,
    RHI_TEXTURE_VIEW_2D_ARRAY = 2,
    RHI_TEXTURE_VIEW_CUBE = 3,
    RHI_TEXTURE_VIEW_3D = 4,
    RHI_TEXTURE_VIEW_TYPE_MAX_ENUM = 0x7FFFFFFF
} RhiTextureViewType;
typedef struct RhiTextureViewDesc {
    uint32_t struct_size;
    RhiTexture texture;
    RhiTextureViewType type;
    RhiFormat format;
    uint32_t usage; /* one RHI_TEXTURE_USAGE_ bit (not FORMAT_VIEWS); 0 means SAMPLED */
    uint32_t base_mip, mip_count;
    uint32_t base_layer, layer_count;
    const char* debug_name;
} RhiTextureViewDesc;
RHI_API RhiResult rhiCreateTextureView(RhiDevice* device, const RhiTextureViewDesc* desc, RhiTexture* out_view);

/* Upload and readback buffers only; persistently mapped. NULL otherwise. */
RHI_API void* rhiMapBuffer(RhiDevice* device, RhiBuffer buffer);
/* ABI 0.19 (RHI-039, DR-0021): the coherence rules for mapped memory.
 *  - CPU writes to an upload buffer are seen by every submit made after
 *    rhiFlushBuffer covers them.
 *  - GPU writes to a readback buffer are seen by the CPU after a wait that
 *    covers the submission (rhiWait, rhiWaitIdle) and rhiInvalidateBuffer.
 *    The submission needs no barrier for this: the RHI adds the host
 *    visibility every backend requires.
 * Both are no-ops where RhiCapabilities.host_coherent; portable code calls
 * them anyway. size UINT64_MAX means to the end of the buffer. */
RHI_API void rhiFlushBuffer(RhiDevice* device, RhiBuffer buffer, uint64_t offset, uint64_t size);
RHI_API void rhiInvalidateBuffer(RhiDevice* device, RhiBuffer buffer, uint64_t offset, uint64_t size);
/* ABI 0.15 (RHI-034). A second heap index over [offset, offset + size) of a
 * buffer: how a shader reaches data past what one index shows, or a part of a
 * buffer. Shader access only: copies and barriers take the buffer itself.
 * Destroy it with rhiDestroyBuffer, before its buffer: a view that outlives
 * its buffer reaches freed memory, which is undefined behaviour (the
 * validation device reports the destroy). offset is a multiple of 256;
 * size a multiple of 4, at most max_storage_buffer_range. */
RHI_API RhiResult rhiCreateBufferView(RhiDevice* device, RhiBuffer buffer, uint64_t offset, uint64_t size,
                                      RhiBuffer* out_view);
/* The bytes a shader sees through this buffer's (or view's) heap index. */
RHI_API uint64_t rhiGetBufferShaderRange(RhiDevice* device, RhiBuffer buffer);
/* The buffer's (or view's) GPU address for shaders that follow pointers;
 * 0 without RHI_FEATURE_BUFFER_POINTERS. */
RHI_API uint64_t rhiGetBufferAddress(RhiDevice* device, RhiBuffer buffer);

/* ---- command lists and submission ------------------------------------------ */

/* Root constants: 16 words for every pipeline; word 0 is the draw ID. */
#define RHI_ROOT_CONSTANT_WORDS 16
#define RHI_DRAW_ID_ROOT_WORD 0

/* What a GPU culling shader writes; read by rhiCmdDrawIndexedIndirectCount.
 * ABI 0.21 (RHI-043, DR-0024): 32 bytes, the bases ahead of the counts (D3D12
 * reads them as root constants, which must come before the draw). reserved:
 * write 0. */
typedef struct RhiDrawIndexedIndirect {
    uint32_t draw_id;       /* rhi_drawId() (vertex, mesh, task) */
    int32_t vertex_offset;  /* added to each index: rhi_vertexIndex() */
    uint32_t first_instance; /* rhi_instanceIndex() of the first instance */
    uint32_t index_count;
    uint32_t instance_count;
    uint32_t first_index;
    uint32_t reserved[2];
} RhiDrawIndexedIndirect;

/* ABI 0.25 (RHI-012): a non-indexed indirect draw (rhiCmdDrawIndirect),
 * laid out as RhiDrawIndexedIndirect: the same three words first, so the
 * bases reach rhi_vertexIndex() and rhi_instanceIndex() the same way.
 * `reserved` is where D3D12 and Vulkan read their own bases: write 0. */
typedef struct RhiDrawIndirect {
    uint32_t draw_id;
    uint32_t first_vertex;
    uint32_t first_instance;
    uint32_t vertex_count;
    uint32_t instance_count;
    uint32_t reserved[3];
} RhiDrawIndirect;

/* ABI 0.12: what a GPU culling shader writes for mesh draws; read by
 * rhiCmdDrawMeshTasksIndirectCount. Group counts are task groups, or mesh
 * groups for a pipeline without a task shader. */
typedef struct RhiDispatchMeshIndirect {
    uint32_t draw_id; /* first, as above */
    uint32_t group_count_x, group_count_y, group_count_z;
} RhiDispatchMeshIndirect;

typedef struct RhiDispatchIndirect { uint32_t groups_x, groups_y, groups_z; } RhiDispatchIndirect;

/* ABI 0.18 (RHI-038, DR-0020): a GPU-driven draw in two steps. */
typedef enum RhiIndirectKind {
    RHI_INDIRECT_DRAW_INDEXED = 0, /* RhiDrawIndexedIndirect records, a vertex pipeline, uint32 indices */
    RHI_INDIRECT_DRAW_MESH = 1,    /* RhiDispatchMeshIndirect records, a mesh pipeline */
    /* ABI 0.35: RhiDrawIndirect records, a vertex pipeline, no index buffer:
     * the two-step form of rhiCmdDrawIndirect (which, on Metal, splits a pass
     * whose encoder is already open). */
    RHI_INDIRECT_DRAW = 2,
    RHI_INDIRECT_KIND_MAX_ENUM = 0x7FFFFFFF
} RhiIndirectKind;

typedef struct RhiIndirectDesc {
    uint32_t struct_size;
    RhiIndirectKind kind;
    RhiPipeline pipeline;    /* bound by rhiCmdExecuteIndirect (it stays bound) */
    RhiBuffer index_buffer;  /* RHI_INDIRECT_DRAW_INDEXED */
    RhiBuffer args;
    uint64_t args_offset;
    RhiBuffer count;         /* one uint32: min(*count, max_draws) draws run. RHI_INDIRECT_DRAW: may be
                              * none, and then max_draws records run */
    uint64_t count_offset;
    uint32_t max_draws;
} RhiIndirectDesc;

/* A prepared set: valid in the command list that prepared it, until that
 * list is submitted. All zero is "none" (a refused prepare). */
typedef struct RhiIndirectSet { uint32_t list, index; } RhiIndirectSet;

/* ABI 0.16 (RHI-035, DR-0019): a barrier orders memory; it never changes a
 * layout. Global when both handles are zero, which every backend implements
 * exactly; naming one buffer or texture narrows it on Vulkan and D3D12 (a
 * precision tool: Metal orders by stage only, so correctness never depends on
 * the narrowing).
 *
 * A barrier orders the work BEFORE it against the work AFTER it in the same
 * command list. To order work in one list against a later list on the same
 * queue, begin the later list with the barrier: Metal attaches a barrier to the
 * next command, so one at the very end of a list has nothing to attach to, and
 * validation reports it. A barrier only for CPU visibility (dst_access
 * RHI_ACCESS_HOST_READ) is the exception; rhiWait already gives that. */
typedef struct RhiBarrier {
    uint32_t src_stages, dst_stages;
    uint32_t src_access, dst_access;
    RhiBuffer buffer;
    RhiTexture texture;
    /* Textures only: a mip and layer range; a count of 0 means "to the end",
     * so zero covers the whole texture. Metal ignores it (stage barriers). */
    uint32_t base_mip, mip_count;
    uint32_t base_layer, layer_count;
    /* ABI 0.28 (RHI-019b): RHI_BARRIER_* bits, in what was a reserved word. */
    uint32_t flags;
    uint32_t reserved[3]; /* ABI 0.22: zero (room for a buffer range) */
} RhiBarrier;

/* ABI 0.28 (RHI-019b, DR-0025): an aliasing barrier. `buffer` or `texture`
 * (exactly one, placed in a memory block) takes over the memory it shares
 * with other resources in its block. src_stages / src_access are the earlier
 * use of that memory, by whichever resources had it; dst_stages / dst_access
 * this resource's first use. After it:
 *  - the resource's contents are undefined: write before reading. A texture
 *    is in its home layout, from Undefined (on D3D12 this initialises a
 *    placed render target or depth texture, as a discard does);
 *  - every other resource overlapping it is AWAY until an aliasing barrier
 *    gives the memory back: not to be used, and a texture away is not
 *    returned home at the end of the list (that would write into the new
 *    owner's memory).
 * It covers the whole resource (no mip or layer range). A resource created
 * over memory another live resource uses is away until its first aliasing
 * barrier; creating it may disturb that memory (librhi brings a new texture
 * to its home layout before the next list), so create aliased resources up
 * front, or once the memory's contents are no longer needed. Validation reports a resource used while away, where a command
 * names it (copies, attachments, barriers, index and indirect buffers);
 * shaders reaching it by index cannot be seen. */
#define RHI_BARRIER_ALIASING (1u << 0)

/* ABI 0.16 (RHI-035), 0.20 (RHI-041, DR-0022): a texture (or a mip/layer
 * range of it) into a new layout. The old layout is the RHI's to know: every
 * command list starts with every texture in its home layout
 * (RhiTextureDesc.home_layout), tracks what it changes, and ends by
 * returning each texture home (one batched barrier), unless the last
 * transition said `keep`. A new texture is brought home by the RHI before
 * its first use. The transition waits for the work that used the texture in
 * its old layout and blocks the work that uses it in the new one: the stages
 * come from the two layouts, so no masks are written. Needed only where a
 * use differs from the home: render or depth target <-> sampled or storage,
 * copies, and present. */
typedef struct RhiTransition {
    RhiTexture texture;
    RhiLayout layout;
    uint32_t base_mip, mip_count;     /* a count of 0: to the end */
    uint32_t base_layer, layer_count;
    /* The old contents are not needed (a pass that clears, a full
     * overwrite): still ordered after the earlier work, but may discard. */
    RhiBool discard;
    /* ABI 0.20 (RHI-041, DR-0022): the layout the texture is in before this
     * transition, for a caller that knows (a render graph); UNDEFINED (0)
     * means the list's own tracking, which starts at the texture's home.
     * Trusted as given; the validation device checks it. */
    RhiLayout from;
    /* Leave the texture in `layout` when the list ends instead of returning
     * it home; the next list to touch it must state `from`.
     * `keep` KEEPS THE LAYOUT, NOT THE ORDERING. A list on another queue
     * that uses the texture next must still wait for this one
     * (RhiSubmitDesc.waits): without that wait the layout is right and the
     * contents are a race. */
    RhiBool keep;
    uint64_t reserved[3]; /* ABI 0.22: zero */
} RhiTransition;

/* ABI 0.48 (RHI-068). */
typedef enum RhiDepthResolveMode {
    RHI_DEPTH_RESOLVE_NONE = 0,
    RHI_DEPTH_RESOLVE_MIN = 1,
    RHI_DEPTH_RESOLVE_MAX = 2,
    RHI_DEPTH_RESOLVE_MODE_MAX_ENUM = 0x7FFFFFFF
} RhiDepthResolveMode;

/* Nested in RhiRenderingDesc, so it cannot grow (see the ABI rules above). */
typedef struct RhiColorAttachment {
    RhiTexture texture;
    RhiLoadOp load;
    float clear_color[4];
    RhiStoreOp store;
    /* ABI 0.26 (RHI-013), in what were reserved words: a single-sample texture
     * of the same format, RENDER_TARGET usage, that the multisampled `texture`
     * is resolved into when the pass ends (zero: none). It is in
     * COLOR_TARGET layout during the pass, like an attachment. */
    RhiTexture resolve_target;
    uint32_t reserved; /* zero */
} RhiColorAttachment;

typedef struct RhiRenderingDesc {
    uint32_t struct_size;
    RhiColorAttachment colors[8];
    uint32_t color_count;
    RhiTexture depth; /* zero: no depth attachment */
    RhiLoadOp depth_load;
    float clear_depth; /* reversed-Z: 0 is far */
    uint32_t width, height;
    RhiStoreOp depth_store;
    /* ABI 0.34 (RHI-020): the occlusion query heap this pass's queries use
     * (zero: none). Metal ties visibility results to a whole pass, so the
     * pass names its heap up front, on every backend. */
    RhiQueryHeap occlusion_queries;
    /* ABI 0.48 (RHI-068, RHI_FEATURE_DEPTH_RESOLVE): the multisampled depth
     * attachment resolved, when the pass ends, into this single-sample
     * texture of the same format and size (DEPTH_STENCIL usage, in
     * DEPTH_TARGET layout during the pass, like an attachment), each pixel the
     * MIN or MAX of its samples. Zero: no resolve. Stencil is not resolved.
     * MIN and MAX are what every backend has (D3D12 has no sample-0 resolve):
     * with reversed-Z, MIN is the farthest sample and MAX the nearest. */
    RhiTexture depth_resolve;
    RhiDepthResolveMode depth_resolve_mode;
} RhiRenderingDesc;

/* One list per thread at a time; returned to the device by rhiQueueSubmit or
 * rhiDiscardCommandList. EVERY BEGUN LIST IS SUBMITTED OR DISCARDED: an open
 * list holds back the reuse of everything destroyed while it records
 * (RHI-042), so a list left open leaks memory and bindless indices (the
 * validation device reports one left open across many submissions). */
/* RHI-058: NULL when the device cannot make or begin a list (out of memory);
 * rhiGetLastErrorMessage says why, and the device stays usable. */
RHI_API RhiCommandList* rhiBeginCommandList(RhiDevice* device, RhiQueue queue);
/* ABI 0.21 (RHI-043): ends a begun list without running it (an error path, a
 * pass culled after its list was begun). The list must not be used after. */
RHI_API void rhiDiscardCommandList(RhiDevice* device, RhiCommandList* list);
/* A GPU-side wait: the submission starts once `queue` reaches `value` on its
 * timeline; the CPU does not block. A wait on a value that queue has never
 * been submitted up to would hang the GPU, and validation reports it. */
typedef struct RhiQueueWait {
    RhiQueue queue;
    uint32_t reserved; /* zero */
    RhiTimelineValue value;
} RhiQueueWait;

/* ABI 0.19 (RHI-039): a value on a shared timeline. */
typedef struct RhiTimelinePoint {
    RhiSharedTimeline* timeline;
    uint64_t value;
    uint64_t reserved[2]; /* ABI 0.22: zero */
} RhiTimelinePoint;

typedef struct RhiSubmitDesc {
    uint32_t struct_size;
    RhiQueue queue;
    RhiCommandList* const* lists;
    uint32_t list_count;
    uint32_t wait_count;
    const RhiQueueWait* waits;
    /* ABI 0.19 (RHI-039): the submission starts after each shared timeline
     * in shared_waits reaches its value, and sets each in shared_signals to
     * its value when done. Timelines of this device only (created or
     * imported here). */
    const RhiTimelinePoint* shared_waits;
    uint32_t shared_wait_count;
    uint32_t shared_signal_count;
    const RhiTimelinePoint* shared_signals;
} RhiSubmitDesc;

/* Submits the lists, in order, after the waits (none: at once). Returns the
 * value this submission signals on the queue's timeline; 0 when nothing was
 * submitted (a lost device: rhiGetDeviceStatus says why). ABI 0.51 (DR-0027):
 * the only submit; rhiSubmit, the same without waits, is gone. */
RHI_API RhiTimelineValue rhiQueueSubmit(RhiDevice* device, const RhiSubmitDesc* desc);
RHI_API RhiTimelineValue rhiGetCompletedValue(const RhiDevice* device, RhiQueue queue);
/* ABI 0.13: RHI_ERROR_DEVICE_LOST if the device is (or becomes) lost; the
 * wait then returns at once instead of blocking forever. */
RHI_API RhiResult rhiWait(RhiDevice* device, RhiQueue queue, RhiTimelineValue value);
RHI_API RhiResult rhiWaitIdle(RhiDevice* device);

/* ---- interop: external memory and shared timelines (ABI 0.19, RHI-039) ---- */

/* An OS handle that carries memory or a timeline to another device or
 * process. Each backend has its own kind and imports only its own (Vulkan to
 * Vulkan, D3D12 to D3D12, Metal to Metal, on the same GPU). How the handle
 * reaches another process is the application's: fd passing (SCM_RIGHTS),
 * DuplicateHandle, or XPC for a Metal shared event. */
typedef enum RhiExternalHandleType {
    RHI_EXTERNAL_HANDLE_NONE = 0,
    RHI_EXTERNAL_HANDLE_VULKAN_OPAQUE_FD = 1,      /* a file descriptor (Linux, Android) */
    RHI_EXTERNAL_HANDLE_VULKAN_OPAQUE_WIN32 = 2,   /* an NT handle */
    RHI_EXTERNAL_HANDLE_D3D12_NT_HANDLE = 3,       /* an NT handle (CreateSharedHandle) */
    RHI_EXTERNAL_HANDLE_METAL_SHARED_MEMORY_FD = 4, /* a file descriptor of shared memory */
    RHI_EXTERNAL_HANDLE_METAL_SHARED_EVENT = 5,     /* a retained MTLSharedEventHandle (an object; XPC-encodable) */
    RHI_EXTERNAL_HANDLE_MAX_ENUM = 0x7FFFFFFF
} RhiExternalHandleType;

typedef struct RhiExternalHandle {
    RhiExternalHandleType type;
    uint32_t reserved; /* zero */
    uint64_t value;    /* the fd, HANDLE or object */
    uint64_t size;     /* memory: the allocation's bytes; an import gives it back */
} RhiExternalHandle;

typedef struct RhiImportBufferDesc {
    uint32_t struct_size;
    uint32_t usage; /* RHI_BUFFER_USAGE_* bits; 0 means STORAGE */
    RhiExternalHandle handle;
    uint64_t size;  /* the buffer's bytes, at most handle.size */
    const char* debug_name;
} RhiImportBufferDesc;

/* A new handle to an exportable buffer's memory; the caller owns it
 * (rhiCloseExternalHandle). */
RHI_API RhiResult rhiExportBuffer(RhiDevice* device, RhiBuffer buffer, RhiExternalHandle* out);
/* A DeviceLocal buffer over imported memory, with its own bindless index.
 * Never takes ownership of the handle. Both sides order their use of the
 * memory with a shared timeline (or a CPU wait). */
RHI_API RhiResult rhiImportBuffer(RhiDevice* device, const RhiImportBufferDesc* desc, RhiBuffer* out);
RHI_API void rhiCloseExternalHandle(const RhiExternalHandle* handle);

/* RHI_FEATURE_EXTERNAL_TIMELINE. Destroy a timeline only after the
 * submissions that use it have completed. */
RHI_API RhiResult rhiCreateSharedTimeline(RhiDevice* device, uint64_t initial_value, RhiSharedTimeline** out);
RHI_API RhiResult rhiImportSharedTimeline(RhiDevice* device, const RhiExternalHandle* handle, RhiSharedTimeline** out);
RHI_API RhiResult rhiExportSharedTimeline(RhiSharedTimeline* timeline, RhiExternalHandle* out);
RHI_API void rhiDestroySharedTimeline(RhiSharedTimeline* timeline);
RHI_API uint64_t rhiGetSharedTimelineValue(RhiSharedTimeline* timeline);
RHI_API void rhiSignalSharedTimeline(RhiSharedTimeline* timeline, uint64_t value); /* from the CPU */
/* From the CPU: 1 once the value is reached, 0 on timeout
 * (UINT64_MAX waits forever). */
RHI_API RhiBool rhiWaitSharedTimeline(RhiSharedTimeline* timeline, uint64_t value, uint64_t timeout_ns);

/* ---- native interop (ABI 0.40, RHI-063) ---------------------------------
 * What a layer built on librhi needs to work with the native API under it:
 * the native objects, native images as librhi textures, and native
 * synchronization at submission. The present module (librhi_present) is
 * built on these alone; they are general, not for presentation only. */
typedef struct RhiNativeHandles {
    uint32_t struct_size;
    RhiBackend backend;
    /* Metal: id<MTLDevice>. D3D12: ID3D12Device*. Vulkan: VkDevice. Not
     * retained: valid while the librhi device lives. */
    void* device;
    /* Metal: id<MTL4CommandQueue>. D3D12: ID3D12CommandQueue*. Vulkan:
     * VkQueue. By RhiQueue. Use a queue only inside rhiQueueRunLocked. */
    void* queues[3];
    /* Vulkan only. */
    void* vulkan_instance;          /* VkInstance */
    void* vulkan_physical_device;   /* VkPhysicalDevice */
    uint32_t vulkan_queue_families[3];
    void* vulkan_get_instance_proc; /* PFN_vkGetInstanceProcAddr */
    /* ABI 0.41: every extension enabled (librhi's own and the device desc's
     * extras), valid while the device lives. */
    const char* const* vulkan_instance_extensions;
    uint32_t vulkan_instance_extension_count;
    const char* const* vulkan_device_extensions;
    uint32_t vulkan_device_extension_count;
} RhiNativeHandles;
RHI_API RhiResult rhiGetNativeHandles(const RhiDevice* device, RhiNativeHandles* out);

/* A native image as a librhi texture: a bindless index, and the views the
 * backend needs (a render-target view on D3D12, an image view on Vulkan),
 * which librhi makes and frees. librhi never frees the image itself: the
 * caller keeps it alive until rhiDestroyTexture's work has completed. */
typedef struct RhiNativeTextureDesc {
    uint32_t struct_size;
    /* Metal: id<MTLTexture>. D3D12: ID3D12Resource*. Vulkan: VkImage. */
    void* image;
    RhiFormat format; /* the format to view it as (an sRGB view of a UNORM image is allowed) */
    uint32_t width, height;
    /* RHI_TEXTURE_USAGE_* it was created with: SAMPLED, RENDER_TARGET and
     * COPY_DST (0: SAMPLED). STORAGE and DEPTH_STENCIL are not imported. */
    uint32_t usage;
    RhiLayout home_layout;   /* its layout between command lists (0: from usage) */
    /* The image's layout now: UNDEFINED (a new image; librhi brings it
     * home, contents discarded, before its first use) or its home layout.
     * Metal has no layouts and ignores it. */
    RhiLayout current_layout;
    uint32_t flags; /* RHI_NATIVE_TEXTURE_* */
    const char* debug_name;
} RhiNativeTextureDesc;
/* Metal: the caller keeps the texture resident (in a residency set of its
 * own, which it adds to the queue); otherwise librhi adds it to its own
 * residency set. */
#define RHI_NATIVE_TEXTURE_RESIDENT_ELSEWHERE 0x1u
RHI_API RhiResult rhiImportNativeTexture(RhiDevice* device, const RhiNativeTextureDesc* desc, RhiTexture* out);

/* The next submission on `queue` (rhiQueueSubmit or
 * rhiQueueSignal) waits, at RHI_STAGE_* `stages`, for a native binary
 * semaphore (Vulkan VkSemaphore) to be signalled. Vulkan only; elsewhere
 * RHI_ERROR_MISSING_CAPABILITY. */
RHI_API RhiResult rhiQueueAddNextSubmitWait(RhiDevice* device, RhiQueue queue, void* native_semaphore, uint32_t stages);
/* An empty submission on `queue`: it signals the queue's timeline (the
 * value returned; 0 if refused) and, on Vulkan, a native binary semaphore
 * if not NULL. */
RHI_API RhiTimelineValue rhiQueueSignal(RhiDevice* device, RhiQueue queue, void* native_semaphore);
/* Calls fn(native_queue, user) while librhi's lock for that queue is held:
 * a native call that must not race librhi's submissions (one that uses the
 * queue: Vulkan's queue functions, a Metal 4 queue's waits and signals).
 * fn makes native calls only: a librhi call from inside it is refused (it
 * would deadlock) with RHI_ERROR_INVALID_ARGUMENT or 0 and the last error
 * set. ABI 0.42: returns the value the last submission on `queue` signals,
 * read while the lock was held (what fn's native work comes after), or 0
 * if refused. */
RHI_API RhiTimelineValue rhiQueueRunLocked(RhiDevice* device, RhiQueue queue, void (*fn)(void* native_queue, void* user), void* user);
/* The value the last submission on `queue` signals (0 before any). */
RHI_API RhiTimelineValue rhiGetSubmittedValue(const RhiDevice* device, RhiQueue queue);
/* ABI 0.42: how many destroyed objects librhi still holds: their native
 * objects and memory wait until the GPU is done with them AND every command
 * list that was recording when they were destroyed has been submitted or
 * discarded (RHI-042). After rhiWaitIdle it is 0 unless such a list is still
 * open. A layer that must know a native object it handed to librhi is
 * released (a DXGI back buffer before ResizeBuffers) waits for 0. */
RHI_API uint32_t rhiGetUnretiredCount(const RhiDevice* device);
/* ABI 0.43: how many submissions the platform refused without losing the
 * device: their work did not run, and their timeline values still signal.
 * Only iOS and iPadOS refuse, while the app is in the background; elsewhere
 * it stays 0. An application that pauses rendering in the background never
 * sees it grow; one that does not compares it before and after a submission
 * whose results it needs, and records that work again. */
RHI_API uint64_t rhiGetRefusedSubmitCount(const RhiDevice* device);
/* A layer saw the device lost (a native call returned device-lost): librhi
 * asks the native device for its reason, and the device is lost from now on
 * (rhiGetDeviceStatus). */
RHI_API void rhiReportDeviceLost(RhiDevice* device);
/* ABI 0.41: the native format librhi uses for `format` on this device
 * (MTLPixelFormat, DXGI_FORMAT, VkFormat; 0 if none). */
RHI_API uint32_t rhiGetNativeFormat(const RhiDevice* device, RhiFormat format);
/* ABI 0.51 (DR-0027): the calls for layers built on librhi (the present
 * module, a validation or capture layer) are in rhi/rhi_layer.h. */

RHI_API void rhiCmdBarrier(RhiCommandList* cl, const RhiBarrier* barriers, uint32_t count);
RHI_API void rhiCmdTransition(RhiCommandList* cl, const RhiTransition* transitions, uint32_t count);
RHI_API void rhiCmdSetPipeline(RhiCommandList* cl, RhiPipeline pipeline);
/* Words [first_word, first_word + count); word 0 is reserved for the draw ID. */
RHI_API void rhiCmdSetRootConstants(RhiCommandList* cl, uint32_t first_word, const uint32_t* words, uint32_t count);
/* ABI 0.24 (RHI-011): the stencil reference (low 8 bits) the stencil tests
 * compare with and REPLACE writes. 0 when a list begins; it lasts until set
 * again, across passes and pipelines. */
RHI_API void rhiCmdSetStencilReference(RhiCommandList* cl, uint32_t reference);

/* ABI 0.25 (RHI-012). Viewport and scissor are pass state: beginRendering
 * sets both to the whole pass; set them after it. Pixels are counted from the
 * pass's top-left corner on every backend. min_depth and max_depth lie in
 * [0, 1] (reversed-Z keeps them 0 and 1). The scissor lies inside the pass. */
/* ABI 0.36: struct_size first, so the struct can grow. */
typedef struct RhiViewport {
    uint32_t struct_size;
    float x, y, width, height;
    float min_depth, max_depth;
} RhiViewport;
RHI_API void rhiCmdSetViewport(RhiCommandList* cl, const RhiViewport* viewport);
RHI_API void rhiCmdSetScissor(RhiCommandList* cl, uint32_t x, uint32_t y, uint32_t width, uint32_t height);
/* List state, zero when a list begins: the colour RHI_BLEND_FACTOR_CONSTANT
 * reads. */
RHI_API void rhiCmdSetBlendConstants(RhiCommandList* cl, const float rgba[4]);
typedef enum RhiIndexType { RHI_INDEX_UINT32 = 0, RHI_INDEX_UINT16 = 1, RHI_INDEX_MAX_ENUM = 0x7FFFFFFF } RhiIndexType;
/* List state: the index buffer rhiCmdDrawIndexed and rhiCmdDrawIndexedIndirect
 * read, from `offset` (a multiple of the index size). The buffer needs
 * RHI_BUFFER_USAGE_INDEX. */
RHI_API void rhiCmdSetIndexBuffer(RhiCommandList* cl, RhiBuffer buffer, uint64_t offset, RhiIndexType type);
RHI_API void rhiCmdDispatch(RhiCommandList* cl, uint32_t x, uint32_t y, uint32_t z);
RHI_API void rhiCmdDispatchIndirect(RhiCommandList* cl, RhiBuffer args, uint64_t offset);
RHI_API void rhiCmdBeginRendering(RhiCommandList* cl, const RhiRenderingDesc* desc);
RHI_API void rhiCmdEndRendering(RhiCommandList* cl);
/* Vertex and instance indices (ABI 0.21, RHI-043, DR-0024). There are no
 * vertex buffers: a vertex shader pulls its data by index, so the bases a
 * draw states reach it only through these indices. On every backend, as in
 * WebGPU, Vulkan and Metal:
 *   rhi_vertexIndex(SV_VertexID)     first_vertex + i (rhiCmdDraw), or the
 *                                    index + vertex_offset (indexed draws)
 *   rhi_instanceIndex(SV_InstanceID) first_instance + i (0 + i for rhiCmdDraw)
 * (shaders/rhi/indirect.slang). Raw SV_VertexID and SV_InstanceID differ by
 * target; portable shaders read them only through these two functions. */
/* The CPU-driven path; draw_id arrives in root-constant word 0. ABI 0.51
 * (DR-0027): with the first instance, once rhiCmdDrawInstanced. */
RHI_API void rhiCmdDraw(RhiCommandList* cl, uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex,
                        uint32_t first_instance, uint32_t draw_id);
/* From the bound index buffer: rhi_vertexIndex() is each index plus
 * vertex_offset, rhi_instanceIndex() first_instance plus the instance. */
RHI_API void rhiCmdDrawIndexed(RhiCommandList* cl, uint32_t index_count, uint32_t instance_count, uint32_t first_index,
                               int32_t vertex_offset, uint32_t first_instance, uint32_t draw_id);
/* draw_count records and no count buffer: RhiDrawIndirect, or
 * RhiDrawIndexedIndirect with the bound index buffer (16 or 32 bits). As
 * the count calls: on Metal they split the pass unless they come first (the
 * draws are correct, at the cost of storing and reloading the attachments).
 * Prefer rhiCmdPrepareIndirect before the pass (ABI 0.35: RHI_INDIRECT_DRAW
 * for RhiDrawIndirect records). */
RHI_API void rhiCmdDrawIndirect(RhiCommandList* cl, RhiBuffer args, uint64_t args_offset, uint32_t draw_count);
RHI_API void rhiCmdDrawIndexedIndirect(RhiCommandList* cl, RhiBuffer args, uint64_t args_offset, uint32_t draw_count);
/* The GPU-driven path: min(*count, max_draws) RhiDrawIndexedIndirect records;
 * uint32 indices. Prefer rhiCmdPrepareIndirect / rhiCmdExecuteIndirect: on
 * Metal this call splits the pass unless it is the pass's first. On Vulkan the
 * vertex shader reads the records too (the draw ID), so keep them within
 * max_storage_buffer_range of the buffer's start. */
/* RHI_FEATURE_MESH_SHADERS, with a mesh pipeline: x*y*z task groups (or mesh
 * groups without a task shader); draw_id arrives as for rhiCmdDraw. */
RHI_API void rhiCmdDrawMeshTasks(RhiCommandList* cl, uint32_t x, uint32_t y, uint32_t z, uint32_t draw_id);
/* The GPU-driven mesh path: min(*count, max_draws) RhiDispatchMeshIndirect
 * records. As for draws: prefer prepare and execute. */
RHI_API void rhiCmdDrawMeshTasksIndirectCount(RhiCommandList* cl, RhiBuffer args, uint64_t args_offset, RhiBuffer count,
                                              uint64_t count_offset, uint32_t max_draws);
RHI_API void rhiCmdDrawIndexedIndirectCount(RhiCommandList* cl, RhiBuffer index_buffer, RhiBuffer args,
                                            uint64_t args_offset, RhiBuffer count, uint64_t count_offset,
                                            uint32_t max_draws);
/* ABI 0.18 (RHI-038, DR-0020): the GPU-driven draws in two steps, so no
 * backend splits a render pass for them. Prepare OUTSIDE a render pass, after
 * the barrier that makes the records and count visible to RHI_STAGE_INDIRECT;
 * Metal turns them into an indirect command buffer there. Execute inside a
 * pass: it binds desc->pipeline and draws. The draws see the root constants
 * set at prepare; keep them, the records and the count unchanged until
 * execute (validation checks). The two one-step calls above are prepare and
 * execute in one: on Metal they split the pass (a store and reload of every
 * attachment on a tile GPU), so they suit one call at the start of a pass. */
RHI_API RhiIndirectSet rhiCmdPrepareIndirect(RhiCommandList* cl, const RhiIndirectDesc* desc);
RHI_API void rhiCmdExecuteIndirect(RhiCommandList* cl, RhiIndirectSet set);
RHI_API void rhiCmdCopyBuffer(RhiCommandList* cl, RhiBuffer dst, uint64_t dst_offset, RhiBuffer src,
                              uint64_t src_offset, uint64_t size);
/* The GPU time at this point in the list (RHI-006). On Metal: after the render
 * pass's fragment work so far, or the compute work so far, or between passes.
 * Graphics and compute queues only; each slot at most once per list. */
RHI_API void rhiCmdWriteTimestamp(RhiCommandList* cl, RhiTimestampHeap heap, uint32_t index);

/* ABI 0.34 (RHI-020): occlusion and pipeline-statistics queries.
 * - OCCLUSION counts the samples that pass the depth and stencil tests;
 *   OCCLUSION_BINARY is zero or not (cheaper where the GPU can tell).
 *   Begun and ended inside a render pass whose desc names the heap.
 * - PIPELINE_STATISTICS (RHI_FEATURE_PIPELINE_STATISTICS) counts what the
 *   GPU did between begin and end: one RhiPipelineStatistics per query. Begun
 *   and ended on the same side of a pass boundary.
 * - Each query once per list; results are read once the submission that
 *   wrote them has completed, as timestamps are. A query not used reads 0. */
typedef enum RhiQueryType {
    RHI_QUERY_OCCLUSION = 0,
    RHI_QUERY_OCCLUSION_BINARY = 1,
    RHI_QUERY_PIPELINE_STATISTICS = 2,
    RHI_QUERY_TYPE_MAX_ENUM = 0x7FFFFFFF
} RhiQueryType;
typedef struct RhiPipelineStatistics {
    uint64_t input_vertices;       /* vertices the input assembler fetched */
    uint64_t input_primitives;     /* primitives it assembled */
    uint64_t vertex_invocations;   /* vertex shader invocations */
    uint64_t clipped_primitives;   /* primitives out of clipping */
    uint64_t fragment_invocations; /* fragment (pixel) shader invocations */
    uint64_t compute_invocations;  /* compute shader invocations */
} RhiPipelineStatistics;
/* ---- acceleration structures (ABI 0.38, RHI-022) -----------------------
 * For inline ray queries (RHI_FEATURE_RAY_QUERY; every call here is
 * RHI_ERROR_MISSING_CAPABILITY without it). Sizes first, then the structure
 * at that size, then a build into it with a scratch buffer the caller gives:
 * librhi allocates nothing at build time. Builds are recorded commands,
 * ordered by barriers at RHI_STAGE_ACCEL_BUILD (RHI_ACCESS_ACCEL_*). */
typedef enum RhiAccelType { RHI_ACCEL_BOTTOM = 0, RHI_ACCEL_TOP = 1, RHI_ACCEL_TYPE_MAX_ENUM = 0x7FFFFFFF } RhiAccelType;
#define RHI_ACCEL_PREFER_FAST_TRACE (1u << 0)
#define RHI_ACCEL_PREFER_FAST_BUILD (1u << 1)
#define RHI_ACCEL_ALLOW_UPDATE (1u << 2)     /* rhiCmdBuildAccelStruct may later refit it (src) */
#define RHI_ACCEL_ALLOW_COMPACTION (1u << 3)
/* One triangle geometry of a BLAS: float3 positions (stride >= 12), and
 * optional indices (an index buffer of none: vertex_count / 3 triangles).
 * Passed as an array, so it cannot grow: reserved words, zero. */
typedef struct RhiAccelTriangles {
    RhiBuffer vertices;
    uint64_t vertex_offset;
    uint32_t vertex_stride; /* 0 means 12 */
    uint32_t vertex_count;
    RhiBuffer indices;
    uint64_t index_offset;
    RhiIndexType index_type;
    uint32_t index_count;
    RhiBool opaque; /* no any-hit work: the only kind ray queries need */
    uint32_t reserved[3];
} RhiAccelTriangles;
typedef struct RhiAccelBuildInputs {
    uint32_t struct_size;
    RhiAccelType type;
    uint32_t flags; /* RHI_ACCEL_* */
    const RhiAccelTriangles* geometries; /* BOTTOM */
    uint32_t geometry_count;
    RhiBuffer instances;                 /* TOP: records, accel_instance_bytes each */
    uint64_t instance_offset;
    uint32_t instance_count;
} RhiAccelBuildInputs;
typedef struct RhiAccelSizes {
    uint32_t struct_size;
    uint64_t size;           /* of the structure */
    uint64_t build_scratch;  /* bytes of scratch a build needs */
    uint64_t update_scratch; /* and an update */
} RhiAccelSizes;
RHI_API RhiResult rhiGetAccelStructSizes(RhiDevice* device, const RhiAccelBuildInputs* inputs, RhiAccelSizes* out);
typedef struct RhiAccelStructDesc {
    uint32_t struct_size;
    RhiAccelType type;
    uint64_t size; /* RhiAccelSizes.size */
    const char* debug_name;
} RhiAccelStructDesc;
RHI_API RhiResult rhiCreateAccelStruct(RhiDevice* device, const RhiAccelStructDesc* desc, RhiAccelStruct* out);
RHI_API void rhiDestroyAccelStruct(RhiDevice* device, RhiAccelStruct accel);
typedef struct RhiAccelBuildDesc {
    uint32_t struct_size;
    RhiAccelStruct dst;
    RhiAccelStruct src;        /* none: a build; else an update of src into dst (may be dst) */
    RhiBuffer scratch;         /* RHI_BUFFER_USAGE_ACCEL_STRUCTURE, at least the scratch size */
    uint64_t scratch_offset;   /* a multiple of 256 */
    const RhiAccelBuildInputs* inputs;
} RhiAccelBuildDesc;
RHI_API void rhiCmdBuildAccelStruct(RhiCommandList* cl, const RhiAccelBuildDesc* desc);
/* A TLAS instance, as the caller gives it; rhiWriteAccelInstances writes it
 * in the device's own record layout. Passed as an array: reserved, zero. */
typedef struct RhiAccelInstance {
    float transform[12];   /* row-major 3x4: object to world */
    uint32_t id;           /* 24 bits: CommittedInstanceID() */
    uint32_t mask;         /* 8 bits: against the ray's mask */
    RhiBool opaque;
    RhiBool cull_disable;  /* triangles hit from both sides */
    RhiAccelStruct blas;
    uint32_t reserved[2];
} RhiAccelInstance;
/* `count` records into `dst` (mapped memory, accel_instance_bytes each). */
RHI_API RhiResult rhiWriteAccelInstances(RhiDevice* device, const RhiAccelInstance* instances, uint32_t count, void* dst);
/* How a record names a BLAS, for records written on the GPU with
 * rhi_accelInstance: a GPU address (D3D12, Vulkan) or a resource ID (Metal).
 * 0 for an unknown handle. */
RHI_API uint64_t rhiGetAccelStructReference(RhiDevice* device, RhiAccelStruct blas);

RHI_API RhiResult rhiCreateQueryHeap(RhiDevice* device, RhiQueryType type, uint32_t count, RhiQueryHeap* out);
RHI_API void rhiDestroyQueryHeap(RhiDevice* device, RhiQueryHeap heap);
RHI_API void rhiCmdBeginQuery(RhiCommandList* cl, RhiQueryHeap heap, uint32_t index);
RHI_API void rhiCmdEndQuery(RhiCommandList* cl, RhiQueryHeap heap, uint32_t index);
/* Results on the CPU: one uint64 per occlusion query, one
 * RhiPipelineStatistics (six uint64) per statistics query. */
RHI_API RhiResult rhiReadQueries(RhiDevice* device, RhiQueryHeap heap, uint32_t first, uint32_t count,
                                 uint64_t* results);
/* Occlusion results into a COPY_DST buffer for GPU use (conditional work):
 * one uint64 each from `offset` (a multiple of 8), outside a pass, a
 * copy-stage write, ordered after the passes that wrote the results by the
 * backend itself. Not for statistics (D3D12's layout differs). */
RHI_API void rhiCmdResolveQueries(RhiCommandList* cl, RhiQueryHeap heap, uint32_t first, uint32_t count,
                                  RhiBuffer dst, uint64_t offset);

/* ABI 0.34 (RHI-016): debug labels, for capture tools (RenderDoc, PIX,
 * Xcode); ignored where none is attached. Vulkan: VK_EXT_debug_utils, enabled
 * whenever the instance offers it. D3D12: PIX events (ANSI, readable by PIX
 * and RenderDoc without WinPixEventRuntime). Metal: debug groups and
 * signposts. `color` (RGBA, 0 to 1) may be NULL; not every tool shows it.
 * Labels nest; a label begun inside a render pass ends inside it, one begun
 * outside ends outside, and a list is submitted with none open (validation
 * reports each). */
RHI_API void rhiCmdBeginLabel(RhiCommandList* cl, const char* name, const float color[4]);
RHI_API void rhiCmdEndLabel(RhiCommandList* cl);
RHI_API void rhiCmdInsertLabel(RhiCommandList* cl, const char* name, const float color[4]);

/* ABI 0.32 (RHI-015): regions, texture-to-texture copies and clears. All are
 * recorded outside a render pass, on any queue that can copy. */

/* A box of mip `mip`: layers [layer, layer + layer_count) of an array or a
 * cube (a cube's faces are layers 0-5), or, for an RHI_TEXTURE_3D texture
 * (whose only layer is 0), slices [z, z + depth). Offsets are texels, whole
 * blocks for a compressed format; a zero width, height or depth reaches the
 * edge from the offset, and a zero layer_count is one. z is 0 and depth 0 or
 * 1 for a texture that is not 3D. A NULL region is the whole of mip 0, layer
 * 0.
 * ABI 0.36: struct_size first (the struct can grow), and z, depth and
 * layer_count. In a buffer, a region's images (each slice or layer) are
 * row_pitch * rows apart, rows being the region's height in blocks; with
 * more than one layer, a layer's bytes must be a multiple of 512. */
typedef struct RhiTextureRegion {
    uint32_t struct_size;
    uint32_t mip, layer;
    uint32_t x, y;
    uint32_t width, height;
    uint32_t z, depth;
    uint32_t layer_count;
} RhiTextureRegion;

/* Copies one region (NULL: all of mip 0, layer 0) between a buffer and a
 * texture: the buffer holds the region's rows, `row_pitch` apart (a multiple
 * of 256), from its offset (a multiple of 512). The texture is in COPY_DST
 * (to it) or COPY_SRC (from it), or GENERAL or COMMON, at that subresource.
 * ABI 0.51 (DR-0027): once rhiCmdCopyBufferToTextureRegion and
 * rhiCmdCopyTextureRegionToBuffer; the whole-texture copies are gone. */
RHI_API void rhiCmdCopyBufferToTexture(RhiCommandList* cl, RhiTexture dst, const RhiTextureRegion* region,
                                       RhiBuffer src, uint64_t src_offset, uint32_t row_pitch);
RHI_API void rhiCmdCopyTextureToBuffer(RhiCommandList* cl, RhiBuffer dst, uint64_t dst_offset, uint32_t row_pitch,
                                       RhiTexture src, const RhiTextureRegion* region);
/* `src_region` of `src` into `dst` at `dst_at`'s mip, layer and offset (its
 * width, height, depth and layer count are ignored: the source's are used). The same format;
 * `dst` has COPY_DST usage; src in COPY_SRC and dst in COPY_DST (or GENERAL,
 * COMMON) at those subresources, which differ if the textures are the same. */
RHI_API void rhiCmdCopyTexture(RhiCommandList* cl, RhiTexture dst, const RhiTextureRegion* dst_at, RhiTexture src,
                               const RhiTextureRegion* src_region);
/* [offset, offset + size) of a COPY_DST buffer set to `value` in every
 * 32-bit word; offset and size multiples of 4. A copy-stage write. */
RHI_API void rhiCmdClearBuffer(RhiCommandList* cl, RhiBuffer buffer, uint64_t offset, uint64_t size, uint32_t value);
/* One whole subresource cleared, outside a render pass: a RENDER_TARGET
 * texture in COLOR_TARGET layout to `color` (an integer format takes the
 * values converted), a DEPTH_STENCIL one in DEPTH_TARGET layout to `depth`
 * and `stencil`. It is a write at the colour-output (or depth) stage, as a
 * pass that clears it would be. */
RHI_API void rhiCmdClearTexture(RhiCommandList* cl, RhiTexture texture, uint32_t mip, uint32_t layer,
                                const float color[4], float depth, uint8_t stencil);
/* ABI 0.45 (RHI-065): a rectangle of one of the current pass's attachments
 * cleared INSIDE the pass (a viewport's depth, a panel's background), in the
 * pass's pixels: x, y from the top-left, width and height (0: nothing). The
 * scissor and viewport do not apply; the bound pipeline and every other
 * state are as they were after it. `attachment` is a colour attachment's
 * index (0-7, a float, unorm or snorm format: integer ones are refused) set
 * to `color`, or RHI_ATTACHMENT_DEPTH_STENCIL: the depth attachment set to
 * `depth`, and its stencil, if it has one, to `stencil`. A colour-output (or
 * depth) write, as a draw's is. */
#define RHI_ATTACHMENT_DEPTH_STENCIL 8u
RHI_API void rhiCmdClearAttachment(RhiCommandList* cl, uint32_t attachment, uint32_t x, uint32_t y, uint32_t width,
                                   uint32_t height, const float color[4], float depth, uint8_t stencil);

/* ---- init helpers --------------------------------------------------------- */

/* C99: RhiBufferDesc d = RHI_INIT(RhiBufferDesc); then set fields. */
#define RHI_INIT(type) ((type){.struct_size = (uint32_t)sizeof(type)})
#define RHI_DEVICE_DESC_INIT ((RhiDeviceDesc){.struct_size = (uint32_t)sizeof(RhiDeviceDesc), .abi_version = RHI_ABI_VERSION})

#ifdef __cplusplus
}
#endif
#endif /* RHI_H */
