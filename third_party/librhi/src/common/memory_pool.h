// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// memory_pool.h — RHI-033: every resource is a range of a backend block.
//
// Drivers allow few live allocations (Vulkan guarantees 4,096), allocate
// slowly and at page granularity, and cannot place or alias what they did not
// place. So no resource owns a driver allocation: each is a range of a block
// (a VkDeviceMemory, an ID3D12Heap or a big ID3D12Resource buffer, an MTLHeap
// or a big MTLBuffer), handed out here. Explicit heaps (RHI-019) will expose
// these same blocks, not a second lifetime model (DR-0017).
//
// A range goes back only when the resource's grave is collected, i.e. after
// every queue has passed its last use: the retirement that already guards
// heap indices (RHI-004, RHI-007) now guards memory too.
#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace rhi::common {

// The block sizes: the most a block grows to, by default (the caller may set
// them, RhiDeviceDesc). A request above half of it gets a block of its own
// (dedicated): sharing a block with one huge resource wastes the rest.
// RHI-019c: blocks start at kFirstBlockBytes (or the first request, rounded
// up to a power of two) and double up to that size, so a small program holds
// a few MB, not 96.
inline constexpr uint64_t kDeviceBlockBytes = 64ull << 20;
inline constexpr uint64_t kHostBlockBytes = 16ull << 20;
inline constexpr uint64_t kFirstBlockBytes = 4ull << 20;

// Where a buffer that is a range of a bigger one starts (D3D12, Metal): a
// texture copy's buffer offset must stay 512-aligned (D3D12's placement
// rule, validated on every backend), and a buffer's own offsets are relative
// to its start.
inline constexpr uint64_t kBufferAlignment = 512;

inline uint64_t alignUp(uint64_t v, uint64_t a) { return a <= 1 ? v : (v + a - 1) / a * a; }

// Best fit over one block: free ranges by offset (to merge neighbours) and by
// size (to find the smallest that fits once aligned). Not thread-safe.
class RangeAllocator {
public:
    explicit RangeAllocator(uint64_t size) { insert(0, size); }

    // Best fit among the ranges that hold `size` once aligned. A range of
    // size + align - 1 holds it wherever it starts, so that bound is tried
    // first; the smaller candidates (which fit only if they happen to start
    // well) are looked at only a few at a time, so misaligned leftovers can
    // never make an allocation scan the whole block.
    std::optional<uint64_t> allocate(uint64_t size, uint64_t align) {
        int smaller = 0;
        for (auto it = m_bySize.lower_bound(size); it != m_bySize.end() && it->first < size + align - 1 && smaller < 8;
             ++it, ++smaller)
            if (auto at = takeFrom(it, size, align)) return at;
        for (auto it = m_bySize.lower_bound(size + (align ? align - 1 : 0)); it != m_bySize.end(); ++it)
            if (auto at = takeFrom(it, size, align)) return at;
        return std::nullopt;
    }

private:
    std::optional<uint64_t> takeFrom(std::multimap<uint64_t, uint64_t>::iterator it, uint64_t size, uint64_t align) {
        {
            const uint64_t start = it->second, len = it->first;
            const uint64_t at = alignUp(start, align);
            if (at + size > start + len) return std::nullopt;  // the padding does not fit
            erase(start, len);
            if (at > start) insert(start, at - start);
            if (at + size < start + len) insert(at + size, start + len - (at + size));
            m_used += size;
            return at;
        }
    }

public:

    void free(uint64_t offset, uint64_t size) {
        m_used -= size;
        auto next = m_byOffset.lower_bound(offset);
        if (next != m_byOffset.end() && next->first == offset + size) {
            size += next->second;
            erase(next->first, next->second);
            next = m_byOffset.lower_bound(offset);
        }
        if (next != m_byOffset.begin()) {
            auto prev = std::prev(next);
            if (prev->first + prev->second == offset) {
                offset = prev->first;
                size += prev->second;
                erase(prev->first, prev->second);
            }
        }
        insert(offset, size);
    }

    uint64_t used() const { return m_used; }
    size_t freeRanges() const { return m_byOffset.size(); }

private:
    // RHI-025: the trees' nodes are recycled, never freed. An erased range's
    // node is extracted and kept, and the next insert reuses it (C++17 node
    // handles), so a create and destroy allocates nothing once the block has
    // seen its most free ranges (perf_cpu counted two heap allocations per
    // buffer before).
    void insert(uint64_t offset, uint64_t size) {
        if (!m_spareOffset.empty()) {
            OffsetMap::node_type n = std::move(m_spareOffset.back());
            m_spareOffset.pop_back();
            n.key() = offset;
            n.mapped() = size;
            m_byOffset.insert(std::move(n));
        } else {
            m_byOffset.emplace(offset, size);
        }
        if (!m_spareSize.empty()) {
            SizeMap::node_type n = std::move(m_spareSize.back());
            m_spareSize.pop_back();
            n.key() = size;
            n.mapped() = offset;
            m_bySize.insert(std::move(n));
        } else {
            m_bySize.emplace(size, offset);
        }
    }
    void erase(uint64_t offset, uint64_t size) {
        if (auto it = m_byOffset.find(offset); it != m_byOffset.end()) m_spareOffset.push_back(m_byOffset.extract(it));
        auto [lo, hi] = m_bySize.equal_range(size);
        for (auto it = lo; it != hi; ++it)
            if (it->second == offset) {
                m_spareSize.push_back(m_bySize.extract(it));
                return;
            }
    }

    using OffsetMap = std::map<uint64_t, uint64_t>;
    using SizeMap = std::multimap<uint64_t, uint64_t>;
    OffsetMap m_byOffset;  // offset -> size
    SizeMap m_bySize;      // size -> offset
    std::vector<OffsetMap::node_type> m_spareOffset;
    std::vector<SizeMap::node_type> m_spareSize;
    uint64_t m_used = 0;
};

