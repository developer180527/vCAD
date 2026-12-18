// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// handle_pool.h — generational slots with GPU-safe retirement.
//
// The slot number is the bindless index, so reuse is the dangerous moment: a
// shader still in flight may read index N after the CPU destroyed it. Release
// therefore kills the handle at once (generation bump) but parks the slot
// until every queue has completed what was submitted before the release.
//
// The pool is tag-agnostic because buffers and textures share one index space
// (rhi/types.h); the typed handles are converted at the device boundary.
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <vector>

#include "common/epochs.h"
#include "core/types.h"

namespace rhi::core::detail {

struct RawHandle {
    uint32_t index = kInvalidIndex;
    uint32_t generation = 0;
};

template <class Tag>
RawHandle raw(Handle<Tag> h) {
    return {h.index, h.generation};
}
template <class H>
H typed(RawHandle r) {
    return {r.index, r.generation};
}

// The latest value submitted on each queue at the moment of a release.
using QueueValues = std::array<TimelineValue, kQueueTypeCount>;

// RHI-036: lookups take no lock. Slots live in fixed-size segments that are
// allocated as the pool grows and never move, so a slot's address is stable;
// each slot has one atomic tag, generation << 1 | live, that a lookup reads
// (acquire) and compares with the handle. A payload is written only while its
// slot is free and is left untouched while any handle to it is live: release
// only bumps the tag, and the payload is cleared when retirement returns the
// slot to the free list. So a lookup that matches the tag reads a payload no
// writer is changing, and a stale handle never matches.
//
// Writers (acquire, release, collect) still serialise among themselves: the
// device calls them under its own lock. Readers (get) may run on any thread,
// at any time, without one.
template <class Payload>
class HandlePool {
public:
    explicit HandlePool(uint32_t capacity) : m_capacity(capacity) {}
    ~HandlePool() {
        for (auto& seg : m_segments)
            if (Slot* s = seg.load(std::memory_order_relaxed)) {
                for (uint32_t i = 0; i < kSegmentSlots; ++i) s[i].~Slot();
                m_cpu->release(s, sizeof(Slot) * kSegmentSlots, alignof(Slot), AllocationTag::Handles);
            }
    }
    // RHI-019c: where segments come from. Before the first acquire only.
    void setAllocator(const CpuAllocator* cpu) { m_cpu = cpu ? cpu : &kDefaultCpu; }
    HandlePool(const HandlePool&) = delete;
    HandlePool& operator=(const HandlePool&) = delete;

    // Before the first acquire only: a capacity known after construction
    // (Vulkan's descriptor limits).
    void setCapacity(uint32_t capacity) { m_capacity = capacity; }

    // Returns an invalid handle when every index is live or still retiring.
    RawHandle acquire(Payload payload) {
        uint32_t index;
        if (!m_free.empty()) {
            index = m_free.back();
            m_free.pop_back();
        } else if (m_size < m_capacity) {
            index = m_size;
            if (index % kSegmentSlots == 0) {  // a new segment, published before any handle into it
                if (index / kSegmentSlots >= kMaxSegments) return {};
                void* raw = m_cpu->allocate(sizeof(Slot) * kSegmentSlots, alignof(Slot), AllocationTag::Handles);
                if (!raw) return {};
                Slot* seg = static_cast<Slot*>(raw);
                for (uint32_t i = 0; i < kSegmentSlots; ++i) new (&seg[i]) Slot();
                m_segments[index / kSegmentSlots].store(seg, std::memory_order_release);
            }
            ++m_size;
        } else {
            return {};
        }
        Slot& s = slot(index);
        s.payload = std::move(payload);
        const uint32_t generation = uint32_t(s.tag.load(std::memory_order_relaxed) >> 1);
        s.tag.store(uint64_t(generation) << 1 | 1, std::memory_order_release);  // payload first, then live
        return {index, generation};
    }

    bool isLive(RawHandle h) const { return find(h) != nullptr; }

    // At device destruction, while the native device still exists: every
    // payload let go (RHI-058: a caller's memory block, referenced by a
    // retiring slot, was otherwise freed after vkDestroyDevice).
    void clearPayloads() {
        for (uint32_t i = 0; i < m_size; ++i) slot(i).payload = {};
    }

