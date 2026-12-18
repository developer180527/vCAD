// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
/* rhi_layer.h: calls for layers built on librhi (the present module, a
 * validation or capture layer), not for programs (ABI 0.51, DR-0027). Part of
 * librhi itself: the same library, the same ABI version as rhi.h. */
#ifndef RHI_LAYER_H
#define RHI_LAYER_H

#include "rhi/rhi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ABI 0.41: a layer's own checks, reported like librhi's: through the
 * device's validation callback (or printed, and the process aborts, when it
 * has none). Nothing happens when the device has no validation. */
RHI_API void rhiReportValidationError(RhiDevice* device, const char* message);
/* ABI 0.41: what rhiGetLastErrorMessage returns next on this thread, for a
 * layer's own failures. `message` must be static storage. */
RHI_API void rhiSetLastErrorMessage(const char* message);

#ifdef __cplusplus
}
#endif
#endif /* RHI_LAYER_H */
