// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#ifndef NEMO_STORAGE_SLOT_HPP
#define NEMO_STORAGE_SLOT_HPP

#include <cstdint>

namespace nemo::storage {

// Represents a compact 4-byte entry in the slotted page directory.
// Bit layout: [0..14] offset (15 bits, up to 32 KB),
//             [15..29] length (15 bits, up to 32 KB),
//             [30..31] flags (2 bits: 0=EMPTY, 1=LIVE, 2=DELETED).
struct Slot {
    std::uint32_t word{0};

    static constexpr std::uint32_t OFFSET_MASK = 0x7FFFu;
    static constexpr std::uint32_t LENGTH_SHIFT = 15u;
    static constexpr std::uint32_t LENGTH_MASK = 0x7FFFu;
    static constexpr std::uint32_t FLAGS_SHIFT = 30u;

    static constexpr std::uint16_t FLAG_EMPTY = 0;
    static constexpr std::uint16_t FLAG_LIVE = 1;
    static constexpr std::uint16_t FLAG_DELETED = 2;

    std::uint32_t offset() const noexcept { return word & OFFSET_MASK; }
    std::uint32_t length() const noexcept { return (word >> LENGTH_SHIFT) & LENGTH_MASK; }
    std::uint16_t flags() const noexcept { return static_cast<std::uint16_t>((word >> FLAGS_SHIFT) & 0x3u); }

    void set(std::uint32_t off, std::uint32_t len, std::uint16_t flg) noexcept {
        word = (off & OFFSET_MASK) |
               ((len & LENGTH_MASK) << LENGTH_SHIFT) |
               ((static_cast<std::uint32_t>(flg) & 0x3u) << FLAGS_SHIFT);
    }
    void set_offset(std::uint32_t off) noexcept {
        word = (word & ~OFFSET_MASK) | (off & OFFSET_MASK);
    }
    void set_length(std::uint32_t len) noexcept {
        word = (word & ~(LENGTH_MASK << LENGTH_SHIFT)) | ((len & LENGTH_MASK) << LENGTH_SHIFT);
    }

    bool is_empty() const noexcept { return flags() == FLAG_EMPTY; }
    bool is_live() const noexcept { return flags() == FLAG_LIVE; }
    bool is_deleted() const noexcept { return flags() == FLAG_DELETED; }

    void set_live() noexcept {
        word = (word & ~(0x3u << FLAGS_SHIFT)) | (static_cast<std::uint32_t>(FLAG_LIVE) << FLAGS_SHIFT);
    }
    void set_deleted() noexcept {
        word = (word & ~(0x3u << FLAGS_SHIFT)) | (static_cast<std::uint32_t>(FLAG_DELETED) << FLAGS_SHIFT);
    }
    void set_empty() noexcept { word = 0; }
};

static_assert(sizeof(Slot) == 4, "Compact Slot must be 4 bytes");

} // namespace nemo::storage

#endif // NEMO_STORAGE_SLOT_HPP