    // Tests only (RHI-057): a free slot's next generation, to reach the wrap
    // without 2^32 releases.
    void setNextGenerationForTest(uint32_t index, uint32_t generation) {
        slot(index).tag.store(uint64_t(generation) << 1, std::memory_order_relaxed);
    }

    // Lock-free: the payload of a live handle, or null for a stale one.
    Payload* get(RawHandle h) { return find(h); }
    const Payload* get(RawHandle h) const { return find(h); }

    // Kills the handle at once; the slot (and its payload) come back only
    // after every command list recording at the release has ended (RHI-042:
    // `stamp`, from RecordingEpochs) and then every queue has passed what was
    // submitted by then (collect). Until then a lookup still recording with
    // the old handle reads a payload nobody changes.
    bool release(RawHandle h, const QueueValues& retireAfter, uint64_t stamp = 0) {
        if (!isLive(h)) return false;
        Slot& s = slot(h.index);
        // 0 is never a generation (the C ABI's "none"): after 2^32 releases of
        // one slot the count skips it (review 2026-10-16).
        uint32_t next = h.generation + 1;
        if (next == 0) next = 1;
        s.tag.store(uint64_t(next) << 1, std::memory_order_release);
        m_retiring.push_back({h.index, retireAfter, stamp, stamp == 0});
        return true;
    }

    // Returns slots to the free list once the lists recording at their
    // release have ended (then their retirement values are taken from
    // `submitted`) and every queue has reached those values.
    void collect(const QueueValues& completed, const common::RecordingEpochs* epochs = nullptr,
                 const QueueValues* submitted = nullptr) {
        size_t kept = 0;
        for (Retiring& r : m_retiring) {
            if (!r.armed) {
                if (epochs && !epochs->settled(r.stamp)) {
                    m_retiring[kept++] = r;
                    continue;
                }
                if (submitted) r.after = *submitted;
                r.armed = true;
            }
            bool done = true;
            for (uint32_t q = 0; q < kQueueTypeCount; ++q) done = done && r.after[q] <= completed[q];
            if (done) {
                slot(r.index).payload = {};  // no live handle names it any more
                m_free.push_back(r.index);
            } else {
                m_retiring[kept++] = r;
            }
        }
        m_retiring.resize(kept);
    }

    uint32_t liveCount() const { return uint32_t(m_size - m_free.size() - m_retiring.size()); }
    uint32_t retiringCount() const { return uint32_t(m_retiring.size()); }

private:
    static constexpr uint32_t kSegmentSlots = 4096;
    static constexpr uint32_t kMaxSegments = (1u << 22) / kSegmentSlots;  // 4M slots at most

    struct Slot {
        // Generation << 1 | live. The generation starts at 1: an all-zero
        // handle never names a live slot, which is what lets the C ABI use
        // zero for "none" (include/rhi/rhi.h).
        std::atomic<uint64_t> tag{uint64_t(1) << 1};
        Payload payload{};
    };
    struct Retiring {
        uint32_t index;
        QueueValues after;
        uint64_t stamp;  // RHI-042: the release's place among recording lists
        bool armed;      // `after` final: the lists recording at the release ended
    };

    Slot& slot(uint32_t index) {
        return m_segments[index / kSegmentSlots].load(std::memory_order_relaxed)[index % kSegmentSlots];
    }
    Payload* find(RawHandle h) const {
        if (h.index >= kMaxSegments * kSegmentSlots) return nullptr;
        Slot* seg = m_segments[h.index / kSegmentSlots].load(std::memory_order_acquire);
        if (!seg) return nullptr;
        Slot& s = seg[h.index % kSegmentSlots];
        if (s.tag.load(std::memory_order_acquire) != (uint64_t(h.generation) << 1 | 1)) return nullptr;
        return &s.payload;
    }

    static inline const CpuAllocator kDefaultCpu{};
    const CpuAllocator* m_cpu = &kDefaultCpu;
    uint32_t m_capacity;
    uint32_t m_size = 0;  // slots ever handed out (writers only)
    std::array<std::atomic<Slot*>, kMaxSegments> m_segments{};
    std::vector<uint32_t> m_free;
    std::vector<Retiring> m_retiring;
};

}  // namespace rhi::core::detail
