// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// vulkan_device.cpp — the Vulkan 1.3 backend (tier L), built in stages.
//
// Stage 1 (this file today): instance and device at the tier-2 floor, the
// bindless heap, queues with timeline semaphores and GPU-side cross-queue
// waits, buffers, compute pipelines from SPIR-V, command lists (barriers,
// dispatch, indirect dispatch, buffer copies), deferred retirement.
// Stage 2: textures (sampled, render-target and per-mip storage views in the
// heap), samplers, graphics pipelines with dynamic rendering, draws, texture
// copies and layout barriers. Stage 3: GPU-driven indexed draws with a
// GPU-written count, and timestamps. Presentation is librhi_present's (RHI-063).
//
// The bindless heap is exactly what Slang's SPIR-V expects (DR-0016):
//   descriptor set 1, binding 0: samplers, indexed by SamplerHandle.index
//   descriptor set 1, binding 2: VK_DESCRIPTOR_TYPE_MUTABLE_EXT, one slot per
//       resource index; a slot holds whatever its resource is (a storage
//       buffer, a sampled or a storage image), so handle.index IS the index.
// Root constants are push constants (16 words, word 0 the draw ID), followed
// by two words the backend owns for indirect draws (kIndirectWord). Set 0 is
// empty: Slang does not use it.
//
// Validation: RHI_VULKAN_VALIDATION=1 enables the Khronos layer, =gpu adds
// GPU-assisted and synchronization validation. Any warning or error aborts
// with the message (RHI-002: a warning is a failure).
#include "vulkan_device.h"

#include <vulkan/vulkan.h>

#if defined(_WIN32)
// Win32 handles: imported and exported memory and semaphores (RHI-039).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <vulkan/vulkan_win32.h>
#else
#include <unistd.h>  // dup and close: imported fds (RHI-039)
#endif


#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <tuple>
#include <vector>

#include "../common/fatal.h"
#include "../common/probes.h"
#include "../common/handle_pool.h"
#include "../common/pipeline_cache_blob.h"
#include "../common/indirect_sets.h"
#include "../common/layouts.h"
#include "../common/aliasing.h"
#include "../common/inject.h"
#include "../common/memory_blocks.h"
#include "../common/memory_pool.h"
#include "../common/shader_reflect.h"
#include "core/formats.h"

namespace rhi::core::detail {
namespace {
static VkCompareOp vkCompare(CompareOp c, VkCompareOp fallback);  // below, with the pipelines


constexpr uint32_t kMaxResourcesWanted = 1u << 20;
constexpr uint32_t kMaxSamplers = 2048;  // D3D12's limit, kept common
constexpr uint32_t kResourceBinding = 2, kSamplerBinding = 0, kHeapSet = 1;
// A Vulkan indirect draw cannot set push-constant word 0 per draw, as D3D12's
// command signature and Metal's indirect command buffer do. So words 16-17
// say where the draw records are, {heap index + 1, first word}, and
// rhi_drawId() (shaders/rhi/indirect.slang) reads its own record's drawId at
// DrawIndex. Both are 0 outside an indirect draw. 72 bytes of push constants;
// Vulkan guarantees 128.
constexpr uint32_t kIndirectWord = kRootConstantWords;
constexpr uint32_t kPushConstantBytes = kRootConstantBytes + 8;

Error err(ErrorCode c, Message m) { return Error{c, m}; }

// An environment variable, or "" (MSVC deprecates getenv).
std::string env(const char* name) {
#if defined(_MSC_VER)
    char* v = nullptr;
    size_t n = 0;
    if (_dupenv_s(&v, &n, name) || !v) return {};
    std::string s(v);
    std::free(v);
    return s;
#else
    const char* v = std::getenv(name);
    return v ? v : "";
#endif
}


// ---- validation messages: fatal -----------------------------------------------

VKAPI_ATTR VkBool32 VKAPI_CALL onVkMessage(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                          VkDebugUtilsMessageTypeFlagsEXT type,
                                          const VkDebugUtilsMessengerCallbackDataEXT* data, void*) {
    // Only the validator's findings about this program are fatal (type
    // VALIDATION). GENERAL messages are about the machine: the loader (a stale
    // Steam or OBS overlay registration on a real PC), the driver (Mesa
    // finding no /dev/dri in a container). Shown, not fatal.
    if (!(type & VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT)) {
        if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT)
            std::fprintf(stderr, "rhi vulkan (not fatal): %s\n", data->pMessage);
        return VK_FALSE;
    }
    // The validator describing its own configuration (GPU-assisted validation
    // reserving descriptors, forcing or dropping its checks): about the tool,
    // not this program. Shown, not fatal; every real finding still is.
    if (data->pMessage && std::strstr(data->pMessage, "Warning that validation is adjusting settings")) {
        std::fprintf(stderr, "rhi vulkan validation setup (not fatal): %s\n", data->pMessage);
        return VK_FALSE;
    }
    if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
        std::fprintf(stderr, "rhi vulkan validation %s: %s\n",
                     severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT ? "ERROR" : "WARNING", data->pMessage);
        std::fflush(stderr);
        rhi::detail::fatal();  // RHI-002: a warning is a failure, like Metal's assert mode
    }
    return VK_FALSE;
}

// ---- sync2 mapping --------------------------------------------------------------

VkPipelineStageFlags2 toVkStages(uint32_t s) {
    if (s == Stage_All) return VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkPipelineStageFlags2 m = 0;
    // RHI-015: fills and clears outside a pass are CLEAR in Vulkan; Stage_Copy is both.
    if (s & Stage_Copy) m |= VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT;
    if (s & Stage_Compute) m |= VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    if (s & Stage_Indirect) m |= VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
    if (s & Stage_Vertex) m |= VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT;
    if (s & Stage_Fragment) m |= VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    if (s & Stage_DepthStencil)
        m |= VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    if (s & Stage_ColorOutput) m |= VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    if (s & Stage_AccelBuild) m |= VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
    return m ? m : VK_PIPELINE_STAGE_2_NONE;
}

VkAccessFlags2 toVkAccess(uint32_t a) {
    VkAccessFlags2 m = 0;
    if (a & Access_ShaderRead) m |= VK_ACCESS_2_SHADER_READ_BIT;
    if (a & Access_ShaderWrite) m |= VK_ACCESS_2_SHADER_WRITE_BIT;
    if (a & Access_IndirectRead) m |= VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
    if (a & Access_CopyRead) m |= VK_ACCESS_2_TRANSFER_READ_BIT;
    if (a & Access_CopyWrite) m |= VK_ACCESS_2_TRANSFER_WRITE_BIT;
    if (a & Access_ColorWrite) m |= VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    if (a & Access_DepthRead) m |= VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
    if (a & Access_DepthWrite) m |= VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    if (a & Access_HostRead) m |= VK_ACCESS_2_HOST_READ_BIT;
    if (a & Access_AccelRead) m |= VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR;   // RHI-022
    if (a & Access_AccelWrite) m |= VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    return m;
}

// ---- formats and layouts (stage 2) ---------------------------------------------------

VkFormat toVk(Format f) {
    switch (f) {
        case Format::RGBA8Unorm: return VK_FORMAT_R8G8B8A8_UNORM;
        case Format::RGBA8Srgb: return VK_FORMAT_R8G8B8A8_SRGB;
        case Format::BGRA8Unorm: return VK_FORMAT_B8G8R8A8_UNORM;
        case Format::BGRA8Srgb: return VK_FORMAT_B8G8R8A8_SRGB;
        case Format::RGBA16Float: return VK_FORMAT_R16G16B16A16_SFLOAT;
        case Format::RGBA32Float: return VK_FORMAT_R32G32B32A32_SFLOAT;
        case Format::R32Uint: return VK_FORMAT_R32_UINT;
        case Format::R32Float: return VK_FORMAT_R32_SFLOAT;
        case Format::RG32Uint: return VK_FORMAT_R32G32_UINT;
        case Format::D32Float: return VK_FORMAT_D32_SFLOAT;
        case Format::BC7Unorm: return VK_FORMAT_BC7_UNORM_BLOCK;
        case Format::BC7Srgb: return VK_FORMAT_BC7_SRGB_BLOCK;
        case Format::BC1Unorm: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
        case Format::BC1Srgb: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
        case Format::BC2Unorm: return VK_FORMAT_BC2_UNORM_BLOCK;
        case Format::BC2Srgb: return VK_FORMAT_BC2_SRGB_BLOCK;
        case Format::BC3Unorm: return VK_FORMAT_BC3_UNORM_BLOCK;
        case Format::BC3Srgb: return VK_FORMAT_BC3_SRGB_BLOCK;
        case Format::BC4Unorm: return VK_FORMAT_BC4_UNORM_BLOCK;
        case Format::BC4Snorm: return VK_FORMAT_BC4_SNORM_BLOCK;
        case Format::BC5Unorm: return VK_FORMAT_BC5_UNORM_BLOCK;
        case Format::BC5Snorm: return VK_FORMAT_BC5_SNORM_BLOCK;
        case Format::R8Unorm: return VK_FORMAT_R8_UNORM;
        case Format::RG8Unorm: return VK_FORMAT_R8G8_UNORM;
        case Format::R16Float: return VK_FORMAT_R16_SFLOAT;
        case Format::RG16Float: return VK_FORMAT_R16G16_SFLOAT;
        case Format::D24UnormS8Uint: return VK_FORMAT_D24_UNORM_S8_UINT;
        case Format::D32FloatS8Uint: return VK_FORMAT_D32_SFLOAT_S8_UINT;
        case Format::R64Uint: return VK_FORMAT_R64_UINT;
        case Format::R8Uint: return VK_FORMAT_R8_UINT;
        case Format::R16Uint: return VK_FORMAT_R16_UINT;
        case Format::R16Unorm: return VK_FORMAT_R16_UNORM;
        case Format::RG16Unorm: return VK_FORMAT_R16G16_UNORM;
        case Format::RGBA16Unorm: return VK_FORMAT_R16G16B16A16_UNORM;
        case Format::RG32Float: return VK_FORMAT_R32G32_SFLOAT;
        case Format::RGB10A2Unorm: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        case Format::RG11B10Float: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
        case Format::D16Unorm: return VK_FORMAT_D16_UNORM;
        case Format::BC6HUfloat: return VK_FORMAT_BC6H_UFLOAT_BLOCK;
        case Format::BC6HSfloat: return VK_FORMAT_BC6H_SFLOAT_BLOCK;
        case Format::R8Snorm: return VK_FORMAT_R8_SNORM;
        case Format::RG8Snorm: return VK_FORMAT_R8G8_SNORM;
        case Format::RGBA8Snorm: return VK_FORMAT_R8G8B8A8_SNORM;
        case Format::R16Snorm: return VK_FORMAT_R16_SNORM;
        case Format::RG16Snorm: return VK_FORMAT_R16G16_SNORM;
        case Format::RGBA16Snorm: return VK_FORMAT_R16G16B16A16_SNORM;
        case Format::R8Sint: return VK_FORMAT_R8_SINT;
        case Format::RG8Uint: return VK_FORMAT_R8G8_UINT;
        case Format::RG8Sint: return VK_FORMAT_R8G8_SINT;
        case Format::RGBA8Uint: return VK_FORMAT_R8G8B8A8_UINT;
        case Format::RGBA8Sint: return VK_FORMAT_R8G8B8A8_SINT;
        case Format::R16Sint: return VK_FORMAT_R16_SINT;
        case Format::RG16Uint: return VK_FORMAT_R16G16_UINT;
        case Format::RG16Sint: return VK_FORMAT_R16G16_SINT;
        case Format::RGBA16Uint: return VK_FORMAT_R16G16B16A16_UINT;
        case Format::RGBA16Sint: return VK_FORMAT_R16G16B16A16_SINT;
        case Format::R32Sint: return VK_FORMAT_R32_SINT;
        case Format::RG32Sint: return VK_FORMAT_R32G32_SINT;
        case Format::RGBA32Uint: return VK_FORMAT_R32G32B32A32_UINT;
        case Format::RGBA32Sint: return VK_FORMAT_R32G32B32A32_SINT;
        case Format::Unknown: break;
    }
    return VK_FORMAT_UNDEFINED;
}

