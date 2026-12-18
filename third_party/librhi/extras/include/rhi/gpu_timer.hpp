// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// rhi::GpuTimer — named GPU sections per frame, from timestamps (RHI-006).
// Header-only, over the public C++ API.
//
//   rhi::GpuTimer timer(dev);                  // 64 sections a frame, 4 frames in the ring
//   timer.beginFrame();
//   { auto s = timer.scope(cl, "sort");  ...record the sort... }   // the end stamp at scope exit
//   timer.submitted(QueueType::Graphics, dev.submit(QueueType::Graphics, lists));
//   if (const auto* f = timer.latest())        // the newest frame the GPU has finished
//       for (const auto& s : f->sections) printf("%s %.3f ms\n", s.name, s.ms);
//
// - A section's two stamps go into the same command list, so its time is that
//   list's own GPU time; sections on other queues may overlap it.
// - Sections with the same name in one frame are summed (`count` says how
//   many), so a frame of several simulation steps reports one "sort".
// - Names are not copied: pass string literals or strings that outlive the
//   timer.
// - On Metal a stamp lands after the work encoded so far, so a section shorter
//   than an encoder boundary can read as zero (rhi.h, rhiCmdWriteTimestamp).
// - Without Feature::Timestamps everything is a no-op and `latest()` is null.
// - A section whose end stamp is not after its begin stamp adds nothing and is
//   counted in `unordered`: its time is unknown, not zero. Metal returns such
//   stamps when passes with no dependency overlap, and under its shader
//   validation while other processes use the GPU (RHI-030).
#pragma once

#include <cstdint>
#include <cstring>
#include <vector>

#include "rhi/rhi.hpp"

namespace rhi {

class GpuTimer {
public:
    struct Section {
        const char* name;
        double ms;       // summed over every section of this name in the frame
        uint32_t count;  // how many were summed
        uint32_t unordered = 0;  // of those, how many had their end stamp at or before the begin: unknown, not zero
    };
    struct Frame {
        uint64_t number = 0;
        std::vector<Section> sections;  // in the order each name first began
        double totalMs() const {
            double t = 0;
            for (const Section& s : sections) t += s.ms;
            return t;
        }
        const Section* find(const char* name) const {
            for (const Section& s : sections)
                if (std::strcmp(s.name, name) == 0) return &s;
            return nullptr;
        }
    };

    // The end stamp is written when the scope ends (or at end()); it must end
    // before its command list is submitted.
    class Scope {
    public:
        Scope(Scope&& o) noexcept : m_cl(o.m_cl), m_heap(o.m_heap), m_index(o.m_index) { o.m_cl = nullptr; }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;
        Scope& operator=(Scope&&) = delete;
        ~Scope() { end(); }
        void end() {
            if (m_cl) m_cl->writeTimestamp(m_heap, m_index);
            m_cl = nullptr;
        }

    private:
        friend class GpuTimer;
        Scope(CommandList cl, TimestampHeapHandle heap, uint32_t index) : m_cl(cl), m_heap(heap), m_index(index) {}
        CommandList m_cl;
        TimestampHeapHandle m_heap;
        uint32_t m_index;
    };

    explicit GpuTimer(Device& dev, uint32_t sectionsPerFrame = 64, uint32_t frames = 4)
        : m_dev(dev), m_sections(sectionsPerFrame), m_slots(frames ? frames : 1) {
        if (!dev.capabilities().has(Feature::Timestamps) || !dev.timestampFrequency()) return;
        // A heap per frame: a heap is readable once every submission writing
        // it has completed, so frames in flight must not share one.
        m_ring.resize(m_slots);
        for (Slot& s : m_ring) {
            auto h = dev.createTimestampHeap(2 * m_sections);
            if (!h) {
                release();
                return;
            }
            s.heap = *h;
            s.names.reserve(m_sections);
        }
        m_enabled = true;
    }
    ~GpuTimer() {
        for (Slot& s : m_ring) waitFor(s);  // the GPU may still write this frame's stamps
        release();
    }
    GpuTimer(const GpuTimer&) = delete;
    GpuTimer& operator=(const GpuTimer&) = delete;

    bool enabled() const { return m_enabled; }

    // Starts the next frame. Its ring slot held the frame `frames` back; if the
    // GPU has not finished that one, this waits for it.
    void beginFrame() {
        ++m_frame;
        if (!enabled()) return;
        Slot& s = slot(m_frame);
        waitFor(s);
        // The frame this slot held is finished now: kept, so latest() has a
        // frame to give even when the CPU runs a whole ring ahead of the GPU.
        if (s.number && resolve(s, m_kept)) m_haveKept = true;
        s.number = m_frame;
        s.names.clear();
        s.dropped = 0;
        for (TimelineValue& v : s.after) v = 0;
    }

