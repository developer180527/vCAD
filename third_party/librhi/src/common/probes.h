// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// probes.h — RHI-025: where a call's CPU time goes, in cycles, for the perf
// investigation of one call (scripts/ci.sh perf-probes). Compiled in only
// with -DRHI_PERF_PROBES=ON; otherwise every RHI_PROBE is nothing. The
// counters are plain (the benchmark records on one thread).
#pragma once

#ifdef RHI_PERF_PROBES
#include <cstdint>
#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(__x86_64__)
#include <x86intrin.h>
#endif

namespace rhi::probes {

inline uint64_t ticks() {
#if defined(_MSC_VER) || defined(__x86_64__)
    return __rdtsc();
#elif defined(__aarch64__)
    uint64_t v;
    asm volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#else
    return 0;
#endif
}

inline constexpr int kCount = 16;
inline uint64_t g_ticks[kCount] = {};
inline uint64_t g_calls[kCount] = {};

struct Scope {
    int site;
    uint64_t t0;
    explicit Scope(int s) : site(s), t0(ticks()) {}
    ~Scope() {
        g_ticks[site] += ticks() - t0;
        ++g_calls[site];
    }
};

}  // namespace rhi::probes

#define RHI_PROBE_CAT2(a, b) a##b
#define RHI_PROBE_CAT(a, b) RHI_PROBE_CAT2(a, b)
#define RHI_PROBE(site) ::rhi::probes::Scope RHI_PROBE_CAT(rhiProbe, __LINE__)(site)
#else
#define RHI_PROBE(site)
#endif

// The sites (perf_cpu prints them by these names).
//  0 rhiCmdBarrier, the whole C call     1 the backend's barrier()
//  2 rhiCmdDispatch, the whole C call    3 the backend's dispatch()
//  4 the native barrier call inside librhi (D3D12: the flush's Barrier)
//  8 the native harness's barrier call   9 the native harness's dispatch call
