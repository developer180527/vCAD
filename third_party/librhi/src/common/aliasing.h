// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// aliasing.h — RHI-019b (DR-0025): what an aliasing barrier does to a
// command list's texture layouts, the same on every backend.
#pragma once

#include <vector>

#include "handle_pool.h"
#include "layouts.h"
#include "memory_blocks.h"

namespace rhi::common {

// `taker` (placed at `p`) takes its memory over: every other texture this
// list has touched that overlaps it is away (layouts.h). `placementOf` gives
// a texture's placement from its handle (an empty one if it is not placed).
template <class PlacementOf>
void takeOver(ListLayouts& layouts, core::detail::RawHandle taker, const Placement& p, PlacementOf&& placementOf) {
    std::vector<uint32_t> away;
    layouts.forEachTexture([&](uint32_t index, uint32_t generation) {
        if (index == taker.index && generation == taker.generation) return;
        if (placementOf(core::detail::RawHandle{index, generation}).overlaps(p)) away.push_back(index);
    });
    for (uint32_t index : away) layouts.away(index);
}

}  // namespace rhi::common
