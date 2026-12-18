// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// layouts.h — RHI-041 (DR-0022): a command list's texture layouts.
//
// Every texture has a home layout (TextureDesc::homeLayout). A command list
// starts with every texture at home and ends with every texture at home, so
// it knows the old layout of each transition by itself: no table shared with
// other lists, no lock, nothing that depends on what other threads record.
//
//   start   a subresource the list has not touched is at home; a transition
//           that states `from` overrides that (a render graph that knows);
//   end     returns() lists every subresource left away from home, which
//           the backend moves home in one batched barrier, unless its last
//           transition said `keep`; then the next list to touch it must
//           state `from` (the validation device checks, in submission order).
//   alias   RHI-019b: when an aliasing barrier gives a texture's memory to
//           another resource, the texture is away: not returned home (that
//           would write into the new owner's memory), its layout undefined.
//           An aliasing barrier on a texture activates it: every subresource
//           from Undefined to home, whatever the list assumed before.
//
// The backend passes each texture's shape (mips, layers, home) from its own
// lock-free texture table on first touch.
#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <vector>

#include "core/sync.h"

namespace rhi::common {

using core::Layout;

struct TextureShape {
    uint32_t generation, mips, layers;
    Layout home;
};

// Mips [baseMip, baseMip + mipCount) of one layer that were in `from`.
struct LayoutRun {
    uint32_t baseMip, mipCount, layer;
    Layout from;
};

class ListLayouts {
public:
    // Moves a range to `to` (or keeps each subresource's layout when `to` is
    // empty: a texture-scoped barrier, a copy, an attachment) and returns the
    // runs with their old layouts, for the backend's barriers. `from`: the
    // caller's statement of the old layout (Undefined: tracked). `keep`: stay
    // in `to` past the list's end. Counts of 0 mean "to the end". The runs
    // live in the table until its next call (no allocation per transition:
    // recording threads would meet in the allocator).
    const std::vector<LayoutRun>& change(uint32_t index, const TextureShape& shape, uint32_t baseMip, uint32_t mipCount,
                                         uint32_t baseLayer, uint32_t layerCount, std::optional<Layout> to,
                                         Layout from = Layout::Undefined, bool keep = false) {
        std::vector<LayoutRun>& runs = m_runs;
        runs.clear();
        Texture& t = touch(index, shape);
        // Form the end only after clamping the count against what remains: a
        // malformed range near UINT32_MAX must not wrap into an empty range.
        const uint32_t mipSpan =
            baseMip < t.mips ? (mipCount ? std::min(mipCount, t.mips - baseMip) : t.mips - baseMip) : 0;
        const uint32_t layerSpan = baseLayer < t.layers
                                       ? (layerCount ? std::min(layerCount, t.layers - baseLayer) : t.layers - baseLayer)
                                       : 0;
        const uint32_t mipEnd = baseMip + mipSpan;
        const uint32_t layerEnd = baseLayer + layerSpan;
        for (uint32_t layer = baseLayer; layer < layerEnd; ++layer)
            for (uint32_t mip = baseMip; mip < mipEnd; ++mip) {
                const size_t i = size_t(layer) * t.mips + mip;
                if (!(t.state[i] & kTouched)) {  // first use in this list: home, or the stated layout
                    t.state[i] |= kTouched;
                    t.entry[i] = t.current[i] = from != Layout::Undefined ? from : t.home;
                } else if (from != Layout::Undefined) {
                    t.current[i] = from;  // trusted; validation compares it with its own tracking
                }
                const Layout old = t.current[i];
                if (!runs.empty() && runs.back().layer == layer && runs.back().from == old &&
                    runs.back().baseMip + runs.back().mipCount == mip)
                    ++runs.back().mipCount;
                else
                    runs.push_back({mip, 1, layer, old});
                if (to) {
                    t.current[i] = *to;
                    t.state[i] = uint8_t((t.state[i] & ~kKept) | (keep ? kKept : 0));
                }
            }
        return runs;
    }

    // A subresource's layout if this list has touched it (validation).
    std::optional<Layout> tracked(uint32_t index, uint32_t generation, uint32_t mip, uint32_t layer) const {
        auto it = m_textures.find(index);
        if (it == m_textures.end() || it->second.generation != generation || mip >= it->second.mips ||
            layer >= it->second.layers)
            return std::nullopt;
        const size_t i = size_t(layer) * it->second.mips + mip;
        if (!(it->second.state[i] & kTouched)) return std::nullopt;
        return it->second.current[i];
    }

