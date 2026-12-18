// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// rhi/bindless.slang — the shader half of the bindless heaps (axiom 2).
//
// A handle's `index` is the shader index: pass it in a root-constant word or a
// GPU buffer, and fetch the resource here. The same source compiles for every
// tier-L backend; only the lowering differs (design-api §4.8):
//
//   Metal   buffer 1 holds one 64-bit entry per index (a texture's
//           MTLResourceID, a buffer's GPU address), buffer 2 one MTLResourceID
//           per sampler. Slang's Metal DescriptorHandle<T> IS that 64-bit
//           value, so the heap is read as an array of one-handle structs,
//           reinterpreted per use from the heap's own address: one buffer
//           parameter, any number of resource types.
//   D3D12   ResourceDescriptorHeap[] / SamplerDescriptorHeap[] (SM 6.6);
//           buffers are raw views (RhiBuffer below).
//   Vulkan  Slang's default descriptor-indexing array.
//
// Divergent indices (two materials in one draw) must be marked: wrap the
// RESULT in nonuniform(), e.g. nonuniform(rhi_texture(i)).Sample(...). Inside
// a helper the decoration is silently dropped (study 008 §5).
module rhi_bindless;

import rhi.indirect;

struct HeapEntry<T : IOpaqueDescriptor> { DescriptorHandle<T> handle; }

// Declared for Metal; the other targets never reference them. The resource
// heap is declared writable because Slang takes __getAddress only of a
// writable buffer; Apple's compiler then warns "writable resources in non-void
// vertex function" for every vertex shader. Harmless: the heap's entries are
// only read, and a buffer reached through one is writable by design.
RWStructuredBuffer<uint64_t> rhi_resourceHeap : register(u1);
StructuredBuffer<HeapEntry<SamplerState>> rhi_samplerHeap : register(t2);

// Any resource type the heap can hold: textures, buffers, RW variants. A
// handle converts implicitly to its resource at a concrete type:
//   RWTexture2D<float> t = rhi_resource<RWTexture2D<float>>(i);
public DescriptorHandle<T> rhi_resource<T : IOpaqueDescriptor>(uint index)
{
    __target_switch
    {
    case metal:
        uint64_t* base = __getAddress(rhi_resourceHeap[0]);
        return ((HeapEntry<T>*)base)[index].handle;
    default:
        return DescriptorHandle<T>(uint2(index, 0));
    }
}

public SamplerState rhi_sampler(uint index)
{
    __target_switch
    {
    case metal:
        return rhi_samplerHeap[index].handle;
    default:
        return DescriptorHandle<SamplerState>(uint2(index, 0));
    }
}

// RHI-066: a comparison sampler (RhiSamplerDesc.compare), for SampleCmp and
// SampleCmpLevelZero: reversed-Z shadow maps compare GREATER_EQUAL.
// On Metal both are a `sampler`: the sampler heap, bound a second time at
// buffer 3, read as the other type (one binding would overlap rhi_samplerHeap).
StructuredBuffer<HeapEntry<SamplerComparisonState>> rhi_samplerCmpHeap : register(t3);
public SamplerComparisonState rhi_samplerCmp(uint index)
{
    __target_switch
    {
    case metal:
        return rhi_samplerCmpHeap[index].handle;
    default:
        return DescriptorHandle<SamplerComparisonState>(uint2(index, 0));
    }
}

public Texture2D rhi_texture(uint index) { return rhi_resource<Texture2D>(index); }

// RHI-013: a multisampled texture (sample_count > 1, SAMPLED usage), read a
// sample at a time with rhi_loadMS below.
public Texture2DMS<float4> rhi_textureMS(uint index) { return rhi_resource<Texture2DMS<float4>>(index); }

float4 rhi_metalReadMS(Texture2DMS<float4> t, uint2 p, uint sample)
{
    __target_switch { case metal: __intrinsic_asm "$0.read($1, $2)"; }
}

// Sample `sample` of pixel p. Prefer this to rhi_textureMS(i).Load: Slang
// (2026.19) lowers Load to read(int2, ...) on Metal, which Metal refuses.
public float4 rhi_loadMS(uint index, uint2 p, uint sample)
{
    Texture2DMS<float4> t = rhi_textureMS(index);
    __target_switch
    {
    case metal: return rhi_metalReadMS(t, p, sample);
    default: return t.Load(int2(p), int(sample));
    }
}

