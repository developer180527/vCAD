// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// pipeline_cache.h — RHI-018: compiled pipelines kept across runs.
//
// A cache is made from a blob a previous run saved (or nothing), handed to
// pipeline creation (ComputePipelineDesc::cache, GraphicsPipelineDesc::cache),
// and written back out with Device::pipelineCacheData. A blob that is
// corrupt, from another backend, or from another GPU or driver is ignored:
// the cache starts empty and loaded() says so. The driver never sees bytes
// librhi has not checked (common/pipeline_cache_blob.h).
#pragma once

#include <cstddef>
#include <mutex>
#include <vector>

namespace rhi::core {

class PipelineCache {
public:
    virtual ~PipelineCache() = default;
    // Whether the blob it was made from was accepted.
    bool loaded() const { return m_loaded; }

    // The C ABI's two calls (size, then bytes) must describe one blob: the
    // blob the size call measured is kept here and the bytes call writes it,
    // even if the cache changed in between (rhiGetPipelineCacheData).
    std::mutex sizedMutex;
    std::vector<std::byte> sized;

protected:
    bool m_loaded = false;
};

}  // namespace rhi::core