    // One subresource's layout here (a copy or an attachment uses it).
    Layout current(uint32_t index, const TextureShape& shape, uint32_t mip, uint32_t layer) {
        const std::vector<LayoutRun>& r = change(index, shape, mip, 1, layer, 1, std::nullopt);
        return r.empty() ? shape.home : r[0].from;
    }

    // RHI-019b: the texture's memory now belongs to another resource.
    void away(uint32_t index) {
        auto it = m_textures.find(index);
        if (it == m_textures.end()) return;
        Texture& t = it->second;
        for (size_t i = 0; i < t.state.size(); ++i)
            if (t.state[i] & kTouched) {
                t.state[i] = uint8_t((t.state[i] & ~kKept) | kAway);
                t.current[i] = t.home;  // what the next list assumes; its aliasing barrier redoes it
            }
    }
    // RHI-019b: an aliasing barrier on the texture: every subresource is at
    // home from now on (the backend's barrier goes there from Undefined), and
    // what the list assumed at its start no longer matters.
    void activate(uint32_t index, const TextureShape& shape) {
        Texture& t = touch(index, shape);
        for (size_t i = 0; i < t.state.size(); ++i) {
            if (!(t.state[i] & kTouched)) t.state[i] = kTouched | kNoEntry;
            t.state[i] = uint8_t(t.state[i] & ~(kAway | kKept));
            t.current[i] = t.home;
        }
    }
    // The textures this list has touched (index, generation).
    template <class F>
    void forEachTexture(F&& f) const {
        for (const auto& [index, t] : m_textures) f(index, t.generation);
    }

    // At the list's end: every subresource away from home and not kept.
    struct Return {
        uint32_t index, generation, mip, layer;
        Layout from, to;
    };
    std::vector<Return> returns() const {
        std::vector<Return> out;
        for (const auto& [index, t] : m_textures)
            for (size_t i = 0; i < t.state.size(); ++i)
                if ((t.state[i] & kTouched) && !(t.state[i] & (kKept | kAway)) && t.current[i] != t.home)
                    out.push_back({index, t.generation, uint32_t(i % t.mips), uint32_t(i / t.mips), t.current[i], t.home});
        return out;
    }

    // For the validation device: what the list assumed at its start, and what
    // it leaves (home, or the kept layout), per subresource it touched.
    struct Edge {
        uint32_t index, generation, mip, layer;
        Layout entry, exit;
        bool kept;
        bool noEntry = false;  // RHI-019b: activated by an aliasing barrier first: no assumption
    };
    std::vector<Edge> edges() const {
        std::vector<Edge> out;
        for (const auto& [index, t] : m_textures)
            for (size_t i = 0; i < t.state.size(); ++i)
                if (t.state[i] & kTouched) {
                    const bool kept = (t.state[i] & kKept) != 0;
                    out.push_back({index, t.generation, uint32_t(i % t.mips), uint32_t(i / t.mips), t.entry[i],
                                   kept ? t.current[i] : t.home, kept, (t.state[i] & kNoEntry) != 0});
                }
        return out;
    }

    void clear() { m_textures.clear(); }  // keeps the map's buckets for the next recording

private:
    static constexpr uint8_t kTouched = 1, kKept = 2, kAway = 4, kNoEntry = 8;
    struct Texture {
        uint32_t generation, mips, layers;
        Layout home;
        std::vector<Layout> entry, current;
        std::vector<uint8_t> state;
    };
    Texture& touch(uint32_t index, const TextureShape& s) {
        auto it = m_textures.find(index);
        if (it != m_textures.end() && it->second.generation == s.generation) return it->second;
        const uint32_t mips = std::max(1u, s.mips), layers = std::max(1u, s.layers);
        const size_t n = size_t(mips) * layers;
        Texture t{s.generation, mips, layers, s.home, std::vector<Layout>(n, s.home), std::vector<Layout>(n, s.home),
                  std::vector<uint8_t>(n, 0)};
        return m_textures[index] = std::move(t);
    }
    std::unordered_map<uint32_t, Texture> m_textures;
    std::vector<LayoutRun> m_runs;
};

}  // namespace rhi::common
