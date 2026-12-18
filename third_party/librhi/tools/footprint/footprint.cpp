// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// footprint — RHI-057: where an idle device's memory goes. For one
// configuration (validation on or off, a resource-table size), the process's
// memory as the OS counts it and librhi's own count (rhiGetMemoryStats:
// blocks, and internal memory) at each stage: before the device, after it,
// after a tiny program's resources, after it is destroyed. The driver stays
// loaded once a device has existed, so each configuration runs in a process
// of its own: --matrix runs this program once per configuration and prints
// the table.
//
//   rhi_footprint [--no-validation] [--max-resources N] [--check-under MB]
//   rhi_footprint --matrix
// --check-under: fail when librhi's own memory (blocks + internal) after the
// tiny program's resources is above that many MB.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#if defined(__APPLE__)
#include <mach/mach.h>
#elif defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#else
#include <unistd.h>
#endif

#include "../../tests/gpu/images.h"
#include "rhi/rhi.hpp"

using namespace rhi;

// The process's memory as the OS charges it: macOS's physical footprint,
// Windows' private bytes, Linux's resident set.
static double processMB() {
#if defined(__APPLE__)
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, task_info_t(&info), &count) != KERN_SUCCESS) return 0;
    return double(info.phys_footprint) / (1 << 20);
#elif defined(_WIN32)
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    if (!K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof pmc))
        return 0;
    return double(pmc.PrivateUsage) / (1 << 20);
#else
    long pages = 0, resident = 0;
    if (FILE* f = std::fopen("/proc/self/statm", "r")) {
        if (std::fscanf(f, "%ld %ld", &pages, &resident) != 2) resident = 0;
        std::fclose(f);
    }
    return double(resident) * double(sysconf(_SC_PAGESIZE)) / (1 << 20);
#endif
}

struct Own {
    double blocks = 0, internal = 0;
};
static Own own(const Device& d) {
    const RhiMemoryStats m = d.memoryStats();
    Own o;
    for (const auto& k : m.kinds) {
        o.blocks += double(k.block_bytes) / (1 << 20);
        o.internal += double(k.internal_bytes) / (1 << 20);
    }
    return o;
}

static int matrix(const char* self) {
    const char* configs[] = {"", "--max-resources 4096", "--no-validation", "--no-validation --max-resources 4096"};
    int failures = 0;
    for (const char* c : configs) {
        const std::string cmd = std::string("\"") + self + "\" " + c;
        std::fflush(stdout);
        failures += std::system(cmd.c_str()) != 0;
    }
    return failures;
}

int main(int argc, char** argv) {
    bool validation = true;
    uint32_t maxResources = 0;
    double checkUnder = 0;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--matrix") == 0) return matrix(argv[0]);
        if (std::strcmp(argv[i], "--no-validation") == 0) validation = false;
        if (std::strcmp(argv[i], "--max-resources") == 0 && i + 1 < argc) maxResources = uint32_t(std::atoi(argv[++i]));
        if (std::strcmp(argv[i], "--check-under") == 0 && i + 1 < argc) checkUnder = std::atof(argv[++i]);
    }
    const double start = processMB();
    double device = 0, resources = 0, tiny = 0, after = 0;
    Own atDevice, atTiny;
    uint32_t slots = 0;
    std::string backend;
    {
        auto made = createDevice({.backend = testimg::backendFromEnv(), .disableValidation = !validation,
                                  .maxResources = maxResources});
        if (!made) {
            std::fprintf(stderr, "footprint: no device: %.*s\n", int(made.error().message.size()), made.error().message.data());
            return 1;
        }
        Device& d = **made;
        backend = std::string(backendName(d.backend()));
        slots = d.capabilities().maxResourceDescriptors;
        device = processMB();
        atDevice = own(d);
        BufferHandle b[3] = {*d.createBuffer({.size = 256}),
                             *d.createBuffer({.size = 256, .usage = BufferUsage_CopySrc, .memory = MemoryKind::Upload}),
                             *d.createBuffer({.size = 256, .usage = BufferUsage_CopyDst, .memory = MemoryKind::Readback})};
        TextureHandle t = *d.createTexture({.format = Format::RGBA8Unorm, .width = 64, .height = 64});
        resources = processMB();
        CommandList cl = d.beginCommandList(QueueType::Graphics);
        cl->copyBuffer(b[2], 0, b[1], 0, 256);
        CommandList l[] = {cl};
        (void)d.wait(QueueType::Graphics, d.submit(QueueType::Graphics, l));
        tiny = processMB();
        atTiny = own(d);
        for (BufferHandle h : b) d.destroy(h);
        d.destroy(t);
    }
    after = processMB();
    std::printf("footprint: %s, validation %s, %u resource slots: process %.0f MB before, +%.0f with the device, "
                "+%.0f with a tiny program's resources, +%.0f with its first submission, %.0f after it is destroyed; "
                "librhi's own: %.1f MB blocks + %.1f MB internal "
                "with the device, %.1f + %.1f with the tiny program\n",
                backend.c_str(), validation ? "on" : "off", slots, start, device - start, resources - device,
                tiny - resources, after,
                atDevice.blocks, atDevice.internal, atTiny.blocks, atTiny.internal);
    if (checkUnder > 0 && atTiny.blocks + atTiny.internal > checkUnder) {
        std::fprintf(stderr, "footprint: librhi holds %.1f MB, above %.1f\n", atTiny.blocks + atTiny.internal, checkUnder);
        return 1;
    }
    return 0;
}
