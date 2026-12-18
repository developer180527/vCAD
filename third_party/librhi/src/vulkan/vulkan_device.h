// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
#pragma once

#include <memory>

#include "core/device.h"

namespace rhi::core::detail {

Result<std::unique_ptr<Device>> createVulkanDevice(const BackendOptions& options = {});

}  // namespace rhi::core::detail
