// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// device.cpp — backend selection (design-api.md §4.7, DR-0014).
//
// Fallback order, and it is said out loud rather than silently downgraded:
//   Apple    Metal 4
//   Windows  D3D12, then Vulkan 1.3
//   other    Vulkan 1.3
// Tier H (Dawn) is not built; when it is, it goes last in every list.
#include "core/device.h"

#include "common/validation_device.h"
#include "null/null_device.h"
#if RHI_HAS_METAL
#include "metal/metal_device.h"
#endif
#if RHI_HAS_VULKAN
#include "vulkan/vulkan_device.h"
#endif
#if RHI_HAS_D3D12
#include "d3d12/d3d12_device.h"
#endif

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif
#if RHI_HAS_METAL
#include <CoreFoundation/CoreFoundation.h>
#endif

namespace rhi::core {

// RHI-039: whatever the handle is, closed the way its OS wants.
void closeExternalHandle(const ExternalHandle& h) {
    switch (h.type) {
        case ExternalHandleType::None: break;
        case ExternalHandleType::VulkanOpaqueFd:
        case ExternalHandleType::MetalSharedMemoryFd:
#if !defined(_WIN32)
            close(int(h.value));
#endif
            break;
        case ExternalHandleType::VulkanOpaqueWin32:
        case ExternalHandleType::D3D12NtHandle:
#if defined(_WIN32)
            if (h.value) CloseHandle(reinterpret_cast<HANDLE>(uintptr_t(h.value)));
#endif
            break;
        case ExternalHandleType::MetalSharedEvent:
#if RHI_HAS_METAL
            if (h.value) CFRelease(reinterpret_cast<CFTypeRef>(uintptr_t(h.value)));
#endif
            break;
    }
}

std::string_view backendName(Backend b) {
    switch (b) {
        case Backend::Null: return "Null";
        case Backend::D3D12: return "D3D12";
        case Backend::Vulkan: return "Vulkan 1.3";
        case Backend::Metal: return "Metal 4";
    }
    return "?";
}

namespace {

// Each backend's factory reports BackendNotBuilt until it exists.
Result<std::unique_ptr<Device>> createBackend(Backend b, const BackendOptions& o) {
    switch (b) {
        case Backend::Null: return detail::createNullDevice(o);
        case Backend::D3D12:
#if RHI_HAS_D3D12
            return detail::createD3D12Device(o);
#else
            return std::unexpected(Error{ErrorCode::BackendNotBuilt, "the D3D12 backend is not built"});
#endif
        case Backend::Vulkan:
#if RHI_HAS_VULKAN
            return detail::createVulkanDevice(o);
#else
            return std::unexpected(Error{ErrorCode::BackendNotBuilt, "the Vulkan 1.3 backend is not built"});
#endif
        case Backend::Metal:
#if RHI_HAS_METAL
            return detail::createMetalDevice(o);
#else
            return std::unexpected(Error{ErrorCode::BackendNotBuilt, "the Metal 4 backend is not built"});
#endif
    }
    return std::unexpected(Error{ErrorCode::InvalidArgument, "unknown backend"});
}

std::span<const Backend> platformOrder() {
#if defined(__APPLE__)
    static constexpr Backend order[] = {Backend::Metal};
#elif defined(_WIN32)
    static constexpr Backend order[] = {Backend::D3D12, Backend::Vulkan};
#else
    static constexpr Backend order[] = {Backend::Vulkan};
#endif
    return order;
}

}  // namespace

Result<std::unique_ptr<Device>> createDevice(const DeviceDesc& desc) {
    BackendOptions options;  // RHI-019c
    if (desc.deviceBlockBytes) options.deviceBlockBytes = desc.deviceBlockBytes;
    if (desc.hostBlockBytes) options.hostBlockBytes = desc.hostBlockBytes;
    options.cpu = desc.cpu;
    options.maxResources = desc.maxResources;  // RHI-057
    options.vulkanInstanceExtensions = desc.vulkanInstanceExtensions;  // RHI-063
    options.vulkanDeviceExtensions = desc.vulkanDeviceExtensions;
    options.crashEvidence = desc.crashEvidence;  // RHI-017
    Result<std::unique_ptr<Device>> device =
        std::unexpected(Error{ErrorCode::MissingCapability, "no tier-L backend in this platform's order"});
    if (desc.autoSelect) {
        for (Backend b : platformOrder()) {
            device = createBackend(b, options);
            if (device) break;
        }
    } else {
        device = createBackend(desc.backend, options);
    }
    if (!device) return device;

#if RHI_VALIDATION
    if (desc.validation) {
        auto wrapped = detail::wrapWithValidation(std::move(*device), desc.onValidationError, desc.validationUser);
        wrapped->setPlacedOnly(desc.placedOnly);
        return wrapped;
    }
#endif
    (*device)->setPlacedOnly(desc.placedOnly);  // RHI-019a
    return device;
}

}  // namespace rhi::core
