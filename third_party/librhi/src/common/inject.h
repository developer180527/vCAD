// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// inject.h — RHI-058: native failures on demand, to test that every one is
// handled (the call fails, nothing half-made is published, nothing leaks,
// the device goes on working). Drivers rarely refuse on a healthy machine,
// so without this those paths never run.
//
//   RHI_INJECT_FAILURE=<site>   every native step at that site fails while set
//
// Sites (each backend that has the step):
//   device.native    an object device creation needs (tables, queues, events)
//   buffer.native    a buffer's native object or its memory binding
//   texture.native   a texture's native object or its memory binding
//   texture.view     a view of a texture (sampled, target, per-mip storage)
//   list.native      a command list's objects, or beginning one
//
// Compiled in without NDEBUG (the CI builds), out of release builds.
#pragma once

#include <cstdlib>
#include <cstring>
#include <string>

namespace rhi::common {

inline bool injectFailure(const char* site) {
#ifdef NDEBUG
    (void)site;
    return false;
#else
#if defined(_MSC_VER)
    char* v = nullptr;
    size_t n = 0;
    if (_dupenv_s(&v, &n, "RHI_INJECT_FAILURE") || !v) return false;
    const bool hit = std::strcmp(v, site) == 0;
    std::free(v);
    return hit;
#else
    const char* v = std::getenv("RHI_INJECT_FAILURE");
    return v && std::strcmp(v, site) == 0;
#endif
#endif
}

}  // namespace rhi::common
