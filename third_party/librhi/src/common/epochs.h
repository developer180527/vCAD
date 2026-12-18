// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// epochs.h — RHI-042 (DR-0023): which command lists were recording when
// something was destroyed.
//
// Destroying a resource while another thread's command list is still
// recording a use of it breaks the threading contract (RHI-007). It must not
// corrupt memory either: that list may hold the resource's native object and
// submit it later, and its lock-free lookups may be reading the slot. So a
// destroyed slot (HandlePool) and a destroyed object's memory (a backend's
// graves) are reclaimed only after every list that was recording at the
// destroy has ended (been submitted). Only then do they take their GPU
// retirement values, which then include those lists' submissions.
//
// A list registers when it begins and unregisters when it is submitted. Every
// call is made under the device's lock; lookups do nothing new.
#pragma once

#include <cstdint>
#include <algorithm>
#include <vector>

namespace rhi::common {

class RecordingEpochs {
public:
    // A list starts recording: its epoch, to give back at submit.
    uint64_t begin() {
        const uint64_t e = ++m_now;
        m_recording.push_back(e);  // epochs only grow, so this stays sorted
        return e;
    }
    void end(uint64_t epoch) {
        const auto it = std::lower_bound(m_recording.begin(), m_recording.end(), epoch);
        if (it != m_recording.end() && *it == epoch) m_recording.erase(it);
    }
    // A destroy's stamp.
    uint64_t stamp() { return ++m_now; }
    // Whether every list that was recording at `stamp` has ended.
    bool settled(uint64_t stamp) const { return m_recording.empty() || m_recording.front() > stamp; }
    size_t recording() const { return m_recording.size(); }

private:
    uint64_t m_now = 0;
    // RHI-025: the open lists' epochs, ascending. A vector, not a std::set:
    // the set allocated a node at every begin (perf_cpu counted one heap
    // allocation per command list). Only the lists open at once are here,
    // so the erase's shift is short, and the capacity stays after growth.
    std::vector<uint64_t> m_recording;
};

}  // namespace rhi::common