// ---- checked mode (RHI-031) -------------------------------------------------
// Compiled with -DRHI_CHECKED, every RhiBuffer load, store and atomic below,
// and the 64-bit image atomics, first look the slot up in a table the
// validation device keeps, and a failed check touches no memory: a load
// returns zero, a store or an atomic does nothing. The failure is recorded in
// the validation device's report buffer, which it reads when the CPU waits
// (rhiWait, rhiWaitIdle) and reports like any other validation error.
// Without the define this file compiles to the same bytes as before.
//
// Heap slot 0 is the table (two words per heap slot: a buffer or buffer
// view's size in bytes and 0; a storage texture mip's width and height); slot
// 1 is the report (word 0 a count, word 1 the table's length in slots, word 2
// RHI_CHECK_ON, then RHI_CHECK_RECORDS records of 8 words). The validation
// device creates both first, so they hold slots 0 and 1. Without it (a device
// with validation off) slot 1 is some other buffer, word 2 is not
// RHI_CHECK_ON, and the checks pass everything: checked shaders then behave
// as unchecked ones, at the cost of one load.
#ifdef RHI_CHECKED
static const uint RHI_CHECK_SIZES = 0;
static const uint RHI_CHECK_REPORT = 1;
static const uint RHI_CHECK_MAGIC = 0x31494852;  // "RHI1": the record is complete
static const uint RHI_CHECK_RECORDS = 64;
static const uint RHI_CHECK_LOAD = 1;
static const uint RHI_CHECK_STORE = 2;
static const uint RHI_CHECK_ATOMIC = 3;
static const uint RHI_CHECK_IMAGE = 4;  // an image atomic
static const uint RHI_CHECK_IMAGE_LOAD = 5;
static const uint RHI_CHECK_IMAGE_STORE = 6;
static const uint RHI_CHECK_NOT_IN_HEAP = 0xFFFFFFFF;
static const uint RHI_CHECK_ON = 0x4B434852;  // "RHCK", written by the validation device

uint rhi_checkReportWord(uint w)
{
    __target_switch
    {
    case hlsl:
        return rhi_resource<RWByteAddressBuffer>(RHI_CHECK_REPORT).Load(w * 4);
    default:
        RWStructuredBuffer<uint> r = rhi_resource<RWStructuredBuffer<uint>>(RHI_CHECK_REPORT);
        return r[w];
    }
}

void rhi_checkReportStore(uint w, uint value)
{
    __target_switch
    {
    case hlsl:
        rhi_resource<RWByteAddressBuffer>(RHI_CHECK_REPORT).Store(w * 4, value);
    default:
        RWStructuredBuffer<uint> r = rhi_resource<RWStructuredBuffer<uint>>(RHI_CHECK_REPORT);
        r[w] = value;
    }
}

// The table's entry for a heap slot; (0, RHI_CHECK_NOT_IN_HEAP) past its end.
uint2 rhi_checkEntry(uint index)
{
    if (index >= rhi_checkReportWord(1)) return uint2(0, RHI_CHECK_NOT_IN_HEAP);
    __target_switch
    {
    case hlsl:
        return rhi_resource<RWByteAddressBuffer>(RHI_CHECK_SIZES).Load<uint2>(index * 8);
    default:
        RWStructuredBuffer<uint2> t = rhi_resource<RWStructuredBuffer<uint2>>(RHI_CHECK_SIZES);
        return t[index];
    }
}

void rhi_checkFail(uint kind, uint index, uint a, uint b, uint2 entry)
{
    uint slot;
    __target_switch
    {
    case hlsl:
        rhi_resource<RWByteAddressBuffer>(RHI_CHECK_REPORT).InterlockedAdd(0, 1, slot);
    default:
        RWStructuredBuffer<uint> r = rhi_resource<RWStructuredBuffer<uint>>(RHI_CHECK_REPORT);
        InterlockedAdd(r[0], 1, slot);
    }
    if (slot >= RHI_CHECK_RECORDS) return;  // counted; the first ones are kept
    const uint base = 4 + slot * 8;
    rhi_checkReportStore(base + 1, kind);
    rhi_checkReportStore(base + 2, index);
    rhi_checkReportStore(base + 3, a);  // buffers: the element; images: x
    rhi_checkReportStore(base + 4, b);  // buffers: the element's bytes; images: y
    rhi_checkReportStore(base + 5, entry.x);
    rhi_checkReportStore(base + 6, entry.y);
    rhi_checkReportStore(base + 0, RHI_CHECK_MAGIC);
}

