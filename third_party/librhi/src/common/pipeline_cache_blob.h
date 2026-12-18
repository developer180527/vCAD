// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// pipeline_cache_blob.h — RHI-018: librhi's envelope around a native
// pipeline-cache blob, the same on every backend.
//
//   offset  0  magic "RHPC"
//           4  format version (1)
//           8  backend (core::Backend)
//          12  reserved, zero
//          16  device identity, 48 bytes (the backend's: GPU and driver)
//          64  payload bytes (uint64)
//          72  payload hash (FNV-1a 64)
//          80  payload: the native blob
//
// unwrap refuses (returns nothing) on any mismatch; the cache then starts
// empty. The native layers check their own blobs too; this check means they
// are never handed bytes from another driver or a torn file.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <vector>

#include "core/types.h"

namespace rhi::common {

using CacheIdentity = std::array<uint8_t, 48>;

// Identity bytes from anything: a string (a device name, a driver version)
// or a value, packed in order, the rest zero.
class CacheIdentityBuilder {
public:
    CacheIdentityBuilder& add(const void* p, size_t n) {
        const size_t take = n < m_id.size() - m_at ? n : m_id.size() - m_at;
        std::memcpy(m_id.data() + m_at, p, take);
        m_at += take;
        return *this;
    }
    template <class T>
    CacheIdentityBuilder& value(const T& v) {
        return add(&v, sizeof v);
    }
    CacheIdentityBuilder& text(const char* s) { return s ? add(s, std::strlen(s)) : *this; }
    CacheIdentity done() const { return m_id; }

private:
    CacheIdentity m_id{};
    size_t m_at = 0;
};

inline constexpr uint32_t kCacheMagic = 0x43504852u;  // "RHPC", little-endian
inline constexpr uint32_t kCacheFormat = 1;
inline constexpr size_t kCacheHeaderBytes = 80;

inline uint64_t fnv1a(std::span<const std::byte> b) {
    uint64_t h = 1469598103934665603ull;
    for (std::byte c : b) h = (h ^ uint8_t(c)) * 1099511628211ull;
    return h;
}

inline std::vector<std::byte> wrapCache(core::Backend backend, const CacheIdentity& id,
                                        std::span<const std::byte> payload) {
    std::vector<std::byte> out(kCacheHeaderBytes + payload.size());
    const uint32_t head[4] = {kCacheMagic, kCacheFormat, uint32_t(backend), 0};
    const uint64_t tail[2] = {uint64_t(payload.size()), fnv1a(payload)};
    std::memcpy(out.data(), head, sizeof head);
    std::memcpy(out.data() + 16, id.data(), id.size());
    std::memcpy(out.data() + 64, tail, sizeof tail);
    if (!payload.empty()) std::memcpy(out.data() + kCacheHeaderBytes, payload.data(), payload.size());
    return out;
}

// The native payload of `blob`, or nothing when it is not this backend's and
// this device's, or is damaged.
inline std::optional<std::span<const std::byte>> unwrapCache(core::Backend backend, const CacheIdentity& id,
                                                             std::span<const std::byte> blob) {
    if (blob.size() < kCacheHeaderBytes) return std::nullopt;
    uint32_t head[4];
    uint64_t tail[2];
    std::memcpy(head, blob.data(), sizeof head);
    std::memcpy(tail, blob.data() + 64, sizeof tail);
    if (head[0] != kCacheMagic || head[1] != kCacheFormat || head[2] != uint32_t(backend) || head[3] != 0)
        return std::nullopt;
    if (std::memcmp(blob.data() + 16, id.data(), id.size()) != 0) return std::nullopt;
    if (tail[0] != blob.size() - kCacheHeaderBytes) return std::nullopt;
    const std::span<const std::byte> payload = blob.subspan(kCacheHeaderBytes);
    if (fnv1a(payload) != tail[1]) return std::nullopt;
    return payload;
}

}  // namespace rhi::common