    // A section in `cl`, from here to the scope's end. Beyond the frame's
    // capacity the section is not timed (`dropped()` counts it).
    [[nodiscard]] Scope scope(CommandList cl, const char* name) {
        if (!enabled() || !m_frame || !cl) return Scope(nullptr, {}, 0);
        Slot& s = slot(m_frame);
        if (s.names.size() >= m_sections) {
            ++s.dropped;
            return Scope(nullptr, {}, 0);
        }
        const uint32_t i = 2 * uint32_t(s.names.size());
        s.names.push_back(name);
        cl->writeTimestamp(s.heap, i);
        return Scope(cl, s.heap, i + 1);
    }

    // The frame's work on `queue` is complete at `value` (pass each submit
    // that holds one of its sections; the latest per queue is kept).
    void submitted(QueueType queue, TimelineValue value) {
        if (!enabled() || !m_frame) return;
        TimelineValue& v = slot(m_frame).after[size_t(queue)];
        if (value > v) v = value;
    }

    // The newest frame the GPU has finished, or null before any has. Never
    // waits: when the CPU runs a whole ring ahead, that is the frame
    // beginFrame last took a slot back from. The pointer stays valid until
    // the next latest() or wait().
    const Frame* latest() {
        if (!enabled()) return nullptr;
        for (uint64_t f = m_frame; f + m_slots > m_frame && f > 0; --f) {
            Slot& s = slot(f);
            if (s.number != f || f == m_frame) continue;  // the current frame is still being recorded
            if (!complete(s)) continue;
            return resolve(s, m_result) ? &m_result : nullptr;
        }
        return m_haveKept ? &m_kept : nullptr;  // the newest frame a slot was taken back from
    }

    // Waits for the current frame's submissions and gives its sections.
    const Frame* wait() {
        if (!enabled() || !m_frame) return nullptr;
        Slot& s = slot(m_frame);
        waitFor(s);
        return resolve(s, m_result) ? &m_result : nullptr;
    }

    // Sections not timed in the current frame for want of room.
    uint32_t dropped() const { return m_enabled && m_frame ? m_ring[m_frame % m_slots].dropped : 0; }
    uint64_t frame() const { return m_frame; }

private:
    static constexpr size_t kQueues = 3;  // Graphics, Compute, Copy
    struct Slot {
        uint64_t number = 0;
        std::vector<const char*> names;
        TimelineValue after[kQueues] = {};
        uint32_t dropped = 0;
        TimestampHeapHandle heap{};
    };

    Slot& slot(uint64_t frame) { return m_ring[frame % m_slots]; }
    void release() {
        for (Slot& s : m_ring)
            if (s.heap.valid()) m_dev.destroy(s.heap);
        m_ring.clear();
        m_enabled = false;
    }
    bool complete(const Slot& s) const {
        for (size_t q = 0; q < kQueues; ++q)
            if (s.after[q] && m_dev.completedValue(QueueType(q)) < s.after[q]) return false;
        return true;
    }
    void waitFor(const Slot& s) {
        for (size_t q = 0; q < kQueues; ++q)
            if (s.after[q]) (void)m_dev.wait(QueueType(q), s.after[q]);
    }
    bool resolve(const Slot& s, Frame& out) {
        out.number = s.number;
        out.sections.clear();
        if (s.names.empty()) return true;
        m_ticks.resize(2 * s.names.size());
        if (!m_dev.readTimestamps(s.heap, 0, m_ticks)) return false;
        const double toMs = 1000.0 / double(m_dev.timestampFrequency());
        for (size_t i = 0; i < s.names.size(); ++i) {
            const uint64_t a = m_ticks[2 * i], b = m_ticks[2 * i + 1];
            const double ms = b > a ? double(b - a) * toMs : 0.0;
            const uint32_t unordered = b > a ? 0u : 1u;
            Section* same = nullptr;
            for (Section& x : out.sections)
                if (x.name == s.names[i] || std::strcmp(x.name, s.names[i]) == 0) same = &x;
            if (same) {
                same->ms += ms;
                ++same->count;
                same->unordered += unordered;
            } else {
                out.sections.push_back({s.names[i], ms, 1, unordered});
            }
        }
        return true;
    }

    Device& m_dev;
    uint32_t m_sections, m_slots;
    bool m_enabled = false;
    std::vector<Slot> m_ring;
    uint64_t m_frame = 0;
    Frame m_result;
    Frame m_kept;  // the last frame beginFrame took a slot back from
    bool m_haveKept = false;
    std::vector<uint64_t> m_ticks;
};

}  // namespace rhi
