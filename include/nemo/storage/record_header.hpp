// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#ifndef NEMO_STORAGE_RECORD_HEADER_HPP
#define NEMO_STORAGE_RECORD_HEADER_HPP

#include <cstdint>
#include <cstddef>
#include <cstring>

#include "nemo/transaction/mvcc_header.hpp"

namespace nemo::storage {

// The header at the beginning of each physical record on a page.
struct RecordHeader {
    std::uint32_t size{0}; // Size of the record data (including header)
    
    // Bitmask for flags (e.g. is_deleted, has_nulls, has_variable_data)
    std::uint16_t flags{0};
    
    // MVCC specific metadata
    transaction::MVCCHeader mvcc;

    // Flag constants
    static constexpr std::uint16_t FLAG_DELETED = 1 << 0;
    static constexpr std::uint16_t FLAG_HAS_NULLS = 1 << 1;
    static constexpr std::uint16_t FLAG_HAS_VARLEN = 1 << 2;
    static constexpr std::uint16_t FLAG_VARLEN_OFFSETS_INCLUDE_NULLS = 1 << 3;
    static constexpr std::uint16_t FLAG_COMPACT_HEADER = 1 << 4;
    static constexpr std::uint16_t FLAG_VARLEN_VARINT = 1 << 5;
    static constexpr std::uint16_t FLAG_COMPACT_INTS = 1 << 6;
    static constexpr std::size_t COMPACT_HEADER_SIZE = 6; // u32 size + u16 flags

    static inline std::uint64_t zigzag_encode_i64(std::int64_t v) noexcept {
        const std::uint64_t uv = static_cast<std::uint64_t>(v);
        return (uv << 1) ^ static_cast<std::uint64_t>(v < 0 ? ~std::uint64_t{0} : std::uint64_t{0});
    }

    static inline std::int64_t zigzag_decode_i64(std::uint64_t z) noexcept {
        return static_cast<std::int64_t>((z >> 1) ^ (std::uint64_t{0} - (z & std::uint64_t{1})));
    }

    static inline std::uint16_t read_flags_le(const std::byte* data) noexcept {
        std::uint16_t f = 0;
        std::memcpy(&f, data + 4, sizeof(f));
        return f;
    }

    static inline std::size_t header_size_for_flags(std::uint16_t f) noexcept {
        return (f & FLAG_COMPACT_HEADER) != 0 ? COMPACT_HEADER_SIZE : sizeof(RecordHeader);
    }

    bool is_deleted() const noexcept { return (flags & FLAG_DELETED) != 0; }
    void set_deleted(bool v) noexcept { 
        if (v) flags = static_cast<std::uint16_t>(flags | FLAG_DELETED); 
        else flags = static_cast<std::uint16_t>(flags & ~FLAG_DELETED); 
    }

    bool has_nulls() const noexcept { return (flags & FLAG_HAS_NULLS) != 0; }
    void set_has_nulls(bool v) noexcept { 
        if (v) flags = static_cast<std::uint16_t>(flags | FLAG_HAS_NULLS); 
        else flags = static_cast<std::uint16_t>(flags & ~FLAG_HAS_NULLS); 
    }

    bool has_varlen() const noexcept { return (flags & FLAG_HAS_VARLEN) != 0; }
    void set_has_varlen(bool v) noexcept { 
        if (v) flags = static_cast<std::uint16_t>(flags | FLAG_HAS_VARLEN); 
        else flags = static_cast<std::uint16_t>(flags & ~FLAG_HAS_VARLEN); 
    }

    bool varlen_offsets_include_nulls() const noexcept {
        return (flags & FLAG_VARLEN_OFFSETS_INCLUDE_NULLS) != 0;
    }

    void set_varlen_offsets_include_nulls(bool v) noexcept {
        if (v) flags = static_cast<std::uint16_t>(flags | FLAG_VARLEN_OFFSETS_INCLUDE_NULLS);
        else flags = static_cast<std::uint16_t>(flags & ~FLAG_VARLEN_OFFSETS_INCLUDE_NULLS);
    }
};

} // namespace nemo::storage

#endif // NEMO_STORAGE_RECORD_HEADER_HPP
