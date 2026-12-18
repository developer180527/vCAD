// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// shader_reflect.h — RHI-037: a shader's thread-group size, read from its
// bytes, so the pipeline desc is never a second source of truth.
//
//   SPIR-V  the entry point's OpExecutionMode LocalSize (x y z), or
//           OpExecutionModeId LocalSizeId (ids of constants).
//   DXIL    the container's PSV0 part: PSVRuntimeInfo2's NumThreadsX/Y/Z,
//           written for compute, mesh and amplification shaders.
//   Metal   a metallib does not say. The build wraps a Slang metallib in a
//           small package that does (tools/rhi_threads, from the same source
//           compiled to SPIR-V); the Metal backend reads the package and
//           loads the metallib inside. A bare metallib (hand-written MSL,
//           which has no [numthreads]) needs the size in the desc.
//
// Only reads; any malformed or truncated input gives nullopt.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "core/resources.h"

namespace rhi::common {

using ThreadGroup = std::array<uint32_t, 3>;

// Sizes from untrusted bytes: saturate instead of wrapping, so an absurd
// declaration reads as huge (and fails a limit), never as small (RHI-043).
inline uint64_t satAdd(uint64_t a, uint64_t b) { return a > UINT64_MAX - b ? UINT64_MAX : a + b; }
inline uint64_t satMul(uint64_t a, uint64_t b) { return b && a > UINT64_MAX / b ? UINT64_MAX : a * b; }
inline uint64_t satAlign(uint64_t v, uint64_t a) {
    const uint64_t r = satAdd(v, a - 1);
    return r == UINT64_MAX ? UINT64_MAX : r / a * a;
}

struct EntryThreads {
    std::string name;
    ThreadGroup size;
};

// What a SPIR-V module says about its entry points (RHI-037, RHI-039).
struct SpirvEntry {
    std::string name;
    uint32_t model = 0;                   // the execution model (5: GLCompute)
    std::optional<ThreadGroup> size;      // nullopt: none, or not known here
    uint64_t workgroupBytes = 0;          // shared (groupshared) memory it uses
};

// Reads every entry point. `spec`: the specialisation constants the pipeline
// gives (resolved over their defaults); nullptr means they are not known yet,
// so a size that depends on one is reported as unknown (the Metal package
// build: Metal specialises later). nullopt when the module is malformed.
inline std::optional<std::vector<SpirvEntry>> spirvReflect(std::span<const std::byte> code,
                                                           const std::span<const core::SpecConstant>* spec) {
    if (code.size() < 20 || code.size() % 4) return std::nullopt;
    const size_t n = code.size() / 4;
    auto word = [&](size_t i) {
        uint32_t w;
        std::memcpy(&w, code.data() + i * 4, 4);
        return w;
    };
    if (word(0) != 0x07230203u) return std::nullopt;
    const uint32_t version = word(1);
    const bool interfaceHasAll = ((version >> 16) & 0xFF) > 1 || ((version >> 8) & 0xFF) >= 4;  // SPIR-V 1.4+
    constexpr uint32_t OpEntryPoint = 15, OpExecutionMode = 16, OpTypeBool = 20, OpTypeInt = 21, OpTypeFloat = 22,
                       OpTypeVector = 23, OpTypeMatrix = 24, OpTypeArray = 28, OpTypeStruct = 30, OpTypePointer = 32,
                       OpConstant = 43, OpSpecConstantTrue = 48, OpSpecConstantFalse = 49, OpSpecConstant = 50,
                       OpSpecConstantOp = 52, OpVariable = 59, OpDecorate = 71, OpExecutionModeId = 331;
    constexpr uint32_t LocalSize = 17, LocalSizeId = 38, DecorationSpecId = 1, StorageWorkgroup = 4;
    struct Entry {
        uint32_t model, id;
        std::string name;
        std::vector<uint32_t> interfaceIds;  // not "interface": a Windows macro
    };
    std::vector<Entry> entries;
    std::unordered_map<uint32_t, uint32_t> specIds;                       // result id -> SpecId
    std::unordered_map<uint32_t, std::pair<uint32_t, bool>> values;       // id -> (value, from a spec constant)
    std::unordered_map<uint32_t, std::pair<ThreadGroup, bool>> sizes;     // function -> (size, by id)
    std::unordered_map<uint32_t, uint64_t> typeBytes, typeAlign;
    std::unordered_map<uint32_t, uint32_t> pointee;                       // Workgroup pointer type -> pointee
    std::vector<std::pair<uint32_t, uint32_t>> workgroupVars;             // (variable, pointer type)
    struct Pending {
        uint32_t id, op, a, b;
    };
    std::vector<Pending> specOps;
    auto specValue = [&](uint32_t id, uint32_t fallback) {
        auto s = specIds.find(id);
        if (s != specIds.end() && spec)
            for (const core::SpecConstant& c : *spec)
                if (c.id == s->second) return c.value;
        return fallback;
    };
    // Constants that size arrays and groups: literals, spec constants, and the
    // integer spec-constant arithmetic Slang emits for array lengths.
    auto resolve = [&](uint32_t id) -> std::optional<std::pair<uint32_t, bool>> {
        auto v = values.find(id);
        if (v == values.end()) return std::nullopt;
        return v->second;
    };
    for (size_t i = 5; i < n;) {
        const uint32_t count = word(i) >> 16, op = word(i) & 0xFFFF;
        if (count == 0 || i + count > n) return std::nullopt;
        if (op == OpEntryPoint && count >= 4) {
            const char* name = reinterpret_cast<const char*>(code.data() + (i + 3) * 4);
            const size_t len = strnlen(name, (count - 3) * 4);
            Entry e{word(i + 1), word(i + 2), std::string(name, len), {}};
            for (size_t k = 3 + (len + 4) / 4; k < count; ++k) e.interfaceIds.push_back(word(i + k));
            entries.push_back(std::move(e));
        } else if ((op == OpExecutionMode || op == OpExecutionModeId) && count >= 6 &&
                   word(i + 2) == (op == OpExecutionMode ? LocalSize : LocalSizeId)) {
            sizes[word(i + 1)] = {{word(i + 3), word(i + 4), word(i + 5)}, op == OpExecutionModeId};
        } else if (op == OpDecorate && count >= 4 && word(i + 2) == DecorationSpecId) {
            specIds[word(i + 1)] = word(i + 3);
        } else if (op == OpConstant && count >= 4) {
            values[word(i + 2)] = {word(i + 3), false};
        } else if (op == OpSpecConstant && count >= 4) {
            values[word(i + 2)] = {specValue(word(i + 2), word(i + 3)), true};
        } else if ((op == OpSpecConstantTrue || op == OpSpecConstantFalse) && count >= 3) {
            values[word(i + 2)] = {specValue(word(i + 2), op == OpSpecConstantTrue), true};
        } else if (op == OpSpecConstantOp && count >= 6) {
            specOps.push_back({word(i + 2), word(i + 3), word(i + 4), word(i + 5)});
            const auto a = resolve(word(i + 4)), b = resolve(word(i + 5));
            if (a && b) {
                const uint32_t x = a->first, y = b->first;
                std::optional<uint32_t> r;
                switch (word(i + 3)) {
                    case 128: r = x + y; break;                     // IAdd
                    case 130: r = x - y; break;                     // ISub
                    case 132: r = x * y; break;                     // IMul
                    case 134: if (y) r = x / y; break;              // UDiv
                }
                if (r) values[word(i + 2)] = {*r, true};
            }
        } else if (op == OpTypeBool && count >= 2) {
            typeBytes[word(i + 1)] = typeAlign[word(i + 1)] = 4;
        } else if ((op == OpTypeInt || op == OpTypeFloat) && count >= 3) {
            typeBytes[word(i + 1)] = typeAlign[word(i + 1)] = std::max<uint32_t>(word(i + 2) / 8, 1);
        } else if ((op == OpTypeVector || op == OpTypeMatrix) && count >= 4) {
            typeBytes[word(i + 1)] = satMul(typeBytes[word(i + 2)], word(i + 3));
            typeAlign[word(i + 1)] = typeAlign[word(i + 2)];
        } else if (op == OpTypeArray && count >= 4) {
            const auto len = resolve(word(i + 3));
            // An unknown length (a spec constant left for later) counts as unknown size.
            typeBytes[word(i + 1)] = len && (spec || !len->second) ? satMul(typeBytes[word(i + 2)], len->first) : 0;
            typeAlign[word(i + 1)] = typeAlign[word(i + 2)];
        } else if (op == OpTypeStruct && count >= 2) {
            uint64_t bytes = 0, align = 1;
            for (size_t k = 2; k < count; ++k) {
                const uint64_t a = std::max<uint64_t>(typeAlign[word(i + k)], 1);
                bytes = satAdd(satAlign(bytes, a), typeBytes[word(i + k)]);
                align = std::max(align, a);
            }
            typeBytes[word(i + 1)] = satAlign(bytes, align);
            typeAlign[word(i + 1)] = align;
        } else if (op == OpTypePointer && count >= 4 && word(i + 2) == StorageWorkgroup) {
            pointee[word(i + 1)] = word(i + 3);
        } else if (op == OpVariable && count >= 4 && word(i + 3) == StorageWorkgroup) {
            workgroupVars.emplace_back(word(i + 2), word(i + 1));
        }
        i += count;
    }
    auto varBytes = [&](uint32_t pointerType) {
        auto p = pointee.find(pointerType);
        return p == pointee.end() ? uint64_t(0) : typeBytes[p->second];
    };
    std::vector<SpirvEntry> out;
    for (const Entry& e : entries) {
        SpirvEntry r{e.name, e.model, std::nullopt, 0};
        if (auto it = sizes.find(e.id); it != sizes.end()) {
            ThreadGroup size = it->second.first;
            bool known = true;
            if (it->second.second)
                for (int k = 0; k < 3; ++k) {
                    const auto v = resolve(size[k]);
                    if (!v || (v->second && !spec)) known = false;  // a spec constant: decided later
                    else size[k] = v->first;
                }
            if (known) r.size = size;
        }
        for (auto [var, type] : workgroupVars)
            if (!interfaceHasAll || std::find(e.interfaceIds.begin(), e.interfaceIds.end(), var) != e.interfaceIds.end())
                r.workgroupBytes = satAdd(r.workgroupBytes, varBytes(type));
        out.push_back(std::move(r));
    }
    return out;
}

// Every entry point of a SPIR-V module that states a thread-group size
// (compute, mesh, task) with no specialisation constant in it.
inline std::optional<std::vector<EntryThreads>> spirvThreadGroups(std::span<const std::byte> code) {
    auto all = spirvReflect(code, nullptr);
    if (!all) return std::nullopt;
    std::vector<EntryThreads> out;
    for (const SpirvEntry& e : *all)
        if (e.size) out.push_back({e.name, *e.size});
    return out;
}

// One entry's size, with the pipeline's specialisation constants applied.
inline std::optional<ThreadGroup> spirvThreadGroup(std::span<const std::byte> code, std::string_view entry,
                                                   std::span<const core::SpecConstant> spec = {}) {
    auto all = spirvReflect(code, &spec);
    if (!all) return std::nullopt;
    for (const SpirvEntry& e : *all)
        if (e.name == entry) return e.size;
    return std::nullopt;
}

// The PSV0 runtime info of a DXIL container, or nullopt (RHI-037, RHI-039).
inline std::optional<std::span<const std::byte>> dxilRuntimeInfo(std::span<const std::byte> code) {
    auto u32 = [&](size_t at) -> std::optional<uint32_t> {
        if (at + 4 > code.size()) return std::nullopt;
        uint32_t v;
        std::memcpy(&v, code.data() + at, 4);
        return v;
    };
    // DXBC container: "DXBC", digest[16], version, size, part count, offsets.
    if (code.size() < 32 || std::memcmp(code.data(), "DXBC", 4) != 0) return std::nullopt;
    const auto parts = u32(28);
    if (!parts || *parts > 64) return std::nullopt;
    for (uint32_t p = 0; p < *parts; ++p) {
        const auto offset = u32(32 + size_t(p) * 4);
        // size_t throughout: in 32 bits an offset near 4 GB wrapped past this
        // check (review 2026-10-16, RHI-043).
        if (!offset || size_t(*offset) + 8 > code.size()) return std::nullopt;
        if (std::memcmp(code.data() + *offset, "PSV0", 4) != 0) continue;
        const auto partSize = u32(size_t(*offset) + 4);
        const size_t data = size_t(*offset) + 8;
        const auto infoSize = u32(data);
        // PSVRuntimeInfo0 (24 bytes) + Info1 (12) + Info2: NumThreadsX/Y/Z at 36.
        if (!partSize || !infoSize || *infoSize < 24 || 4 + size_t(*infoSize) > *partSize ||
            data + 4 + size_t(*infoSize) > code.size())
            return std::nullopt;
        return code.subspan(data + 4, *infoSize);
    }
    return std::nullopt;
}

// RHI-070: whether a shader computes in float64: SPIR-V's OpCapability
// Float64; DXIL's SFI0 part (feature flags: Doubles 0x1, the D3D11.1 double
// extensions 0x20). Malformed bytes say no: the driver refuses those anyway.
inline bool spirvUsesFloat64(std::span<const std::byte> code) {
    if (code.size() < 20 || code.size() % 4) return false;
    const size_t n = code.size() / 4;
    auto word = [&](size_t i) {
        uint32_t w;
        std::memcpy(&w, code.data() + i * 4, 4);
        return w;
    };
    if (word(0) != 0x07230203u) return false;
    constexpr uint32_t OpCapability = 17, Float64 = 10;
    for (size_t i = 5; i < n;) {
        const uint32_t count = word(i) >> 16, op = word(i) & 0xFFFF;
        if (count == 0 || i + count > n) return false;
        if (op == OpCapability && count >= 2 && word(i + 1) == Float64) return true;
        if (op != OpCapability && op != 10 /* OpExtension */ && op != 11 /* OpExtInstImport */)
            return false;  // capabilities come first, before OpMemoryModel
        i += count;
    }
    return false;
}
inline bool dxilUsesFloat64(std::span<const std::byte> code) {
    auto u32 = [&](size_t at) -> std::optional<uint32_t> {
        if (at + 4 > code.size()) return std::nullopt;
        uint32_t v;
        std::memcpy(&v, code.data() + at, 4);
        return v;
    };
    if (code.size() < 32 || std::memcmp(code.data(), "DXBC", 4) != 0) return false;
    const auto parts = u32(28);
    if (!parts || *parts > 64) return false;
    for (uint32_t p = 0; p < *parts; ++p) {
        const auto offset = u32(32 + size_t(p) * 4);
        if (!offset || size_t(*offset) + 16 > code.size()) return false;
        if (std::memcmp(code.data() + *offset, "SFI0", 4) != 0) continue;
        const auto flags = u32(size_t(*offset) + 8);  // the low word of the 64-bit flags
        return flags && (*flags & 0x21u) != 0;
    }
    return false;
}
inline core::Message float64Problem(bool uses, uint32_t features) {
    if (!uses || (features & uint32_t(core::Feature::ShaderFloat64))) return {};
    return "the shader computes in float64 (double), which needs Feature::ShaderFloat64; this device has none";
}

inline std::optional<ThreadGroup> dxilThreadGroup(std::span<const std::byte> code) {
    const auto info = dxilRuntimeInfo(code);
    if (!info || info->size() < 48) return std::nullopt;  // PSVRuntimeInfo2: NumThreadsX/Y/Z at 36
    uint32_t t[3];
    std::memcpy(t, info->data() + 36, 12);
    if (!t[0]) return std::nullopt;  // zero: a stage without a group (vertex, pixel)
    return ThreadGroup{t[0], t[1], t[2]};
}

// RHI-039: the wave size a shader requires ([WaveSize(N)], SM 6.6), from
// PSVRuntimeInfo0's expected lane counts (min, max at 16 and 20; DXC writes
// 0 and UINT32_MAX when the shader states none). nullopt: none stated.
inline std::optional<uint32_t> dxilWaveSize(std::span<const std::byte> code) {
    const auto info = dxilRuntimeInfo(code);
    if (!info) return std::nullopt;
    uint32_t lanes[2];
    std::memcpy(lanes, info->data() + 16, 8);
    if (lanes[0] == 0 || lanes[0] != lanes[1]) return std::nullopt;
    return lanes[0];
}


// The sized-metallib package (RHI-037), little-endian:
//   "RHIT" | u32 version (1) | u32 metallib offset | u32 entry count
//   entries: u32 x, y, z | u32 name length | name, zero-padded to 4 bytes
//   zero padding to the metallib offset (a multiple of 16) | the metallib
struct MetalPackage {
    std::span<const std::byte> metallib;
    std::vector<EntryThreads> entries;  // empty for a bare metallib
    bool packaged = false;
    std::optional<ThreadGroup> threads(std::string_view entry) const {
        for (const EntryThreads& e : entries)
            if (e.name == entry) return e.size;
        return std::nullopt;
    }
};

// A bare metallib comes back as itself; a malformed package as nullopt.
inline std::optional<MetalPackage> readMetalPackage(std::span<const std::byte> code) {
    if (code.size() < 4 || std::memcmp(code.data(), "RHIT", 4) != 0) return MetalPackage{code, {}, false};
    auto u32 = [&](size_t at) -> std::optional<uint32_t> {
        if (at + 4 > code.size()) return std::nullopt;
        uint32_t v;
        std::memcpy(&v, code.data() + at, 4);
        return v;
    };
    const auto version = u32(4), offset = u32(8), count = u32(12);
    // Zero entries is a graphics-only library, still a package; each entry
    // takes at least 16 bytes before the metallib.
    if (!version || *version != 1 || !offset || *offset > code.size() || *offset % 16 || *offset < 16 || !count ||
        *count > (*offset - 16) / 16)
        return std::nullopt;
    MetalPackage p{code.subspan(*offset), {}, true};
    size_t at = 16;
    for (uint32_t i = 0; i < *count; ++i) {
        const auto x = u32(at), y = u32(at + 4), z = u32(at + 8), len = u32(at + 12);
        if (!x || !y || !z || !len || at + 16 + size_t(*len) > size_t(*offset)) return std::nullopt;
        p.entries.push_back({std::string(reinterpret_cast<const char*>(code.data() + at + 16), *len), {*x, *y, *z}});
        at += 16 + ((size_t(*len) + 3) & ~size_t(3));
    }
    return p;
}

inline std::vector<std::byte> writeMetalPackage(std::span<const std::byte> metallib,
                                                const std::vector<EntryThreads>& entries) {
    std::vector<std::byte> out;
    auto put = [&](uint32_t v) {
        const auto* b = reinterpret_cast<const std::byte*>(&v);
        out.insert(out.end(), b, b + 4);
    };
    out.insert(out.end(), {std::byte('R'), std::byte('H'), std::byte('I'), std::byte('T')});
    put(1);
    put(0);  // the offset, patched below
    put(uint32_t(entries.size()));
    for (const EntryThreads& e : entries) {
        put(e.size[0]);
        put(e.size[1]);
        put(e.size[2]);
        put(uint32_t(e.name.size()));
        for (char c : e.name) out.push_back(std::byte(c));
        while (out.size() % 4) out.push_back(std::byte{0});
    }
    while (out.size() % 16) out.push_back(std::byte{0});
    const uint32_t offset = uint32_t(out.size());
    std::memcpy(out.data() + 8, &offset, 4);
    out.insert(out.end(), metallib.begin(), metallib.end());
    return out;
}

}  // namespace rhi::common

namespace rhi::common {

// RHI-037: the pipeline desc's size against the shader's. Zero (all three)
// means "the shader's". Returns the problem, or null. A size the shader does
// not state (Metal, or bytes that do not say) is trusted when given.
inline core::Message threadGroupProblem(const uint32_t given[3], std::optional<ThreadGroup> shader) {
    const bool none = !given[0] && !given[1] && !given[2];
    if (none && !shader) return "no thread-group size: the shader's could not be read, so the pipeline desc must give it";
    if (!none && shader && ((*shader)[0] != given[0] || (*shader)[1] != given[1] || (*shader)[2] != given[2]))
        return "the pipeline desc's thread-group size differs from the shader's [numthreads] (leave it zero to use the "
               "shader's)";
    return {};
}

}  // namespace rhi::common