// Every aspect (barriers, attachments), or what a shader samples (depth only).
VkImageAspectFlags aspects(Format f) {
    const FormatInfo i = formatInfo(f);
    if (!(i.flags & FormatFlag_Depth)) return VK_IMAGE_ASPECT_COLOR_BIT;
    return VK_IMAGE_ASPECT_DEPTH_BIT | ((i.flags & FormatFlag_Stencil) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
}
VkImageAspectFlags sampledAspect(Format f) {
    return (formatInfo(f).flags & FormatFlag_Depth) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
}

// The layout convention (design-api §4.6f): the heap records ShaderRead for
// sampled views and General for per-mip storage views, so a caller must have
// transitioned a texture to that layout before a shader reads it.
// RHI-041: on drivers with VK_KHR_unified_image_layouts every layout but
// Undefined and Present is GENERAL, which they guarantee is as fast.
VkImageLayout toVk(Layout l, Format f, bool unified = false) {
    const bool depth = formatInfo(f).flags & FormatFlag_Depth;
    if (unified && l != Layout::Undefined && l != Layout::Present) return VK_IMAGE_LAYOUT_GENERAL;
    switch (l) {
        case Layout::Undefined: return VK_IMAGE_LAYOUT_UNDEFINED;
        case Layout::General: return VK_IMAGE_LAYOUT_GENERAL;
        case Layout::ShaderRead: return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        case Layout::ColorTarget: return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        case Layout::DepthTarget:
            return depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        case Layout::CopySrc: return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        case Layout::CopyDst: return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        case Layout::Present: return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        case Layout::Common: return VK_IMAGE_LAYOUT_GENERAL;  // copies and sampling, any queue
    }
    return VK_IMAGE_LAYOUT_UNDEFINED;
}

// RHI-039: a pipeline's specialisation constants, as Vulkan takes them. Ids a
// stage does not declare are ignored ("that map entry does not affect the
// behavior of the pipeline"), so one set serves every stage.
struct Specialization {
    std::vector<VkSpecializationMapEntry> map;
    std::vector<uint32_t> data;
    VkSpecializationInfo info{};
    explicit Specialization(std::span<const SpecConstant> s) {
        for (const SpecConstant& c : s) {
            map.push_back({c.id, uint32_t(data.size() * 4), 4});
            data.push_back(c.value);
        }
        info = {uint32_t(map.size()), map.data(), data.size() * 4, data.data()};
    }
    Specialization(const Specialization&) = delete;
    Specialization& operator=(const Specialization&) = delete;
    const VkSpecializationInfo* get() const { return map.empty() ? nullptr : &info; }
};

// ---- resources --------------------------------------------------------------------

enum class ResourceKind : uint8_t { None, Buffer, Texture, StorageView, BufferView, Accel, TextureView };

// RHI-033: a block of device memory, mapped once when the CPU can see it.
struct VkBlock {
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped = nullptr;
    uint64_t bytes = 0;  // RHI-039: flush and invalidate ranges stay inside it
};
using VkPool = common::BlockPool<VkBlock>;
// RHI-019a (DR-0025): a caller's block, and the memory type it was made of.
struct VkCallerBlock {
    VkBlock block;
    uint32_t type = UINT32_MAX;
};
using CallerBlockRef = common::CallerBlockRef<VkCallerBlock>;

// Where a resource's memory lives: a range of a pool's block, or (when the
// driver asks for it) a dedicated allocation of its own.
struct Memory {
    VkPool* pool = nullptr;
    VkPool::Allocation range;
    VkDeviceMemory dedicated = VK_NULL_HANDLE;
    uint64_t dedicatedBytes = 0;
    MemoryKind kind = MemoryKind::DeviceLocal;
    // RHI-019a: placed by the caller in its block, which this keeps alive.
    CallerBlockRef caller{};
    uint64_t callerOffset = 0;
    common::Placement placement{};  // RHI-019b: where in it
    VkDeviceMemory block() const {
        return caller ? caller->native.block.memory : dedicated ? dedicated : range.native->memory;
    }
    uint64_t offset() const { return caller ? callerOffset : dedicated ? 0 : range.offset; }
    uint64_t bytes() const { return dedicated ? dedicatedBytes : range.size; }  // the placement
    uint64_t blockBytes() const {
        return caller ? caller->native.block.bytes : dedicated ? dedicatedBytes : range.native->bytes;
    }
};

struct Resource {
    ResourceKind kind = ResourceKind::None;
    VkBuffer buffer = VK_NULL_HANDLE;
    Memory memory;
    void* mapped = nullptr;
    uint64_t size = 0;
    VkDeviceAddress address = 0;  // RHI-034: for shaders that follow pointers
    uint64_t placed = 0;          // RHI-040: buffers the RHI allocated: their placement
    // Textures (stage 2).
    VkImage image = VK_NULL_HANDLE;
    VkImageView sampledView = VK_NULL_HANDLE;  // every mip and layer; in the heap
    VkImageView targetView = VK_NULL_HANDLE;   // mip 0, layer 0: render passes
    Format format = Format::Unknown;
    uint32_t width = 0, height = 0, mips = 0, layers = 0;
    std::vector<RawHandle> storage;            // per-mip storage slots (RHI-005)
    std::vector<VkImageView> storageViews;
    bool external = false;                     // RHI-063: an imported image: its views are ours, it is not
    bool exportable = false;                   // RHI-039: dedicated memory with an export handle type
    uint32_t depth = 1;                        // ABI 0.36: a 3D texture's depth (1 otherwise)
    Layout home = Layout::ShaderRead;          // RHI-041: between command lists
    ViewParent viewParent{};                   // RHI-064: textures, what views of them may be
    // RHI-022 (kind Accel): the structure, over `buffer`; a TLAS also has a
    // small host-visible buffer holding its device address, which is what its
    // heap slot shows (Slang reaches a TLAS on Vulkan from its address).
    VkAccelerationStructureKHR accel = VK_NULL_HANDLE;
    VkBuffer holder = VK_NULL_HANDLE;
    Memory holderMemory;
};

// RHI-022: one acceleration-structure build's geometry, primitive counts and
// ranges, as Vulkan takes them.
struct AccelGeometry {
    std::vector<VkAccelerationStructureGeometryKHR> geoms;
    std::vector<uint32_t> counts;
    std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges;
    VkAccelerationStructureBuildGeometryInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
};

// RHI-018: a VkPipelineCache. Vulkan's caches are internally synchronized,
// so pipelines can be created through one from many threads at once.
class VulkanPipelineCache final : public PipelineCache {
public:
    VulkanPipelineCache(VkDevice d, VkPipelineCache c, bool loaded) : device(d), cache(c) { m_loaded = loaded; }
    ~VulkanPipelineCache() override { vkDestroyPipelineCache(device, cache, nullptr); }
    VkDevice device;
    VkPipelineCache cache;
};
inline VkPipelineCache vkCache(PipelineCache* c) { return c ? static_cast<VulkanPipelineCache*>(c)->cache : VK_NULL_HANDLE; }

// What a command list needs to know about a texture, copied under the lock.
struct TextureInfo {
    VkImage image = VK_NULL_HANDLE;
    VkImageView targetView = VK_NULL_HANDLE;
    Format format = Format::Unknown;
    uint32_t width = 0, height = 0, mips = 0, layers = 0;
    Layout home = Layout::ShaderRead;  // RHI-041
    uint32_t depth = 1;                // ABI 0.36: a 3D texture's depth
};

struct Pipeline {
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPipelineBindPoint bindPoint = VK_PIPELINE_BIND_POINT_COMPUTE;
};

// A Vulkan object whose handle is dead but which the GPU may still use.
struct Grave {
    VkBuffer buffer = VK_NULL_HANDLE;
    Memory memory;
    VkPipeline pipeline = VK_NULL_HANDLE;
    QueueValues after{};
    VkImage image = VK_NULL_HANDLE;
    std::vector<VkImageView> views;
    VkSampler sampler = VK_NULL_HANDLE;
    VkQueryPool queryPool = VK_NULL_HANDLE;
    // RHI-042: freed only after the lists recording at the destroy ended
    // (then `after` is taken again, covering their submissions).
    uint64_t stamp = 0;
    bool armed = false;
    VkAccelerationStructureKHR accel = VK_NULL_HANDLE;  // RHI-022: destroyed before its buffer
    VkBuffer holder = VK_NULL_HANDLE;
    Memory holderMemory;
};

// A timestamp heap: a query pool, or none on a device without timestamps
// (writes record nothing, reads give zeros: design-api §4.6e).
struct TimestampPool {
    VkQueryPool pool = VK_NULL_HANDLE;
    uint32_t count = 0;
};

// RHI-020: an occlusion or pipeline-statistics query pool.
struct QueryPool {
    VkQueryPool pool = VK_NULL_HANDLE;
    uint32_t count = 0;
    QueryType type = QueryType::Occlusion;
};

// A queue the library's QueueType maps to; several types may share one
// VkQueue when the GPU has fewer queues (lavapipe has one), hence the lock.
struct VkQueueSlot {
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    std::mutex* lock = nullptr;
};

class VulkanDevice;

class VulkanCommandList final : public CommandList {
public:
    VulkanCommandList(VulkanDevice& dev, uint32_t family);
    ~VulkanCommandList() override;

    // RHI-058: false when the native pool or command buffers were refused;
    // such a list is never handed out.
    bool valid() const { return m_pool && m_cb && m_resetCb; }
    // False when resetting or beginning was refused: the list goes back to
    // the pool and beginCommandList returns null.
    bool begin(QueueType queue);
    // Ends recording and appends the command buffers to submit, in order:
    // first the layout fix-ups this list needs (RHI-035; device lock held).
    // False when ending was refused (out of memory): nothing to submit.
    bool finish(std::vector<VkCommandBufferSubmitInfo>& out);
    // RHI-041: new textures from Undefined to their homes (an internal list).
    void initialise(std::span<const TextureHandle> textures);
    common::ListLayouts& layouts() { return m_layouts; }
    QueueType queue() const { return m_queue; }
    uint32_t family() const { return m_family; }
    QueueValues retireAfter{};

    void barrier(std::span<const Barrier> barriers) override;
    void transition(std::span<const Transition> transitions) override;
    void setPipeline(PipelineHandle pipeline) override;
    void setRootConstants(uint32_t firstWord, std::span<const uint32_t> words) override;
    void setStencilReference(uint32_t reference) override {  // RHI-011: dynamic state in every pipeline
        vkCmdSetStencilReference(m_cb, VK_STENCIL_FACE_FRONT_AND_BACK, reference & 0xFF);
    }
    void dispatch(uint32_t x, uint32_t y, uint32_t z) override;
    void dispatchIndirect(BufferHandle args, uint64_t offset) override;
    void beginRendering(const RenderingDesc& desc) override;
    void endRendering() override;
    void drawInstanced(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance,
                       uint32_t drawId) override;
    // RHI-012
    void drawIndexed(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset,
                     uint32_t firstInstance, uint32_t drawId) override;
    void drawIndirect(BufferHandle args, uint64_t argsOffset, uint32_t drawCount) override;
    void drawIndexedIndirect(BufferHandle args, uint64_t argsOffset, uint32_t drawCount) override;
    void setViewport(const Viewport& v) override {
        // y up, as beginRendering's: a negative height from the bottom edge.
        const VkViewport vp{v.x, v.y + v.height, v.width, -v.height, v.minDepth, v.maxDepth};
        vkCmdSetViewport(m_cb, 0, 1, &vp);
    }
    void setScissor(uint32_t x, uint32_t y, uint32_t w, uint32_t h) override {
        const VkRect2D r{{int32_t(x), int32_t(y)}, {w, h}};
        vkCmdSetScissor(m_cb, 0, 1, &r);
    }
    void setBlendConstants(const float rgba[4]) override { vkCmdSetBlendConstants(m_cb, rgba); }
    void setIndexBuffer(BufferHandle b, uint64_t offset, IndexType t) override {
        m_index = b;
        m_indexOffset = offset;
        m_indexType = t;
    }
    bool bindIndexBuffer();  // the list's, before an indexed draw (the count call binds its own)
    void directDrawRoot(uint32_t drawId);
    BufferHandle m_index{};
    uint64_t m_indexOffset = 0;
    IndexType m_indexType = IndexType::Uint32;
    void drawIndexedIndirectCount(BufferHandle indexBuffer, BufferHandle args, uint64_t argsOffset, BufferHandle count,
                                  uint64_t countOffset, uint32_t maxDraws) override;
    void drawMeshTasks(uint32_t x, uint32_t y, uint32_t z, uint32_t drawId) override;
    // ABI 0.35: a prepared Draw set; no count buffer: maxDraws records.
    void drawIndirectCount(BufferHandle args, uint64_t argsOffset, BufferHandle count, uint64_t countOffset,
                           uint32_t maxDraws);
    void drawMeshTasksIndirectCount(BufferHandle args, uint64_t argsOffset, BufferHandle count, uint64_t countOffset,
                                    uint32_t maxDraws) override;
    // RHI-038: nothing to translate here; execute is the count draw.
    IndirectSet prepareIndirect(const IndirectDesc& d) override { return m_sets.add(d); }
    void executeIndirect(IndirectSet s) override {
        const IndirectDesc* d = m_sets.find(s);
        if (!d) return;
        setPipeline(d->pipeline);
        if (d->kind == IndirectKind::DrawMesh)
            drawMeshTasksIndirectCount(d->args, d->argsOffset, d->count, d->countOffset, d->maxDraws);
        else if (d->kind == IndirectKind::Draw)  // ABI 0.35: non-indexed, the count optional
            drawIndirectCount(d->args, d->argsOffset, d->count, d->countOffset, d->maxDraws);
        else
            drawIndexedIndirectCount(d->indexBuffer, d->args, d->argsOffset, d->count, d->countOffset, d->maxDraws);
    }
    void copyBuffer(BufferHandle dst, uint64_t dstOffset, BufferHandle src, uint64_t srcOffset,
                    uint64_t size) override;
    void copyBufferToTexture(TextureHandle dst, const TextureRegion& region, BufferHandle src, uint64_t srcOffset,
                             uint32_t rowPitch) override;
    void copyTextureToBuffer(BufferHandle dst, uint64_t dstOffset, uint32_t rowPitch, TextureHandle src,
                             const TextureRegion& region) override;
    void copyTexture(TextureHandle dst, const TextureRegion& dstAt, TextureHandle src,
                     const TextureRegion& srcRegion) override;
    void clearBuffer(BufferHandle buffer, uint64_t offset, uint64_t size, uint32_t value) override;
    void clearAttachment(uint32_t attachment, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                         const float color[4], float depth, uint8_t stencil) override;
    Format m_passFormats[9]{};  // RHI-065: the open pass's colours, then depth (Unknown: none)
    uint32_t m_passWidth = 0, m_passHeight = 0;
    void clearTexture(TextureHandle texture, uint32_t mip, uint32_t layer, const float color[4], float depth,
                      uint8_t stencil) override;
    void writeTimestamp(TimestampHeapHandle heap, uint32_t index) override;
    void buildAccelStruct(const AccelBuildDesc& d) override;  // RHI-022
    void beginQuery(QueryHeapHandle heap, uint32_t index) override;
    void endQuery(QueryHeapHandle heap, uint32_t index) override;
    void resolveQueries(QueryHeapHandle heap, uint32_t first, uint32_t count, BufferHandle dst,
                        uint64_t offset) override;
    void beginLabel(const char* name, const float* color) override;
    void endLabel() override;
    void insertLabel(const char* name, const float* color) override;

private:
    VulkanDevice& m_dev;
    uint32_t m_family;
    VkCommandPool m_pool = VK_NULL_HANDLE;
    VkCommandBuffer m_cb = VK_NULL_HANDLE;
    // Recorded at finish and submitted just ahead of m_cb: the resets of the
    // timestamp slots this list writes (a reset may not happen inside a pass).
    VkCommandBuffer m_resetCb = VK_NULL_HANDLE;
    std::vector<std::pair<VkQueryPool, uint32_t>> m_resets;
    common::ListLayouts m_layouts;
    // RHI-025: the barriers being built, kept with the list so recording
    // allocates nothing once they have grown (a vector per call was one heap
    // allocation per barrier, perf_cpu). Cleared, never shrunk.
    std::vector<VkMemoryBarrier2> m_memoryScratch;
    std::vector<VkBufferMemoryBarrier2> m_bufferScratch;
    std::vector<VkImageMemoryBarrier2> m_imageScratch;
    // RHI-022: kept until the list is reused (buildAccelStruct). Pointers, not
    // a deque: a deque may allocate while empty (MSVC's did, and the perf
    // gate caught it as allocations in submit); an empty vector never does.
    std::vector<std::unique_ptr<AccelGeometry>> m_accelBuilds;
    // One image barrier per run of subresources, from each run's old layout.
    // The API's stages and access classes as Vulkan's, with this queue's
    // adjustments (`dst`: the blocked side).
    std::pair<VkPipelineStageFlags2, VkAccessFlags2> vkSync(uint32_t stages, uint32_t access, bool dst) const;
    // RHI-025: a barrier's four masks, translated, for the last pair of
    // sides seen. Programs repeat their barriers, and the translation (four
    // calls of bit tests) was most of a barrier's cost in perf_cpu. Valid for
    // the list's life: it depends only on the list's queue and the device.
    struct SyncPair {
        bool valid = false;  // nothing translated yet (no sentinel: every value is a legal barrier)
        uint32_t srcStages = 0, srcAccess = 0, dstStages = 0, dstAccess = 0;
        VkPipelineStageFlags2 src = 0, dst = 0;
        VkAccessFlags2 sa = 0, da = 0;
    };
    SyncPair m_lastSync;
    const SyncPair& syncPair(const Barrier& b) {
        SyncPair& c = m_lastSync;
        if (!c.valid || c.srcStages != b.srcStages || c.srcAccess != b.srcAccess || c.dstStages != b.dstStages ||
            c.dstAccess != b.dstAccess) {
            c.valid = true;
            c.srcStages = b.srcStages, c.srcAccess = b.srcAccess, c.dstStages = b.dstStages, c.dstAccess = b.dstAccess;
            std::tie(c.src, c.sa) = vkSync(b.srcStages, b.srcAccess, false);
            std::tie(c.dst, c.da) = vkSync(b.dstStages, b.dstAccess, true);
        }
        return c;
    }
    void imageBarriers(const TextureInfo& t, std::span<const common::LayoutRun> runs, std::optional<Layout> to,
                       uint32_t srcStages, uint32_t dstStages, uint32_t srcAccess, uint32_t dstAccess,
                       std::vector<VkImageMemoryBarrier2>& out);
    QueueType m_queue = QueueType::Graphics;
    bool m_inPass = false;          // a vkCmdBeginRendering is open
    common::IndirectSets<IndirectDesc> m_sets;  // RHI-038: prepared, drawn at execute
    bool m_indirectWords = false;   // words 16-17 are non-zero
public:
    uint64_t epoch = 0;  // RHI-042: its place among recording lists (device's lock)
};

class VulkanDevice final : public Device {
public:
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorSet heapSet = VK_NULL_HANDLE;

    static Result<std::unique_ptr<Device>> create(const BackendOptions& options) {
        auto dev = std::unique_ptr<VulkanDevice>(new VulkanDevice(options));
        if (auto e = dev->init()) return std::unexpected(*e);
        return std::unique_ptr<Device>(std::move(dev));
    }

    ~VulkanDevice() override {
        if (!device) {
            destroyInstance();
            return;
        }
        waitIdle();
        m_lists.clear();
        {
            // The GPU is idle: every grave can go now.
            std::unique_lock lock(m_mutex);
            for (Grave& g : m_graves) bury(g);
            m_graves.clear();
        }
        for (VkSemaphore s : m_timelines)
            if (s) vkDestroySemaphore(device, s, nullptr);
        if (m_heapPool) vkDestroyDescriptorPool(device, m_heapPool, nullptr);
        if (layout) vkDestroyPipelineLayout(device, layout, nullptr);
        for (VkDescriptorSetLayout l : m_setLayouts)
            if (l) vkDestroyDescriptorSetLayout(device, l, nullptr);
        m_resources.clearPayloads();  // RHI-058: caller blocks they hold, before the device goes
        m_blocks.clearPayloads();
        m_pools.clear();  // every block back to the driver (RHI-033)
        vkDestroyDevice(device, nullptr);
        destroyInstance();
    }

    Backend backend() const override { return Backend::Vulkan; }
    const Capabilities& capabilities() const override { return m_caps; }

    // ---- buffers --------------------------------------------------------------

    Result<BufferHandle> createBuffer(const BufferDesc& d) override {
        if (d.size == 0) return std::unexpected(err(ErrorCode::InvalidArgument, "buffer size is zero"));
        if (Message p = shaderRangeProblem(d, m_caps.maxStorageBufferRange))
            return std::unexpected(err(ErrorCode::InvalidArgument, p));
        if (!d.block.valid() && placedOnly()) return std::unexpected(err(ErrorCode::InvalidArgument, kPlacedOnly));
        if (d.block.valid() && d.exportable)
            return std::unexpected(err(ErrorCode::InvalidArgument, "placement: an exportable buffer has its own allocation"));
        VkBufferCreateInfo bci = bufferInfo(d.size);
        return makeBuffer(d, bci, nullptr);
    }
    VkBufferCreateInfo bufferInfo(uint64_t size) const {
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = size;
        // Every use the API allows, so a buffer never lacks one Vulkan wants;
        // validation checks the API's usage flags itself.
        share(bci.sharingMode, bci.queueFamilyIndexCount, bci.pQueueFamilyIndices);
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                    VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                    VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        // RHI-022: build inputs and scratch, where ray queries are on.
        if (m_rayQuery) bci.usage |= VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
        return bci;
    }

    // createBuffer's tail, shared with imports (RHI-039): `import` is the
    // memory to bind, or null for the RHI's own (exportable when asked).
    Result<BufferHandle> makeBuffer(const BufferDesc& d, VkBufferCreateInfo& bci, const ExternalHandle* import) {
        const bool external = d.exportable || import;
        if (external && !m_caps.has(Feature::ExternalMemory))
            return std::unexpected(err(ErrorCode::MissingCapability, "no external memory on this device"));
        if (d.exportable && d.memory != MemoryKind::DeviceLocal)
            return std::unexpected(err(ErrorCode::InvalidArgument, "an exportable buffer must be DeviceLocal"));
        VkExternalMemoryBufferCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
        ext.handleTypes = m_memoryHandleType;
        if (external) bci.pNext = &ext;
        VkBuffer buffer;
        if (common::injectFailure("buffer.native") || vkCreateBuffer(device, &bci, nullptr, &buffer) != VK_SUCCESS)
            return std::unexpected(err(ErrorCode::OutOfMemory, "vkCreateBuffer failed"));
        auto mem = external     ? allocateExternal(buffer, import)
                   : d.block.valid() ? placeIn(d.block, d.blockOffset, buffer, VK_NULL_HANDLE, d.memory, 0)
                                     : allocateFor(buffer, VK_NULL_HANDLE, d.memory);
        if (!mem) {
            vkDestroyBuffer(device, buffer, nullptr);
            return std::unexpected(mem.error());
        }
        // RHI-058: a refused bind unwinds; pooled, dedicated, imported or the
        // caller's memory each go back their own way (release()).
        if (vkBindBufferMemory(device, buffer, mem->block(), mem->offset()) != VK_SUCCESS) {
            vkDestroyBuffer(device, buffer, nullptr);
            release(*mem);
            return std::unexpected(err(ErrorCode::OutOfMemory, "vkBindBufferMemory failed"));
        }
        void* mapped = mappedAt(*mem);
        if (d.debugName) name(VK_OBJECT_TYPE_BUFFER, uint64_t(buffer), d.debugName);

        std::unique_lock lock(m_mutex);
        VkBufferDeviceAddressInfo bai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        bai.buffer = buffer;
        const VkDeviceAddress address = vkGetBufferDeviceAddress(device, &bai);
        Resource res{ResourceKind::Buffer, buffer, *mem, mapped, d.size, address};
        res.exportable = d.exportable;
        const bool counted = !import && !mem->caller;  // RHI-040: what librhi placed
        res.placed = counted ? mem->bytes() : 0;
        RawHandle h = m_resources.acquire(std::move(res));
        if (h.index == kInvalidIndex) {
            pushGrave({buffer, *mem, VK_NULL_HANDLE, {}});
            return std::unexpected(err(ErrorCode::OutOfDescriptors, "resource heap full"));
        }
        if (counted) m_alignmentLoss[size_t(d.memory)] += mem->bytes() - d.size;
        // The heap slot: this buffer as a storage buffer, as much of it as one
        // descriptor may cover (maxStorageBufferRange; 128 MB guaranteed).
        VkDescriptorBufferInfo info{buffer, 0, std::min<uint64_t>(d.size, m_caps.maxStorageBufferRange)};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = heapSet;
        w.dstBinding = kResourceBinding;
        w.dstArrayElement = h.index;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w.pBufferInfo = &info;
        vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
        return typed<BufferHandle>(h);
    }

    void destroy(BufferHandle h) override {
        std::unique_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(h));
        if (r && r->kind == ResourceKind::BufferView) {  // a heap slot over its buffer's memory: nothing to free
            m_resources.release(raw(h), m_submitted, m_epochs.stamp());
            return;
        }
        if (!r || r->kind != ResourceKind::Buffer) return;
        if (r->placed) m_alignmentLoss[size_t(r->memory.kind)] -= r->placed - r->size;
        pushGrave({r->buffer, r->memory, VK_NULL_HANDLE, m_submitted});
        m_resources.release(raw(h), m_submitted, m_epochs.stamp());
    }

    // RHI-034: a second heap slot over part of a buffer.
    Result<BufferHandle> createBufferView(BufferHandle b, uint64_t offset, uint64_t size) override {
        std::unique_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(b));
        if (!r || r->kind != ResourceKind::Buffer)
            return std::unexpected(err(ErrorCode::StaleHandle, "createBufferView: not a live buffer"));
        if (Message p = bufferViewProblem(r->size, offset, size, m_caps.maxStorageBufferRange))
            return std::unexpected(err(ErrorCode::InvalidArgument, p));
        Resource v{};
        v.kind = ResourceKind::BufferView;
        v.buffer = r->buffer;
        v.size = size;
        v.address = r->address + offset;
        const VkBuffer parent = r->buffer;
        RawHandle h = m_resources.acquire(std::move(v));
        if (h.index == kInvalidIndex) return std::unexpected(err(ErrorCode::OutOfDescriptors, "resource heap full"));
        VkDescriptorBufferInfo info{parent, offset, size};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = heapSet;
        w.dstBinding = kResourceBinding;
        w.dstArrayElement = h.index;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w.pBufferInfo = &info;
        vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
        return typed<BufferHandle>(h);
    }

    uint64_t bufferPlacementBytes(BufferHandle h) override {  // RHI-040
        std::shared_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(h));
        return r && r->kind == ResourceKind::Buffer ? r->placed : 0;
    }
    uint64_t bufferShaderRange(BufferHandle h) override {
        // RHI-043: a device-level lookup (not inside a list, so no epoch):
        // reclamation, which needs this lock exclusively, cannot clear the
        // payload while it is read.
        std::shared_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(h));
        if (!r || (r->kind != ResourceKind::Buffer && r->kind != ResourceKind::BufferView)) return 0;
        return r->kind == ResourceKind::BufferView ? r->size : std::min(r->size, m_caps.maxStorageBufferRange);
    }

    uint64_t bufferAddress(BufferHandle h) override {
        // RHI-043: a device-level lookup (not inside a list, so no epoch):
        // reclamation, which needs this lock exclusively, cannot clear the
        // payload while it is read.
        std::shared_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(h));
        return r && (r->kind == ResourceKind::Buffer || r->kind == ResourceKind::BufferView) ? r->address : 0;
    }

    void* mappedPointer(BufferHandle h) override {
        // RHI-043: a device-level lookup (not inside a list, so no epoch):
        // reclamation, which needs this lock exclusively, cannot clear the
        // payload while it is read.
        std::shared_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(h));
        return r && r->kind == ResourceKind::Buffer ? r->mapped : nullptr;
    }

    VkBuffer buffer(BufferHandle h) {
        const Resource* r = m_resources.get(raw(h));
        return r && r->kind == ResourceKind::Buffer ? r->buffer : VK_NULL_HANDLE;
    }
    uint64_t bufferSize(BufferHandle h) {  // RHI-059: for the copies' range rules
        const Resource* r = m_resources.get(raw(h));
        return r && r->kind == ResourceKind::Buffer ? r->size : 0;
    }

    // ---- pipeline caches (RHI-018) -------------------------------------------------
    // The identity a blob must carry: Vulkan's own cache UUID with the vendor,
    // device and driver, so a blob from another driver never reaches the driver.
    common::CacheIdentity cacheIdentity() const {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(gpu, &p);
        return common::CacheIdentityBuilder()
            .add(p.pipelineCacheUUID, VK_UUID_SIZE)
            .value(p.vendorID)
            .value(p.deviceID)
            .value(p.driverVersion)
            .done();
    }
    Result<std::unique_ptr<PipelineCache>> createPipelineCache(std::span<const std::byte> blob) override {
        const auto payload = blob.empty() ? std::nullopt : common::unwrapCache(Backend::Vulkan, cacheIdentity(), blob);
        VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        if (payload) {
            ci.initialDataSize = payload->size();
            ci.pInitialData = payload->data();
        }
        VkPipelineCache c;
        if (vkCreatePipelineCache(device, &ci, nullptr, &c) != VK_SUCCESS) {
            // The driver refused the payload despite the envelope: start empty.
            ci.initialDataSize = 0;
            ci.pInitialData = nullptr;
            if (vkCreatePipelineCache(device, &ci, nullptr, &c) != VK_SUCCESS)
                return std::unexpected(err(ErrorCode::OutOfMemory, "vkCreatePipelineCache failed"));
            return std::unique_ptr<PipelineCache>(new VulkanPipelineCache(device, c, false));
        }
        return std::unique_ptr<PipelineCache>(new VulkanPipelineCache(device, c, payload.has_value()));
    }
    Result<std::vector<std::byte>> pipelineCacheData(PipelineCache& cache) override {
        const VkPipelineCache c = static_cast<VulkanPipelineCache&>(cache).cache;
        size_t n = 0;
        if (vkGetPipelineCacheData(device, c, &n, nullptr) != VK_SUCCESS)
            return std::unexpected(err(ErrorCode::OutOfMemory, "vkGetPipelineCacheData failed"));
        std::vector<std::byte> payload(n);
        if (n && vkGetPipelineCacheData(device, c, &n, payload.data()) != VK_SUCCESS)
            return std::unexpected(err(ErrorCode::OutOfMemory, "vkGetPipelineCacheData failed"));
        payload.resize(n);
        return common::wrapCache(Backend::Vulkan, cacheIdentity(), payload);
    }

    // ---- acceleration structures (RHI-022) ---------------------------------------
    // Instance records are VkAccelerationStructureInstanceKHR (64 bytes, the
    // transform row-major 3x4); a record names its BLAS by device address.

    VkAccelerationStructureKHR accel(AccelStructHandle h) {
        const Resource* r = m_resources.get(raw(h));
        return r && r->kind == ResourceKind::Accel ? r->accel : VK_NULL_HANDLE;
    }
    // A build's geometry, its primitive counts and ranges, from `in`; an
    // error message for an input outside its buffers.
    Message accelGeometry(const AccelBuildInputs& in, AccelGeometry& g) {
        auto inside = [&](BufferHandle b, uint64_t offset, uint64_t bytes, VkDeviceAddress& at) {
            const Resource* r = m_resources.get(raw(b));
            if (!r || r->kind != ResourceKind::Buffer || offset > r->size || r->size - offset < bytes) return false;
            at = r->address + offset;
            return true;
        };
        if (in.type == AccelType::Bottom) {
            if (in.geometries.empty()) return "a bottom-level structure needs geometries";
            for (const AccelTriangles& t : in.geometries) {
                VkAccelerationStructureGeometryKHR geo{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
                geo.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
                geo.flags = t.opaque ? VK_GEOMETRY_OPAQUE_BIT_KHR : 0;
                auto& tri = geo.geometry.triangles;
                tri.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
                tri.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
                tri.vertexStride = t.vertexStride;
                tri.maxVertex = t.vertexCount ? t.vertexCount - 1 : 0;
                if (t.vertexStride < 12 ||
                    !inside(t.vertices, t.vertexOffset, t.vertexCount ? uint64_t(t.vertexCount - 1) * t.vertexStride + 12 : 0,
                            tri.vertexData.deviceAddress))
                    return "a geometry's vertices are not inside a live buffer (stride at least 12)";
                uint32_t triangles = t.vertexCount / 3;
                tri.indexType = VK_INDEX_TYPE_NONE_KHR;
                if (t.indices.valid()) {
                    tri.indexType = t.index16 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
                    if (!inside(t.indices, t.indexOffset, uint64_t(t.indexCount) * (t.index16 ? 2 : 4),
                                tri.indexData.deviceAddress))
                        return "a geometry's indices are not inside a live buffer";
                    triangles = t.indexCount / 3;
                }
                g.geoms.push_back(geo);
                g.counts.push_back(triangles);
                g.ranges.push_back({triangles, 0, 0, 0});
            }
            g.info.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        } else {
            VkAccelerationStructureGeometryKHR geo{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
            geo.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
            auto& inst = geo.geometry.instances;
            inst.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
            inst.arrayOfPointers = VK_FALSE;
            if (!inside(in.instances, in.instanceOffset, uint64_t(in.instanceCount) * sizeof(VkAccelerationStructureInstanceKHR),
                        inst.data.deviceAddress))
                return "the instance records are not inside a live buffer";
            g.geoms.push_back(geo);
            g.counts.push_back(in.instanceCount);
            g.ranges.push_back({in.instanceCount, 0, 0, 0});
            g.info.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        }
        VkBuildAccelerationStructureFlagsKHR f = 0;
        if (in.flags & AccelBuild_PreferFastTrace) f |= VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        if (in.flags & AccelBuild_PreferFastBuild) f |= VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
        if (in.flags & AccelBuild_AllowUpdate) f |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
        if (in.flags & AccelBuild_AllowCompaction) f |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR;
        if ((f & VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR) && (f & VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR))
            f &= ~VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;  // Vulkan allows one; build wins, as on Metal
        g.info.flags = f;
        g.info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        g.info.geometryCount = uint32_t(g.geoms.size());
        g.info.pGeometries = g.geoms.data();
        return {};
    }

    Result<AccelSizes> accelStructSizes(const AccelBuildInputs& in) override {
        if (!m_rayQuery) return std::unexpected(err(ErrorCode::MissingCapability, "no ray queries on this device"));
        std::shared_lock lock(m_mutex);
        AccelGeometry g;
        if (Message why = accelGeometry(in, g)) return std::unexpected(err(ErrorCode::InvalidArgument, why));
        VkAccelerationStructureBuildSizesInfoKHR s{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
        m_accelSizes(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &g.info, g.counts.data(), &s);
        // The scratch is placed at the caller's offset, aligned to the device's
        // scratch alignment: room for that alignment is included.
        return AccelSizes{s.accelerationStructureSize, s.buildScratchSize + m_accelScratchAlign,
                          s.updateScratchSize + m_accelScratchAlign};
    }

    Result<AccelStructHandle> createAccelStruct(const AccelStructDesc& d) override {
        if (!m_rayQuery) return std::unexpected(err(ErrorCode::MissingCapability, "no ray queries on this device"));
        if (d.size == 0) return std::unexpected(err(ErrorCode::InvalidArgument, "an acceleration structure needs a size (accelStructSizes)"));
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = d.size;
        bci.usage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        share(bci.sharingMode, bci.queueFamilyIndexCount, bci.pQueueFamilyIndices);
        VkBuffer buffer;
        if (vkCreateBuffer(device, &bci, nullptr, &buffer) != VK_SUCCESS)
            return std::unexpected(err(ErrorCode::OutOfMemory, "vkCreateBuffer failed"));
        auto mem = allocateFor(buffer, VK_NULL_HANDLE, MemoryKind::DeviceLocal);
        if (!mem) {
            vkDestroyBuffer(device, buffer, nullptr);
            return std::unexpected(mem.error());
        }
        if (vkBindBufferMemory(device, buffer, mem->block(), mem->offset()) != VK_SUCCESS) {
            vkDestroyBuffer(device, buffer, nullptr);
            release(*mem);
            return std::unexpected(err(ErrorCode::OutOfMemory, "vkBindBufferMemory failed"));
        }
        VkAccelerationStructureCreateInfoKHR aci{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
        aci.buffer = buffer;
        aci.size = d.size;
        aci.type = d.type == AccelType::Top ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR
                                            : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        Grave undo{};
        undo.buffer = buffer;
        undo.memory = *mem;
        if (m_createAccel(device, &aci, nullptr, &undo.accel) != VK_SUCCESS) {
            bury(undo);
            return std::unexpected(err(ErrorCode::OutOfMemory, "vkCreateAccelerationStructureKHR failed"));
        }
        if (d.debugName) name(VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR, uint64_t(undo.accel), d.debugName);
        VkAccelerationStructureDeviceAddressInfoKHR ai{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
        ai.accelerationStructure = undo.accel;
        const VkDeviceAddress address = m_accelAddress(device, &ai);
        // A TLAS's heap slot: a storage buffer holding its address.
        if (d.type == AccelType::Top) {
            VkBufferCreateInfo hci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            hci.size = 16;
            hci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
            share(hci.sharingMode, hci.queueFamilyIndexCount, hci.pQueueFamilyIndices);
            if (vkCreateBuffer(device, &hci, nullptr, &undo.holder) != VK_SUCCESS) {
                bury(undo);
                return std::unexpected(err(ErrorCode::OutOfMemory, "vkCreateBuffer failed (the TLAS's address)"));
            }
            auto hm = allocateFor(undo.holder, VK_NULL_HANDLE, MemoryKind::Upload);
            if (!hm || vkBindBufferMemory(device, undo.holder, hm->block(), hm->offset()) != VK_SUCCESS) {
                if (hm) undo.holderMemory = *hm;
                bury(undo);
                return std::unexpected(err(ErrorCode::OutOfMemory, "no memory for the TLAS's address"));
            }
            undo.holderMemory = *hm;
            void* p = mappedAt(*hm);
            if (!p) {
                bury(undo);
                return std::unexpected(err(ErrorCode::OutOfMemory, "the TLAS's address buffer is not mapped"));
            }
            std::memcpy(p, &address, sizeof address);
            if (!m_caps.hostCoherent) {  // as mappedRange does: whole atoms
                VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
                range.memory = hm->block();
                range.offset = hm->offset() / m_atomSize * m_atomSize;
                const uint64_t last = (hm->offset() + sizeof address + m_atomSize - 1) / m_atomSize * m_atomSize;
                range.size = last >= hm->blockBytes() ? VK_WHOLE_SIZE : last - range.offset;
                vkFlushMappedMemoryRanges(device, 1, &range);
            }
        }
        std::unique_lock lock(m_mutex);
        Resource res{};
        res.kind = ResourceKind::Accel;
        res.buffer = buffer;
        res.memory = *mem;
        res.size = d.size;
        res.address = address;
        res.accel = undo.accel;
        res.holder = undo.holder;
        res.holderMemory = undo.holderMemory;
        RawHandle h = m_resources.acquire(std::move(res));
        if (h.index == kInvalidIndex) {
            pushGrave(std::move(undo));
            return std::unexpected(err(ErrorCode::OutOfDescriptors, "resource heap full"));
        }
        if (undo.holder) {
            VkDescriptorBufferInfo info{undo.holder, 0, 16};
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = heapSet;
            w.dstBinding = kResourceBinding;
            w.dstArrayElement = h.index;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            w.pBufferInfo = &info;
            vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
        }
        return typed<AccelStructHandle>(h);
    }
    void destroy(AccelStructHandle h) override {
        std::unique_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(h));
        if (!r || r->kind != ResourceKind::Accel) return;
        Grave g{};
        g.buffer = r->buffer;
        g.memory = r->memory;
        g.accel = r->accel;
        g.holder = r->holder;
        g.holderMemory = r->holderMemory;
        g.after = m_submitted;
        pushGrave(std::move(g));
        m_resources.release(raw(h), m_submitted, m_epochs.stamp());
    }
    uint64_t accelStructReference(AccelStructHandle h) const override {
        std::shared_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(h));
        return r && r->kind == ResourceKind::Accel ? r->address : 0;
    }
    uint32_t accelInstanceBytes() const override {
        return m_rayQuery ? uint32_t(sizeof(VkAccelerationStructureInstanceKHR)) : 0;
    }
    Result<void> writeAccelInstances(std::span<const AccelInstance> instances, void* dst) override {
        if (!m_rayQuery) return std::unexpected(err(ErrorCode::MissingCapability, "no ray queries on this device"));
        auto* out = static_cast<VkAccelerationStructureInstanceKHR*>(dst);
        for (size_t i = 0; i < instances.size(); ++i) {
            const AccelInstance& in = instances[i];
            const uint64_t ref = accelStructReference(in.blas);
            if (!ref) return std::unexpected(err(ErrorCode::StaleHandle, "an instance's blas is not a live acceleration structure"));
            VkAccelerationStructureInstanceKHR rec{};
            static_assert(sizeof rec.transform == sizeof in.transform);
            std::memcpy(&rec.transform, in.transform, sizeof in.transform);
            rec.instanceCustomIndex = in.id & 0xFFFFFF;
            rec.mask = in.mask & 0xFF;
            rec.instanceShaderBindingTableRecordOffset = 0;
            rec.flags = (in.opaque ? VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR : 0) |
                        (in.cullDisable ? VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR : 0);
            rec.accelerationStructureReference = ref;
            std::memcpy(out + i, &rec, sizeof rec);
        }
        return {};
    }
    uint32_t accelScratchAlign() const { return m_accelScratchAlign; }

    // ---- not built yet --------------------------------------------------------------

    // ---- textures (stage 2) ------------------------------------------------------

    Result<TextureHandle> createTexture(const TextureDesc& d) override {
        const VkFormat vf = toVk(d.format);
        if (d.width == 0 || d.height == 0 || d.format == Format::Unknown)
            return std::unexpected(err(ErrorCode::InvalidArgument, "texture extent or format is empty"));
        const uint32_t need = supportNeeded(d.usage);
        if (vf == VK_FORMAT_UNDEFINED || (formatSupport(d.format) & need) != need)
            return std::unexpected(err(ErrorCode::MissingCapability,
                                       "this device does not support the format for the requested usage"));
        if (Message why = textureHomeProblem(d)) return std::unexpected(err(ErrorCode::InvalidArgument, why));  // RHI-058
        if (Message why = textureSampleProblem(d, formatSupport(d.format)))  // RHI-013
            return std::unexpected(err(ErrorCode::MissingCapability, why));
        if (!d.block.valid() && placedOnly()) return std::unexpected(err(ErrorCode::InvalidArgument, kPlacedOnly));
        if (Message why = textureFormatViewsProblem(d)) return std::unexpected(err(ErrorCode::InvalidArgument, why));
        const uint32_t layers = textureLayers(d);
        VkImageCreateInfo ici = imageInfo(d, vf);
        VkImageFormatListCreateInfo list{};
        VkFormat twins[2]{};
        formatViews(d, ici, list, twins);  // RHI-064
        VkImage image;
        if (common::injectFailure("texture.native") || vkCreateImage(device, &ici, nullptr, &image) != VK_SUCCESS)
            return std::unexpected(err(ErrorCode::OutOfMemory, "vkCreateImage failed"));
        auto mem = d.block.valid()
                       ? placeIn(d.block, d.blockOffset, VK_NULL_HANDLE, image, MemoryKind::DeviceLocal, textureBlockFlags(d))
                       : allocateFor(VK_NULL_HANDLE, image, MemoryKind::DeviceLocal);
        if (!mem) {
            vkDestroyImage(device, image, nullptr);
            return std::unexpected(mem.error());
        }
        // RHI-058: a refused bind unwinds; the GPU never saw the image.
        if (vkBindImageMemory(device, image, mem->block(), mem->offset()) != VK_SUCCESS) {
            vkDestroyImage(device, image, nullptr);
            release(*mem);
            return std::unexpected(err(ErrorCode::OutOfMemory, "vkBindImageMemory failed"));
        }
        if (d.debugName) name(VK_OBJECT_TYPE_IMAGE, uint64_t(image), d.debugName);

        const VkImageViewType all = d.dimension == TextureDimension::Cube    ? VK_IMAGE_VIEW_TYPE_CUBE
                                    : d.dimension == TextureDimension::Tex3D ? VK_IMAGE_VIEW_TYPE_3D
                                    : layers > 1                             ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                                                                             : VK_IMAGE_VIEW_TYPE_2D;
        Resource res{};
        res.kind = ResourceKind::Texture;
        res.image = image;
        res.memory = *mem;
        res.format = d.format;
        res.width = d.width;
        res.height = d.height;
        res.mips = ici.mipLevels;
        res.layers = layers;
        res.depth = d.dimension == TextureDimension::Tex3D ? std::max(d.depthOrLayers, 1u) : 1u;
        res.home = homeLayout(d.usage, d.homeLayout);
        res.viewParent = viewParent(d);  // RHI-064
        if (d.usage & TextureUsage_Sampled)
            res.sampledView = view(image, all, vf, sampledAspect(d.format), 0, ici.mipLevels, 0, layers);
        if (d.usage & (TextureUsage_RenderTarget | TextureUsage_DepthStencil))
            res.targetView = view(image, VK_IMAGE_VIEW_TYPE_2D, vf, aspects(d.format), 0, 1, 0, 1);
        if (d.usage & TextureUsage_Storage)
            for (uint32_t m = 0; m < ici.mipLevels; ++m)
                res.storageViews.push_back(view(image, layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D,
                                                vf, VK_IMAGE_ASPECT_COLOR_BIT, m, 1, 0, layers));

        std::unique_lock lock(m_mutex);
        // RHI-058: every view made, or nothing is published (the image, its
        // memory and the views made go back through a grave: no GPU use yet,
        // so they are freed at the next retirement).
        bool viewsMade = !((d.usage & TextureUsage_Sampled) && !res.sampledView) &&
                         !((d.usage & (TextureUsage_RenderTarget | TextureUsage_DepthStencil)) && !res.targetView);
        for (VkImageView v : res.storageViews) viewsMade = viewsMade && v != VK_NULL_HANDLE;
        if (!viewsMade) {
            buryTexture(res);
            return std::unexpected(err(ErrorCode::OutOfMemory, "vkCreateImageView failed"));
        }
        for (VkImageView v : res.storageViews) {
            Resource slotRes{};
            slotRes.kind = ResourceKind::StorageView;
            RawHandle slot = m_resources.acquire(std::move(slotRes));
            if (slot.index == kInvalidIndex) {
                buryTexture(res);
                return std::unexpected(err(ErrorCode::OutOfDescriptors, "resource heap full (storage mips)"));
            }
            // Per-mip storage views are used in General (§4.6f).
            writeImage(slot.index, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, v, VK_IMAGE_LAYOUT_GENERAL);  // GENERAL either way
            res.storage.push_back(slot);
        }
        const VkImageView sampled = res.sampledView;
        Resource keep = res;  // what to bury if the last slot is refused
        RawHandle h = m_resources.acquire(std::move(res));
        if (h.index == kInvalidIndex) {
            buryTexture(keep);
            return std::unexpected(err(ErrorCode::OutOfDescriptors, "resource heap full"));
        }
        // Sampled views are read in ShaderRead (§4.6f).
        if (sampled)
            writeImage(h.index, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, sampled,
                       toVk(Layout::ShaderRead, d.format, m_unifiedLayouts));
        queueInit(typed<TextureHandle>(h));  // RHI-041: home before its first use
        return typed<TextureHandle>(h);
    }

    void destroy(TextureHandle h) override {
        std::unique_lock lock(m_mutex);
        Resource* r = m_resources.get(raw(h));
        if (r && r->kind == ResourceKind::TextureView) {  // RHI-064: its image view waits for the GPU
            Grave g{};
            g.after = m_submitted;
            g.views.push_back(r->sampledView ? r->sampledView : r->targetView);
            pushGrave(std::move(g));
            m_resources.release(raw(h), m_submitted, m_epochs.stamp());
            return;
        }
        if (!r || r->kind != ResourceKind::Texture) return;
        std::erase_if(m_pendingInit, [&](TextureHandle p) { return p.index == h.index; });
        if (r->external) {  // RHI-063: the owner frees the image; its views wait for the GPU
            Grave g{};
            g.after = m_submitted;
            if (r->sampledView) g.views.push_back(r->sampledView);
            if (r->targetView) g.views.push_back(r->targetView);
            pushGrave(std::move(g));
            m_resources.release(raw(h), m_submitted, m_epochs.stamp());
            return;
        }
        Grave g{};
        g.image = r->image;
        g.memory = r->memory;
        g.after = m_submitted;
        if (r->sampledView) g.views.push_back(r->sampledView);
        if (r->targetView) g.views.push_back(r->targetView);
        for (VkImageView v : r->storageViews) g.views.push_back(v);
        const std::vector<RawHandle> slots = r->storage;
        pushGrave(std::move(g));
        m_resources.release(raw(h), m_submitted, m_epochs.stamp());
        for (RawHandle slot : slots) m_resources.release(slot, m_submitted, m_epochs.stamp());
    }

    // RHI-019b: a live resource's place in a caller's block (empty if none).
    common::Placement placementOf(RawHandle h) {
        const Resource* r = m_resources.get(h);
        return r ? r->memory.placement : common::Placement{};
    }
    bool texture(TextureHandle h, TextureInfo& out) {
        const Resource* r = m_resources.get(raw(h));
        if (!r || r->kind != ResourceKind::Texture) return false;
        out = {r->image, r->targetView, r->format, r->width, r->height, r->mips, r->layers, r->home, r->depth};
        return true;
    }
    // RHI-064 phase 2: a pass's colour or depth attachment, a texture or an
    // attachment view (its own 2D view of one mip and layer, its format).
    bool attachment(TextureHandle h, TextureInfo& out) {
        const Resource* r = m_resources.get(raw(h));
        if (r && r->kind == ResourceKind::TextureView && r->targetView) {
            out = {};
            out.targetView = r->targetView;
            out.format = r->format;
            return true;
        }
        return texture(h, out);
    }

    // RHI-064 (DR-0026): an image view of part of a texture, in a heap slot of
    // its own, read in the layouts the texture's own views are (ShaderRead
    // sampled, General storage: §4.6f).
    Result<TextureHandle> createTextureView(const TextureViewDesc& d) override {
        VkImage image = VK_NULL_HANDLE;
        ViewParent p;
        {
            std::shared_lock lock(m_mutex);
            const Resource* r = m_resources.get(raw(d.texture));
            if (!r || r->kind != ResourceKind::Texture)
                return std::unexpected(err(ErrorCode::StaleHandle, "createTextureView: not a live texture"));
            image = r->image;
            p = r->viewParent;
        }
        ResolvedView v;
        if (Message why = textureViewProblem(p, d, v)) return std::unexpected(err(ErrorCode::InvalidArgument, why));
        const VkImageViewType type = v.type == TextureViewType::Cube         ? VK_IMAGE_VIEW_TYPE_CUBE
                                     : v.type == TextureViewType::Tex3D      ? VK_IMAGE_VIEW_TYPE_3D
                                     : v.type == TextureViewType::Tex2DArray ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                                                                             : VK_IMAGE_VIEW_TYPE_2D;
        const bool storage = v.usage == TextureUsage_Storage;
        // Phase 2: an attachment view is a 2D view of one mip and layer, as a
        // texture's own target view is of mip 0, layer 0.
        const bool target = v.usage == TextureUsage_RenderTarget || v.usage == TextureUsage_DepthStencil;
        const VkImageUsageFlags use = storage                                  ? VK_IMAGE_USAGE_STORAGE_BIT
                                      : v.usage == TextureUsage_RenderTarget   ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
                                      : v.usage == TextureUsage_DepthStencil   ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                                                                               : VK_IMAGE_USAGE_SAMPLED_BIT;
        VkImageView iv = view(image, target ? VK_IMAGE_VIEW_TYPE_2D : type, toVk(v.format),
                              target    ? aspects(v.format)
                              : storage ? VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT)
                                        : sampledAspect(v.format),
                              v.baseMip, v.mipCount, v.baseLayer, v.layerCount, use);
        if (!iv) return std::unexpected(err(ErrorCode::OutOfMemory, "vkCreateImageView failed (texture view)"));
        if (d.debugName) name(VK_OBJECT_TYPE_IMAGE_VIEW, uint64_t(iv), d.debugName);
        std::unique_lock lock(m_mutex);
        Resource res{};
        res.kind = ResourceKind::TextureView;
        res.format = v.format;
        (target ? res.targetView : res.sampledView) = iv;  // an attachment's, or a shader's
        RawHandle h = m_resources.acquire(std::move(res));
        if (h.index == kInvalidIndex) {
            Grave g{};
            g.after = m_submitted;
            g.views.push_back(iv);
            pushGrave(std::move(g));
            return std::unexpected(err(ErrorCode::OutOfDescriptors, "resource heap full"));
        }
        if (target) return typed<TextureHandle>(h);  // no shader reads it: its heap slot stays as it was
        if (storage)
            writeImage(h.index, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, iv, VK_IMAGE_LAYOUT_GENERAL);
        else
            writeImage(h.index, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, iv, toVk(Layout::ShaderRead, v.format, m_unifiedLayouts));
        return typed<TextureHandle>(h);
    }

    uint32_t storageIndex(TextureHandle t, uint32_t mip) override {
        // RHI-043: a device-level lookup (not inside a list, so no epoch):
        // reclamation, which needs this lock exclusively, cannot clear the
        // payload while it is read.
        std::shared_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(t));
        if (!r || r->kind != ResourceKind::Texture || mip >= r->storage.size()) return kInvalidIndex;
        return r->storage[mip].index;
    }

    // From the driver's own format properties: what it really supports.
    // Storage means read-write without a format in the shader (Slang's
    // storage images are untyped), so it needs those format features too.
    uint32_t formatSupport(Format f) const override {
        const VkFormat vf = toVk(f);
        if (vf == VK_FORMAT_UNDEFINED) return 0;
        VkFormatProperties3 p3{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
        VkFormatProperties2 p2{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2};
        p2.pNext = &p3;
        vkGetPhysicalDeviceFormatProperties2(gpu, vf, &p2);
        const VkFormatFeatureFlags2 t = p3.optimalTilingFeatures;
        // R64Uint is for 64-bit atomics alone (shaders declare it R64ui).
        if (f == Format::R64Uint)
            return m_atomic64 && (t & VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT) &&
                           (t & VK_FORMAT_FEATURE_2_STORAGE_IMAGE_ATOMIC_BIT)
                       ? uint32_t(FormatSupport_Storage | FormatSupport_StorageWrite)
                       : 0u;
        uint32_t s = 0;
        if (t & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT) s |= FormatSupport_Sampled;
        // Shaders declare storage images without a format (Slang's
        // RWTexture2D<T>), so reads and writes need the WITHOUT_FORMAT bits.
        // Never for depth formats: librhi's storage views are colour views
        // (NVIDIA reports STORAGE_IMAGE for D32_SFLOAT; found by RHI-014).
        if (!(formatInfo(f).flags & FormatFlag_Depth) && (t & VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT) &&
            (t & VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT)) {
            s |= FormatSupport_StorageWrite;  // RHI-014
            if (t & VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT) s |= FormatSupport_Storage;
        }
        if (t & VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT) s |= FormatSupport_RenderTarget;
        if (t & VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BLEND_BIT) s |= FormatSupport_Blend;
        if (t & VK_FORMAT_FEATURE_2_DEPTH_STENCIL_ATTACHMENT_BIT) s |= FormatSupport_DepthStencil;
        // RHI-013: the sample counts an image of this format may have, as a
        // render target (resolvable: not integer) or depth texture, with the
        // usages createTexture gives it.
        const bool depth = s & FormatSupport_DepthStencil;
        if ((s & FormatSupport_RenderTarget && !(formatInfo(f).flags & FormatFlag_Integer)) || depth) {
            VkImageFormatProperties ip{};
            VkImageUsageFlags u = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                  (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
            if (s & FormatSupport_Sampled) u |= VK_IMAGE_USAGE_SAMPLED_BIT;
            if (vkGetPhysicalDeviceImageFormatProperties(gpu, vf, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, u, 0, &ip) ==
                VK_SUCCESS)
                for (uint32_t n : {2u, 4u, 8u})
                    if (ip.sampleCounts & n) s |= msaaSupportBit(n);
        }
        return s;
    }

    // ---- samplers ---------------------------------------------------------------

    Result<SamplerHandle> createSampler(const SamplerDesc& d) override {
        if (Message why = samplerProblem(d, m_caps.has(Feature::SamplerReduction)))  // RHI-066
            return std::unexpected(err(d.reduction != SamplerReduction::Average && !m_caps.has(Feature::SamplerReduction)
                                           ? ErrorCode::MissingCapability
                                           : ErrorCode::InvalidArgument,
                                       why));
        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.magFilter = sci.minFilter = d.minMag == Filter::Linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        sci.mipmapMode = d.mip == Filter::Linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        auto am = [](AddressMode a) {
            return a == AddressMode::Repeat          ? VK_SAMPLER_ADDRESS_MODE_REPEAT
                   : a == AddressMode::Mirror        ? VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT
                   : a == AddressMode::ClampToBorder ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER
                                                     : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        };
        sci.addressModeU = am(d.address);
        sci.addressModeV = am(d.addressV);
        sci.addressModeW = am(d.addressW);
        sci.borderColor = d.border == BorderColor::OpaqueBlack   ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK
                          : d.border == BorderColor::OpaqueWhite ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
                                                                 : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        sci.anisotropyEnable = d.maxAnisotropy > 1.0f && m_anisotropy;
        sci.maxAnisotropy = sci.anisotropyEnable ? d.maxAnisotropy : 1.0f;
        sci.compareEnable = d.compare != CompareOp::Default;
        sci.compareOp = vkCompare(d.compare, VK_COMPARE_OP_NEVER);
        sci.mipLodBias = d.lodBias;
        sci.minLod = d.minLod;
        sci.maxLod = d.maxLod >= 1000.0f ? VK_LOD_CLAMP_NONE : d.maxLod;
        VkSamplerReductionModeCreateInfo red{VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO};
        if (d.reduction != SamplerReduction::Average) {
            red.reductionMode = d.reduction == SamplerReduction::Min ? VK_SAMPLER_REDUCTION_MODE_MIN
                                                                     : VK_SAMPLER_REDUCTION_MODE_MAX;
            sci.pNext = &red;
        }
        VkSampler sampler;
        if (vkCreateSampler(device, &sci, nullptr, &sampler) != VK_SUCCESS)
            return std::unexpected(err(ErrorCode::OutOfMemory, "vkCreateSampler failed"));
        std::unique_lock lock(m_mutex);
        RawHandle h = m_samplers.acquire(sampler);
        if (h.index == kInvalidIndex) {
            Grave g{};
            g.sampler = sampler;
            pushGrave(std::move(g));
            return std::unexpected(err(ErrorCode::OutOfDescriptors, "sampler heap full"));
        }
        VkDescriptorImageInfo info{sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = heapSet;
        w.dstBinding = kSamplerBinding;
        w.dstArrayElement = h.index;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        w.pImageInfo = &info;
        vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
        return typed<SamplerHandle>(h);
    }

    void destroy(SamplerHandle h) override {
        std::unique_lock lock(m_mutex);
        if (const VkSampler* s = m_samplers.get(raw(h))) {
            Grave g{};
            g.sampler = *s;
            g.after = m_submitted;
            pushGrave(std::move(g));
            m_samplers.release(raw(h), m_submitted, m_epochs.stamp());
        }
    }

    Result<PipelineHandle> createGraphicsPipeline(const GraphicsPipelineDesc& d) override;


    // ---- timestamps (stage 3): query pools --------------------------------------------

    // The pool is reset from the CPU once, so a slot never written reads as
    // "not ready" rather than garbage; after that each command list resets
    // the slots it writes, just ahead of itself (VulkanCommandList::finish).
    Result<TimestampHeapHandle> createTimestampHeap(uint32_t count) override {
        if (count == 0) return std::unexpected(err(ErrorCode::InvalidArgument, "a timestamp heap needs slots"));
        TimestampPool t{VK_NULL_HANDLE, count};
        if (m_timestampFrequency) {
            VkQueryPoolCreateInfo qci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            qci.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qci.queryCount = count;
            if (vkCreateQueryPool(device, &qci, nullptr, &t.pool) != VK_SUCCESS)
                return std::unexpected(err(ErrorCode::OutOfMemory, "vkCreateQueryPool failed"));
            vkResetQueryPool(device, t.pool, 0, count);
        }
        std::unique_lock lock(m_mutex);
        RawHandle h = m_timestampPools.acquire(t);
        if (h.index == kInvalidIndex) {
            Grave g{};
            g.queryPool = t.pool;
            pushGrave(std::move(g));
            return std::unexpected(err(ErrorCode::OutOfMemory, "timestamp heap table full"));
        }
        return typed<TimestampHeapHandle>(h);
    }
    void destroy(TimestampHeapHandle h) override {
        std::unique_lock lock(m_mutex);
        if (const TimestampPool* t = m_timestampPools.get(raw(h))) {
            Grave g{};
            g.queryPool = t->pool;  // the GPU may still write it
            g.after = m_submitted;
            pushGrave(std::move(g));
            m_timestampPools.release(raw(h), m_submitted, m_epochs.stamp());
        }
    }
    // ---- queries (RHI-020) ----------------------------------------------------------
    // Each query is reset from the CPU when a list begins it (hostQueryReset):
    // an occlusion query is begun inside a pass, where no reset may be
    // recorded. A query is not reused until its last use has completed (rhi.h).
    Result<QueryHeapHandle> createQueryHeap(QueryType type, uint32_t count) override {
        if (count == 0) return std::unexpected(err(ErrorCode::InvalidArgument, "a query heap needs queries"));
        if (!m_hostQueryReset)
            return std::unexpected(err(ErrorCode::MissingCapability, "query heaps need Vulkan's hostQueryReset"));
        if (type == QueryType::PipelineStatistics && !m_caps.has(Feature::PipelineStatistics))
            return std::unexpected(err(ErrorCode::MissingCapability, "no pipeline-statistics queries on this device"));
        if (type == QueryType::Occlusion && !m_preciseOcclusion)
            return std::unexpected(err(ErrorCode::MissingCapability, "counting occlusion queries need occlusionQueryPrecise"));
        QueryPool q{VK_NULL_HANDLE, count, type};
        VkQueryPoolCreateInfo qci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qci.queryType = type == QueryType::PipelineStatistics ? VK_QUERY_TYPE_PIPELINE_STATISTICS : VK_QUERY_TYPE_OCCLUSION;
        qci.queryCount = count;
        if (type == QueryType::PipelineStatistics)  // RhiPipelineStatistics' six, in Vulkan's bit order
            qci.pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_VERTICES_BIT |
                                     VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_PRIMITIVES_BIT |
                                     VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT |
                                     VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT |
                                     VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT |
                                     VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT;
        if (vkCreateQueryPool(device, &qci, nullptr, &q.pool) != VK_SUCCESS)
            return std::unexpected(err(ErrorCode::OutOfMemory, "vkCreateQueryPool failed"));
        vkResetQueryPool(device, q.pool, 0, count);  // a query never begun reads 0
        std::unique_lock lock(m_mutex);
        RawHandle h = m_queryPools.acquire(q);
        if (h.index == kInvalidIndex) {
            Grave g{};
            g.queryPool = q.pool;
            pushGrave(std::move(g));
            return std::unexpected(err(ErrorCode::OutOfMemory, "query heap table full"));
        }
        return typed<QueryHeapHandle>(h);
    }
    void destroy(QueryHeapHandle h) override {
        std::unique_lock lock(m_mutex);
        if (const QueryPool* q = m_queryPools.get(raw(h))) {
            Grave g{};
            g.queryPool = q->pool;  // the GPU may still write it
            g.after = m_submitted;
            pushGrave(std::move(g));
            m_queryPools.release(raw(h), m_submitted, m_epochs.stamp());
        }
    }
    QueryPool queryPool(QueryHeapHandle h) {
        const QueryPool* q = m_queryPools.get(raw(h));
        return q ? *q : QueryPool{};
    }
    bool readQueries(QueryHeapHandle h, uint32_t first, uint32_t count, uint64_t* results) override {
        std::shared_lock lock(m_mutex);
        const QueryPool* q = m_queryPools.get(raw(h));
        if (!q || !rangeInside(first, count, q->count)) return false;
        if (count == 0) return true;
        const uint32_t words = queryWords(q->type);
        // Read once the writing submission completed, so no WAIT; a query
        // reset and never ended reads NOT_READY, which leaves 0 here.
        std::fill(results, results + size_t(count) * words, uint64_t(0));
        vkGetQueryPoolResults(device, q->pool, first, count, size_t(count) * words * 8, results, words * 8,
                              VK_QUERY_RESULT_64_BIT);
        return true;
    }

    // The pool and its size, for a command list; a null pool records nothing.
    TimestampPool timestampPool(TimestampHeapHandle h) {
        const TimestampPool* t = m_timestampPools.get(raw(h));
        return t ? *t : TimestampPool{};
    }
    bool readTimestamps(TimestampHeapHandle h, uint32_t first, uint32_t count, uint64_t* ticks) override {
        // RHI-043: a device-level lookup (not inside a list, so no epoch):
        // reclamation, which needs this lock exclusively, cannot clear the
        // payload while it is read.
        std::shared_lock lock(m_mutex);
        const TimestampPool t = timestampPool(h);
        if (!t.count || !rangeInside(first, count, t.count)) return false;
        if (count == 0) return true;  // RHI-058: nothing to read (ticks may be null)
        if (!t.pool) {
            std::fill(ticks, ticks + count, 0);
            return true;
        }
        // No WAIT flag: before the writing submission completes this is
        // VK_NOT_READY, and validation has reported the early read.
        return vkGetQueryPoolResults(device, t.pool, first, count, count * sizeof(uint64_t), ticks, sizeof(uint64_t),
                                     VK_QUERY_RESULT_64_BIT) == VK_SUCCESS;
    }
    uint64_t timestampFrequency() const override { return m_timestampFrequency; }
    // Timestamps on this queue: graphics and compute (validation reports a
    // copy-queue write; Vulkan cannot reset queries on a transfer queue).
    bool timestampsOn(QueueType q) const { return m_timestampFrequency && q != QueueType::Copy && m_queueTimestamps[size_t(q)]; }

    // ---- pipelines ----------------------------------------------------------------------

    Result<PipelineHandle> createComputePipeline(const ComputePipelineDesc& d) override {
        if (d.compute.code.empty() || d.compute.code.size() % 4)
            return std::unexpected(err(ErrorCode::InvalidArgument, "SPIR-V must be a non-empty multiple of 4 bytes"));
        if (Message why = common::float64Problem(common::spirvUsesFloat64(d.compute.code), m_caps.features))  // RHI-070
            return std::unexpected(err(ErrorCode::MissingCapability, why));
        const char* entry = d.compute.entryPoint ? d.compute.entryPoint : "main";
        // RHI-037: the size comes from the shader (specialised, RHI-039); a
        // desc that names one must agree.
        const auto reflected = common::spirvReflect(d.compute.code, &d.specialization);
        const common::SpirvEntry* info = nullptr;
        if (reflected)
            for (const common::SpirvEntry& e : *reflected)
                if (e.name == entry) info = &e;
        const std::optional<common::ThreadGroup> shaderSize = info ? info->size : std::nullopt;
        if (Message why = common::threadGroupProblem(d.threadsPerGroup, shaderSize))
            return std::unexpected(err(ErrorCode::InvalidArgument, why));
        // RHI-039: shared memory past the device's limit is undefined on
        // Vulkan, not an error, so it is refused here.
        if (info && info->workgroupBytes > m_caps.maxSharedMemoryBytes)
            return std::unexpected(err(ErrorCode::InvalidArgument,
                                       "the shader's shared (groupshared) memory exceeds the device's "
                                       "max_shared_memory_bytes"));
        const uint32_t groupX = d.threadsPerGroup[0] ? d.threadsPerGroup[0] : shaderSize ? (*shaderSize)[0] : 0;
        if (Message why = subgroupProblem(d.requiredSubgroupSize, d.fullSubgroups, groupX))
            return std::unexpected(err(ErrorCode::InvalidArgument, why));
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = d.compute.code.size();
        smci.pCode = reinterpret_cast<const uint32_t*>(d.compute.code.data());
        VkShaderModule module;
        if (vkCreateShaderModule(device, &smci, nullptr, &module) != VK_SUCCESS)
            return std::unexpected(err(ErrorCode::InvalidArgument, "vkCreateShaderModule failed"));
        const Specialization spec(d.specialization);
        VkPipelineShaderStageRequiredSubgroupSizeCreateInfo required{
            VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO};
        required.requiredSubgroupSize = d.requiredSubgroupSize;
        VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                      d.requiredSubgroupSize ? &required : nullptr,
                      d.fullSubgroups ? VkPipelineShaderStageCreateFlags(VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT) : 0,
                      VK_SHADER_STAGE_COMPUTE_BIT, module, entry, spec.get()};
        cpci.layout = layout;
        VkPipeline pipeline;
        VkResult vr = vkCreateComputePipelines(device, vkCache(d.cache), 1, &cpci, nullptr, &pipeline);
        vkDestroyShaderModule(device, module, nullptr);
        if (vr != VK_SUCCESS)
            return std::unexpected(err(ErrorCode::InvalidArgument, "vkCreateComputePipelines failed"));
        if (d.debugName) name(VK_OBJECT_TYPE_PIPELINE, uint64_t(pipeline), d.debugName);
        std::unique_lock lock(m_mutex);
        RawHandle h = m_pipelines.acquire({pipeline, VK_PIPELINE_BIND_POINT_COMPUTE});
        if (h.index == kInvalidIndex) {
            pushGrave({VK_NULL_HANDLE, {}, pipeline, {}});
            return std::unexpected(err(ErrorCode::OutOfMemory, "pipeline table full"));
        }
        return typed<PipelineHandle>(h);
    }

    void destroy(PipelineHandle h) override {
        std::unique_lock lock(m_mutex);
        if (const Pipeline* p = m_pipelines.get(raw(h))) {
            pushGrave({VK_NULL_HANDLE, {}, p->pipeline, m_submitted});
            m_pipelines.release(raw(h), m_submitted, m_epochs.stamp());
        }
    }

    bool pipeline(PipelineHandle h, Pipeline& out) {
        const Pipeline* p = m_pipelines.get(raw(h));
        if (p) out = *p;
        return p != nullptr;
    }

    // ---- submission -------------------------------------------------------------------

    CommandList* beginCommandList(QueueType queue) override {
        if (!validQueue(queue)) return nullptr;  // RHI-061
        std::unique_lock lock(m_mutex);
        return beginLocked(queue);
    }
    // RHI-043: back to the pool unrun. Its command buffer is reset with its
    // pool at the next begin (vkResetCommandPool takes any state).
    void discard(CommandList* l) override {
        std::unique_lock lock(m_mutex);
        auto* cl = static_cast<VulkanCommandList*>(l);
        cl->retireAfter = {};
        m_epochs.end(cl->epoch);
        m_freeLists.push_back(cl);
    }
    // beginCommandList with m_mutex held exclusively.
    VulkanCommandList* beginLocked(QueueType queue) {
        collect();  // retirement also runs here, not only in wait (review 2026-10-13)
        const uint32_t family = m_queues[size_t(queue)].family;
        VulkanCommandList* cl = nullptr;
        for (size_t i = 0; i < m_freeLists.size(); ++i) {
            VulkanCommandList* c = m_freeLists[i];
            if (c->family() != family) continue;
            bool done = true;
            for (uint32_t q = 0; q < kQueueTypeCount; ++q) done = done && c->retireAfter[q] <= completed(QueueType(q));
            if (done) {
                cl = c;
                m_freeLists.erase(m_freeLists.begin() + ptrdiff_t(i));
                break;
            }
        }
        if (!cl) {
            auto made = std::make_unique<VulkanCommandList>(*this, family);
            if (!made->valid()) return nullptr;  // RHI-058: its destructor frees what was made
            m_lists.push_back(std::move(made));
            cl = m_lists.back().get();
        }
        if (!cl->begin(queue)) {  // RHI-058: back to the pool, unbegun
            m_freeLists.push_back(cl);
            return nullptr;
        }
        cl->epoch = m_epochs.begin();
        return cl;
    }

    TimelineValue submit(QueueType queue, std::span<CommandList* const> lists, std::span<const QueueWait> waits,
                         std::span<const TimelinePoint> sharedWaits, std::span<const TimelinePoint> sharedSignals) override {
        return submitFlushed(queue, lists, waits, sharedWaits, sharedSignals, VK_NULL_HANDLE);
    }
    // submit, and a binary semaphore to signal too (RHI-063: rhiQueueSignal).
    TimelineValue submitFlushed(QueueType queue, std::span<CommandList* const> lists, std::span<const QueueWait> waits,
                                std::span<const TimelinePoint> sharedWaits, std::span<const TimelinePoint> sharedSignals,
                                VkSemaphore binary) {
        if (!validQueue(queue)) return 0;  // RHI-061
        for (const QueueWait& w : waits)
            if (!validQueue(w.queue)) return 0;
        // RHI-041: new textures go home first, on the graphics queue; other
        // queues wait for that on the GPU while it is unfinished.
        flushInits();
        const TimelineValue init = m_initValue.load();
        if (queue == QueueType::Graphics || init <= completedValue(QueueType::Graphics))
            return submitWith(queue, lists, waits, binary, sharedWaits, sharedSignals);
        // The caller's waits plus the initialisation's, on the stack when few
        // (RHI-025: a submit allocates nothing in the common case).
        QueueWait local[8];
        std::vector<QueueWait> many;
        std::span<const QueueWait> all;
        if (waits.size() < std::size(local)) {
            std::copy(waits.begin(), waits.end(), local);
            local[waits.size()] = {QueueType::Graphics, init};
            all = {local, waits.size() + 1};
        } else {
            many.assign(waits.begin(), waits.end());
            many.push_back({QueueType::Graphics, init});
            all = many;
        }
        return submitWith(queue, lists, all, binary, sharedWaits, sharedSignals);
    }

    // RHI-041: the textures created (or native images imported undefined)
    // since the last submission, from Undefined to their homes, in one list.
    // All under one exclusive hold of m_mutex, so no texture in the batch is
    // destroyed between recording and submission: a destroy's retirement
    // value then covers this submission (found by threading_vulkan).
    void flushInits() {
        std::unique_lock lock(m_mutex);
        if (m_pendingInit.empty() || m_loss) return;
        VulkanCommandList* cl = beginLocked(QueueType::Graphics);
        if (!cl) return;  // RHI-058: tried again at the next submission
        cl->initialise(m_pendingInit);
        m_pendingInit.clear();
        CommandList* l[] = {cl};
        m_initValue = submitLocked(QueueType::Graphics, l, {}, VK_NULL_HANDLE);
    }

    // submit, plus a binary semaphore to signal (RHI-063: rhiQueueSignal).
    TimelineValue submitWith(QueueType queue, std::span<CommandList* const> lists, std::span<const QueueWait> waits,
                             VkSemaphore signalBinary, std::span<const TimelinePoint> sharedWaits = {},
                             std::span<const TimelinePoint> sharedSignals = {}) {
        std::unique_lock lock(m_mutex);
        return submitLocked(queue, lists, waits, signalBinary, sharedWaits, sharedSignals);
    }
    // submitWith with m_mutex held exclusively.
    TimelineValue submitLocked(QueueType queue, std::span<CommandList* const> lists, std::span<const QueueWait> waits,
                               VkSemaphore signalBinary, std::span<const TimelinePoint> sharedWaits = {},
                               std::span<const TimelinePoint> sharedSignals = {}) {
        collect();
        const size_t q = size_t(queue);
        // RHI-025: reused, under m_mutex: a submit allocates nothing once
        // these have grown (three vectors per submit before, perf_cpu).
        std::vector<VkCommandBufferSubmitInfo>& cbs = m_submitCbs;
        std::vector<VkSemaphoreSubmitInfo>& waitInfos = m_submitWaits;
        std::vector<VkSemaphoreSubmitInfo>& signals = m_submitSignals;
        cbs.clear();
        waitInfos.clear();
        signals.clear();
        for (CommandList* l : lists) {
            auto* cl = static_cast<VulkanCommandList*>(l);
            if (!cl->finish(cbs)) m_loss.mark("device lost: vkEndCommandBuffer failed (out of memory)");  // RHI-058
        }
        if (m_loss) return discard(lists);  // RHI-032: nothing is submitted to a lost device
        for (const QueueWait& w : waits) {
            if (!w.value) continue;
            VkSemaphoreSubmitInfo s{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
            s.semaphore = m_timelines[size_t(w.queue)];
            s.value = w.value;
            s.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            waitInfos.push_back(s);
        }
        const TimelineValue value = ++m_submitted[q];
        // Submissions on one queue are ordered (design-api §4.6b): this one
        // starts after the previous one on this queue completes, its writes
        // visible. Vulkan gives no such order on its own; synchronization
        // validation found two copies into one buffer racing across submits.
        if (value > 1) {
            VkSemaphoreSubmitInfo self{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
            self.semaphore = m_timelines[q];
            self.value = value - 1;
            self.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            waitInfos.push_back(self);
        }
        // RHI-063: any native semaphore a layer asked this queue to wait for
        // (a swapchain image's acquire: this submission is the first that may
        // touch it).
        waitInfos.insert(waitInfos.end(), m_nextWaits[q].begin(), m_nextWaits[q].end());
        m_nextWaits[q].clear();
        // RHI-039: shared timelines (other devices and processes).
        auto point = [](const TimelinePoint& p) {
            VkSemaphoreSubmitInfo s{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
            s.semaphore = static_cast<VulkanSharedTimeline*>(p.timeline)->semaphore;
            s.value = p.value;
            s.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            return s;
        };
        for (const TimelinePoint& p : sharedWaits) waitInfos.push_back(point(p));
        signals.assign(2, {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO});
        signals[0].semaphore = m_timelines[q];
        signals[0].value = value;
        signals[0].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        signals[1].semaphore = signalBinary;
        signals[1].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        if (!signalBinary) signals.pop_back();
        for (const TimelinePoint& p : sharedSignals) signals.push_back(point(p));
        VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        si.waitSemaphoreInfoCount = uint32_t(waitInfos.size());
        si.pWaitSemaphoreInfos = waitInfos.data();
        si.commandBufferInfoCount = uint32_t(cbs.size());
        si.pCommandBufferInfos = cbs.data();
        si.signalSemaphoreInfoCount = uint32_t(signals.size());
        si.pSignalSemaphoreInfos = signals.data();
        {
            std::lock_guard qlock(*m_queues[q].lock);
            const VkResult r = vkQueueSubmit2(m_queues[q].queue, 1, &si, VK_NULL_HANDLE);
            if (r == VK_SUCCESS) m_onQueue[q] = value;  // under the queue lock (runQueueLocked)
            if (r != VK_SUCCESS) {
                if (r == VK_ERROR_DEVICE_LOST) m_nativeLost = true;
                m_loss.mark(r == VK_ERROR_DEVICE_LOST ? Message("device lost (vkQueueSubmit2)")
                                                      : Message("device lost: vkQueueSubmit2 failed (out of memory)"));
                --m_submitted[q];
                return discard(lists);
            }
        }
        for (CommandList* l : lists) {
            auto* cl = static_cast<VulkanCommandList*>(l);
            cl->retireAfter = {};
            cl->retireAfter[q] = value;
            // RHI-042: it stops recording now that its submission is counted,
            // so what was destroyed while it recorded retires after `value`.
            m_epochs.end(cl->epoch);
            m_freeLists.push_back(cl);
        }
        return value;
    }

    // Lists given to a submit that cannot happen: reusable at once.
    TimelineValue discard(std::span<CommandList* const> lists) {  // m_mutex held exclusively
        for (CommandList* l : lists) {
            auto* cl = static_cast<VulkanCommandList*>(l);
            cl->retireAfter = {};
            m_epochs.end(cl->epoch);  // RHI-042: never runs, so it holds nothing back
            m_freeLists.push_back(cl);
        }
        return 0;
    }

    TimelineValue completedValue(QueueType queue) const override { return validQueue(queue) ? completed(queue) : 0; }

    // Blocking waits hold no lock (RHI-007).
    void wait(QueueType queue, TimelineValue value) override {
        if (!validQueue(queue)) return;  // RHI-061
        VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        wi.semaphoreCount = 1;
        wi.pSemaphores = &m_timelines[size_t(queue)];
        wi.pValues = &value;
        // A lost device may never signal: give up at once (RHI-032). RHI-058:
        // nor a device whose creation stopped before this queue's timeline.
        if (m_loss || !m_timelines[size_t(queue)] || value == 0) return;
        if (vkWaitSemaphores(device, &wi, UINT64_MAX) == VK_ERROR_DEVICE_LOST) {
            m_nativeLost = true;
            m_loss.mark("device lost (vkWaitSemaphores)");
            return;
        }

        std::unique_lock lock(m_mutex);
        collect();
    }

    void waitIdle() override {
        QueueValues target;
        {
            std::shared_lock lock(m_mutex);
            target = m_submitted;
        }
        for (uint32_t q = 0; q < kQueueTypeCount; ++q) wait(QueueType(q), target[q]);
    }

    std::optional<Error> lost() const override { return m_loss.get(); }
    void simulateLoss() override { m_loss.mark("device lost (simulated by rhiSimulateDeviceLoss)"); }
    void markLost(Message reason) { m_loss.mark(reason); }

    uint32_t heapResources() const { return m_maxResources; }
    bool meshShaders() const { return m_meshShaders; }
    bool rayQuery() const { return m_rayQuery; }  // RHI-022
    PFN_vkCmdBuildAccelerationStructuresKHR cmdBuildAccel = nullptr;
    PFN_vkCmdDrawMeshTasksEXT drawMeshTasksEXT = nullptr;
    PFN_vkCmdDrawMeshTasksIndirectCountEXT drawMeshTasksIndirectCountEXT = nullptr;
    // RHI-016: VK_EXT_debug_utils, loaded when the instance offers it (a
    // capture tool's layer, or validation); null otherwise, and then nothing
    // is named or labelled.
    PFN_vkSetDebugUtilsObjectNameEXT setObjectName = nullptr;
    PFN_vkCmdBeginDebugUtilsLabelEXT beginLabel = nullptr;
    PFN_vkCmdEndDebugUtilsLabelEXT endLabel = nullptr;
    PFN_vkCmdInsertDebugUtilsLabelEXT insertLabel = nullptr;


    // Resources are shared by every queue family the queues use: a buffer or
    // texture written on the copy queue is read on the graphics queue with a
    // timeline wait alone (RHI-004), and that is the API's whole cross-queue
    // contract. EXCLUSIVE would need explicit ownership transfers, which the
    // API does not have. The cost, on some GPUs, is compression for images
    // used by several families (not measured here: one GPU is NVIDIA).
    void share(VkSharingMode& mode, uint32_t& count, const uint32_t*& families) const {
        if (m_families.size() < 2) return;  // one family: EXCLUSIVE is exact
        mode = VK_SHARING_MODE_CONCURRENT;
        count = uint32_t(m_families.size());
        families = m_families.data();
    }

    // ---- native interop (RHI-063) -------------------------------------------------
    NativeHandles nativeHandles() const override {
        NativeHandles h;
        h.device = device;
        h.vkInstance = instance;
        h.vkPhysicalDevice = gpu;
        for (uint32_t q = 0; q < kQueueTypeCount; ++q) {
            h.queues[q] = m_queues[q].queue;
            h.vkQueueFamilies[q] = m_queues[q].family;
        }
        h.vkGetInstanceProc = reinterpret_cast<void*>(&vkGetInstanceProcAddr);
        h.vkInstanceExtensions = m_instanceExts;
        h.vkDeviceExtensions = m_deviceExts;
        return h;
    }
    // A 2D image someone else made (a swapchain's, another API's): librhi
    // makes and frees its views; the image stays the caller's.
    Result<TextureHandle> importNativeTexture(const NativeTextureDesc& d) override {
        const VkFormat vf = toVk(d.format);
        const uint32_t need = supportNeeded(d.usage);
        if (vf == VK_FORMAT_UNDEFINED || (formatSupport(d.format) & need) != need)
            return std::unexpected(err(ErrorCode::MissingCapability, "importNativeTexture: the format does not support that usage"));
        VkImage image = VkImage(d.image);
        Resource res{};
        res.kind = ResourceKind::Texture;
        res.external = true;
        res.image = image;
        res.format = d.format;
        res.width = d.width;
        res.height = d.height;
        res.mips = res.layers = 1;
        res.home = d.homeLayout;
        if (d.usage & TextureUsage_Sampled)
            res.sampledView = view(image, VK_IMAGE_VIEW_TYPE_2D, vf, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1);
        if (d.usage & TextureUsage_RenderTarget)
            res.targetView = view(image, VK_IMAGE_VIEW_TYPE_2D, vf, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1);
        if (((d.usage & TextureUsage_Sampled) && !res.sampledView) || ((d.usage & TextureUsage_RenderTarget) && !res.targetView)) {
            if (res.sampledView) vkDestroyImageView(device, res.sampledView, nullptr);
            if (res.targetView) vkDestroyImageView(device, res.targetView, nullptr);
            return std::unexpected(err(ErrorCode::OutOfMemory, "vkCreateImageView failed (an imported image)"));
        }
        if (d.debugName && res.targetView) name(VK_OBJECT_TYPE_IMAGE_VIEW, uint64_t(res.targetView), d.debugName);
        const VkImageView sampled = res.sampledView, target = res.targetView;
        std::unique_lock lock(m_mutex);
        const RawHandle h = m_resources.acquire(std::move(res));
        if (h.index == kInvalidIndex) {
            if (sampled) vkDestroyImageView(device, sampled, nullptr);
            if (target) vkDestroyImageView(device, target, nullptr);
            return std::unexpected(err(ErrorCode::OutOfDescriptors, "resource heap full"));
        }
        if (sampled)
            writeImage(h.index, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, sampled, toVk(Layout::ShaderRead, d.format, m_unifiedLayouts));
        if (d.undefinedNow) queueInit(typed<TextureHandle>(h));  // RHI-041: home before its first use
        return typed<TextureHandle>(h);
    }
    Result<void> addNextSubmitWait(QueueType queue, void* semaphore, uint32_t stages) override {
        if (!validQueue(queue)) return std::unexpected(err(ErrorCode::InvalidArgument, "not a queue"));
        VkSemaphoreSubmitInfo a{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        a.semaphore = VkSemaphore(semaphore);
        a.stageMask = toVkStages(stages);
        std::unique_lock lock(m_mutex);
        m_nextWaits[size_t(queue)].push_back(a);
        return {};
    }
    // An empty submission, as rhiQueueSubmit with no lists: textures imported or
    // created undefined go home first (a swapchain image presented with no
    // frame submitted in between is still brought to Present).
    TimelineValue signalQueue(QueueType queue, void* semaphore) override {
        return submitFlushed(queue, {}, {}, {}, {}, VkSemaphore(semaphore));
    }
    // Under the native queue's own lock (not the device's: a present may
    // block for vsync). The value is the last one submitted on the native
    // queue, which submitLocked records under the same lock.
    TimelineValue runQueueLocked(QueueType queue, void (*fn)(void*, void*), void* user) override {
        if (!validQueue(queue)) return 0;
        std::lock_guard qlock(*m_queues[size_t(queue)].lock);
        fn(m_queues[size_t(queue)].queue, user);
        return m_onQueue[size_t(queue)];
    }
    uint32_t unretiredCount() const override {
        std::shared_lock lock(m_mutex);
        return uint32_t(m_graves.size());
    }
    TimelineValue submittedValue(QueueType queue) const override {
        if (!validQueue(queue)) return 0;
        std::shared_lock lock(m_mutex);
        return m_submitted[size_t(queue)];
    }
    // Lost from now on. Not a native loss as far as VK_EXT_device_fault goes:
    // that needs the driver itself to have returned VK_ERROR_DEVICE_LOST, and
    // a caller may report one the driver has not (review 2026-10-21).
    void reportLost() override { m_loss.mark("device lost (reported through rhiReportDeviceLost)"); }
    // Whether the driver says the device is lost: a call of librhi's returned
    // VK_ERROR_DEVICE_LOST, or asking now does (a timeline's value).
    bool nativeLost() const {
        if (m_nativeLost) return true;
        uint64_t v = 0;
        if (m_timelines[0] && vkGetSemaphoreCounterValue(device, m_timelines[0], &v) == VK_ERROR_DEVICE_LOST)
            m_nativeLost = true;
        return m_nativeLost;
    }
    // RHI-017: VK_EXT_device_fault's account, asked for once, and only of a
    // device the driver has reported lost (the call's precondition).
    std::string lostReport() const override {
        if (!m_loss) return {};
        std::lock_guard lock(m_reportMutex);
        if (!m_report) {
            if (!nativeLost()) return "vulkan: the driver has not reported this device lost (the loss was "
                                      "reported to librhi), so there is no device fault to ask for";
            m_report = faultReport();
        }
        return *m_report;
    }
    std::string faultReport() const {
        if (!m_getFaultInfo) return "vulkan: no VK_EXT_device_fault on this device; the driver says nothing more";
        VkDeviceFaultCountsEXT counts{VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
        if (m_getFaultInfo(device, &counts, nullptr) != VK_SUCCESS && counts.addressInfoCount == 0 &&
            counts.vendorInfoCount == 0)
            return "vulkan: vkGetDeviceFaultInfoEXT gave nothing";
        std::vector<VkDeviceFaultAddressInfoEXT> addresses(counts.addressInfoCount);
        std::vector<VkDeviceFaultVendorInfoEXT> vendor(counts.vendorInfoCount);
        counts.vendorBinarySize = 0;  // the vendor's binary dump is not asked for
        VkDeviceFaultInfoEXT info{VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
        info.pAddressInfos = addresses.empty() ? nullptr : addresses.data();
        info.pVendorInfos = vendor.empty() ? nullptr : vendor.data();
        const VkResult r = m_getFaultInfo(device, &counts, &info);
        if (r != VK_SUCCESS && r != VK_INCOMPLETE) return "vulkan: vkGetDeviceFaultInfoEXT failed";
        std::string out = std::string("vulkan device fault: ") + info.description;
        auto hex = [](uint64_t v) {
            char b[24];
            std::snprintf(b, sizeof b, "0x%llx", (unsigned long long)v);
            return std::string(b);
        };
        for (uint32_t i = 0; i < counts.addressInfoCount; ++i) {
            const VkDeviceFaultAddressInfoEXT& a = addresses[i];
            const char* type = a.addressType == VK_DEVICE_FAULT_ADDRESS_TYPE_READ_INVALID_EXT     ? "invalid read"
                               : a.addressType == VK_DEVICE_FAULT_ADDRESS_TYPE_WRITE_INVALID_EXT  ? "invalid write"
                               : a.addressType == VK_DEVICE_FAULT_ADDRESS_TYPE_EXECUTE_INVALID_EXT ? "invalid execute"
                               : a.addressType == VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_UNKNOWN_EXT
                                   ? "instruction pointer (unknown)"
                               : a.addressType == VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_INVALID_EXT
                                   ? "instruction pointer (invalid)"
                               : a.addressType == VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_FAULT_EXT
                                   ? "instruction pointer (fault)"
                                   : "address";
            out += std::string("\nvulkan device fault: ") + type + " at " + hex(a.reportedAddress) + " (within " +
                   hex(a.addressPrecision) + " bytes)";
        }
        for (uint32_t i = 0; i < counts.vendorInfoCount; ++i)
            out += std::string("\nvulkan device fault (vendor): ") + vendor[i].description + ", code " +
                   hex(vendor[i].vendorFaultCode) + ", data " + hex(vendor[i].vendorFaultData);
        return out;
    }
    uint32_t nativeFormat(Format f) const override { return uint32_t(toVk(f)); }
    // RHI-041: the shape a command list's layout table needs, lock-free.
    std::optional<common::TextureShape> textureShape(TextureHandle h) {
        const Resource* r = m_resources.get(raw(h));
        if (!r || r->kind != ResourceKind::Texture) return std::nullopt;
        return common::TextureShape{h.generation, r->mips, r->layers, r->home};
    }
    bool unifiedLayouts() const { return m_unifiedLayouts; }
    // A texture to bring from Undefined to its home before its first use: in
    // one batch, on the graphics queue, ahead of the next submission (m_mutex
    // held by the caller).
    void queueInit(TextureHandle h) { m_pendingInit.push_back(h); }
    // texture() for the device's own use while it holds m_mutex (submit).
    bool textureHeld(TextureHandle h, TextureInfo& out) {
        const Resource* r = m_resources.get(raw(h));
        if (!r || r->kind != ResourceKind::Texture) return false;
        out = {r->image, r->targetView, r->format, r->width, r->height, r->mips, r->layers, r->home};
        return true;
    }


private:
    explicit VulkanDevice(const BackendOptions& options) : m_options(options) {
        m_resources.setAllocator(&m_options.cpu);  // RHI-019c
        m_pipelines.setAllocator(&m_options.cpu);
        m_samplers.setAllocator(&m_options.cpu);
        m_timestampPools.setAllocator(&m_options.cpu);
        m_queryPools.setAllocator(&m_options.cpu);
        m_blocks.setAllocator(&m_options.cpu);
    }

    // Returns an error, or nothing on success.
    std::optional<Error> init() {
        const std::string v = env("RHI_VULKAN_VALIDATION");
        const bool validate = !v.empty() && v != "0";
        // 1: core checks; sync: core plus synchronization validation; gpu:
        // GPU-assisted validation alone (the layer advises against GPU-AV
        // together with core checks, which the other lanes cover).
        const bool gpuAssisted = v == "gpu", sync = v == "sync";
        m_gpuAssisted = gpuAssisted;

        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "librhi";
        app.apiVersion = VK_API_VERSION_1_3;
        std::vector<const char*> layers, exts;
        VkValidationFeatureEnableEXT enable = gpuAssisted ? VK_VALIDATION_FEATURE_ENABLE_GPU_ASSISTED_EXT
                                                          : VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT;
        VkValidationFeatureDisableEXT disable = VK_VALIDATION_FEATURE_DISABLE_CORE_CHECKS_EXT;
        VkValidationFeaturesEXT features{VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT};
        features.enabledValidationFeatureCount = 1;
        features.pEnabledValidationFeatures = &enable;
        features.disabledValidationFeatureCount = gpuAssisted ? 1 : 0;
        features.pDisabledValidationFeatures = &disable;
        VkDebugUtilsMessengerCreateInfoEXT dm{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
        dm.messageSeverity =
            VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        dm.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
        dm.pfnUserCallback = onVkMessage;
        if (validate) {
            layers.push_back("VK_LAYER_KHRONOS_validation");
            exts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
            if (gpuAssisted || sync) dm.pNext = &features;
        }
        {
            uint32_t en = 0;
            vkEnumerateInstanceExtensionProperties(nullptr, &en, nullptr);
            std::vector<VkExtensionProperties> available(en);
            vkEnumerateInstanceExtensionProperties(nullptr, &en, available.data());
            auto has = [&](const char* name) {
                for (const VkExtensionProperties& e : available)
                    if (std::strcmp(e.extensionName, name) == 0) return true;
                return false;
            };
            // RHI-016: debug names and labels for capture tools (RenderDoc's
            // layer offers the extension) whenever the instance has it, not
            // only under validation.
            if (!validate && has(VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) exts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
            m_debugUtils = validate || has(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
            // RHI-063: a layer's (the present module's), where offered.
            for (const std::string& e : m_options.vulkanInstanceExtensions)
                if (has(e.c_str()) && std::none_of(exts.begin(), exts.end(), [&](const char* x) { return e == x; }))
                    exts.push_back(e.c_str());
        }
        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pNext = validate ? &dm : nullptr;
        ici.pApplicationInfo = &app;
        ici.enabledLayerCount = uint32_t(layers.size());
        ici.ppEnabledLayerNames = layers.data();
        ici.enabledExtensionCount = uint32_t(exts.size());
        ici.ppEnabledExtensionNames = exts.data();
        m_instanceExts = exts;
        if (vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS)
            return err(ErrorCode::MissingCapability,
                       validate ? Message("no Vulkan 1.3 instance (is VK_LAYER_KHRONOS_validation installed?)")
                                : Message("no Vulkan 1.3 instance"));
        if (m_debugUtils) {
            setObjectName = (PFN_vkSetDebugUtilsObjectNameEXT)vkGetInstanceProcAddr(instance, "vkSetDebugUtilsObjectNameEXT");
            beginLabel = (PFN_vkCmdBeginDebugUtilsLabelEXT)vkGetInstanceProcAddr(instance, "vkCmdBeginDebugUtilsLabelEXT");
            endLabel = (PFN_vkCmdEndDebugUtilsLabelEXT)vkGetInstanceProcAddr(instance, "vkCmdEndDebugUtilsLabelEXT");
            insertLabel = (PFN_vkCmdInsertDebugUtilsLabelEXT)vkGetInstanceProcAddr(instance, "vkCmdInsertDebugUtilsLabelEXT");
        }
        if (validate) {
            VkDebugUtilsMessengerCreateInfoEXT standalone = dm;
            standalone.pNext = nullptr;
            auto create = (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(instance,
                                                                                    "vkCreateDebugUtilsMessengerEXT");
            if (create) create(instance, &standalone, nullptr, &m_messenger);
        }

        // The first device at the tier-2 floor (DR-0014 §5, DR-0016).
        uint32_t n = 0;
        vkEnumeratePhysicalDevices(instance, &n, nullptr);
        std::vector<VkPhysicalDevice> gpus(n);
        vkEnumeratePhysicalDevices(instance, &n, gpus.data());
        for (VkPhysicalDevice g : gpus)
            if (meetsFloor(g)) {
                gpu = g;
                break;
            }
        if (!gpu)
            return err(ErrorCode::MissingCapability,
                       "no Vulkan 1.3 device with descriptor indexing, BDA, timeline semaphores, synchronization2, "
                       "dynamic rendering, multi-draw indirect with a count, and VK_EXT_mutable_descriptor_type (DR-0016)");

        if (auto e = createDevice()) return e;
        if (m_deviceFault)  // RHI-017
            m_getFaultInfo = (PFN_vkGetDeviceFaultInfoEXT)vkGetDeviceProcAddr(device, "vkGetDeviceFaultInfoEXT");
        if (auto e = createHeap()) return e;

        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(gpu, &props);
        m_caps.maxResourceDescriptors = m_maxResources;
        m_caps.maxSamplerDescriptors = kMaxSamplers;
        m_caps.maxStorageBufferRange = props.limits.maxStorageBufferRange;
        // bufferDeviceAddress is part of the floor, so every device follows pointers (RHI-034).
        m_caps.features |= uint32_t(Feature::BufferPointers);
        m_caps.unifiedMemory = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ||
                               props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
        m_caps.features |= uint32_t(Feature::WaveOps);  // subgroups are core in 1.1
        // RHI-039 (DR-0021): specialisation is core; subgroup sizes, shared memory, coherence.
        m_caps.features |= uint32_t(Feature::SpecializationConstants);
        if (m_unifiedLayouts) m_caps.features |= uint32_t(Feature::UnifiedLayouts);  // RHI-041
        {
            VkPhysicalDeviceVulkan13Properties p13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES};
            VkPhysicalDeviceVulkan12Properties p12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
            p13.pNext = &p12;
            VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
            p2.pNext = &p13;
            vkGetPhysicalDeviceProperties2(gpu, &p2);
            // RHI-068: MIN and MAX depth resolve, both (SAMPLE_ZERO alone is not portable: D3D12 has none).
            constexpr VkResolveModeFlags minMax = VK_RESOLVE_MODE_MIN_BIT | VK_RESOLVE_MODE_MAX_BIT;
            if ((p12.supportedDepthResolveModes & minMax) == minMax) m_caps.features |= uint32_t(Feature::DepthResolve);
            m_caps.minSubgroupSize = p13.minSubgroupSize;
            m_caps.maxSubgroupSize = p13.maxSubgroupSize;
            m_requiredSubgroupStages = p13.requiredSubgroupSizeStages;
            if (m_samplerMinmax) m_caps.features |= uint32_t(Feature::SamplerReduction);  // RHI-066
            if (m_dualSrcBlend) m_caps.features |= uint32_t(Feature::DualSourceBlend);  // RHI-069
            if (m_subgroupSizeControl && (p13.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT))
                m_caps.features |= uint32_t(Feature::SubgroupSizeControl);
        }
        m_caps.maxSharedMemoryBytes = props.limits.maxComputeSharedMemorySize;
        m_atomSize = std::max<uint64_t>(props.limits.nonCoherentAtomSize, 1);
        m_granularity = std::max<uint64_t>(props.limits.bufferImageGranularity, 1);
        m_forceFlush = env("RHI_VULKAN_HOST_NONCOHERENT") == "1";
        m_caps.hostCoherent = !m_forceFlush && !hostMemoryMayBeNonCoherent();
        // RHI-039 interop: memory when the extension is there and a buffer's
        // opaque handle is exportable and importable; timelines likewise.
        {
            VkPhysicalDeviceExternalBufferInfo bi{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO};
            bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            bi.handleType = m_memoryHandleType;
            VkExternalBufferProperties bp{VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
            vkGetPhysicalDeviceExternalBufferProperties(gpu, &bi, &bp);
            const VkExternalMemoryFeatureFlags mf = bp.externalMemoryProperties.externalMemoryFeatures;
            if (m_externalMemoryExt && (mf & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) &&
                (mf & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT))
                m_caps.features |= uint32_t(Feature::ExternalMemory);
            VkSemaphoreTypeCreateInfo timeline{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
            timeline.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            VkPhysicalDeviceExternalSemaphoreInfo si{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO};
            si.pNext = &timeline;
            si.handleType = m_semaphoreHandleType;
            VkExternalSemaphoreProperties sp{VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
            vkGetPhysicalDeviceExternalSemaphoreProperties(gpu, &si, &sp);
            if (m_externalSemaphoreExt && (sp.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT) &&
                (sp.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT))
                m_caps.features |= uint32_t(Feature::ExternalTimeline);
#if defined(_WIN32)
            m_getMemoryWin32 = (PFN_vkGetMemoryWin32HandleKHR)vkGetDeviceProcAddr(device, "vkGetMemoryWin32HandleKHR");
            m_getSemaphoreWin32 = (PFN_vkGetSemaphoreWin32HandleKHR)vkGetDeviceProcAddr(device, "vkGetSemaphoreWin32HandleKHR");
            m_importSemaphoreWin32 =
                (PFN_vkImportSemaphoreWin32HandleKHR)vkGetDeviceProcAddr(device, "vkImportSemaphoreWin32HandleKHR");
#else
            m_getMemoryFd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(device, "vkGetMemoryFdKHR");
            m_getSemaphoreFd = (PFN_vkGetSemaphoreFdKHR)vkGetDeviceProcAddr(device, "vkGetSemaphoreFdKHR");
            m_importSemaphoreFd = (PFN_vkImportSemaphoreFdKHR)vkGetDeviceProcAddr(device, "vkImportSemaphoreFdKHR");
#endif
        }
        if (m_atomic64) m_caps.features |= uint32_t(Feature::Atomic64);
        if (m_rayQuery) {  // RHI-022
            m_createAccel = (PFN_vkCreateAccelerationStructureKHR)vkGetDeviceProcAddr(device, "vkCreateAccelerationStructureKHR");
            m_destroyAccel = (PFN_vkDestroyAccelerationStructureKHR)vkGetDeviceProcAddr(device, "vkDestroyAccelerationStructureKHR");
            m_accelSizes = (PFN_vkGetAccelerationStructureBuildSizesKHR)vkGetDeviceProcAddr(
                device, "vkGetAccelerationStructureBuildSizesKHR");
            m_accelAddress = (PFN_vkGetAccelerationStructureDeviceAddressKHR)vkGetDeviceProcAddr(
                device, "vkGetAccelerationStructureDeviceAddressKHR");
            cmdBuildAccel = (PFN_vkCmdBuildAccelerationStructuresKHR)vkGetDeviceProcAddr(
                device, "vkCmdBuildAccelerationStructuresKHR");
            if (m_createAccel && m_destroyAccel && m_accelSizes && m_accelAddress && cmdBuildAccel)
                m_caps.features |= uint32_t(Feature::RayQuery);
            else
                m_rayQuery = false;
        }
        if (m_meshShaders) {
            m_caps.features |= uint32_t(Feature::MeshShaders);
            drawMeshTasksEXT = (PFN_vkCmdDrawMeshTasksEXT)vkGetDeviceProcAddr(device, "vkCmdDrawMeshTasksEXT");
            drawMeshTasksIndirectCountEXT = (PFN_vkCmdDrawMeshTasksIndirectCountEXT)vkGetDeviceProcAddr(
                device, "vkCmdDrawMeshTasksIndirectCountEXT");
        }
        // Timestamps: on the graphics queue at least, with a host reset for
        // new pools. timestampPeriod is nanoseconds per tick.
        if (props.limits.timestampComputeAndGraphics && props.limits.timestampPeriod > 0 && m_hostQueryReset &&
            m_queueTimestamps[size_t(QueueType::Graphics)]) {
            m_timestampFrequency = uint64_t(1e9 / double(props.limits.timestampPeriod) + 0.5);
            m_caps.features |= uint32_t(Feature::Timestamps);
        }
        if (m_getFaultInfo) m_caps.features |= uint32_t(Feature::CrashEvidence);  // RHI-017
        return std::nullopt;
    }

    bool meetsFloor(VkPhysicalDevice g) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(g, &p);
        if (p.apiVersion < VK_API_VERSION_1_3) return false;
        VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT fm{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT};
        VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        f13.pNext = &fm;
        VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        f12.pNext = &f13;
        // Slang's SPIR-V declares DrawParameters (core 1.1, universal).
        VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
        f11.pNext = &f12;
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        f2.pNext = &f11;
        vkGetPhysicalDeviceFeatures2(g, &f2);
        return f12.descriptorIndexing && f12.runtimeDescriptorArray && f12.descriptorBindingPartiallyBound &&
               f12.descriptorBindingUpdateUnusedWhilePending && f12.descriptorBindingSampledImageUpdateAfterBind &&
               f12.descriptorBindingStorageImageUpdateAfterBind && f12.descriptorBindingStorageBufferUpdateAfterBind &&
               f12.shaderSampledImageArrayNonUniformIndexing &&
               f12.shaderStorageBufferArrayNonUniformIndexing && f12.bufferDeviceAddress && f12.timelineSemaphore &&
               f12.drawIndirectCount && f13.synchronization2 && f13.dynamicRendering && fm.mutableDescriptorType &&
               f11.shaderDrawParameters && f2.features.multiDrawIndirect && f2.features.drawIndirectFirstInstance &&
               f2.features.vertexPipelineStoresAndAtomics && f2.features.fragmentStoresAndAtomics;
    }

    std::optional<Error> createDevice() {
        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(gpu, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qf(qn);
        vkGetPhysicalDeviceQueueFamilyProperties(gpu, &qn, qf.data());
        // Graphics: a family with graphics+compute. Compute: a compute family
        // without graphics if there is one. Copy: transfer-only if there is one.
        auto pick = [&](VkQueueFlags must, VkQueueFlags mustNot) -> int {
            for (uint32_t i = 0; i < qn; ++i)
                if ((qf[i].queueFlags & must) == must && !(qf[i].queueFlags & mustNot)) return int(i);
            return -1;
        };
        const int gfx = pick(VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT, 0);
        if (gfx < 0) return err(ErrorCode::MissingCapability, "no Vulkan queue family with graphics and compute");
        int comp = pick(VK_QUEUE_COMPUTE_BIT, VK_QUEUE_GRAPHICS_BIT);
        int copy = pick(VK_QUEUE_TRANSFER_BIT, VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT);
        const int families[kQueueTypeCount] = {gfx, comp < 0 ? gfx : comp, copy < 0 ? gfx : copy};
        // Queues per family: one per QueueType mapped to it, up to what it has.
        std::vector<uint32_t> wanted(qn, 0), next(qn, 0);
        for (int f : families) wanted[f]++;
        std::vector<VkDeviceQueueCreateInfo> qcis;
        float priorities[kQueueTypeCount] = {1, 1, 1};
        for (uint32_t i = 0; i < qn; ++i)
            if (wanted[i]) {
                VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
                q.queueFamilyIndex = i;
                q.queueCount = std::min(wanted[i], qf[i].queueCount);
                q.pQueuePriorities = priorities;
                qcis.push_back(q);
            }

        VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT em{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT};
        em.mutableDescriptorType = VK_TRUE;
        VkPhysicalDeviceVulkan13Features e13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        e13.pNext = &em;
        e13.synchronization2 = e13.dynamicRendering = VK_TRUE;
        VkPhysicalDeviceVulkan12Features e12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        e12.pNext = &e13;
        e12.descriptorIndexing = e12.runtimeDescriptorArray = e12.descriptorBindingPartiallyBound = VK_TRUE;
        e12.descriptorBindingUpdateUnusedWhilePending = VK_TRUE;
        // The heap is written while the GPU uses other slots: every binding is
        // update-after-bind, which needs these per descriptor kind (samplers
        // count as sampled images here).
        e12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
        e12.descriptorBindingStorageImageUpdateAfterBind = VK_TRUE;
        e12.descriptorBindingStorageBufferUpdateAfterBind = VK_TRUE;
        e12.shaderSampledImageArrayNonUniformIndexing = e12.shaderStorageBufferArrayNonUniformIndexing = VK_TRUE;
        e12.bufferDeviceAddress = e12.timelineSemaphore = e12.drawIndirectCount = VK_TRUE;
        // What the device has, for the optional features below.
        VkPhysicalDeviceVulkan13Features h13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceVulkan12Features h12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        h12.pNext = &h13;
        VkPhysicalDeviceVulkan11Features h11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
        h11.pNext = &h12;
        VkPhysicalDeviceFeatures2 h2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        h2.pNext = &h11;
        vkGetPhysicalDeviceFeatures2(gpu, &h2);
        // Optional: timestamps need it to reset a new pool from the CPU.
        e12.hostQueryReset = m_hostQueryReset = h12.hostQueryReset;
        // RHI-039: a required subgroup size, and full subgroups, where offered (core 1.3, optional).
        e13.subgroupSizeControl = m_subgroupSizeControl = h13.subgroupSizeControl;
        e12.samplerFilterMinmax = m_samplerMinmax = h12.samplerFilterMinmax;  // RHI-066: min/max reduction
        e13.computeFullSubgroups = m_computeFullSubgroups = h13.computeFullSubgroups;
        VkPhysicalDeviceVulkan11Features e11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
        e11.pNext = &e12;
        e11.shaderDrawParameters = VK_TRUE;
        // Under GPU-assisted validation only: what its instrumentation needs,
        // where the device has it, so the layer does not have to force it
        // (it warns when it does: "validation is adjusting settings").
        if (m_gpuAssisted) {
            e12.vulkanMemoryModel = h12.vulkanMemoryModel;
            e12.vulkanMemoryModelDeviceScope = h12.vulkanMemoryModelDeviceScope;
            e12.scalarBlockLayout = h12.scalarBlockLayout;
            e12.storageBuffer8BitAccess = h12.storageBuffer8BitAccess;
            e12.shaderInt8 = h12.shaderInt8;
            e11.storageBuffer16BitAccess = h11.storageBuffer16BitAccess;
        }
        VkPhysicalDeviceFeatures2 e2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        e2.pNext = &e11;
        // Slang's storage images are untyped: read and write without a format.
        VkPhysicalDeviceFeatures have;
        vkGetPhysicalDeviceFeatures(gpu, &have);
        e2.features.shaderStorageImageReadWithoutFormat = have.shaderStorageImageReadWithoutFormat;
        e2.features.shaderStorageImageWriteWithoutFormat = have.shaderStorageImageWriteWithoutFormat;
        e2.features.samplerAnisotropy = have.samplerAnisotropy;
        // GPU-driven draws: many records per call, each with its firstInstance.
        e2.features.multiDrawIndirect = e2.features.drawIndirectFirstInstance = VK_TRUE;
        // The heap is one writable binding seen by every stage (bindless), so
        // vertex and fragment shaders may write and atomically update buffers.
        // Universal on desktop GPUs; found by the 1.4 validation layer on NVIDIA.
        e2.features.vertexPipelineStoresAndAtomics = e2.features.fragmentStoresAndAtomics = VK_TRUE;
        m_anisotropy = have.samplerAnisotropy;
        // RHI-011: wireframe, depth clamp and a depth-bias clamp, where offered.
        e2.features.fillModeNonSolid = have.fillModeNonSolid;
        e2.features.depthClamp = have.depthClamp;
        e2.features.depthBiasClamp = m_depthBiasClamp = have.depthBiasClamp;
        e2.features.independentBlend = m_independentBlend = have.independentBlend;  // per-target blend
        e2.features.dualSrcBlend = m_dualSrcBlend = have.dualSrcBlend;  // RHI-069
        e2.features.shaderFloat64 = have.shaderFloat64;                    // RHI-070
        if (have.shaderFloat64) m_caps.features |= uint32_t(Feature::ShaderFloat64);
        if (have.fillModeNonSolid) m_caps.features |= uint32_t(Feature::Wireframe);
        if (have.depthClamp) m_caps.features |= uint32_t(Feature::DepthClamp);
        m_caps.features |= uint32_t(Feature::SampleMask);  // RHI-013: core Vulkan
        // RHI-020: counting occlusion queries need precise results; pipeline
        // statistics are optional.
        e2.features.occlusionQueryPrecise = m_preciseOcclusion = have.occlusionQueryPrecise;
        e2.features.pipelineStatisticsQuery = have.pipelineStatisticsQuery;
        if (have.pipelineStatisticsQuery && m_hostQueryReset) m_caps.features |= uint32_t(Feature::PipelineStatistics);
        e2.features.shaderInt64 = have.shaderInt64;  // 64-bit integers in shaders, where offered
        // A fragment shader reading SV_PrimitiveID declares the Geometry
        // capability (Slang's choice), which needs this feature; desktop GPUs
        // all have it (the Nanite example's visibility pass uses it).
        e2.features.geometryShader = have.geometryShader;
        if (m_gpuAssisted) e2.features.shaderInt16 = have.shaderInt16;
        std::vector<const char*> deviceExts = {VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME};
        // Presentation is optional: a compute or offscreen device has none.
        uint32_t en = 0;
        vkEnumerateDeviceExtensionProperties(gpu, nullptr, &en, nullptr);
        std::vector<VkExtensionProperties> available(en);
        vkEnumerateDeviceExtensionProperties(gpu, nullptr, &en, available.data());
        bool imageAtomic64Ext = false, meshExt = false, unifiedExt = false, faultExt = false;
        bool accelExt = false, rayQueryExt = false, deferredExt = false;  // RHI-022
        for (const VkExtensionProperties& e : available) {
            if (std::strcmp(e.extensionName, VK_EXT_SHADER_IMAGE_ATOMIC_INT64_EXTENSION_NAME) == 0)
                imageAtomic64Ext = true;
            if (std::strcmp(e.extensionName, VK_EXT_MESH_SHADER_EXTENSION_NAME) == 0) meshExt = true;
            if (std::strcmp(e.extensionName, VK_EXT_DEVICE_FAULT_EXTENSION_NAME) == 0) faultExt = true;  // RHI-017
            if (std::strcmp(e.extensionName, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) == 0) accelExt = true;
            if (std::strcmp(e.extensionName, VK_KHR_RAY_QUERY_EXTENSION_NAME) == 0) rayQueryExt = true;
            if (std::strcmp(e.extensionName, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME) == 0) deferredExt = true;
            if (std::strcmp(e.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME) == 0) {  // RHI-019c
                deviceExts.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
                m_memoryBudget = true;
            }
            if (std::strcmp(e.extensionName, VK_EXT_CONSERVATIVE_RASTERIZATION_EXTENSION_NAME) == 0) {  // RHI-011
                deviceExts.push_back(VK_EXT_CONSERVATIVE_RASTERIZATION_EXTENSION_NAME);
                m_caps.features |= uint32_t(Feature::ConservativeRaster);
            }
#ifdef VK_KHR_UNIFIED_IMAGE_LAYOUTS_EXTENSION_NAME
            if (std::strcmp(e.extensionName, VK_KHR_UNIFIED_IMAGE_LAYOUTS_EXTENSION_NAME) == 0) unifiedExt = true;
#endif
            // RHI-039: interop through the platform's opaque handles.
#if defined(_WIN32)
            const char* memExt = VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME;
            const char* semExt = VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME;
#else
            const char* memExt = VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME;
            const char* semExt = VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME;
#endif
            if (std::strcmp(e.extensionName, memExt) == 0) {
                deviceExts.push_back(memExt);
                m_externalMemoryExt = true;
            }
            if (std::strcmp(e.extensionName, semExt) == 0) {
                deviceExts.push_back(semExt);
                m_externalSemaphoreExt = true;
            }
        }
        // RHI-022: Feature::RayQuery (optional): acceleration structures and
        // ray queries, both features on. The acceleration-structure extension
        // requires deferred host operations (never used here).
        VkPhysicalDeviceAccelerationStructureFeaturesKHR asf{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
        VkPhysicalDeviceRayQueryFeaturesKHR rqf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
        if (accelExt && rayQueryExt && deferredExt) {
            VkPhysicalDeviceFeatures2 q2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            q2.pNext = &asf;
            asf.pNext = &rqf;
            vkGetPhysicalDeviceFeatures2(gpu, &q2);
            m_rayQuery = asf.accelerationStructure && rqf.rayQuery;
        }
        // RHI-022, a driver quirk (the first for RHI-060's register): lavapipe
        // crashes in every BLAS build. Its build kernel stores outside every
        // buffer the application gave it (gdb, 2026-10-20: the fault address
        // is in no vertex, index, structure or scratch range), on Mesa 26.0.8
        // (LLVM 21, arm64 and x86_64) and 25.2.8 (LLVM 20); a standalone
        // 70-line program crashes the same way. So librhi does not claim ray
        // queries there. RHI_VULKAN_FORCE_RAY_QUERY=1 claims them anyway, to
        // check a newer Mesa.
        if (m_rayQuery) {
            VkPhysicalDeviceDriverProperties drv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
            VkPhysicalDeviceProperties2 pp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
            pp.pNext = &drv;
            vkGetPhysicalDeviceProperties2(gpu, &pp);
            if (drv.driverID == VK_DRIVER_ID_MESA_LLVMPIPE && env("RHI_VULKAN_FORCE_RAY_QUERY") != "1") {
                std::fprintf(stderr, "rhi vulkan: ray queries not reported on lavapipe (%s): its acceleration-structure "
                                     "builds crash (RHI-022); RHI_VULKAN_FORCE_RAY_QUERY=1 to try\n",
                             drv.driverInfo);
                m_rayQuery = false;
            }
        }
        if (m_rayQuery) {
            deviceExts.push_back(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
            deviceExts.push_back(VK_KHR_RAY_QUERY_EXTENSION_NAME);
            deviceExts.push_back(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
            asf = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
            asf.accelerationStructure = VK_TRUE;
            rqf = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
            rqf.rayQuery = VK_TRUE;
            rqf.pNext = e2.pNext;
            asf.pNext = &rqf;
            e2.pNext = &asf;
            VkPhysicalDeviceAccelerationStructurePropertiesKHR ap{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
            VkPhysicalDeviceProperties2 pp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
            pp.pNext = &ap;
            vkGetPhysicalDeviceProperties2(gpu, &pp);
            m_accelScratchAlign = std::max(ap.minAccelerationStructureScratchOffsetAlignment, 1u);
        }
        // Feature::MeshShaders (optional): task and mesh shaders, VK_EXT_mesh_shader.
        VkPhysicalDeviceMeshShaderFeaturesEXT ms{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
        if (meshExt) {
            VkPhysicalDeviceFeatures2 q2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            q2.pNext = &ms;
            vkGetPhysicalDeviceFeatures2(gpu, &q2);
            m_meshShaders = ms.taskShader && ms.meshShader;
        }
        if (m_meshShaders) {
            deviceExts.push_back(VK_EXT_MESH_SHADER_EXTENSION_NAME);
            VkPhysicalDeviceMeshShaderFeaturesEXT keep{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
            keep.taskShader = keep.meshShader = VK_TRUE;
            ms = keep;
            ms.pNext = e2.pNext;
            e2.pNext = &ms;
        }
        // RHI-017: VK_EXT_device_fault, where offered: what the driver knows
        // about a loss (rhiGetDeviceLostReport). Free until a loss.
        VkPhysicalDeviceFaultFeaturesEXT fault{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
        if (faultExt) {
            VkPhysicalDeviceFeatures2 q2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            q2.pNext = &fault;
            vkGetPhysicalDeviceFeatures2(gpu, &q2);
            m_deviceFault = fault.deviceFault;
        }
        if (m_deviceFault) {
            deviceExts.push_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
            VkPhysicalDeviceFaultFeaturesEXT keep{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
            keep.deviceFault = VK_TRUE;
            fault = keep;
            fault.pNext = e2.pNext;
            e2.pNext = &fault;
        }
        // Feature::Atomic64 (optional): 64-bit integers, 64-bit buffer atomics
        // (core 1.2) and 64-bit image atomics on R64_UINT (the EXT).
        VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT ia{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_IMAGE_ATOMIC_INT64_FEATURES_EXT};
        if (imageAtomic64Ext) {
            VkPhysicalDeviceFeatures2 q2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            q2.pNext = &ia;
            vkGetPhysicalDeviceFeatures2(gpu, &q2);
            VkFormatProperties3 r64p3{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
            VkFormatProperties2 r64p2{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2};
            r64p2.pNext = &r64p3;
            vkGetPhysicalDeviceFormatProperties2(gpu, VK_FORMAT_R64_UINT, &r64p2);
            m_atomic64 = have.shaderInt64 && h12.shaderBufferInt64Atomics && ia.shaderImageInt64Atomics &&
                         (r64p3.optimalTilingFeatures & VK_FORMAT_FEATURE_2_STORAGE_IMAGE_ATOMIC_BIT);
        }
#ifdef VK_KHR_UNIFIED_IMAGE_LAYOUTS_EXTENSION_NAME
        // RHI-041: GENERAL everywhere but Present, where the driver guarantees
        // it is as fast (RHI_VULKAN_UNIFIED_LAYOUTS=0 keeps the optimal
        // layouts, so both paths are tested on one machine).
        VkPhysicalDeviceUnifiedImageLayoutsFeaturesKHR ul{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFIED_IMAGE_LAYOUTS_FEATURES_KHR};
        if (unifiedExt && env("RHI_VULKAN_UNIFIED_LAYOUTS") != "0") {
            VkPhysicalDeviceFeatures2 q2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            q2.pNext = &ul;
            vkGetPhysicalDeviceFeatures2(gpu, &q2);
            if (ul.unifiedImageLayouts) {
                m_unifiedLayouts = true;
                deviceExts.push_back(VK_KHR_UNIFIED_IMAGE_LAYOUTS_EXTENSION_NAME);
                ul.unifiedImageLayoutsVideo = VK_FALSE;
                ul.pNext = e2.pNext;
                e2.pNext = &ul;
            }
        }
#else
        (void)unifiedExt;
#endif
        if (m_atomic64) {
            deviceExts.push_back(VK_EXT_SHADER_IMAGE_ATOMIC_INT64_EXTENSION_NAME);
            e12.shaderBufferInt64Atomics = VK_TRUE;
            ia.sparseImageInt64Atomics = VK_FALSE;
            ia.pNext = e2.pNext;
            e2.pNext = &ia;
        }
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        dci.pNext = &e2;
        dci.queueCreateInfoCount = uint32_t(qcis.size());
        dci.pQueueCreateInfos = qcis.data();
        // RHI-063, last (no name twice): a layer's (the present module's), where offered.
        for (const std::string& want : m_options.vulkanDeviceExtensions)
            if (std::any_of(available.begin(), available.end(), [&](const VkExtensionProperties& e) { return want == e.extensionName; }) &&
                std::none_of(deviceExts.begin(), deviceExts.end(), [&](const char* x) { return want == x; }))
                deviceExts.push_back(want.c_str());
        dci.enabledExtensionCount = uint32_t(deviceExts.size());
        dci.ppEnabledExtensionNames = deviceExts.data();
        m_deviceExts = deviceExts;
        if (vkCreateDevice(gpu, &dci, nullptr, &device) != VK_SUCCESS)
            return err(ErrorCode::MissingCapability, "vkCreateDevice failed at the tier-2 floor");
        {  // RHI-040: what a tiny buffer is aligned to (no buffer is made to ask)
            VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bci.size = 4;
            bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                        VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                        VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
            VkDeviceBufferMemoryRequirements q{VK_STRUCTURE_TYPE_DEVICE_BUFFER_MEMORY_REQUIREMENTS};
            q.pCreateInfo = &bci;
            VkMemoryRequirements2 req{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
            vkGetDeviceBufferMemoryRequirements(device, &q, &req);
            m_caps.minBufferGranularity = req.memoryRequirements.alignment;
        }

        for (uint32_t t = 0; t < kQueueTypeCount; ++t) {
            const uint32_t f = uint32_t(families[t]);
            const uint32_t count = std::min(wanted[f], qf[f].queueCount);
            const uint32_t idx = next[f] < count ? next[f]++ : count - 1;  // share the last when short
            VkQueue q;
            vkGetDeviceQueue(device, f, idx, &q);
            m_queues[t].queue = q;
            m_queues[t].family = f;
            m_queueTimestamps[t] = qf[f].timestampValidBits > 0;
            if (std::find(m_families.begin(), m_families.end(), f) == m_families.end()) m_families.push_back(f);
            // One lock per distinct VkQueue: shared queues serialise submits.
            for (uint32_t u = 0; u < t; ++u)
                if (m_queues[u].queue == q) m_queues[t].lock = m_queues[u].lock;
            if (!m_queues[t].lock) m_queues[t].lock = &m_queueLocks[t];

            VkSemaphoreTypeCreateInfo tci{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
            tci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            sci.pNext = &tci;
            // RHI-058: the destructor frees whatever was made before a refusal.
            if (common::injectFailure("device.native") ||
                vkCreateSemaphore(device, &sci, nullptr, &m_timelines[t]) != VK_SUCCESS) {
                m_timelines[t] = VK_NULL_HANDLE;
                return err(ErrorCode::OutOfMemory, "vkCreateSemaphore failed (a queue's timeline)");
            }
        }
        return std::nullopt;
    }

    std::optional<Error> createHeap() {
        VkPhysicalDeviceVulkan12Properties p12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p2.pNext = &p12;
        vkGetPhysicalDeviceProperties2(gpu, &p2);
        m_maxResources = std::min({kMaxResourcesWanted, p12.maxDescriptorSetUpdateAfterBindStorageBuffers,
                                   p12.maxDescriptorSetUpdateAfterBindSampledImages,
                                   p12.maxDescriptorSetUpdateAfterBindStorageImages,
                                   p12.maxPerStageDescriptorUpdateAfterBindStorageBuffers,
                                   p12.maxPerStageDescriptorUpdateAfterBindSampledImages,
                                   p12.maxPerStageDescriptorUpdateAfterBindStorageImages});
        m_maxResources = m_options.resources(m_maxResources);  // RHI-057: the caller's ask
        const uint32_t samplers = std::min(kMaxSamplers, p12.maxPerStageDescriptorUpdateAfterBindSamplers);

        // Binding 2 is mutable over the three resource kinds; binding 0 plain.
        VkDescriptorType mutableTypes[] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                           VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
        // The type lists are per entry of pBindings (the spec), and binding 1
        // is an empty placeholder so that entry i IS binding i: the lists are
        // right however a layer or driver indexes them. Ubuntu 24.04's
        // validation layer (1.3.275) refused a storage-buffer write into
        // binding 2 while the lists followed only the spec's order.
        VkMutableDescriptorTypeListEXT lists[3] = {{0, nullptr}, {0, nullptr}, {3, mutableTypes}};
        VkMutableDescriptorTypeCreateInfoEXT mutableInfo{VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT};
        mutableInfo.mutableDescriptorTypeListCount = 3;
        mutableInfo.pMutableDescriptorTypeLists = lists;

        VkDescriptorSetLayoutBinding bindings[3] = {
            {kSamplerBinding, VK_DESCRIPTOR_TYPE_SAMPLER, samplers, VK_SHADER_STAGE_ALL, nullptr},
            {1, VK_DESCRIPTOR_TYPE_SAMPLER, 0, VK_SHADER_STAGE_ALL, nullptr},  // placeholder, no descriptors
            {kResourceBinding, VK_DESCRIPTOR_TYPE_MUTABLE_EXT, m_maxResources, VK_SHADER_STAGE_ALL, nullptr},
        };
        static_assert(kSamplerBinding == 0 && kResourceBinding == 2, "entry i must be binding i");
        const VkDescriptorBindingFlags bf = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
                                            VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT |
                                            VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
        VkDescriptorBindingFlags flags[3] = {bf, 0, bf};
        VkDescriptorSetLayoutBindingFlagsCreateInfo bfi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
        bfi.pNext = &mutableInfo;
        bfi.bindingCount = 3;
        bfi.pBindingFlags = flags;
        VkDescriptorSetLayoutCreateInfo dsl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dsl.pNext = &bfi;
        dsl.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
        dsl.bindingCount = 3;
        dsl.pBindings = bindings;
        if (vkCreateDescriptorSetLayout(device, &dsl, nullptr, &m_setLayouts[1]) != VK_SUCCESS)
            return err(ErrorCode::MissingCapability, "the bindless heap's descriptor set layout was refused");
        VkDescriptorSetLayoutCreateInfo empty{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        if (vkCreateDescriptorSetLayout(device, &empty, nullptr, &m_setLayouts[0]) != VK_SUCCESS)  // RHI-058
            return err(ErrorCode::OutOfMemory, "an empty descriptor set layout was refused");

        VkPushConstantRange pc{VK_SHADER_STAGE_ALL, 0, kPushConstantBytes};
        VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        plci.setLayoutCount = 2;
        plci.pSetLayouts = m_setLayouts.data();
        plci.pushConstantRangeCount = 1;
        plci.pPushConstantRanges = &pc;
        if (vkCreatePipelineLayout(device, &plci, nullptr, &layout) != VK_SUCCESS)
            return err(ErrorCode::MissingCapability, "vkCreatePipelineLayout failed");

        VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_SAMPLER, samplers},
                                         {VK_DESCRIPTOR_TYPE_MUTABLE_EXT, m_maxResources}};
        VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        // The pool needs the same mutable type lists, one per pool size (in
        // order: sampler, then the mutable resources).
        VkMutableDescriptorTypeListEXT poolLists[2] = {{0, nullptr}, {3, mutableTypes}};  // per pool size
        VkMutableDescriptorTypeCreateInfoEXT poolMutable{VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT};
        poolMutable.mutableDescriptorTypeListCount = 2;
        poolMutable.pMutableDescriptorTypeLists = poolLists;
        dpci.pNext = &poolMutable;
        dpci.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
        dpci.maxSets = 1;
        dpci.poolSizeCount = 2;
        dpci.pPoolSizes = sizes;
        if (vkCreateDescriptorPool(device, &dpci, nullptr, &m_heapPool) != VK_SUCCESS)
            return err(ErrorCode::OutOfMemory, "the bindless heap's descriptor pool was refused");
        VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dsai.descriptorPool = m_heapPool;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts = &m_setLayouts[1];
        if (vkAllocateDescriptorSets(device, &dsai, &heapSet) != VK_SUCCESS)
            return err(ErrorCode::OutOfMemory, "the bindless heap's descriptor set was refused");
        m_resources.setCapacity(m_maxResources);
        return std::nullopt;
    }

    // `usage`: 0 is the image's own; else what this view is for (RHI-064: a
    // view in the format's twin may not support every use the image has).
    VkImageView view(VkImage image, VkImageViewType type, VkFormat format, VkImageAspectFlags aspect, uint32_t mip,
                     uint32_t mips, uint32_t layer, uint32_t layers, VkImageUsageFlags usage = 0) {
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        VkImageViewUsageCreateInfo uci{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
        uci.usage = usage;
        if (usage) vci.pNext = &uci;
        vci.image = image;
        vci.viewType = type;
        vci.format = format;
        vci.subresourceRange = {aspect, mip, mips, layer, layers};
        VkImageView v = VK_NULL_HANDLE;
        if (common::injectFailure("texture.view")) return VK_NULL_HANDLE;  // RHI-058
        if (vkCreateImageView(device, &vci, nullptr, &v) != VK_SUCCESS) return VK_NULL_HANDLE;  // callers check
        return v;
    }

    void writeImage(uint32_t slot, VkDescriptorType type, VkImageView v, VkImageLayout imageLayout) {
        VkDescriptorImageInfo info{VK_NULL_HANDLE, v, imageLayout};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = heapSet;
        w.dstBinding = kResourceBinding;
        w.dstArrayElement = slot;
        w.descriptorCount = 1;
        w.descriptorType = type;
        w.pImageInfo = &info;
        vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
    }

    // A texture that never got its handle (creation refused part-way).
    void buryTexture(const Resource& r) {
        Grave g{};
        g.image = r.image;
        g.memory = r.memory;
        if (r.sampledView) g.views.push_back(r.sampledView);
        if (r.targetView) g.views.push_back(r.targetView);
        for (VkImageView v : r.storageViews) g.views.push_back(v);
        for (RawHandle slot : r.storage) m_resources.release(slot, m_submitted, m_epochs.stamp());
        pushGrave(std::move(g));
    }

    static uint32_t textureLayers(const TextureDesc& d) {
        return d.dimension == TextureDimension::Cube    ? 6
               : d.dimension == TextureDimension::Tex3D ? 1
                                                        : std::max(1u, d.depthOrLayers);
    }
    static uint32_t textureBlockFlags(const TextureDesc& d) { return d.sampleCount > 1 ? MemoryBlockFlag_Msaa : 0u; }
    // RHI-064 (DR-0026): FORMAT_VIEWS makes the image's format mutable within
    // exactly its sRGB-linear pair, so a driver may keep it compressed;
    // EXTENDED_USAGE because the twin may lack a use the image has (storage).
    static void formatViews(const TextureDesc& d, VkImageCreateInfo& ici, VkImageFormatListCreateInfo& list,
                            VkFormat (&twins)[2]) {
        if (!(d.usage & TextureUsage_FormatViews)) return;
        twins[0] = toVk(d.format);
        twins[1] = toVk(srgbTwin(d.format));
        list = {VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
        list.viewFormatCount = 2;
        list.pViewFormats = twins;
        list.pNext = ici.pNext;
        ici.pNext = &list;
        ici.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
    }

    VkImageCreateInfo imageInfo(const TextureDesc& d, VkFormat vf) const {
        const uint32_t layers = textureLayers(d);
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = d.dimension == TextureDimension::Tex3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
        if (d.dimension == TextureDimension::Cube) ici.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        ici.format = vf;
        ici.extent = {d.width, d.height, d.dimension == TextureDimension::Tex3D ? d.depthOrLayers : 1};
        ici.mipLevels = std::max(1u, d.mipLevels);
        ici.arrayLayers = layers;
        ici.samples = VkSampleCountFlagBits(d.sampleCount);  // RHI-013: 1, 2, 4 or 8 are the bits' values
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        // Copies need no usage flag in the API, so every texture can be copied.
        ici.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (d.usage & TextureUsage_Sampled) ici.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
        if (d.usage & TextureUsage_Storage) ici.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        if (d.usage & TextureUsage_RenderTarget) ici.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if (d.usage & TextureUsage_DepthStencil) ici.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        share(ici.sharingMode, ici.queueFamilyIndexCount, ici.pQueueFamilyIndices);
        return ici;
    }

    // ---- RHI-019a (DR-0025): the caller's memory blocks -----------------------

    // A block's memory type: one every buffer can use and, for a DeviceLocal
    // block, the usual textures too (where one type serves both).
    uint32_t blockMemoryType(MemoryKind kind) const {
        VkBufferCreateInfo bci = bufferInfo(256);
        VkDeviceBufferMemoryRequirements bq{VK_STRUCTURE_TYPE_DEVICE_BUFFER_MEMORY_REQUIREMENTS};
        bq.pCreateInfo = &bci;
        VkMemoryRequirements2 br{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
        vkGetDeviceBufferMemoryRequirements(device, &bq, &br);
        uint32_t bits = br.memoryRequirements.memoryTypeBits;
        if (kind == MemoryKind::DeviceLocal) {
            TextureDesc t{.format = Format::RGBA8Unorm, .width = 64, .height = 64,
                          .usage = TextureUsage_Sampled | TextureUsage_Storage | TextureUsage_RenderTarget};
            VkImageCreateInfo ici = imageInfo(t, toVk(t.format));
            VkDeviceImageMemoryRequirements iq{VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS};
            iq.pCreateInfo = &ici;
            VkMemoryRequirements2 ir{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
            vkGetDeviceImageMemoryRequirements(device, &iq, &ir);
            if (const uint32_t both = bits & ir.memoryRequirements.memoryTypeBits;
                hostMemoryType(both, kind) != UINT32_MAX)
                bits = both;
        }
        return hostMemoryType(bits, kind);
    }

    Result<MemoryBlockHandle> createMemoryBlock(const MemoryBlockDesc& d) override {
        if (Message why = memoryBlockProblem(d)) return std::unexpected(err(ErrorCode::InvalidArgument, why));
        const uint32_t type = blockMemoryType(d.memory);
        if (type == UINT32_MAX) return std::unexpected(err(ErrorCode::MissingCapability, "no suitable Vulkan memory type"));
        auto b = allocateBlock(d.size, type, d.memory, true);
        if (!b) return std::unexpected(err(ErrorCode::OutOfMemory, "vkAllocateMemory failed for a memory block"));
        if (d.debugName) name(VK_OBJECT_TYPE_DEVICE_MEMORY, uint64_t(b->memory), d.debugName);
        auto block = std::make_shared<common::CallerBlock<VkCallerBlock>>(
            VkCallerBlock{*b, type}, d, [this](VkCallerBlock& c) { vkFreeMemory(device, c.block.memory, nullptr); },
            &m_callerBlockStats);
        std::unique_lock lock(m_mutex);
        RawHandle h = m_blocks.acquire(std::move(block));
        if (h.index == kInvalidIndex) return std::unexpected(err(ErrorCode::OutOfMemory, "memory block table full"));
        return typed<MemoryBlockHandle>(h);
    }
    void destroy(MemoryBlockHandle h) override {
        std::unique_lock lock(m_mutex);
        if (const CallerBlockRef* b = m_blocks.get(raw(h))) {
            Grave g{};
            g.memory.caller = *b;  // released when the GPU is done and nothing is placed in it
            pushGrave(std::move(g));
            m_blocks.release(raw(h), m_submitted, m_epochs.stamp());
        }
    }
    // Aligned to bufferImageGranularity as well, so buffers and textures may
    // sit side by side in one block wherever the caller packs them.
    MemoryRequirements requirements(const VkMemoryRequirements& r, uint32_t flags) const {
        return {r.size, std::max<uint64_t>(r.alignment, m_granularity), flags};
    }
    Result<MemoryRequirements> bufferRequirements(const BufferDesc& d) override {
        if (d.size == 0) return std::unexpected(err(ErrorCode::InvalidArgument, "buffer size is zero"));
        VkBufferCreateInfo bci = bufferInfo(d.size);
        VkDeviceBufferMemoryRequirements q{VK_STRUCTURE_TYPE_DEVICE_BUFFER_MEMORY_REQUIREMENTS};
        q.pCreateInfo = &bci;
        VkMemoryRequirements2 r{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
        vkGetDeviceBufferMemoryRequirements(device, &q, &r);
        return requirements(r.memoryRequirements, 0);
    }
    Result<MemoryRequirements> textureRequirements(const TextureDesc& d) override {
        const VkFormat vf = toVk(d.format);
        if (d.width == 0 || d.height == 0 || vf == VK_FORMAT_UNDEFINED)
            return std::unexpected(err(ErrorCode::InvalidArgument, "texture extent or format is empty"));
        VkImageCreateInfo ici = imageInfo(d, vf);
        VkImageFormatListCreateInfo list{};
        VkFormat twins[2]{};
        formatViews(d, ici, list, twins);  // RHI-064: the same image createTexture makes
        VkDeviceImageMemoryRequirements q{VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS};
        q.pCreateInfo = &ici;
        VkMemoryRequirements2 r{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
        vkGetDeviceImageMemoryRequirements(device, &q, &r);
        return requirements(r.memoryRequirements, textureBlockFlags(d));
    }
    // A buffer or image's memory in the caller's block, once checked.
    Result<Memory> placeIn(MemoryBlockHandle h, uint64_t offset, VkBuffer buffer, VkImage image, MemoryKind kind,
                           uint32_t flags) {
        CallerBlockRef block;
        {
            std::shared_lock lock(m_mutex);
            if (const CallerBlockRef* b = m_blocks.get(raw(h))) block = *b;
        }
        if (!block) return std::unexpected(err(ErrorCode::StaleHandle, "placement: not a live memory block"));
        VkMemoryRequirements req;
        if (buffer) vkGetBufferMemoryRequirements(device, buffer, &req);
        else vkGetImageMemoryRequirements(device, image, &req);
        if (Message why = placementProblem(block->desc, requirements(req, flags), offset, kind, image != VK_NULL_HANDLE))
            return std::unexpected(err(ErrorCode::InvalidArgument, why));
        if (!(req.memoryTypeBits & (1u << block->native.type)))
            return std::unexpected(err(ErrorCode::InvalidArgument,
                                       "placement: this device cannot put this resource in the block's memory type"));
        Memory m;
        m.kind = kind;
        m.placement = {block.get(), offset, offset + req.size};
        m.caller = std::move(block);
        m.callerOffset = offset;
        return m;
    }

    // ---- memory (RHI-033) -------------------------------------------------------

    // The memory for one buffer or image: a range of a pool's block, unless
    // the driver prefers a dedicated allocation (VkMemoryDedicatedRequirements).
    // Buffers and images use separate pools, so bufferImageGranularity never
    // applies between neighbours.
    Result<Memory> allocateFor(VkBuffer buffer, VkImage image, MemoryKind kind) {
        VkMemoryDedicatedRequirements ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
        VkMemoryRequirements2 req2{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
        req2.pNext = &ded;
        if (buffer) {
            VkBufferMemoryRequirementsInfo2 info{VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2};
            info.buffer = buffer;
            vkGetBufferMemoryRequirements2(device, &info, &req2);
        } else {
            VkImageMemoryRequirementsInfo2 info{VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2};
            info.image = image;
            vkGetImageMemoryRequirements2(device, &info, &req2);
        }
        const VkMemoryRequirements& req = req2.memoryRequirements;
        const uint32_t type = hostMemoryType(req.memoryTypeBits, kind);
        if (type == UINT32_MAX) return std::unexpected(err(ErrorCode::OutOfMemory, "no suitable Vulkan memory type"));

        Memory m;
        m.kind = kind;
        if (ded.requiresDedicatedAllocation || ded.prefersDedicatedAllocation) {
            VkMemoryDedicatedAllocateInfo dai{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
            dai.buffer = buffer;
            dai.image = image;
            auto block = allocateBlock(req.size, type, kind, buffer != VK_NULL_HANDLE, &dai);
            if (!block) return std::unexpected(err(ErrorCode::OutOfMemory, "vkAllocateMemory failed (dedicated)"));
            m.dedicated = block->memory;
            m.dedicatedBytes = req.size;
            m_dedicatedMapped[uintptr_t(block->memory)] = block->mapped;
            ++m_dedicatedCount[size_t(kind)];
            m_dedicatedBytes[size_t(kind)] += req.size;
            return m;
        }
        m.pool = pool(type, kind, buffer != VK_NULL_HANDLE);
        m.range = m.pool->allocate(req.size, req.alignment);
        if (!m.range) return std::unexpected(err(ErrorCode::OutOfMemory, "vkAllocateMemory failed for a memory block"));
        return m;
    }

    // One driver allocation, mapped for its life when the CPU can see it.
    // Buffer memory carries the device-address bit (buffers get
    // SHADER_DEVICE_ADDRESS usage).
    std::optional<VkBlock> allocateBlock(uint64_t bytes, uint32_t type, MemoryKind kind, bool forBuffers,
                                         const void* next = nullptr) {
        VkMemoryAllocateFlagsInfo flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
        flags.pNext = next;
        flags.flags = forBuffers ? VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT : 0;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.pNext = &flags;
        mai.allocationSize = bytes;
        mai.memoryTypeIndex = type;
        VkBlock b;
        b.bytes = bytes;
        if (vkAllocateMemory(device, &mai, nullptr, &b.memory) != VK_SUCCESS) return std::nullopt;
        // RHI-058: a CPU-visible block the CPU cannot see is no block.
        if (kind != MemoryKind::DeviceLocal && vkMapMemory(device, b.memory, 0, VK_WHOLE_SIZE, 0, &b.mapped) != VK_SUCCESS) {
            vkFreeMemory(device, b.memory, nullptr);
            return std::nullopt;
        }
        return b;
    }

    // The pool for one memory type, memory kind, and buffers or images. The
    // kind is part of the key: on unified memory (lavapipe, integrated GPUs)
    // DeviceLocal and Upload share a memory type, and only Upload's blocks
    // are mapped.
    VkPool* pool(uint32_t type, MemoryKind kind, bool forBuffers) {
        std::lock_guard lock(m_poolMutex);
        const uint32_t key = (type * 3 + uint32_t(kind)) * 2 + (forBuffers ? 1 : 0);
        auto& p = m_pools[key];
        if (!p.pool) {
            p.kind = kind;
            p.pool = std::make_unique<VkPool>(
                kind == MemoryKind::DeviceLocal ? m_options.deviceBlockBytes : m_options.hostBlockBytes,
                [this, type, kind, forBuffers](uint64_t bytes) { return allocateBlock(bytes, type, kind, forBuffers); },
                [this](VkBlock& b) { vkFreeMemory(device, b.memory, nullptr); });
        }
        return p.pool.get();
    }

    void* mappedAt(const Memory& m) {
        if (m.caller) {  // RHI-019a
            void* base = m.caller->native.block.mapped;
            return base ? static_cast<char*>(base) + m.callerOffset : nullptr;
        }
        if (m.dedicated) {
            std::lock_guard lock(m_poolMutex);
            void* p = m_dedicatedMapped[uintptr_t(m.dedicated)];
            return p;
        }
        return m.range.native->mapped ? static_cast<char*>(m.range.native->mapped) + m.range.offset : nullptr;
    }

    // After the buffer or image bound to it is destroyed.
    void release(Memory& m) {
        if (m.caller) {  // RHI-019a: the block goes when its last reference does
            m.caller.reset();
        } else if (m.dedicated) {
            vkFreeMemory(device, m.dedicated, nullptr);
            std::lock_guard lock(m_poolMutex);
            m_dedicatedMapped.erase(uintptr_t(m.dedicated));
            --m_dedicatedCount[size_t(m.kind)];
            m_dedicatedBytes[size_t(m.kind)] -= m.dedicatedBytes;
        } else if (m.pool) {
            m.pool->free(m.range);
        }
    }

public:
    // RHI-019c: device-local heaps are local, the rest non-local; unified
    // when every heap is device-local (integrated GPUs, lavapipe). Without
    // VK_EXT_memory_budget: the heaps' sizes, and librhi's own blocks.
    Result<MemoryBudget> memoryBudget() const override {
        VkPhysicalDeviceMemoryBudgetPropertiesEXT bp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
        VkPhysicalDeviceMemoryProperties2 mp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
        if (m_memoryBudget) mp.pNext = &bp;
        vkGetPhysicalDeviceMemoryProperties2(gpu, &mp);
        MemoryBudget b;
        b.unified = true;
        for (uint32_t h = 0; h < mp.memoryProperties.memoryHeapCount; ++h)
            b.unified = b.unified && (mp.memoryProperties.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT);
        for (uint32_t h = 0; h < mp.memoryProperties.memoryHeapCount; ++h) {
            const bool local = mp.memoryProperties.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
            const uint64_t budget = m_memoryBudget ? bp.heapBudget[h] : mp.memoryProperties.memoryHeaps[h].size;
            (local ? b.localBudget : b.nonlocalBudget) += budget;
            if (m_memoryBudget) (local ? b.localUsage : b.nonlocalUsage) += bp.heapUsage[h];
        }
        if (!m_memoryBudget) {
            const MemoryStats s = memoryStats();
            b.localUsage = s.kinds[0].blockBytes;
            (b.unified ? b.localUsage : b.nonlocalUsage) += s.kinds[1].blockBytes + s.kinds[2].blockBytes;
        }
        return b;
    }
    MemoryStats memoryStats() const override {
        std::lock_guard lock(m_poolMutex);
        MemoryStats out;
        for (const auto& [key, p] : m_pools) {
            const common::PoolStats ps = p.pool->stats();
            MemoryStats::Kind& k = out.kinds[size_t(p.kind)];
            k.blockBytes += ps.blockBytes;
            k.usedBytes += ps.usedBytes;
            k.blocks += ps.blocks;
            k.resources += ps.allocations;
        }
        for (size_t i = 0; i < 3; ++i) {
            out.kinds[i].blockBytes += m_dedicatedBytes[i];
            out.kinds[i].usedBytes += m_dedicatedBytes[i];
            out.kinds[i].blocks += m_dedicatedCount[i];
            out.kinds[i].alignmentLossBytes = m_alignmentLoss[i].load();
            out.kinds[i].resources += m_dedicatedCount[i];
            out.kinds[i].blockBytes += m_callerBlockStats.bytes[i].load();  // RHI-019a
            out.kinds[i].blocks += m_callerBlockStats.blocks[i].load();
        }
        return out;
    }

private:
    // RHI-039 (DR-0021). Upload: coherent first (write-combined writes need
    // no flush), else any host-visible type. Readback: cached and coherent,
    // else cached (CPU reads of uncached memory are many times slower, so a
    // cached non-coherent type beats an uncached coherent one; the caller's
    // rhiInvalidateBuffer then matters), else coherent.
    uint32_t hostMemoryType(uint32_t bits, MemoryKind kind) const {
        constexpr VkMemoryPropertyFlags V = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, C = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                        K = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        if (kind == MemoryKind::DeviceLocal) return memoryType(bits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        const VkMemoryPropertyFlags order[2][3] = {{V | C, V, 0}, {V | C | K, V | K, V | C}};
        for (VkMemoryPropertyFlags want : order[kind == MemoryKind::Readback])
            if (want)
                if (uint32_t t = memoryType(bits, want); t != UINT32_MAX) return t;
        return UINT32_MAX;
    }
    // Whether a buffer's upload or readback memory may lack HOST_COHERENT.
    bool hostMemoryMayBeNonCoherent() const {
        VkPhysicalDeviceMemoryProperties mp;
        vkGetPhysicalDeviceMemoryProperties(gpu, &mp);
        for (MemoryKind k : {MemoryKind::Upload, MemoryKind::Readback}) {
            const uint32_t t = hostMemoryType(~0u, k);
            if (t != UINT32_MAX && !(mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) return true;
        }
        return false;
    }

    // ---- external memory and shared timelines (RHI-039, DR-0021) ------------

    // Dedicated memory for an exportable or imported buffer. An import must
    // allocate exactly the exporter's bytes; Vulkan takes ownership of an
    // imported fd (so a duplicate is given), never of an NT handle.
    Result<Memory> allocateExternal(VkBuffer buffer, const ExternalHandle* import) {
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(device, buffer, &req);
        const uint64_t bytes = import ? import->size : req.size;
        if (bytes < req.size)
            return std::unexpected(err(ErrorCode::InvalidArgument, "the imported memory is smaller than the buffer needs"));
        const uint32_t type = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (type == UINT32_MAX) return std::unexpected(err(ErrorCode::OutOfMemory, "no device-local memory type"));
        VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        ded.buffer = buffer;
        VkExportMemoryAllocateInfo exp{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
        exp.pNext = &ded;
        exp.handleTypes = m_memoryHandleType;
#if defined(_WIN32)
        VkImportMemoryWin32HandleInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR};
        imp.pNext = &ded;
        imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
        if (import) imp.handle = reinterpret_cast<HANDLE>(uintptr_t(import->value));
#else
        VkImportMemoryFdInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
        imp.pNext = &ded;
        imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        if (import) {
            imp.fd = dup(int(import->value));
            if (imp.fd < 0) return std::unexpected(err(ErrorCode::InvalidArgument, "the imported fd is not valid"));
        }
#endif
        auto block = allocateBlock(bytes, type, MemoryKind::DeviceLocal, true, import ? static_cast<const void*>(&imp)
                                                                                     : static_cast<const void*>(&exp));
        if (!block) {
#if !defined(_WIN32)
            if (import) close(imp.fd);  // not taken on failure
#endif
            return std::unexpected(err(import ? ErrorCode::InvalidArgument : ErrorCode::OutOfMemory,
                                       import ? Message("the memory could not be imported (wrong handle, size or device)")
                                              : Message("vkAllocateMemory failed (exportable)")));
        }
        Memory m;
        m.kind = MemoryKind::DeviceLocal;
        m.dedicated = block->memory;
        m.dedicatedBytes = bytes;
        std::lock_guard lock(m_poolMutex);
        m_dedicatedMapped[uintptr_t(block->memory)] = nullptr;
        ++m_dedicatedCount[size_t(MemoryKind::DeviceLocal)];
        m_dedicatedBytes[size_t(MemoryKind::DeviceLocal)] += bytes;
        return m;
    }

    Result<ExternalHandle> exportBuffer(BufferHandle h) override {
        // RHI-043: a device-level lookup (not inside a list, so no epoch):
        // reclamation, which needs this lock exclusively, cannot clear the
        // payload while it is read.
        std::shared_lock lock(m_mutex);
        const Resource* r = m_resources.get(raw(h));
        if (!r || r->kind != ResourceKind::Buffer || !r->exportable)
            return std::unexpected(err(ErrorCode::InvalidArgument, "exportBuffer: not a live buffer created exportable"));
#if defined(_WIN32)
        VkMemoryGetWin32HandleInfoKHR gi{VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR};
        gi.memory = r->memory.dedicated;
        gi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
        HANDLE handle = nullptr;
        if (!m_getMemoryWin32 || m_getMemoryWin32(device, &gi, &handle) != VK_SUCCESS)
            return std::unexpected(err(ErrorCode::OutOfMemory, "vkGetMemoryWin32HandleKHR failed"));
        return ExternalHandle{ExternalHandleType::VulkanOpaqueWin32, uint64_t(uintptr_t(handle)), r->memory.dedicatedBytes};
#else
        VkMemoryGetFdInfoKHR gi{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
        gi.memory = r->memory.dedicated;
        gi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        int fd = -1;
        if (!m_getMemoryFd || m_getMemoryFd(device, &gi, &fd) != VK_SUCCESS)
            return std::unexpected(err(ErrorCode::OutOfMemory, "vkGetMemoryFdKHR failed"));
        return ExternalHandle{ExternalHandleType::VulkanOpaqueFd, uint64_t(fd), r->memory.dedicatedBytes};
#endif
    }

    Result<BufferHandle> importBuffer(const ImportBufferDesc& d) override {
#if defined(_WIN32)
        constexpr ExternalHandleType kType = ExternalHandleType::VulkanOpaqueWin32;
#else
        constexpr ExternalHandleType kType = ExternalHandleType::VulkanOpaqueFd;
#endif
        if (d.handle.type != kType)
            return std::unexpected(err(ErrorCode::InvalidArgument, "importBuffer: not this platform's Vulkan handle type"));
        if (d.size == 0 || d.size > d.handle.size)
            return std::unexpected(err(ErrorCode::InvalidArgument, "importBuffer: size is zero or past the memory"));
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = d.size;
        share(bci.sharingMode, bci.queueFamilyIndexCount, bci.pQueueFamilyIndices);
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                    VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                    VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        return makeBuffer({.size = d.size, .usage = d.usage, .debugName = d.debugName}, bci, &d.handle);
    }

    class VulkanSharedTimeline final : public SharedTimeline {
    public:
        VulkanSharedTimeline(VulkanDevice& dev, VkSemaphore s) : m_dev(dev), semaphore(s) {}
        std::atomic<bool> m_failed{false};  // RHI-058: a CPU signal was refused
        ~VulkanSharedTimeline() override { vkDestroySemaphore(m_dev.device, semaphore, nullptr); }
        uint64_t value() override {
            uint64_t v = 0;
            vkGetSemaphoreCounterValue(m_dev.device, semaphore, &v);
            return v;
        }
        void signal(uint64_t v) override {
            if (v <= value()) {  // RHI-058: values only increase (SharedTimeline)
                std::fprintf(stderr, "rhi: shared timeline signal(%llu) is not above its value; ignored\n",
                             (unsigned long long)v);
                return;
            }
            VkSemaphoreSignalInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
            si.semaphore = semaphore;
            si.value = v;
            if (vkSignalSemaphore(m_dev.device, &si) != VK_SUCCESS) {
                m_failed = true;
                std::fprintf(stderr, "rhi vulkan: vkSignalSemaphore failed on a shared timeline\n");
            }
        }
        bool wait(uint64_t v, uint64_t timeoutNs) override {
            if (m_failed && value() < v) return false;  // RHI-058: never reached
            VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
            wi.semaphoreCount = 1;
            wi.pSemaphores = &semaphore;
            wi.pValues = &v;
            return vkWaitSemaphores(m_dev.device, &wi, timeoutNs) == VK_SUCCESS;
        }
        Result<ExternalHandle> exportHandle() override {
#if defined(_WIN32)
            VkSemaphoreGetWin32HandleInfoKHR gi{VK_STRUCTURE_TYPE_SEMAPHORE_GET_WIN32_HANDLE_INFO_KHR};
            gi.semaphore = semaphore;
            gi.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
            HANDLE handle = nullptr;
            if (!m_dev.m_getSemaphoreWin32 || m_dev.m_getSemaphoreWin32(m_dev.device, &gi, &handle) != VK_SUCCESS)
                return std::unexpected(err(ErrorCode::OutOfMemory, "vkGetSemaphoreWin32HandleKHR failed"));
            return ExternalHandle{ExternalHandleType::VulkanOpaqueWin32, uint64_t(uintptr_t(handle)), 0};
#else
            VkSemaphoreGetFdInfoKHR gi{VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR};
            gi.semaphore = semaphore;
            gi.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
            int fd = -1;
            if (!m_dev.m_getSemaphoreFd || m_dev.m_getSemaphoreFd(m_dev.device, &gi, &fd) != VK_SUCCESS)
                return std::unexpected(err(ErrorCode::OutOfMemory, "vkGetSemaphoreFdKHR failed"));
            return ExternalHandle{ExternalHandleType::VulkanOpaqueFd, uint64_t(fd), 0};
#endif
        }
        VulkanDevice& m_dev;
        VkSemaphore semaphore;
    };

    // A timeline semaphore that can be exported (and so imported).
    VkSemaphore exportableTimeline(uint64_t initial) {
        VkExportSemaphoreCreateInfo exp{VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO};
        exp.handleTypes = m_semaphoreHandleType;
        VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
        type.pNext = &exp;
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        type.initialValue = initial;
        VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        sci.pNext = &type;
        VkSemaphore s = VK_NULL_HANDLE;
        vkCreateSemaphore(device, &sci, nullptr, &s);
        return s;
    }

    Result<std::unique_ptr<SharedTimeline>> createSharedTimeline(uint64_t initial) override {
        if (!m_caps.has(Feature::ExternalTimeline))
            return std::unexpected(err(ErrorCode::MissingCapability, "no shared timelines on this device"));
        VkSemaphore s = exportableTimeline(initial);
        if (!s) return std::unexpected(err(ErrorCode::OutOfMemory, "vkCreateSemaphore failed (shared timeline)"));
        return std::unique_ptr<SharedTimeline>(new VulkanSharedTimeline(*this, s));
    }

    Result<std::unique_ptr<SharedTimeline>> importSharedTimeline(const ExternalHandle& h) override {
        if (!m_caps.has(Feature::ExternalTimeline))
            return std::unexpected(err(ErrorCode::MissingCapability, "no shared timelines on this device"));
        VkSemaphore s = exportableTimeline(0);
        if (!s) return std::unexpected(err(ErrorCode::OutOfMemory, "vkCreateSemaphore failed (shared timeline)"));
#if defined(_WIN32)
        VkImportSemaphoreWin32HandleInfoKHR ii{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR};
        ii.semaphore = s;
        ii.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
        ii.handle = reinterpret_cast<HANDLE>(uintptr_t(h.value));
        const bool ok = h.type == ExternalHandleType::VulkanOpaqueWin32 && m_importSemaphoreWin32 &&
                        m_importSemaphoreWin32(device, &ii) == VK_SUCCESS;
#else
        VkImportSemaphoreFdInfoKHR ii{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR};
        ii.semaphore = s;
        ii.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
        ii.fd = h.type == ExternalHandleType::VulkanOpaqueFd ? dup(int(h.value)) : -1;
        const bool ok = ii.fd >= 0 && m_importSemaphoreFd && m_importSemaphoreFd(device, &ii) == VK_SUCCESS;
        if (!ok && ii.fd >= 0) close(ii.fd);  // taken only on success
#endif
        if (!ok) {
            vkDestroySemaphore(device, s, nullptr);
            return std::unexpected(err(ErrorCode::InvalidArgument, "the timeline could not be imported"));
        }
        return std::unique_ptr<SharedTimeline>(new VulkanSharedTimeline(*this, s));
    }

    // RHI-039 (DR-0021): a required subgroup size and full subgroups, or why
    // this device cannot guarantee them. `groupX`: the group's x size.
    Message subgroupProblem(uint32_t required, bool full, uint32_t groupX) const {
        if (required) {
            if (!m_caps.has(Feature::SubgroupSizeControl))
                return "required_subgroup_size: this device cannot require a subgroup size for compute "
                       "(RHI_FEATURE_SUBGROUP_SIZE_CONTROL)";
            if ((required & (required - 1)) || required < m_caps.minSubgroupSize || required > m_caps.maxSubgroupSize)
                return "required_subgroup_size must be a power of two within the device's [min, max]_subgroup_size";
        }
        if (full) {
            if (!m_computeFullSubgroups) return "full_subgroups: this device cannot guarantee full subgroups";
            const uint32_t width = required ? required : m_caps.maxSubgroupSize;
            if (!groupX || groupX % width)
                return "full_subgroups: the group's x size must be a multiple of the subgroup size (the required "
                       "one, else max_subgroup_size)";
        }
        return {};
    }

    // RHI-039: flush (CPU writes to GPU) or invalidate (GPU writes to CPU) a
    // mapped range, rounded out to nonCoherentAtomSize within its allocation.
    void mappedRange(BufferHandle h, uint64_t offset, uint64_t size, bool flush) {
        // RHI-043: a device-level lookup (not inside a list, so no epoch):
        // reclamation, which needs this lock exclusively, cannot clear the
        // payload while it is read.
        std::shared_lock lock(m_mutex);
        if (m_caps.hostCoherent) return;
        const Resource* r = m_resources.get(raw(h));
        if (!r || r->kind != ResourceKind::Buffer || !r->mapped || offset >= r->size) return;
        const uint64_t end = size == UINT64_MAX || size > r->size - offset ? r->size : offset + size;
        const uint64_t base = r->memory.offset();
        const uint64_t blockBytes = r->memory.blockBytes();
        VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        range.memory = r->memory.block();
        range.offset = (base + offset) / m_atomSize * m_atomSize;
        const uint64_t last = (base + end + m_atomSize - 1) / m_atomSize * m_atomSize;
        range.size = last >= blockBytes ? VK_WHOLE_SIZE : last - range.offset;
        if (flush) vkFlushMappedMemoryRanges(device, 1, &range);
        else vkInvalidateMappedMemoryRanges(device, 1, &range);
    }
    void flushBuffer(BufferHandle h, uint64_t offset, uint64_t size) override { mappedRange(h, offset, size, true); }
    void invalidateBuffer(BufferHandle h, uint64_t offset, uint64_t size) override {
        mappedRange(h, offset, size, false);
    }

    uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags want) const {
        VkPhysicalDeviceMemoryProperties mp;
        vkGetPhysicalDeviceMemoryProperties(gpu, &mp);
        for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
            if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
        return UINT32_MAX;
    }

    void name(VkObjectType type, uint64_t handle, const char* label) {
        if (!setObjectName) return;
        VkDebugUtilsObjectNameInfoEXT n{VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT};
        n.objectType = type;
        n.objectHandle = handle;
        n.pObjectName = label;
        setObjectName(device, &n);
    }

    TimelineValue completed(QueueType q) const {
        uint64_t v = 0;
        if (!m_timelines[size_t(q)]) return 0;  // RHI-058: creation stopped before it
        vkGetSemaphoreCounterValue(device, m_timelines[size_t(q)], &v);
        return v;
    }

    void bury(Grave& g) {
        if (g.accel) m_destroyAccel(device, g.accel, nullptr);  // RHI-022
        if (g.holder) vkDestroyBuffer(device, g.holder, nullptr);
        release(g.holderMemory);
        for (VkImageView v : g.views) vkDestroyImageView(device, v, nullptr);
        if (g.image) vkDestroyImage(device, g.image, nullptr);
        if (g.sampler) vkDestroySampler(device, g.sampler, nullptr);
        if (g.buffer) vkDestroyBuffer(device, g.buffer, nullptr);
        release(g.memory);  // after the buffer or image bound to it
        if (g.pipeline) vkDestroyPipeline(device, g.pipeline, nullptr);
        if (g.queryPool) vkDestroyQueryPool(device, g.queryPool, nullptr);
    }

    // RHI-042: every destroyed object waits for the lists recording at its
    // destroy (stamped here), then for the GPU.
    void pushGrave(Grave g) {
        g.stamp = m_epochs.stamp();
        m_graves.push_back(std::move(g));
    }

    void collect() {  // m_mutex held exclusively
        QueueValues done{};
        for (uint32_t q = 0; q < kQueueTypeCount; ++q) done[q] = completed(QueueType(q));
        m_resources.collect(done, &m_epochs, &m_submitted);
        m_pipelines.collect(done, &m_epochs, &m_submitted);
        m_samplers.collect(done, &m_epochs, &m_submitted);
        m_timestampPools.collect(done, &m_epochs, &m_submitted);
        m_queryPools.collect(done, &m_epochs, &m_submitted);
        m_blocks.collect(done, &m_epochs, &m_submitted);
        size_t kept = 0;
        for (Grave& g : m_graves) {
            if (!g.armed) {
                if (!m_epochs.settled(g.stamp)) {
                    m_graves[kept++] = g;
                    continue;
                }
                g.after = m_submitted;
                g.armed = true;
            }
            bool free = true;
            for (uint32_t q = 0; q < kQueueTypeCount; ++q) free = free && g.after[q] <= done[q];
            if (free)
                bury(g);
            else
                m_graves[kept++] = g;
        }
        m_graves.resize(kept);
    }

    void destroyInstance() {
        if (m_messenger) {
            auto destroy = (PFN_vkDestroyDebugUtilsMessengerEXT)vkGetInstanceProcAddr(
                instance, "vkDestroyDebugUtilsMessengerEXT");
            if (destroy) destroy(instance, m_messenger, nullptr);
        }
        if (instance) vkDestroyInstance(instance, nullptr);
    }

    VkDebugUtilsMessengerEXT m_messenger = VK_NULL_HANDLE;
    bool m_debugUtils = false;  // RHI-016
    bool m_preciseOcclusion = false;  // RHI-020
    std::array<VkDescriptorSetLayout, 2> m_setLayouts{};
    VkDescriptorPool m_heapPool = VK_NULL_HANDLE;
    uint32_t m_maxResources = 0;
    VkQueueSlot m_queues[kQueueTypeCount];
    std::mutex m_queueLocks[kQueueTypeCount];
    VkSemaphore m_timelines[kQueueTypeCount] = {};

    // Same scheme as Metal (RHI-007): exclusive for create/destroy/submit and
    // retirement, shared for lookups while recording, none in blocking waits.
    mutable std::shared_mutex m_mutex;
    Capabilities m_caps;
    common::CallerBlockStats m_callerBlockStats;  // RHI-019a: before every table holding blocks
    BackendOptions m_options;  // RHI-019c: before the pools, which use its allocator
    HandlePool<Resource> m_resources{1};
    HandlePool<Pipeline> m_pipelines{1u << 16};
    HandlePool<VkSampler> m_samplers{kMaxSamplers};
    HandlePool<TimestampPool> m_timestampPools{1u << 12};
    HandlePool<QueryPool> m_queryPools{1u << 12};  // RHI-020
    HandlePool<CallerBlockRef> m_blocks{1u << 12};  // RHI-019a
    uint64_t m_timestampFrequency = 0;
    bool m_queueTimestamps[kQueueTypeCount] = {};
    bool m_anisotropy = false;
    bool m_depthBiasClamp = false;  // RHI-011: a non-zero depth_bias_clamp needs it
    bool m_independentBlend = false;  // RHI-011: targets that blend differently need it
    bool m_dualSrcBlend = false;      // RHI-069
    bool m_hostQueryReset = false;
    bool m_samplerMinmax = false;  // RHI-066
    bool m_subgroupSizeControl = false, m_computeFullSubgroups = false;  // RHI-039
    // RHI-039 interop: the platform's opaque handle types and their entry points.
#if defined(_WIN32)
    static constexpr VkExternalMemoryHandleTypeFlagBits m_memoryHandleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    static constexpr VkExternalSemaphoreHandleTypeFlagBits m_semaphoreHandleType =
        VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    PFN_vkGetMemoryWin32HandleKHR m_getMemoryWin32 = nullptr;
    PFN_vkGetSemaphoreWin32HandleKHR m_getSemaphoreWin32 = nullptr;
    PFN_vkImportSemaphoreWin32HandleKHR m_importSemaphoreWin32 = nullptr;
#else
    static constexpr VkExternalMemoryHandleTypeFlagBits m_memoryHandleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    static constexpr VkExternalSemaphoreHandleTypeFlagBits m_semaphoreHandleType =
        VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
    PFN_vkGetMemoryFdKHR m_getMemoryFd = nullptr;
    PFN_vkGetSemaphoreFdKHR m_getSemaphoreFd = nullptr;
    PFN_vkImportSemaphoreFdKHR m_importSemaphoreFd = nullptr;
#endif
    bool m_externalMemoryExt = false, m_externalSemaphoreExt = false;
    uint32_t m_requiredSubgroupStages = 0;
    bool m_forceFlush = false;          // RHI_VULKAN_HOST_NONCOHERENT=1: flush and invalidate always (tests the path)
    uint64_t m_atomSize = 1;            // nonCoherentAtomSize
    uint64_t m_granularity = 1;         // bufferImageGranularity (RHI-019a)
    bool m_memoryBudget = false;        // VK_EXT_memory_budget enabled (RHI-019c)
    // RHI-017: VK_EXT_device_fault enabled; a native call returned
    // VK_ERROR_DEVICE_LOST (only then may the fault be asked for); the
    // report, made once.
    bool m_deviceFault = false;
    PFN_vkGetDeviceFaultInfoEXT m_getFaultInfo = nullptr;
    mutable std::atomic<bool> m_nativeLost{false};
    // RHI-063: each queue's last value submitted to the native queue (its lock).
    TimelineValue m_onQueue[kQueueTypeCount] = {};
    mutable std::mutex m_reportMutex;
    mutable std::optional<std::string> m_report;
    bool m_gpuAssisted = false;  // RHI_VULKAN_VALIDATION=gpu
    bool m_atomic64 = false;     // Feature::Atomic64
    bool m_meshShaders = false;  // Feature::MeshShaders
    // RHI-022: Feature::RayQuery (VK_KHR_acceleration_structure + VK_KHR_ray_query).
    bool m_rayQuery = false;
    uint32_t m_accelScratchAlign = 256;
    PFN_vkCreateAccelerationStructureKHR m_createAccel = nullptr;
    PFN_vkDestroyAccelerationStructureKHR m_destroyAccel = nullptr;
    PFN_vkGetAccelerationStructureBuildSizesKHR m_accelSizes = nullptr;
    PFN_vkGetAccelerationStructureDeviceAddressKHR m_accelAddress = nullptr;
    std::vector<uint32_t> m_families;  // the distinct queue families the queues use
    // RHI-063: every extension enabled (RhiNativeHandles); the names are
    // literals or m_options' strings.
    std::vector<const char*> m_instanceExts, m_deviceExts;
    std::vector<Grave> m_graves;
    common::RecordingEpochs m_epochs;  // RHI-042: the lists recording now
    std::vector<TextureHandle> m_pendingInit;  // RHI-041: new textures, not yet at home
    std::atomic<TimelineValue> m_initValue{0}; // the graphics value of the last initialisation
    bool m_unifiedLayouts = false;             // VK_KHR_unified_image_layouts (RHI-041)
    // RHI-033: memory pools per memory type (buffers and images apart), and
    // the dedicated allocations the driver asked for. Own lock: allocation
    // happens outside m_mutex, and release inside it.
    struct PoolEntry {
        MemoryKind kind = MemoryKind::DeviceLocal;
        std::unique_ptr<VkPool> pool;
    };
    mutable std::mutex m_poolMutex;
    std::map<uint32_t, PoolEntry> m_pools;
    std::map<uintptr_t, void*> m_dedicatedMapped;
    uint32_t m_dedicatedCount[3] = {};
    uint64_t m_dedicatedBytes[3] = {};
    std::atomic<uint64_t> m_alignmentLoss[3] = {};  // RHI-040: per MemoryKind
    QueueValues m_submitted{};
    LossState m_loss;
    // RHI-063: native semaphores each queue's next submit waits for (m_mutex).
    std::array<std::vector<VkSemaphoreSubmitInfo>, kQueueTypeCount> m_nextWaits;
    std::vector<std::unique_ptr<VulkanCommandList>> m_lists;
    std::vector<VulkanCommandList*> m_freeLists;
    // RHI-025: submitLocked's, under m_mutex.
    std::vector<VkCommandBufferSubmitInfo> m_submitCbs;
    std::vector<VkSemaphoreSubmitInfo> m_submitWaits, m_submitSignals;
};

// ---- command list --------------------------------------------------------------------

VulkanCommandList::VulkanCommandList(VulkanDevice& dev, uint32_t family) : m_dev(dev), m_family(family) {
    VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    cpi.queueFamilyIndex = family;
    // RHI-058: each step checked; valid() says whether all of it exists.
    if (common::injectFailure("list.native") || vkCreateCommandPool(dev.device, &cpi, nullptr, &m_pool) != VK_SUCCESS) {
        m_pool = VK_NULL_HANDLE;
        return;
    }
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = m_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(dev.device, &cbai, &m_cb) != VK_SUCCESS) m_cb = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(dev.device, &cbai, &m_resetCb) != VK_SUCCESS) m_resetCb = VK_NULL_HANDLE;
}

VulkanCommandList::~VulkanCommandList() {
    if (m_pool) vkDestroyCommandPool(m_dev.device, m_pool, nullptr);
}

bool VulkanCommandList::begin(QueueType queue) {
    m_queue = queue;
    m_resets.clear();
    m_layouts.clear();
    m_inPass = m_indirectWords = false;
    m_lastSync = {};  // the queue may differ from the list's last use
    m_sets.reset();
    m_accelBuilds.clear();  // RHI-022: the last use's builds have run (the list is reused after it completed)
    if (common::injectFailure("list.native") || vkResetCommandPool(m_dev.device, m_pool, 0) != VK_SUCCESS)
        return false;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(m_cb, &bi) != VK_SUCCESS) return false;
    // The heap is bound once per list, at set 1, for both bind points. A copy
    // queue family may lack compute; bind only where the family supports it
    // (validation would say so otherwise).
    if (queue != QueueType::Copy) {
        vkCmdBindDescriptorSets(m_cb, VK_PIPELINE_BIND_POINT_COMPUTE, m_dev.layout, kHeapSet, 1, &m_dev.heapSet, 0,
                                nullptr);
        if (queue == QueueType::Graphics)
            vkCmdBindDescriptorSets(m_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, m_dev.layout, kHeapSet, 1, &m_dev.heapSet,
                                    0, nullptr);
        uint32_t zeros[kPushConstantBytes / 4] = {};
        vkCmdPushConstants(m_cb, m_dev.layout, VK_SHADER_STAGE_ALL, 0, kPushConstantBytes, zeros);
        // RHI-011: the stencil reference is dynamic in every graphics
        // pipeline, so it is set before any draw: zero, as the ABI says.
        if (queue == QueueType::Graphics) {
            vkCmdSetStencilReference(m_cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
            const float zero[4] = {0, 0, 0, 0};  // RHI-012: dynamic too, zero at begin
            vkCmdSetBlendConstants(m_cb, zero);
            m_index = {};
        }
    }
    return true;
}

bool VulkanCommandList::finish(std::vector<VkCommandBufferSubmitInfo>& out) {
    // RHI-041 (DR-0022): every texture this list left away from home goes
    // back, in one barrier, unless it was kept. Not where the Vulkan layouts
    // are the same (unified layouts): the next list on this queue is ordered
    // after this one anyway (submissions wait for their predecessor).
    std::vector<VkImageMemoryBarrier2>& images = m_imageScratch;
    images.clear();
    if (m_queue != QueueType::Copy)
        for (const common::ListLayouts::Return& r : m_layouts.returns()) {
            TextureInfo t;
            if (!m_dev.texture(TextureHandle{r.index, r.generation}, t)) continue;
            if (toVk(r.from, t.format, m_dev.unifiedLayouts()) == toVk(r.to, t.format, m_dev.unifiedLayouts())) continue;
            const common::LayoutRun run{r.mip, 1, r.layer, r.from};
            imageBarriers(t, {&run, 1}, r.to, layoutSync(r.from).stages, layoutSync(r.to).stages,
                          layoutSync(r.from).access, layoutSync(r.to).access, images);
        }
    if (!images.empty()) {
        VkDependencyInfo back{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        back.imageMemoryBarrierCount = uint32_t(images.size());
        back.pImageMemoryBarriers = images.data();
        vkCmdPipelineBarrier2(m_cb, &back);
    }
    // RHI-039 (DR-0021): every device write in this list visible to the
    // host. A fence or semaphore wait alone does not give that ("Signaling a
    // fence and waiting on the host does not guarantee that the results of
    // memory accesses will be visible to the host", Vulkan spec). The second
    // scope is the host only, so later GPU work is not held back.
    VkMemoryBarrier2 host{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    host.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    host.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    host.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    host.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo hostDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    hostDep.memoryBarrierCount = 1;
    hostDep.pMemoryBarriers = &host;
    vkCmdPipelineBarrier2(m_cb, &hostDep);
    if (vkEndCommandBuffer(m_cb) != VK_SUCCESS) return false;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (!m_resets.empty()) {
        if (vkBeginCommandBuffer(m_resetCb, &bi) != VK_SUCCESS) return false;
        for (auto [pool, slot] : m_resets) vkCmdResetQueryPool(m_resetCb, pool, slot, 1);
        if (vkEndCommandBuffer(m_resetCb) != VK_SUCCESS) return false;
        out.push_back({VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, m_resetCb, 0});
    }
    out.push_back({VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, m_cb, 0});
    return true;
}

// RHI-041: new textures from Undefined to their homes, every subresource;
// placed nothing to keep, so nothing to wait for.
void VulkanCommandList::initialise(std::span<const TextureHandle> textures) {
    std::vector<VkImageMemoryBarrier2> images;
    for (TextureHandle h : textures) {
        TextureInfo t;
        if (!m_dev.textureHeld(h, t)) continue;
        for (uint32_t layer = 0; layer < std::max(1u, t.layers); ++layer) {
            const common::LayoutRun run{0, std::max(1u, t.mips), layer, Layout::Undefined};
            imageBarriers(t, {&run, 1}, t.home, Stage_None, layoutSync(t.home).stages, Access_None,
                          layoutSync(t.home).access, images);
        }
    }
    if (images.empty()) return;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.imageMemoryBarrierCount = uint32_t(images.size());
    dep.pImageMemoryBarriers = images.data();
    vkCmdPipelineBarrier2(m_cb, &dep);
}

std::pair<VkPipelineStageFlags2, VkAccessFlags2> VulkanCommandList::vkSync(uint32_t stages, uint32_t access,
                                                                           bool dst) const {
    // A copy queue family has no shader or graphics stages: there, only the
    // copy part of a mask is meaningful (layouts imply wider masks).
    if (m_queue == QueueType::Copy && stages != Stage_All) {
        stages &= Stage_Copy;
        access &= Access_CopyRead | Access_CopyWrite | Access_HostRead;
    }
    VkPipelineStageFlags2 st = toVkStages(stages);
    VkAccessFlags2 ac = toVkAccess(access);
    // RHI-022: a ray query reads its TLAS as a shader read (rhi.h).
    if (m_dev.rayQuery() && (access & Access_ShaderRead)) ac |= VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR;
    if (m_queue == QueueType::Graphics) {
        // Draw records are also read by the vertex shader here (rhi_drawId()
        // reads its record's drawId), so wherever the caller orders indirect
        // arguments, the vertex stage is ordered too. Graphics queue only: a
        // compute-only family has no vertex stage.
        if (stages & Stage_Indirect) st |= VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT;
        if (dst && (access & Access_IndirectRead) && (stages & Stage_Indirect)) ac |= VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
        // Index buffers are read where vertices are: ShaderRead at the vertex
        // stage covers them (Stage_Vertex includes index input).
        if (dst && (access & Access_ShaderRead) && (stages & Stage_Vertex)) ac |= VK_ACCESS_2_INDEX_READ_BIT;
        // Stage_Vertex is the whole geometry front end: with mesh shaders,
        // task and mesh too (they also read draw records, rhi_drawId()).
        if (m_dev.meshShaders() && stages != Stage_All && (stages & (Stage_Vertex | Stage_Indirect)))
            st |= VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT | VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT;
    } else if (m_queue == QueueType::Compute && stages != Stage_All) {
        // RHI-046: COPY_BIT is what Stage_Copy maps to (toVkStages); with only
        // TRANSFER_BIT here a copy's stage was dropped while its access was
        // kept, which Vulkan forbids (VUID-VkMemoryBarrier2-srcAccessMask-03915,
        // found by the compute acceptance program on the GTX 1660).
        st &= VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT |
              VK_PIPELINE_STAGE_2_TRANSFER_BIT |
              VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
    }
    return {st, ac};
}

void VulkanCommandList::imageBarriers(const TextureInfo& t, std::span<const common::LayoutRun> runs,
                                      std::optional<Layout> to, uint32_t srcStages, uint32_t dstStages,
                                      uint32_t srcAccess, uint32_t dstAccess, std::vector<VkImageMemoryBarrier2>& out) {
    for (const common::LayoutRun& r : runs) {
        const Layout next = to ? *to : r.from;
        auto [src, sa] = vkSync(srcStages, srcAccess, false);
        auto [dst, da] = vkSync(dstStages, dstAccess, true);
        // RHI-068: Vulkan writes a depth resolve at COLOR_ATTACHMENT_OUTPUT with
        // COLOR_ATTACHMENT_WRITE (sync validation names it), so the depth
        // layout's scope includes that too: a texture in DepthTarget may be a
        // resolve target.
        constexpr VkPipelineStageFlags2 kResolveStage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        constexpr VkAccessFlags2 kResolveAccess = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        if (r.from == Layout::DepthTarget) src |= kResolveStage, sa |= kResolveAccess;
        if (next == Layout::DepthTarget) dst |= kResolveStage, da |= kResolveAccess;
        VkImageMemoryBarrier2 ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        ib.srcStageMask = src;
        ib.srcAccessMask = sa;
        ib.dstStageMask = dst;
        ib.dstAccessMask = da;
        ib.oldLayout = toVk(r.from, t.format, m_dev.unifiedLayouts());
        ib.newLayout = toVk(next, t.format, m_dev.unifiedLayouts());
        ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.image = t.image;
        // A transition into Present names no later stage (nothing in the list
        // follows it); the present's own submission signals at ALL_COMMANDS,
        // so chaining to that orders it before the presentation engine reads.
        if (next == Layout::Present && ib.dstStageMask == VK_PIPELINE_STAGE_2_NONE)
            ib.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        ib.subresourceRange = {aspects(t.format), r.baseMip, r.mipCount, r.layer, 1};
        out.push_back(ib);
    }
}

void VulkanCommandList::barrier(std::span<const Barrier> barriers) {
    RHI_PROBE(1);
    // RHI-025: one barrier on one buffer, the common case, straight to the
    // driver: no vectors.
    if (barriers.size() == 1 && barriers[0].buffer.valid() && !barriers[0].aliasing) {
        const Barrier& b = barriers[0];
        VkBufferMemoryBarrier2 bb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
        const SyncPair& sync = [&]() -> const SyncPair& {
            RHI_PROBE(13);
            return syncPair(b);
        }();
        bb.srcStageMask = sync.src;
        bb.srcAccessMask = sync.sa;
        bb.dstStageMask = sync.dst;
        bb.dstAccessMask = sync.da;
        bb.srcQueueFamilyIndex = bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        {
            RHI_PROBE(14);
            bb.buffer = m_dev.buffer(b.buffer);
        }
        bb.size = VK_WHOLE_SIZE;
        if (!bb.buffer) return;
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.bufferMemoryBarrierCount = 1;
        dep.pBufferMemoryBarriers = &bb;
        RHI_PROBE(4);
        vkCmdPipelineBarrier2(m_cb, &dep);
        return;
    }
    std::vector<VkMemoryBarrier2>& memory = m_memoryScratch;
    std::vector<VkBufferMemoryBarrier2>& buffers = m_bufferScratch;
    std::vector<VkImageMemoryBarrier2>& images = m_imageScratch;
    memory.clear();
    buffers.clear();
    images.clear();
    for (const Barrier& b : barriers) {
        const SyncPair& sync = syncPair(b);
        const VkPipelineStageFlags2 src = sync.src, dst = sync.dst;
        const VkAccessFlags2 sa = sync.sa, da = sync.da;
        if (b.aliasing) {  // RHI-019b
            const RawHandle taker = b.buffer.valid() ? raw(b.buffer) : raw(b.texture);
            const common::Placement p = m_dev.placementOf(taker);
            if (p.block) common::takeOver(m_layouts, taker, p, [&](RawHandle h) { return m_dev.placementOf(h); });
            // The earlier owners' work, whichever resources they were: a
            // memory dependency on all memory (their handles are not known).
            VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            mb.srcStageMask = src;
            mb.srcAccessMask = sa;
            mb.dstStageMask = dst;
            mb.dstAccessMask = da;
            memory.push_back(mb);
            TextureInfo t;
            if (b.texture.valid() && p.block && m_dev.texture(b.texture, t)) {  // from Undefined to home
                m_layouts.activate(b.texture.index, {b.texture.generation, t.mips, t.layers, t.home});
                std::vector<common::LayoutRun> runs;
                for (uint32_t layer = 0; layer < t.layers; ++layer) runs.push_back({0, t.mips, layer, Layout::Undefined});
                imageBarriers(t, runs, t.home, b.srcStages, b.dstStages, b.srcAccess, b.dstAccess, images);
            }
            continue;
        }
        if (b.buffer.valid()) {
            VkBufferMemoryBarrier2 bb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
            bb.srcStageMask = src;
            bb.srcAccessMask = sa;
            bb.dstStageMask = dst;
            bb.dstAccessMask = da;
            bb.srcQueueFamilyIndex = bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bb.buffer = m_dev.buffer(b.buffer);
            bb.size = VK_WHOLE_SIZE;
            if (bb.buffer) buffers.push_back(bb);
        } else if (b.texture.valid()) {
            // Scoped to a texture: an image barrier in the layouts it has here.
            TextureInfo t;
            if (!m_dev.texture(b.texture, t)) continue;
            const common::TextureShape shape{b.texture.generation, t.mips, t.layers, t.home};
            const auto& runs = m_layouts.change(b.texture.index, shape, b.baseMip, b.mipCount, b.baseLayer,
                                               b.layerCount, std::nullopt);
            imageBarriers(t, runs, std::nullopt, b.srcStages, b.dstStages, b.srcAccess, b.dstAccess, images);
        } else {
            VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            mb.srcStageMask = src;
            mb.srcAccessMask = sa;
            mb.dstStageMask = dst;
            mb.dstAccessMask = da;
            memory.push_back(mb);
        }
    }
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.memoryBarrierCount = uint32_t(memory.size());
    dep.pMemoryBarriers = memory.data();
    dep.bufferMemoryBarrierCount = uint32_t(buffers.size());
    dep.pBufferMemoryBarriers = buffers.data();
    dep.imageMemoryBarrierCount = uint32_t(images.size());
    dep.pImageMemoryBarriers = images.data();
    vkCmdPipelineBarrier2(m_cb, &dep);
}

// RHI-035: the old layout is tracked; the stages come from the two layouts.
void VulkanCommandList::transition(std::span<const Transition> transitions) {
    std::vector<VkImageMemoryBarrier2>& images = m_imageScratch;
    images.clear();
    for (const Transition& tr : transitions) {
        if (!validLayout(tr.layout) || !validLayout(tr.from)) continue;  // RHI-061
        TextureInfo t;
        if (!m_dev.texture(tr.texture, t)) continue;
        const common::TextureShape shape{tr.texture.generation, t.mips, t.layers, t.home};
        const auto& runs = m_layouts.change(tr.texture.index, shape, tr.baseMip, tr.mipCount, tr.baseLayer,
                                           tr.layerCount, tr.layout, tr.from, tr.keep);
        const LayoutSync to = layoutSync(tr.layout);
        for (common::LayoutRun r : runs) {
            const LayoutSync from = layoutSync(r.from);  // still wait for the old layout's work
            if (tr.discard) r.from = Layout::Undefined;   // but do not keep its contents
            imageBarriers(t, {&r, 1}, tr.layout, from.stages, to.stages, from.access, to.access, images);
        }
    }
    if (images.empty()) return;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.imageMemoryBarrierCount = uint32_t(images.size());
    dep.pImageMemoryBarriers = images.data();
    vkCmdPipelineBarrier2(m_cb, &dep);
}

void VulkanCommandList::setPipeline(PipelineHandle h) {
    Pipeline p;
    if (m_dev.pipeline(h, p)) vkCmdBindPipeline(m_cb, p.bindPoint, p.pipeline);
}

void VulkanCommandList::setRootConstants(uint32_t firstWord, std::span<const uint32_t> words) {
    if (words.empty() || firstWord >= kRootConstantWords) return;
    const uint32_t n = std::min<uint32_t>(uint32_t(words.size()), kRootConstantWords - firstWord);
    vkCmdPushConstants(m_cb, m_dev.layout, VK_SHADER_STAGE_ALL, firstWord * 4, n * 4, words.data());
}

void VulkanCommandList::dispatch(uint32_t x, uint32_t y, uint32_t z) {
    RHI_PROBE(3);
    vkCmdDispatch(m_cb, x, y, z);
}

void VulkanCommandList::dispatchIndirect(BufferHandle args, uint64_t offset) {
    if (VkBuffer b = m_dev.buffer(args)) vkCmdDispatchIndirect(m_cb, b, offset);
}

void VulkanCommandList::copyBuffer(BufferHandle dst, uint64_t dstOffset, BufferHandle src, uint64_t srcOffset,
                                   uint64_t size) {
    VkBuffer d = m_dev.buffer(dst), s = m_dev.buffer(src);
    if (!d || !s) return;
    if (bufferRangeProblem(m_dev.bufferSize(dst), dstOffset, size) ||
        bufferRangeProblem(m_dev.bufferSize(src), srcOffset, size))
        return;  // RHI-059: never recorded
    VkBufferCopy region{srcOffset, dstOffset, size};
    vkCmdCopyBuffer(m_cb, s, d, 1, &region);
}

// ---- graphics pipelines (stage 2) ------------------------------------------------------

// RHI-011: core state to Vulkan's.
static VkCompareOp vkCompare(CompareOp c, VkCompareOp fallback) {
    static constexpr VkCompareOp k[] = {VK_COMPARE_OP_NEVER, VK_COMPARE_OP_NEVER, VK_COMPARE_OP_LESS,
                                        VK_COMPARE_OP_EQUAL, VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_GREATER,
                                        VK_COMPARE_OP_NOT_EQUAL, VK_COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_ALWAYS};
    return c == CompareOp::Default ? fallback : k[size_t(c)];
}
static VkStencilOp vkStencil(StencilOp o) {
    static constexpr VkStencilOp k[] = {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_ZERO, VK_STENCIL_OP_REPLACE,
                                        VK_STENCIL_OP_INCREMENT_AND_CLAMP, VK_STENCIL_OP_DECREMENT_AND_CLAMP,
                                        VK_STENCIL_OP_INVERT, VK_STENCIL_OP_INCREMENT_AND_WRAP,
                                        VK_STENCIL_OP_DECREMENT_AND_WRAP};
    return k[size_t(o)];
}
static VkBlendFactor vkFactor(BlendFactor f, bool source) {
    static constexpr VkBlendFactor k[] = {
        VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR,
        VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_DST_ALPHA,
        VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_SRC_ALPHA_SATURATE, VK_BLEND_FACTOR_CONSTANT_COLOR,
        VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR, VK_BLEND_FACTOR_SRC1_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR,
        VK_BLEND_FACTOR_SRC1_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA};  // RHI-069
    if (f == BlendFactor::Default) return source ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ZERO;
    return k[size_t(f)];
}
static VkBlendOp vkBlendOp(BlendOp o) {
    static constexpr VkBlendOp k[] = {VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_REVERSE_SUBTRACT,
                                      VK_BLEND_OP_MIN, VK_BLEND_OP_MAX};
    return k[size_t(o)];
}

Result<PipelineHandle> VulkanDevice::createGraphicsPipeline(const GraphicsPipelineDesc& d) {
    const bool mesh = !d.mesh.code.empty();
    if (Message why = pipelineStateProblem(d, m_caps.features))  // RHI-011: never ignored
        return std::unexpected(err(ErrorCode::MissingCapability, why));
    if (d.perTargetBlend && !m_independentBlend)
        for (uint32_t i = 1; i < std::min<uint32_t>(d.colorCount, 8); ++i)
            if (const ColorTargetBlend &a = d.targets[i], &b = d.targets[0];  // field by field: padding is indeterminate
                a.enable != b.enable || a.srcColor != b.srcColor || a.dstColor != b.dstColor || a.colorOp != b.colorOp ||
                a.srcAlpha != b.srcAlpha || a.dstAlpha != b.dstAlpha || a.alphaOp != b.alphaOp || a.writeOff != b.writeOff)
                return std::unexpected(err(ErrorCode::MissingCapability,
                                           "targets[]: targets that blend differently need Vulkan's independentBlend"));
    if (d.depthBiasClamp != 0 && !m_depthBiasClamp)
        return std::unexpected(err(ErrorCode::MissingCapability, "depth_bias_clamp: this Vulkan device has no depthBiasClamp"));
    if (mesh && !m_meshShaders)
        return std::unexpected(err(ErrorCode::MissingCapability, "mesh shaders need VK_EXT_mesh_shader (task and mesh)"));
    for (const ShaderBytes* s : {&d.vertex, &d.fragment, &d.mesh, &d.task})  // RHI-070
        if (Message why = common::float64Problem(common::spirvUsesFloat64(s->code), m_caps.features))
            return std::unexpected(err(ErrorCode::MissingCapability, why));
    if (mesh) {  // RHI-037: as compute, for the mesh and task stages
        auto group = [&](const ShaderBytes& b) {
            return common::spirvThreadGroup(b.code, b.entryPoint ? b.entryPoint : "main", d.specialization);
        };
        Message why = common::threadGroupProblem(d.threadsPerMeshGroup, group(d.mesh));
        if (!why && !d.task.code.empty()) why = common::threadGroupProblem(d.threadsPerTaskGroup, group(d.task));
        if (why) return std::unexpected(err(ErrorCode::InvalidArgument, why));
    }
    auto module = [&](const ShaderBytes& b) -> VkShaderModule {
        if (b.code.empty() || b.code.size() % 4) return VK_NULL_HANDLE;
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = b.code.size();
        smci.pCode = reinterpret_cast<const uint32_t*>(b.code.data());
        VkShaderModule m = VK_NULL_HANDLE;
        vkCreateShaderModule(device, &smci, nullptr, &m);
        return m;
    };
    // The geometry stages: vertex, or (task and) mesh; then fragment.
    std::vector<VkShaderModule> modules;
    std::vector<VkPipelineShaderStageCreateInfo> stages;
    const Specialization spec(d.specialization);  // RHI-039: every stage
    bool bad = false;
    auto stage = [&](const ShaderBytes& b, VkShaderStageFlagBits s) {
        if (b.code.empty()) return;
        VkShaderModule m = module(b);
        if (!m) {
            bad = true;
            return;
        }
        modules.push_back(m);
        stages.push_back({VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, s, m,
                          b.entryPoint ? b.entryPoint : "main", spec.get()});
    };
    if (mesh) {
        stage(d.task, VK_SHADER_STAGE_TASK_BIT_EXT);
        stage(d.mesh, VK_SHADER_STAGE_MESH_BIT_EXT);
    } else {
        stage(d.vertex, VK_SHADER_STAGE_VERTEX_BIT);
    }
    stage(d.fragment, VK_SHADER_STAGE_FRAGMENT_BIT);
    auto destroyModules = [&] {
        for (VkShaderModule m : modules) vkDestroyShaderModule(device, m, nullptr);
    };
    if (bad || stages.empty()) {
        destroyModules();
        return std::unexpected(err(ErrorCode::InvalidArgument, "SPIR-V must be a non-empty multiple of 4 bytes"));
    }

    VkFormat colors[8] = {};
    const uint32_t colorCount = std::min<uint32_t>(d.colorCount, 8);
    for (uint32_t i = 0; i < colorCount; ++i) colors[i] = toVk(d.colorFormats[i]);
    const FormatInfo depthInfo = formatInfo(d.depthFormat);
    VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rendering.colorAttachmentCount = colorCount;
    rendering.pColorAttachmentFormats = colors;
    if (depthInfo.flags & FormatFlag_Depth) rendering.depthAttachmentFormat = toVk(d.depthFormat);
    if (depthInfo.flags & FormatFlag_Stencil) rendering.stencilAttachmentFormat = toVk(d.depthFormat);

    VkPipelineVertexInputStateCreateInfo vertexInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    static constexpr VkPrimitiveTopology kTopology[] = {  // RHI-011, by core::Topology
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
        VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_POINT_LIST};
    assembly.topology = kTopology[size_t(d.topology)];
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = d.fill == FillMode::Wireframe ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
    raster.depthClampEnable = d.depthClamp;
    raster.depthBiasEnable = d.depthBias != 0 || d.depthBiasSlope != 0;
    raster.depthBiasConstantFactor = float(d.depthBias);
    raster.depthBiasSlopeFactor = d.depthBiasSlope;
    raster.depthBiasClamp = d.depthBiasClamp;
    VkPipelineRasterizationConservativeStateCreateInfoEXT conservative{
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_CONSERVATIVE_STATE_CREATE_INFO_EXT};
    conservative.conservativeRasterizationMode = VK_CONSERVATIVE_RASTERIZATION_MODE_OVERESTIMATE_EXT;
    if (d.conservative) raster.pNext = &conservative;
    raster.cullMode = d.cull == CullMode::Back    ? VK_CULL_MODE_BACK_BIT
                      : d.cull == CullMode::Front ? VK_CULL_MODE_FRONT_BIT
                                                  : VK_CULL_MODE_NONE;
    // With the viewport flipped to y-up (beginRendering), clockwise is front,
    // as in D3D12 and Metal's defaults.
    raster.frontFace = d.frontFace == FrontFace::Clockwise ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VkSampleCountFlagBits(d.sampleCount);  // RHI-013
    multisample.alphaToCoverageEnable = d.alphaToCoverage;
    const VkSampleMask sampleMask = d.sampleMask;
    multisample.pSampleMask = &sampleMask;
    VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depth.depthTestEnable = (depthInfo.flags & FormatFlag_Depth) && d.depthTest ? VK_TRUE : VK_FALSE;
    depth.depthWriteEnable = depth.depthTestEnable && d.depthWrite;
    depth.depthCompareOp = vkCompare(d.depthCompare, VK_COMPARE_OP_GREATER_OR_EQUAL);  // default: reversed-Z
    if (d.stencil && (depthInfo.flags & FormatFlag_Stencil)) {  // RHI-011
        depth.stencilTestEnable = VK_TRUE;
        for (int f = 0; f < 2; ++f) {
            const StencilFace& in = f ? d.stencilBack : d.stencilFront;
            VkStencilOpState& o = f ? depth.back : depth.front;
            o.failOp = vkStencil(in.fail);
            o.depthFailOp = vkStencil(in.depthFail);
            o.passOp = vkStencil(in.pass);
            o.compareOp = vkCompare(in.compare, VK_COMPARE_OP_ALWAYS);
            o.compareMask = d.stencilReadMask;
            o.writeMask = d.stencilWriteMask;
        }
    }
    VkPipelineColorBlendAttachmentState blends[8] = {};
    for (uint32_t i = 0; i < colorCount; ++i) {
        VkPipelineColorBlendAttachmentState& b = blends[i];
        b.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
                           VK_COLOR_COMPONENT_A_BIT;
        if (d.perTargetBlend) {  // RHI-011
            const ColorTargetBlend& t = d.targets[i];
            b.blendEnable = t.enable;
            b.srcColorBlendFactor = vkFactor(t.srcColor, true);
            b.dstColorBlendFactor = vkFactor(t.dstColor, false);
            b.colorBlendOp = vkBlendOp(t.colorOp);
            b.srcAlphaBlendFactor = vkFactor(t.srcAlpha, true);
            b.dstAlphaBlendFactor = vkFactor(t.dstAlpha, false);
            b.alphaBlendOp = vkBlendOp(t.alphaOp);
            if (t.writeOff & ColorWriteOff_R) b.colorWriteMask &= ~VK_COLOR_COMPONENT_R_BIT;
            if (t.writeOff & ColorWriteOff_G) b.colorWriteMask &= ~VK_COLOR_COMPONENT_G_BIT;
            if (t.writeOff & ColorWriteOff_B) b.colorWriteMask &= ~VK_COLOR_COMPONENT_B_BIT;
            if (t.writeOff & ColorWriteOff_A) b.colorWriteMask &= ~VK_COLOR_COMPONENT_A_BIT;
        } else if (d.blend != BlendMode::Opaque) {
            b.blendEnable = VK_TRUE;
            b.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
            b.dstColorBlendFactor =
                d.blend == BlendMode::Additive ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            b.colorBlendOp = b.alphaBlendOp = VK_BLEND_OP_ADD;
            b.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            b.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        }
    }
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = colorCount;
    blend.pAttachments = blends;
    VkDynamicState dynamic[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
                                VK_DYNAMIC_STATE_BLEND_CONSTANTS};
    VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dyn.dynamicStateCount = 4;
    dyn.pDynamicStates = dynamic;

    VkGraphicsPipelineCreateInfo gpci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gpci.pNext = &rendering;
    gpci.stageCount = uint32_t(stages.size());
    gpci.pStages = stages.data();
    // A mesh pipeline has no vertex input or input assembly.
    gpci.pVertexInputState = mesh ? nullptr : &vertexInput;
    gpci.pInputAssemblyState = mesh ? nullptr : &assembly;
    gpci.pViewportState = &viewport;
    gpci.pRasterizationState = &raster;
    gpci.pMultisampleState = &multisample;
    gpci.pDepthStencilState = &depth;
    gpci.pColorBlendState = &blend;
    gpci.pDynamicState = &dyn;
    gpci.layout = layout;
    VkPipeline pipeline;
    VkResult vr = vkCreateGraphicsPipelines(device, vkCache(d.cache), 1, &gpci, nullptr, &pipeline);
    destroyModules();
    if (vr != VK_SUCCESS) return std::unexpected(err(ErrorCode::InvalidArgument, "vkCreateGraphicsPipelines failed"));
    if (d.debugName) name(VK_OBJECT_TYPE_PIPELINE, uint64_t(pipeline), d.debugName);
    std::unique_lock lock(m_mutex);
    RawHandle h = m_pipelines.acquire({pipeline, VK_PIPELINE_BIND_POINT_GRAPHICS});
    if (h.index == kInvalidIndex) {
        Grave g{};
        g.pipeline = pipeline;
        pushGrave(std::move(g));
        return std::unexpected(err(ErrorCode::OutOfMemory, "pipeline table full"));
    }
    return typed<PipelineHandle>(h);
}

// ---- rendering, draws, texture copies (stage 2) ----------------------------------------

void VulkanCommandList::beginRendering(const RenderingDesc& d) {
    VkRenderingAttachmentInfo colors[8] = {};
    const uint32_t count = std::min<uint32_t>(d.colorCount, 8);
    for (uint32_t i = 0; i < count; ++i) {
        TextureInfo t;
        if (!m_dev.attachment(d.colors[i].texture, t)) return;  // validation has said why
        VkRenderingAttachmentInfo& a = colors[i];
        a.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        a.imageView = t.targetView;
        a.imageLayout = toVk(Layout::ColorTarget, Format::RGBA8Unorm, m_dev.unifiedLayouts());  // the caller's ColorTarget
        a.loadOp = d.colors[i].clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        a.storeOp = d.colors[i].store ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
        TextureInfo r;  // RHI-013: resolved in the pass (it is in ColorTarget, like an attachment)
        if (d.colors[i].resolve.valid() && m_dev.texture(d.colors[i].resolve, r)) {
            a.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
            a.resolveImageView = r.targetView;
            a.resolveImageLayout = a.imageLayout;
        }
        std::memcpy(a.clearValue.color.float32, d.colors[i].clearColor, sizeof(float) * 4);
    }
    VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    TextureInfo dt;
    const bool hasDepth = d.depth.valid() && m_dev.attachment(d.depth, dt);
    if (hasDepth) {
        depth.imageView = dt.targetView;
        depth.imageLayout = m_dev.unifiedLayouts() ? VK_IMAGE_LAYOUT_GENERAL
                                                   : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;  // DepthTarget
        depth.loadOp = d.clearDepth ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        depth.storeOp = d.storeDepth ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.clearValue.depthStencil = {d.clearDepthValue, 0};
        TextureInfo rt;  // RHI-068: resolved in the pass, in the depth layout like an attachment
        if (d.depthResolveMode != RenderingDesc::DepthResolve::None && m_dev.capabilities().has(Feature::DepthResolve) &&
            m_dev.texture(d.depthResolve, rt)) {
            depth.resolveMode = d.depthResolveMode == RenderingDesc::DepthResolve::Min ? VK_RESOLVE_MODE_MIN_BIT
                                                                                        : VK_RESOLVE_MODE_MAX_BIT;
            depth.resolveImageView = rt.targetView;
            depth.resolveImageLayout = depth.imageLayout;
        }
    }
    const bool hasStencil = hasDepth && (formatInfo(dt.format).flags & FormatFlag_Stencil);
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, {d.width, d.height}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = count;
    ri.pColorAttachments = colors;
    ri.pDepthAttachment = hasDepth ? &depth : nullptr;
    // The stencil aspect is the same attachment, never resolved (RHI-068:
    // MIN and MAX are depth-only resolve modes).
    VkRenderingAttachmentInfo stencil = depth;
    stencil.resolveMode = VK_RESOLVE_MODE_NONE;
    stencil.resolveImageView = VK_NULL_HANDLE;
    ri.pStencilAttachment = hasStencil ? &stencil : nullptr;
    vkCmdBeginRendering(m_cb, &ri);
    m_inPass = true;
    for (Format& f : m_passFormats) f = Format::Unknown;  // RHI-065
    for (uint32_t i = 0; i < count; ++i) {
        TextureInfo t;
        if (m_dev.attachment(d.colors[i].texture, t)) m_passFormats[i] = t.format;
    }
    if (hasDepth) m_passFormats[8] = dt.format;
    m_passWidth = d.width;
    m_passHeight = d.height;
    // y up, as on Metal and D3D12: a negative-height viewport (core since 1.1).
    VkViewport vp{0, float(d.height), float(d.width), -float(d.height), 0, 1};
    VkRect2D scissor{{0, 0}, {d.width, d.height}};
    vkCmdSetViewport(m_cb, 0, 1, &vp);
    vkCmdSetScissor(m_cb, 0, 1, &scissor);
}

// RHI-065: native in Vulkan, in the pass's own coordinates (y down: no flip).
void VulkanCommandList::clearAttachment(uint32_t attachment, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                                        const float color[4], float depth, uint8_t stencil) {
    const Format f = attachment <= 8 ? m_passFormats[attachment] : Format::Unknown;
    if (clearAttachmentProblem(m_inPass, attachment, f, x, y, width, height, m_passWidth, m_passHeight) || !width ||
        !height)
        return;  // validation has said why
    VkClearAttachment a{};
    if (attachment < 8) {
        a.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        a.colorAttachment = attachment;
        std::memcpy(a.clearValue.color.float32, color, sizeof(float) * 4);
    } else {
        a.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        if (formatInfo(f).flags & FormatFlag_Stencil) a.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
        a.clearValue.depthStencil = {depth, stencil};
    }
    const VkClearRect r{{{int32_t(x), int32_t(y)}, {width, height}}, 0, 1};
    vkCmdClearAttachments(m_cb, 1, &a, 1, &r);
}

// Only a pass that began: one refused for a dead handle (validation has said
// why) must not end someone else's.
void VulkanCommandList::endRendering() {
    if (m_inPass) vkCmdEndRendering(m_cb);
    m_inPass = false;
}

// A direct draw: its draw ID in word 0, and words 16-17 zero so the shader
// takes the bases from the draw's built-ins.
void VulkanCommandList::directDrawRoot(uint32_t drawId) {
    vkCmdPushConstants(m_cb, m_dev.layout, VK_SHADER_STAGE_ALL, kDrawIdRootWord * 4, 4, &drawId);
    if (m_indirectWords) {
        const uint32_t zeros[2] = {};
        vkCmdPushConstants(m_cb, m_dev.layout, VK_SHADER_STAGE_ALL, kIndirectWord * 4, 8, zeros);
        m_indirectWords = false;
    }
}

void VulkanCommandList::drawInstanced(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex,
                                      uint32_t firstInstance, uint32_t drawId) {
    if (!m_inPass) return;
    directDrawRoot(drawId);
    vkCmdDraw(m_cb, vertexCount, instanceCount, firstVertex, firstInstance);
}

bool VulkanCommandList::bindIndexBuffer() {
    VkBuffer ib = m_dev.buffer(m_index);
    if (!ib) return false;
    vkCmdBindIndexBuffer(m_cb, ib, m_indexOffset, m_indexType == IndexType::Uint16 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
    return true;
}

// RHI-012.
void VulkanCommandList::drawIndexed(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex,
                                    int32_t vertexOffset, uint32_t firstInstance, uint32_t drawId) {
    if (!m_inPass || !bindIndexBuffer()) return;
    directDrawRoot(drawId);
    vkCmdDrawIndexed(m_cb, indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
}

// As the count calls: the shader reads its record (drawId, bases) through
// words 16-17; the API draw starts at the record's fourth word, whose last two
// words (reserved, zero) are Vulkan's own bases.
void VulkanCommandList::drawIndirect(BufferHandle args, uint64_t argsOffset, uint32_t drawCount) {
    VkBuffer ab = m_dev.buffer(args);
    if (!m_inPass || !ab || !drawCount) return;
    const uint32_t words[2] = {(args.index + 1) | (uint32_t(sizeof(DrawIndirect) / 4) << 24), uint32_t(argsOffset / 4)};
    vkCmdPushConstants(m_cb, m_dev.layout, VK_SHADER_STAGE_ALL, kIndirectWord * 4, 8, words);
    m_indirectWords = true;
    vkCmdDrawIndirect(m_cb, ab, argsOffset + offsetof(DrawIndirect, vertexCount), drawCount, sizeof(DrawIndirect));
}

void VulkanCommandList::drawIndexedIndirect(BufferHandle args, uint64_t argsOffset, uint32_t drawCount) {
    VkBuffer ab = m_dev.buffer(args);
    if (!m_inPass || !ab || !drawCount || !bindIndexBuffer()) return;
    const uint32_t words[2] = {(args.index + 1) | (uint32_t(sizeof(DrawIndexedIndirect) / 4) << 24),
                               uint32_t(argsOffset / 4)};
    vkCmdPushConstants(m_cb, m_dev.layout, VK_SHADER_STAGE_ALL, kIndirectWord * 4, 8, words);
    m_indirectWords = true;
    vkCmdDrawIndexedIndirect(m_cb, ab, argsOffset + offsetof(DrawIndexedIndirect, indexCount), drawCount,
                             sizeof(DrawIndexedIndirect));
}

// Each record is {drawId, VkDrawIndexedIndirectCommand} (rhi/indirect.h puts
// drawId first for D3D12's command signature), so Vulkan reads the records
// from their second word with the records' stride, and the shader finds the
// drawId through words 16-17 (kIndirectWord). The count stays on the GPU.
void VulkanCommandList::drawIndirectCount(BufferHandle args, uint64_t argsOffset, BufferHandle count,
                                          uint64_t countOffset, uint32_t maxDraws) {
    if (!count.valid()) return drawIndirect(args, argsOffset, maxDraws);
    VkBuffer ab = m_dev.buffer(args), cb = m_dev.buffer(count);
    if (!m_inPass || !ab || !cb || maxDraws == 0) return;
    const uint32_t words[2] = {(args.index + 1) | (uint32_t(sizeof(DrawIndirect) / 4) << 24), uint32_t(argsOffset / 4)};
    vkCmdPushConstants(m_cb, m_dev.layout, VK_SHADER_STAGE_ALL, kIndirectWord * 4, 8, words);
    m_indirectWords = true;
    vkCmdDrawIndirectCount(m_cb, ab, argsOffset + offsetof(DrawIndirect, vertexCount), cb, countOffset, maxDraws,
                           sizeof(DrawIndirect));
}
void VulkanCommandList::drawIndexedIndirectCount(BufferHandle indexBuffer, BufferHandle args, uint64_t argsOffset,
                                                 BufferHandle count, uint64_t countOffset, uint32_t maxDraws) {
    VkBuffer ib = m_dev.buffer(indexBuffer), ab = m_dev.buffer(args), cb = m_dev.buffer(count);
    if (!m_inPass || !ib || !ab || !cb || maxDraws == 0) return;
    vkCmdBindIndexBuffer(m_cb, ib, 0, VK_INDEX_TYPE_UINT32);
    // {records' index + 1 with the record's word count in the top byte, first word}
    const uint32_t words[2] = {(args.index + 1) | (uint32_t(sizeof(DrawIndexedIndirect) / 4) << 24),
                               uint32_t(argsOffset / 4)};
    vkCmdPushConstants(m_cb, m_dev.layout, VK_SHADER_STAGE_ALL, kIndirectWord * 4, 8, words);
    m_indirectWords = true;
    vkCmdDrawIndexedIndirectCount(m_cb, ab, argsOffset + offsetof(DrawIndexedIndirect, indexCount), cb, countOffset,
                                  maxDraws, sizeof(DrawIndexedIndirect));
}

void VulkanCommandList::drawMeshTasks(uint32_t x, uint32_t y, uint32_t z, uint32_t drawId) {
    if (!m_inPass || !m_dev.drawMeshTasksEXT) return;
    vkCmdPushConstants(m_cb, m_dev.layout, VK_SHADER_STAGE_ALL, kDrawIdRootWord * 4, 4, &drawId);
    if (m_indirectWords) {
        const uint32_t zeros[2] = {};
        vkCmdPushConstants(m_cb, m_dev.layout, VK_SHADER_STAGE_ALL, kIndirectWord * 4, 8, zeros);
        m_indirectWords = false;
    }
    m_dev.drawMeshTasksEXT(m_cb, x, y, z);
}

// As drawIndexedIndirectCount: {drawId, VkDrawMeshTasksIndirectCommandEXT}
// records, read from their second word; the shaders find the drawId through
// words 16-17, with a 4-word record stride.
void VulkanCommandList::drawMeshTasksIndirectCount(BufferHandle args, uint64_t argsOffset, BufferHandle count,
                                                   uint64_t countOffset, uint32_t maxDraws) {
    VkBuffer ab = m_dev.buffer(args), cb = m_dev.buffer(count);
    if (!m_inPass || !ab || !cb || maxDraws == 0 || !m_dev.drawMeshTasksIndirectCountEXT) return;
    const uint32_t words[2] = {(args.index + 1) | (uint32_t(sizeof(DispatchMeshIndirect) / 4) << 24),
                               uint32_t(argsOffset / 4)};
    vkCmdPushConstants(m_cb, m_dev.layout, VK_SHADER_STAGE_ALL, kIndirectWord * 4, 8, words);
    m_indirectWords = true;
    m_dev.drawMeshTasksIndirectCountEXT(m_cb, ab, argsOffset + offsetof(DispatchMeshIndirect, groupsX), cb, countOffset,
                                        maxDraws, sizeof(DispatchMeshIndirect));
}

// A copy row is `rowPitch` bytes: Vulkan wants it in texels, and a BC
// format's rows are 4-texel blocks (RHI-008).
// The pitch in blocks is exact: textureCopyProblem refused one that is not.
static VkBufferImageCopy copyRegion(const TextureInfo& t, const TextureRegion& r, uint64_t offset, uint32_t rowPitch) {
    const FormatInfo i = formatInfo(t.format);
    VkBufferImageCopy c{};
    c.bufferOffset = offset;
    c.bufferRowLength = i.bytesPerBlock ? rowPitch / i.bytesPerBlock * i.blockWidth : 0;
    // ABI 0.36: a layer range, or slices of a 3D texture; images tightly
    // `rows` apart (bufferImageHeight 0: the extent's height).
    c.imageSubresource = {sampledAspect(t.format), r.mip, r.layer, r.layerCount};
    c.imageOffset = {int32_t(r.x), int32_t(r.y), int32_t(r.z)};
    c.imageExtent = {r.width, r.height, r.depth};
    return c;
}

// RHI-015: the region resolved against the texture (validation reported a bad one).
static bool resolved(const TextureInfo& t, const TextureRegion& r, TextureRegion& out) {
    return !regionProblem(t.format, t.width, t.height, t.mips, t.layers, r, out, t.depth);
}

void VulkanCommandList::copyBufferToTexture(TextureHandle dst, const TextureRegion& wanted, BufferHandle src,
                                            uint64_t srcOffset, uint32_t rowPitch) {
    TextureInfo t;
    TextureRegion r;
    VkBuffer b = m_dev.buffer(src);
    if (!b || !m_dev.texture(dst, t) || !resolved(t, wanted, r)) return;
    if (textureCopyProblem(t.format, r.width, r.height, rowPitch, srcOffset, m_dev.bufferSize(src), r.depth,
                           r.layerCount))
        return;  // RHI-059: never recorded (copyRegion would truncate the pitch)
    VkBufferImageCopy c = copyRegion(t, r, srcOffset, rowPitch);
    // In the layout the subresource has here (CopyDst, Common or General: validation's rule).
    const Layout l = m_layouts.current(dst.index, {dst.generation, t.mips, t.layers, t.home}, r.mip, r.layer);
    vkCmdCopyBufferToImage(m_cb, b, t.image, toVk(l, t.format, m_dev.unifiedLayouts()), 1, &c);
}

void VulkanCommandList::copyTextureToBuffer(BufferHandle dst, uint64_t dstOffset, uint32_t rowPitch,
                                            TextureHandle src, const TextureRegion& wanted) {
    TextureInfo t;
    TextureRegion r;
    VkBuffer b = m_dev.buffer(dst);
    if (!b || !m_dev.texture(src, t) || !resolved(t, wanted, r)) return;
    if (textureCopyProblem(t.format, r.width, r.height, rowPitch, dstOffset, m_dev.bufferSize(dst), r.depth,
                           r.layerCount))
        return;  // RHI-059: never recorded
    VkBufferImageCopy c = copyRegion(t, r, dstOffset, rowPitch);
    // In the layout the subresource has here (CopySrc, Common or General: validation's rule).
    const Layout l = m_layouts.current(src.index, {src.generation, t.mips, t.layers, t.home}, r.mip, r.layer);
    vkCmdCopyImageToBuffer(m_cb, t.image, toVk(l, t.format, m_dev.unifiedLayouts()), b, 1, &c);
}

void VulkanCommandList::copyTexture(TextureHandle dst, const TextureRegion& dstAt, TextureHandle src,
                                    const TextureRegion& srcRegion) {
    TextureInfo d, s;
    TextureRegion sr, dr;
    if (!m_dev.texture(dst, d) || !m_dev.texture(src, s) || d.format != s.format || !resolved(s, srcRegion, sr)) return;
    TextureRegion at = dstAt;
    at.width = sr.width;
    at.height = sr.height;
    at.depth = sr.depth;
    at.layerCount = sr.layerCount;
    if (!resolved(d, at, dr)) return;
    VkImageCopy c{};
    c.srcSubresource = {aspects(s.format), sr.mip, sr.layer, sr.layerCount};
    c.srcOffset = {int32_t(sr.x), int32_t(sr.y), int32_t(sr.z)};
    c.dstSubresource = {aspects(d.format), dr.mip, dr.layer, dr.layerCount};
    c.dstOffset = {int32_t(dr.x), int32_t(dr.y), int32_t(dr.z)};
    c.extent = {sr.width, sr.height, sr.depth};
    const bool unified = m_dev.unifiedLayouts();
    const Layout ls = m_layouts.current(src.index, {src.generation, s.mips, s.layers, s.home}, sr.mip, sr.layer);
    const Layout ld = m_layouts.current(dst.index, {dst.generation, d.mips, d.layers, d.home}, dr.mip, dr.layer);
    vkCmdCopyImage(m_cb, s.image, toVk(ls, s.format, unified), d.image, toVk(ld, d.format, unified), 1, &c);
}

void VulkanCommandList::clearBuffer(BufferHandle buffer, uint64_t offset, uint64_t size, uint32_t value) {
    VkBuffer b = m_dev.buffer(buffer);
    if (!b || offset % 4 || size % 4 || !size || bufferRangeProblem(m_dev.bufferSize(buffer), offset, size)) return;
    vkCmdFillBuffer(m_cb, b, offset, size, value);
}

// RHI-015: Vulkan clears an image outside a pass in TRANSFER_DST (or
// GENERAL); the caller has it in ColorTarget or DepthTarget, as for a pass
// that clears. So: to TRANSFER_DST, clear, and back, all on that subresource.
void VulkanCommandList::clearTexture(TextureHandle texture, uint32_t mip, uint32_t layer, const float color[4],
                                     float depth, uint8_t stencil) {
    TextureInfo t;
    TextureRegion r;
    if (!m_dev.texture(texture, t) || !resolved(t, TextureRegion{.mip = mip, .layer = layer}, r)) return;
    const FormatInfo fi = formatInfo(t.format);
    const bool isDepth = (fi.flags & FormatFlag_Depth) != 0;
    const bool unified = m_dev.unifiedLayouts();
    const Layout here = m_layouts.current(texture.index, {texture.generation, t.mips, t.layers, t.home}, mip, layer);
    const VkImageLayout from = toVk(here, t.format, unified);
    const VkImageLayout clearLayout = from == VK_IMAGE_LAYOUT_GENERAL ? VK_IMAGE_LAYOUT_GENERAL
                                                                      : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const VkImageSubresourceRange range{aspects(t.format), mip, 1, layer, 1};
    const VkPipelineStageFlags2 targetStages =
        isDepth ? VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT
                : VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    const VkAccessFlags2 targetAccess = isDepth ? VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                                      VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT
                                                : VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                                                      VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT;
    auto barrier = [&](VkPipelineStageFlags2 srcStages, VkAccessFlags2 srcAccess, VkImageLayout oldLayout,
                       VkPipelineStageFlags2 dstStages, VkAccessFlags2 dstAccess, VkImageLayout newLayout) {
        VkImageMemoryBarrier2 ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        ib.srcStageMask = srcStages;
        ib.srcAccessMask = srcAccess;
        ib.dstStageMask = dstStages;
        ib.dstAccessMask = dstAccess;
        ib.oldLayout = oldLayout;
        ib.newLayout = newLayout;
        ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.image = t.image;
        ib.subresourceRange = range;
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.imageMemoryBarrierCount = 1;
        dep.pImageMemoryBarriers = &ib;
        vkCmdPipelineBarrier2(m_cb, &dep);
    };
    barrier(targetStages, targetAccess, from, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            clearLayout);
    if (isDepth) {
        const VkClearDepthStencilValue v{depth, stencil};
        vkCmdClearDepthStencilImage(m_cb, t.image, clearLayout, &v, 1, &range);
    } else {
        VkClearColorValue v{};
        for (int k = 0; k < 4; ++k) {
            if (!(fi.flags & FormatFlag_Integer)) v.float32[k] = color[k];
            else if (fi.flags & FormatFlag_Signed) v.int32[k] = int32_t(color[k]);
            else v.uint32[k] = uint32_t(std::max(color[k], 0.0f));
        }
        vkCmdClearColorImage(m_cb, t.image, clearLayout, &v, 1, &range);
    }
    barrier(VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, clearLayout, targetStages, targetAccess,
            from);
}

// ---- queries (RHI-020) ----------------------------------------------------------
void VulkanCommandList::beginQuery(QueryHeapHandle heap, uint32_t index) {
    const QueryPool q = m_dev.queryPool(heap);
    if (!q.pool || index >= q.count) return;
    vkResetQueryPool(m_dev.device, q.pool, index, 1);  // from the CPU (hostQueryReset): see createQueryHeap
    vkCmdBeginQuery(m_cb, q.pool, index, q.type == QueryType::Occlusion ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
}
void VulkanCommandList::endQuery(QueryHeapHandle heap, uint32_t index) {
    const QueryPool q = m_dev.queryPool(heap);
    if (!q.pool || index >= q.count) return;
    vkCmdEndQuery(m_cb, q.pool, index);
}
void VulkanCommandList::resolveQueries(QueryHeapHandle heap, uint32_t first, uint32_t count, BufferHandle dst,
                                       uint64_t offset) {
    const QueryPool q = m_dev.queryPool(heap);
    VkBuffer b = m_dev.buffer(dst);
    if (!q.pool || !b || q.type == QueryType::PipelineStatistics || !rangeInside(first, count, q.count) || !count ||
        bufferRangeProblem(m_dev.bufferSize(dst), offset, uint64_t(count) * 8))
        return;
    // Ordered after the queries by the caller's barrier; WAIT makes the copy
    // wait for results still being written (it is on the GPU timeline).
    vkCmdCopyQueryPoolResults(m_cb, q.pool, first, count, b, offset, 8,
                              VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
}

// ---- debug labels (RHI-016) --------------------------------------------------
static VkDebugUtilsLabelEXT vkLabel(const char* name, const float* color) {
    VkDebugUtilsLabelEXT l{VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT};
    l.pLabelName = name ? name : "";
    if (color)
        for (int k = 0; k < 4; ++k) l.color[k] = color[k];
    return l;
}
void VulkanCommandList::beginLabel(const char* name, const float* color) {
    if (!m_dev.beginLabel) return;
    const VkDebugUtilsLabelEXT l = vkLabel(name, color);
    m_dev.beginLabel(m_cb, &l);
}
void VulkanCommandList::endLabel() {
    if (m_dev.endLabel) m_dev.endLabel(m_cb);
}
void VulkanCommandList::insertLabel(const char* name, const float* color) {
    if (!m_dev.insertLabel) return;
    const VkDebugUtilsLabelEXT l = vkLabel(name, color);
    m_dev.insertLabel(m_cb, &l);
}

// RHI-022: one build or update, at the acceleration-structure build stage.
void VulkanCommandList::buildAccelStruct(const AccelBuildDesc& d) {
    if (!m_dev.rayQuery()) return;
    const VkAccelerationStructureKHR dst = m_dev.accel(d.dst);
    const VkAccelerationStructureKHR src = d.src.valid() ? m_dev.accel(d.src) : VK_NULL_HANDLE;
    const uint64_t scratchAddress = m_dev.bufferAddress(d.scratch);
    if (!dst || (d.src.valid() && !src) || !scratchAddress) return;  // validation reports
    // The arrays a build names are kept until the list is reused: lavapipe
    // (Mesa 26.0) replays recorded commands at submit and reads them then,
    // not when recorded as the spec has it.
    m_accelBuilds.push_back(std::make_unique<AccelGeometry>());
    AccelGeometry& g = *m_accelBuilds.back();
    if (m_dev.accelGeometry(d.inputs, g)) return;
    g.info.mode = src ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    g.info.srcAccelerationStructure = src;
    g.info.dstAccelerationStructure = dst;
    const uint64_t align = m_dev.accelScratchAlign();
    g.info.scratchData.deviceAddress = (scratchAddress + d.scratchOffset + align - 1) / align * align;
    const VkAccelerationStructureBuildRangeInfoKHR* ranges = g.ranges.data();
    m_dev.cmdBuildAccel(m_cb, 1, &g.info, &ranges);
}

void VulkanCommandList::writeTimestamp(TimestampHeapHandle heap, uint32_t index) {
    if (!m_dev.timestampsOn(m_queue)) return;  // no feature: records nothing
    const TimestampPool t = m_dev.timestampPool(heap);
    if (!t.pool || index >= t.count) return;
    m_resets.emplace_back(t.pool, index);
    // After every earlier command in the list, wherever it is: inside a pass,
    // after the pass's work so far (Metal records after the fragment stage).
    vkCmdWriteTimestamp2(m_cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, t.pool, index);
}

}  // namespace

Result<std::unique_ptr<Device>> createVulkanDevice(const BackendOptions& options) { return VulkanDevice::create(options); }

}  // namespace rhi::core::detail