struct PoolStats {
    uint32_t blocks = 0;       // live driver allocations, dedicated ones included
    uint32_t allocations = 0;  // live ranges (resources)
    uint64_t blockBytes = 0;   // what the driver gave
    uint64_t usedBytes = 0;    // what resources hold (alignment padding excluded)
};

// One kind of memory. Blocks are made on demand through the backend's
// callbacks and returned when empty, except one, so a create/destroy loop
// does not churn the driver. Thread-safe; the callbacks run under the pool's
// lock and must not call back into the device's own locks.
template <class Native>
class BlockPool {
public:
    struct Allocation {
        Native* native = nullptr;  // stable while the range lives
        uint32_t block = UINT32_MAX;
        uint64_t offset = 0, size = 0;
        explicit operator bool() const { return native != nullptr; }
    };
    using Create = std::function<std::optional<Native>(uint64_t bytes)>;
    using Destroy = std::function<void(Native&)>;

    // `blockSize`: the most a block grows to; blocks start at `firstBlock`
    // (at most blockSize) and double.
    BlockPool(uint64_t blockSize, Create create, Destroy destroy, uint64_t firstBlock = kFirstBlockBytes)
        : m_blockSize(blockSize), m_first(std::min(firstBlock, blockSize)), m_next(m_first), m_create(std::move(create)),
          m_destroy(std::move(destroy)) {}
    ~BlockPool() {
        for (auto& b : m_blocks)
            if (b) m_destroy(b->native);
    }
    BlockPool(const BlockPool&) = delete;
    BlockPool& operator=(const BlockPool&) = delete;

    // `size` is rounded up to `align`: the next range then starts aligned
    // too, instead of leaving a gap too small for anything aligned.
    Allocation allocate(uint64_t size, uint64_t align) {
        size = alignUp(size, align);
        std::lock_guard lock(m_mutex);
        if (size > m_blockSize / 2) {  // dedicated: a block of its own, freed with it
            const uint32_t i = newBlock(alignUp(size, align), true);
            return i == UINT32_MAX ? Allocation{} : take(i, size, align);
        }
        for (uint32_t i = 0; i < m_blocks.size(); ++i)
            if (m_blocks[i] && !m_blocks[i]->dedicated)
                if (Allocation a = take(i, size, align)) return a;
        // RHI-019c: the next size, or the request's rounded up to the first
        // block's size (RHI-057: not to a power of two, which made an 8 MB
        // request take 16 MB), then doubling for the block after. A new
        // block's first range starts at 0, aligned to anything: the
        // alignment costs nothing there.
        const uint64_t bytes = std::min(std::max(m_next, alignUp(size, m_first)), m_blockSize);
        const uint32_t i = newBlock(bytes, false);
        if (i == UINT32_MAX) return Allocation{};
        m_next = std::min(m_blockSize, bytes * 2);
        return take(i, size, align);
    }

    void free(const Allocation& a) {
        if (!a) return;
        std::lock_guard lock(m_mutex);
        Block& b = *m_blocks[a.block];
        b.ranges.free(a.offset, a.size);
        --b.live;
        --m_stats.allocations;
        m_stats.usedBytes -= a.size;
        if (b.live) return;
        if (!b.dedicated && !m_empty) {  // the one empty block kept for reuse
            m_empty = 1;
            m_emptyBlock = a.block;
            return;
        }
        retire(a.block);
    }

    PoolStats stats() const {
        std::lock_guard lock(m_mutex);
        return m_stats;
    }

private:
    struct Block {
        Native native;
        RangeAllocator ranges;
        uint64_t size;
        uint32_t live = 0;
        bool dedicated;
    };

    uint32_t newBlock(uint64_t bytes, bool dedicated) {
        std::optional<Native> n = m_create(bytes);
        if (!n) return UINT32_MAX;
        auto b = std::unique_ptr<Block>(new Block{std::move(*n), RangeAllocator(bytes), bytes, 0, dedicated});
        ++m_stats.blocks;
        m_stats.blockBytes += bytes;
        for (uint32_t i = 0; i < m_blocks.size(); ++i)
            if (!m_blocks[i]) {
                m_blocks[i] = std::move(b);
                return i;
            }
        m_blocks.push_back(std::move(b));
        return uint32_t(m_blocks.size() - 1);
    }

    Allocation take(uint32_t i, uint64_t size, uint64_t align) {
        Block& b = *m_blocks[i];
        std::optional<uint64_t> at = b.ranges.allocate(size, align);
        if (!at) return {};
        if (b.live++ == 0 && !b.dedicated && m_empty && m_emptyBlock == i) {
            --m_empty;
            m_emptyBlock = UINT32_MAX;
        }
        ++m_stats.allocations;
        m_stats.usedBytes += size;
        return {&b.native, i, *at, size};
    }

    void retire(uint32_t i) {
        m_destroy(m_blocks[i]->native);
        --m_stats.blocks;
        m_stats.blockBytes -= m_blocks[i]->size;
        m_blocks[i].reset();
    }

    const uint64_t m_blockSize;
    const uint64_t m_first;  // RHI-019c: the first shared block's size, and the rounding of larger ones
    uint64_t m_next;         // the next shared block's size
    Create m_create;
    Destroy m_destroy;
    mutable std::mutex m_mutex;
    std::vector<std::unique_ptr<Block>> m_blocks;  // null: a returned block's slot
    uint32_t m_empty = 0;                          // empty blocks kept (at most one)
    uint32_t m_emptyBlock = UINT32_MAX;
    PoolStats m_stats;
};

}  // namespace rhi::common