// Element k of `elementBytes` bytes lies inside the buffer (or view) at index.
bool rhi_checkBuffer(uint index, uint k, uint elementBytes, uint kind)
{
    if (rhi_checkReportWord(2) != RHI_CHECK_ON) return true;  // no validation device: unchecked
    const uint2 e = rhi_checkEntry(index);
    const bool ok = e.y == 0 && k < e.x / elementBytes;  // no overflow: k is never multiplied
    if (!ok) rhi_checkFail(kind, index, k, elementBytes, e);
    return ok;
}

// Pixel c lies inside the storage texture mip at index.
bool rhi_checkImage(uint index, uint2 c, uint kind = RHI_CHECK_IMAGE)
{
    if (rhi_checkReportWord(2) != RHI_CHECK_ON) return true;  // no validation device: unchecked
    const uint2 e = rhi_checkEntry(index);
    const bool ok = e.y != 0 && e.y != RHI_CHECK_NOT_IN_HEAP && c.x < e.x && c.y < e.y;
    if (!ok) rhi_checkFail(kind, index, c.x, c.y, e);
    return ok;
}
#endif

// A buffer in the heap, read and written as an array of T:
//   let b = rhi_buffer<Material>(i);  Material m = b[k];  b[k] = m;
// One buffer may be read as different T in different shaders, so the heap
// entry carries no element size: on D3D12 it is a raw (byte-address) view,
// because a structured view's stride must match the shader's struct
// (design-api §4.6g); on Metal it is the buffer's GPU address; on Vulkan a
// storage buffer. Element k is at byte k * sizeof(T): keep T's members 4-byte
// scalars and 16-byte vectors so every target lays it out the same.
public struct RhiBuffer<T>
{
    public uint index;

    public __subscript(uint k) -> T
    {
        get
        {
#ifdef RHI_CHECKED
            if (!rhi_checkBuffer(index, k, sizeof(T), RHI_CHECK_LOAD)) { T zero = {}; return zero; }
#endif
            __target_switch
            {
            case hlsl:
                return rhi_resource<RWByteAddressBuffer>(index).Load<T>(k * sizeof(T));
            default:
                RWStructuredBuffer<T> s = rhi_resource<RWStructuredBuffer<T>>(index);
                return s[k];
            }
        }
        [nonmutating] set
        {
#ifdef RHI_CHECKED
            if (!rhi_checkBuffer(index, k, sizeof(T), RHI_CHECK_STORE)) return;
#endif
            __target_switch
            {
            case hlsl:
                rhi_resource<RWByteAddressBuffer>(index).Store<T>(k * sizeof(T), newValue);
            default:
                RWStructuredBuffer<T> s = rhi_resource<RWStructuredBuffer<T>>(index);
                s[k] = newValue;
            }
        }
    }
}

public RhiBuffer<T> rhi_buffer<T>(uint index)
{
    RhiBuffer<T> b;
    b.index = index;
    return b;
}

// Adds `value` to word k atomically and returns the word's previous value:
// GPU culling's "append a draw" (count = atomicAdd(counter, 0, 1)).
public uint rhi_atomicAdd(RhiBuffer<uint> b, uint k, uint value)
{
    uint previous;
#ifdef RHI_CHECKED
    if (!rhi_checkBuffer(b.index, k, 4, RHI_CHECK_ATOMIC)) return 0;
#endif
    __target_switch
    {
    case hlsl:
        rhi_resource<RWByteAddressBuffer>(b.index).InterlockedAdd(k * 4, value, previous);
    default:
        RWStructuredBuffer<uint> s = rhi_resource<RWStructuredBuffer<uint>>(b.index);
        InterlockedAdd(s[k], value, previous);
    }
    return previous;
}

