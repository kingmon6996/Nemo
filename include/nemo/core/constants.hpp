// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#ifndef NEMO_CORE_CONSTANTS_HPP
#define NEMO_CORE_CONSTANTS_HPP

#include <cstddef>
#include <cstdint>

namespace nemo::core {

// Default size of a database page.
constexpr std::size_t DEFAULT_PAGE_SIZE = 8192;

// Default size for the buffer pool memory.
constexpr std::size_t DEFAULT_BUFFER_POOL_SIZE = 64 * 1024 * 1024; // 64 MB

// Buffer pool size clamping bounds
// Auto-detect uses 1/4 of available RAM clamped to [32 MB, 512 MB] so a single
// database never pressures a shared server. Explicit user overrides may go up
// to BUFFER_POOL_MAX_BYTES (8 GB).
constexpr std::size_t BUFFER_POOL_MIN_BYTES      = 32ULL   * 1024 * 1024; // 32 MB floor
constexpr std::size_t BUFFER_POOL_AUTO_MAX_BYTES = 512ULL  * 1024 * 1024; // 512 MB auto ceiling
constexpr std::size_t BUFFER_POOL_MAX_BYTES      = 8192ULL * 1024 * 1024; // 8 GB override ceiling

// In-RAM WAL write-buffer bounds (double-buffered; stays bounded inside pool budget)
constexpr std::size_t WRITE_BUFFER_MIN_BYTES      = 4ULL   * 1024 * 1024; // 4 MB floor
constexpr std::size_t WRITE_BUFFER_AUTO_MAX_BYTES = 16ULL  * 1024 * 1024; // 16 MB auto ceiling
constexpr std::size_t WRITE_BUFFER_MAX_BYTES      = 128ULL * 1024 * 1024; // 128 MB override ceiling

constexpr std::size_t clamp_buffer_pool_bytes(
    std::size_t requested_bytes, std::size_t available_ram_bytes) noexcept {
    if (requested_bytes == 0) {
        const std::size_t auto_target = available_ram_bytes / 4;
        return auto_target < BUFFER_POOL_MIN_BYTES
            ? BUFFER_POOL_MIN_BYTES
            : auto_target > BUFFER_POOL_AUTO_MAX_BYTES
                ? BUFFER_POOL_AUTO_MAX_BYTES
                : auto_target;
    }
    return requested_bytes < BUFFER_POOL_MIN_BYTES
        ? BUFFER_POOL_MIN_BYTES
        : requested_bytes > BUFFER_POOL_MAX_BYTES
            ? BUFFER_POOL_MAX_BYTES
            : requested_bytes;
}

constexpr std::size_t compute_write_buffer_bytes(
    std::size_t requested_bytes, std::size_t buffer_pool_bytes) noexcept {
    if (requested_bytes == 0) {
        const std::size_t frac = buffer_pool_bytes / 16;
        const std::size_t cap = (buffer_pool_bytes / 8) < WRITE_BUFFER_AUTO_MAX_BYTES
            ? (buffer_pool_bytes / 8)
            : WRITE_BUFFER_AUTO_MAX_BYTES;
        const std::size_t effective_cap = cap < WRITE_BUFFER_MIN_BYTES ? WRITE_BUFFER_MIN_BYTES : cap;
        return frac < WRITE_BUFFER_MIN_BYTES
            ? WRITE_BUFFER_MIN_BYTES
            : frac > effective_cap
                ? effective_cap
                : frac;
    }
    const std::size_t pool_half = buffer_pool_bytes / 2;
    const std::size_t override_cap = pool_half < WRITE_BUFFER_MAX_BYTES
        ? (pool_half < WRITE_BUFFER_MIN_BYTES ? WRITE_BUFFER_MIN_BYTES : pool_half)
        : WRITE_BUFFER_MAX_BYTES;
    return requested_bytes < WRITE_BUFFER_MIN_BYTES
        ? WRITE_BUFFER_MIN_BYTES
        : requested_bytes > override_cap
            ? override_cap
            : requested_bytes;
}

} // namespace nemo::core

#endif // NEMO_CORE_CONSTANTS_HPP
