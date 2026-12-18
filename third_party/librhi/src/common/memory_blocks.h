// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// memory_blocks.h — RHI-019a (DR-0025): blocks of memory the caller owns.
//
// A block is one driver allocation (a VkDeviceMemory, an ID3D12Heap, a
// placement MTLHeap). It is shared: its handle holds one reference, every
// resource placed in it holds one, and so does a grave until the GPU is done.
// The native object goes back to the driver when the last reference does, so
// destroying a block before its resources is safe (DR-0023): the memory stays
// until they are gone.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>

#include "core/resources.h"

namespace rhi::common {

// The bytes and count of live caller blocks per memory kind, for memoryStats.
struct CallerBlockStats {
    std::atomic<uint64_t> bytes[3] = {};
    std::atomic<uint32_t> blocks[3] = {};
};

template <class Native>
struct CallerBlock {
    Native native;
    core::MemoryBlockDesc desc;
    std::function<void(Native&)> release;
    CallerBlockStats* stats = nullptr;

    CallerBlock(Native n, const core::MemoryBlockDesc& d, std::function<void(Native&)> r, CallerBlockStats* s)
        : native(std::move(n)), desc(d), release(std::move(r)), stats(s) {
        desc.debugName = nullptr;  // the caller's string is not kept
        const size_t k = size_t(desc.memory);
        stats->bytes[k] += desc.size;
        ++stats->blocks[k];
    }
    ~CallerBlock() {
        release(native);
        const size_t k = size_t(desc.memory);
        stats->bytes[k] -= desc.size;
        --stats->blocks[k];
    }
    CallerBlock(const CallerBlock&) = delete;
    CallerBlock& operator=(const CallerBlock&) = delete;
};

// RHI-019b: where a placed resource lives, to tell which resources alias.
struct Placement {
    const void* block = nullptr;  // the CallerBlock; null: not placed by the caller
    uint64_t begin = 0, end = 0;
    bool overlaps(const Placement& o) const {
        return block && block == o.block && begin < o.end && o.begin < end;
    }
};

template <class Native>
using CallerBlockRef = std::shared_ptr<CallerBlock<Native>>;

}  // namespace rhi::common