// RHI-046: word k becomes min(word, value) or max(word, value); returns the
// previous word. Unsigned: compare floats through an order-preserving map
// (bits ^ (sign ? 0xFFFFFFFF : 0x80000000)). Found missing by the compute
// acceptance program (bounds of a particle set), which needed them.
public uint rhi_atomicMin(RhiBuffer<uint> b, uint k, uint value)
{
    uint previous;
#ifdef RHI_CHECKED
    if (!rhi_checkBuffer(b.index, k, 4, RHI_CHECK_ATOMIC)) return 0;
#endif
    __target_switch
    {
    case hlsl:
        rhi_resource<RWByteAddressBuffer>(b.index).InterlockedMin(k * 4, value, previous);
    default:
        RWStructuredBuffer<uint> s = rhi_resource<RWStructuredBuffer<uint>>(b.index);
        InterlockedMin(s[k], value, previous);
    }
    return previous;
}
public uint rhi_atomicMax(RhiBuffer<uint> b, uint k, uint value)
{
    uint previous;
#ifdef RHI_CHECKED
    if (!rhi_checkBuffer(b.index, k, 4, RHI_CHECK_ATOMIC)) return 0;
#endif
    __target_switch
    {
    case hlsl:
        rhi_resource<RWByteAddressBuffer>(b.index).InterlockedMax(k * 4, value, previous);
    default:
        RWStructuredBuffer<uint> s = rhi_resource<RWStructuredBuffer<uint>>(b.index);
        InterlockedMax(s[k], value, previous);
    }
    return previous;
}

// ---- 64-bit atomics (Feature::Atomic64) -------------------------------------
// The visibility buffer's operations: keep the largest (or smallest) 64-bit
// value, e.g. (depth << 32) | triangle ID, without returning the old one.
// Non-returning on purpose: Metal has 64-bit min/max only in that form, and
// it is all a rasterizer needs.

// A 64-bit storage texture (Format::R64Uint), read through its per-mip
// storage index: rhi_image64(i)[pixel]. On Vulkan the image is declared R64ui
// (Vulkan's rule for 64-bit image atomics); on D3D12 it is an R32G32_UINT
// view, on Metal an RG32Uint texture.
public typealias RhiImage64 = _Texture<uint64_t, __Shape2D, 0, 0, 0, 1, 0, 0, 40 /* r64ui */>;
#ifdef RHI_CHECKED
// Checked (RHI-031): rhi_image64(i)[pixel] reads and writes through a check;
// the call reads the same. Hold the result with `let`, not as RhiImage64.
public struct RhiCheckedImage64
{
    public uint index;
    public __subscript(uint2 c) -> uint64_t
    {
        get
        {
            if (!rhi_checkImage(index, c, RHI_CHECK_IMAGE_LOAD)) return 0;
            return rhi_resource<RhiImage64>(index)[c];
        }
        [nonmutating] set
        {
            if (!rhi_checkImage(index, c, RHI_CHECK_IMAGE_STORE)) return;
            RhiImage64 t = rhi_resource<RhiImage64>(index);
            t[c] = newValue;
        }
    }
}
public RhiCheckedImage64 rhi_image64(uint index) { RhiCheckedImage64 r; r.index = index; return r; }
#else
public RhiImage64 rhi_image64(uint index) { return rhi_resource<RhiImage64>(index); }
#endif

// A 2D storage texture of T, through its per-mip storage index:
//   let img = rhi_image<float>(i);  float v = img[p];  img[p] = v;
// Unchecked, it is the RWTexture2D<T> itself. Checked (RHI-031), loads and
// stores are checked against the mip's extent (a failed load returns zero, a
// failed store does nothing), and GetDimensions works as on the texture.
#ifdef RHI_CHECKED
public struct RhiImage<T : ITexelElement>
{
    public uint index;
    public __subscript(uint2 c) -> T
    {
        get
        {
            if (!rhi_checkImage(index, c, RHI_CHECK_IMAGE_LOAD)) { T zero = {}; return zero; }
            return rhi_resource<RWTexture2D<T>>(index)[c];
        }
        [nonmutating] set
        {
            if (!rhi_checkImage(index, c, RHI_CHECK_IMAGE_STORE)) return;
            RWTexture2D<T> t = rhi_resource<RWTexture2D<T>>(index);
            t[c] = newValue;
        }
    }
    public void GetDimensions(out uint width, out uint height)
    {
        rhi_resource<RWTexture2D<T>>(index).GetDimensions(width, height);
    }
}
public RhiImage<T> rhi_image<T : ITexelElement>(uint index) { RhiImage<T> r; r.index = index; return r; }
#else
public RWTexture2D<T> rhi_image<T : ITexelElement>(uint index) { return rhi_resource<RWTexture2D<T>>(index); }
#endif

