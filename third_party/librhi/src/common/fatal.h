// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// fatal.h — how a validation failure ends the process: std::abort(), but on
// Windows without the debug CRT's "abort() has been called" dialog, which
// would hold an unattended run (the GPU runner) until someone clicks it.
#pragma once

#include <cstdlib>

namespace rhi::detail {

[[noreturn]] inline void fatal() {
#if defined(_MSC_VER)
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
    std::abort();
}

}  // namespace rhi::detail
