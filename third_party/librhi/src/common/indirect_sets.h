// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// indirect_sets.h — a command list's prepared indirect sets (RHI-038).
//
// A set names the recording that prepared it (a serial, unique per begin),
// so a set from another list, or from this list's previous recording, finds
// nothing instead of drawing someone else's records.
#pragma once

#include <atomic>
#include <cstdint>
#include <vector>

#include "core/device.h"

namespace rhi::common {

inline uint32_t nextListSerial() {
    static std::atomic<uint32_t> next{0};
    uint32_t s;
    do s = ++next;
    while (s == 0);  // 0 is "no set"
    return s;
}

template <class T>
class IndirectSets {
public:
    void reset() {
        m_serial = nextListSerial();
        m_sets.clear();
    }
    core::IndirectSet add(T t) {
        if (!m_serial) reset();
        m_sets.push_back(std::move(t));
        return {m_serial, uint32_t(m_sets.size() - 1)};
    }
    const T* find(core::IndirectSet s) const {
        return s.list && s.list == m_serial && s.index < m_sets.size() ? &m_sets[s.index] : nullptr;
    }

private:
    uint32_t m_serial = 0;
    std::vector<T> m_sets;
};

}  // namespace rhi::common