void rhi_metalAtomicMax64(uint64_t* p, uint64_t v)
{
    __target_switch { case metal: __intrinsic_asm "atomic_max_explicit((device atomic_ulong*)($0), $1, memory_order_relaxed)"; }
}
void rhi_metalAtomicMin64(uint64_t* p, uint64_t v)
{
    __target_switch { case metal: __intrinsic_asm "atomic_min_explicit((device atomic_ulong*)($0), $1, memory_order_relaxed)"; }
}
void rhi_metalImageAtomicMax64(RhiImage64 t, uint2 c, uint64_t v)
{
    __target_switch { case metal: __intrinsic_asm "$0.atomic_max($1, $2)"; }
}
void rhi_metalImageAtomicMin64(RhiImage64 t, uint2 c, uint64_t v)
{
    __target_switch { case metal: __intrinsic_asm "$0.atomic_min($1, $2)"; }
}

// Word k (a uint64_t) of buffer b becomes max(word, value).
public void rhi_atomicMax64(RhiBuffer<uint64_t> b, uint k, uint64_t value)
{
#ifdef RHI_CHECKED
    if (!rhi_checkBuffer(b.index, k, 8, RHI_CHECK_ATOMIC)) return;
#endif
    __target_switch
    {
    case metal:
        RWStructuredBuffer<uint64_t> m = rhi_resource<RWStructuredBuffer<uint64_t>>(b.index);
        rhi_metalAtomicMax64(__getAddress(m[k]), value);
    case hlsl:
        rhi_resource<RWByteAddressBuffer>(b.index).InterlockedMaxU64(k * 8, value);
    default:
        RWStructuredBuffer<uint64_t> s = rhi_resource<RWStructuredBuffer<uint64_t>>(b.index);
        InterlockedMax(s[k], value);
    }
}

public void rhi_atomicMin64(RhiBuffer<uint64_t> b, uint k, uint64_t value)
{
#ifdef RHI_CHECKED
    if (!rhi_checkBuffer(b.index, k, 8, RHI_CHECK_ATOMIC)) return;
#endif
    __target_switch
    {
    case metal:
        RWStructuredBuffer<uint64_t> m = rhi_resource<RWStructuredBuffer<uint64_t>>(b.index);
        rhi_metalAtomicMin64(__getAddress(m[k]), value);
    case hlsl:
        rhi_resource<RWByteAddressBuffer>(b.index).InterlockedMinU64(k * 8, value);
    default:
        RWStructuredBuffer<uint64_t> s = rhi_resource<RWStructuredBuffer<uint64_t>>(b.index);
        InterlockedMin(s[k], value);
    }
}

// Pixel c of the 64-bit image at storage index `image` becomes max(pixel, value).
public void rhi_imageAtomicMax64(uint image, uint2 c, uint64_t value)
{
#ifdef RHI_CHECKED
    if (!rhi_checkImage(image, c)) return;
#endif
#ifdef RHI_CHECKED
    RhiImage64 t = rhi_resource<RhiImage64>(image);  // the checked wrapper is not a texture
#else
    RhiImage64 t = rhi_image64(image);
#endif
    __target_switch
    {
    case metal: rhi_metalImageAtomicMax64(t, c, value);
    default: InterlockedMax(t[c], value);
    }
}

public void rhi_imageAtomicMin64(uint image, uint2 c, uint64_t value)
{
#ifdef RHI_CHECKED
    if (!rhi_checkImage(image, c)) return;
#endif
#ifdef RHI_CHECKED
    RhiImage64 t = rhi_resource<RhiImage64>(image);  // the checked wrapper is not a texture
#else
    RhiImage64 t = rhi_image64(image);
#endif
    __target_switch
    {
    case metal: rhi_metalImageAtomicMin64(t, c, value);
    default: InterlockedMin(t[c], value);
    }
}
