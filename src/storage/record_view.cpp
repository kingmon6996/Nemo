// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#include "nemo/storage/record_view.hpp"
#include "nemo/storage/record_header.hpp"
#include "nemo/types/type_serializer.hpp"
#include <cstring>
#include <bit>

namespace nemo::storage {

namespace {

std::uint32_t read_le32(const std::byte* ptr) {
    std::uint32_t val;
    std::memcpy(&val, ptr, 4);
    if constexpr (std::endian::native == std::endian::big) {
        auto* p = reinterpret_cast<std::uint8_t*>(&val);
        std::swap(p[0], p[3]);
        std::swap(p[1], p[2]);
    }
    return val;
}

std::uint16_t read_le16(const std::byte* ptr) {
    std::uint16_t val;
    std::memcpy(&val, ptr, 2);
    if constexpr (std::endian::native == std::endian::big) {
        auto* p = reinterpret_cast<std::uint8_t*>(&val);
        std::swap(p[0], p[1]);
    }
    return val;
}

inline std::uint32_t read_varint(const std::byte* data, std::size_t size, std::size_t& pos) {
    std::uint32_t result = 0;
    unsigned shift = 0;
    while (pos < size && shift < 35) {
        const std::uint8_t b = std::to_integer<std::uint8_t>(data[pos++]);
        result |= static_cast<std::uint32_t>(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0) return result;
        shift += 7;
    }
    throw std::runtime_error("Corrupted varint in compact record");
}

inline std::uint64_t read_varint64(const std::byte* data, std::size_t size, std::size_t& pos) {
    std::uint64_t result = 0;
    unsigned shift = 0;
    while (pos < size && shift < 70) {
        const std::uint8_t b = std::to_integer<std::uint8_t>(data[pos++]);
        result |= static_cast<std::uint64_t>(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0) return result;
        shift += 7;
    }
    throw std::runtime_error("Corrupted 64-bit varint in compact record");
}

inline bool is_compact_int_col(const TupleLayout::Column& col) noexcept {
    return col.fixed_length > 0 &&
           (col.type == types::TypeID::SmallInt ||
            col.type == types::TypeID::Integer ||
            col.type == types::TypeID::BigInt);
}

} // namespace

RecordView::RecordView(std::span<const std::byte> bytes, const TupleLayout& layout) 
    : m_bytes(bytes), m_layout(layout) 
{
    if (bytes.size() < RecordHeader::COMPACT_HEADER_SIZE) {
        throw std::runtime_error("RecordView span too small for header");
    }

    const std::uint16_t flags = read_le16(bytes.data() + 4);
    m_header_size = RecordHeader::header_size_for_flags(flags);
    if (bytes.size() < m_header_size) {
        throw std::runtime_error("RecordView span too small for header");
    }
    
    m_has_nulls = (flags & RecordHeader::FLAG_HAS_NULLS) != 0;
    m_varlen_offsets_include_nulls =
        (flags & RecordHeader::FLAG_VARLEN_OFFSETS_INCLUDE_NULLS) != 0;
    m_varlen_varint = (flags & RecordHeader::FLAG_VARLEN_VARINT) != 0;
    m_compact_ints = (flags & RecordHeader::FLAG_COMPACT_INTS) != 0;
    const bool has_varlen = (flags & RecordHeader::FLAG_HAS_VARLEN) != 0;

    std::size_t null_bitmap_bytes = 0;
    if (m_has_nulls) {
        null_bitmap_bytes = (layout.column_count() + 7) / 8;
    }
    
    m_fixed_data_offset = m_header_size + null_bitmap_bytes;
    if (m_compact_ints) {
        std::size_t non_int_fixed = 0;
        for (std::size_t i = 0; i < layout.column_count(); ++i) {
            const auto& col = layout.column(i);
            if (col.fixed_length > 0 && !is_compact_int_col(col)) {
                non_int_fixed += col.fixed_length;
            }
        }
        m_compact_int_data_offset = m_fixed_data_offset + non_int_fixed;
        std::size_t pos = m_compact_int_data_offset;
        for (std::size_t i = 0; i < layout.column_count(); ++i) {
            const auto& col = layout.column(i);
            if (!is_compact_int_col(col) || is_null(i)) continue;
            (void)read_varint64(bytes.data(), bytes.size(), pos);
        }
        m_var_offset_array = pos;
        m_var_data_offset = pos;
    } else {
        m_var_offset_array = m_fixed_data_offset + layout.fixed_part_size();
        if (has_varlen && !m_varlen_varint) {
            std::size_t offset_count = layout.variable_count();
            if (!m_varlen_offsets_include_nulls) {
                offset_count = 0;
                for (std::size_t i = 0; i < layout.column_count(); ++i) {
                    if (layout.column(i).fixed_length == 0 && !is_null(i)) ++offset_count;
                }
            }
            m_var_data_offset = m_var_offset_array + offset_count * sizeof(std::uint32_t);
        } else {
            m_var_data_offset = m_var_offset_array;
        }
    }
}

bool RecordView::is_null(std::size_t index) const {
    if (!m_has_nulls) return false;
    
    std::size_t bitmap_offset = m_header_size;
    std::size_t byte_idx = index / 8;
    std::size_t bit_idx = index % 8;
    
    const std::uint8_t* bitmap = reinterpret_cast<const std::uint8_t*>(m_bytes.data() + bitmap_offset);
    return (bitmap[byte_idx] & (1 << bit_idx)) != 0;
}

types::Value RecordView::field(std::size_t index) const {
    if (is_null(index)) {
        return types::Value(m_layout.column(index).type);
    }
    
    const auto& col = m_layout.column(index);
    if (col.fixed_length > 0) {
        if (m_compact_ints) {
            if (is_compact_int_col(col)) {
                std::size_t pos = m_compact_int_data_offset;
                std::uint64_t zz = 0;
                for (std::size_t i = 0; i <= index; ++i) {
                    const auto& c = m_layout.column(i);
                    if (!is_compact_int_col(c) || is_null(i)) continue;
                    zz = read_varint64(m_bytes.data(), m_bytes.size(), pos);
                }
                const std::int64_t v = RecordHeader::zigzag_decode_i64(zz);
                if (col.type == types::TypeID::SmallInt) return types::Value(static_cast<std::int16_t>(v));
                if (col.type == types::TypeID::Integer) return types::Value(static_cast<std::int32_t>(v));
                return types::Value(v);
            }
            std::size_t non_int_off = 0;
            for (std::size_t i = 0; i < index; ++i) {
                const auto& c = m_layout.column(i);
                if (c.fixed_length > 0 && !is_compact_int_col(c)) {
                    non_int_off += c.fixed_length;
                }
            }
            const std::uint8_t* ptr = reinterpret_cast<const std::uint8_t*>(m_bytes.data() + m_fixed_data_offset + non_int_off);
            std::vector<std::uint8_t> buf(ptr, ptr + col.fixed_length);
            return types::TypeSerializer::deserialize(buf, col.type);
        }
        // Fixed length
        const std::uint8_t* ptr = reinterpret_cast<const std::uint8_t*>(m_bytes.data() + m_fixed_data_offset + col.offset);
        std::vector<std::uint8_t> buf(ptr, ptr + col.fixed_length);
        return types::TypeSerializer::deserialize(buf, col.type);
    } else if (m_varlen_varint) {
        std::size_t pos = m_var_data_offset;
        std::uint32_t len = 0;
        for (std::size_t i = 0; i <= index; ++i) {
            if (m_layout.column(i).fixed_length != 0 || is_null(i)) continue;
            len = read_varint(m_bytes.data(), m_bytes.size(), pos);
            if (pos + len > m_bytes.size()) {
                throw std::runtime_error("Corrupted compact varlen field");
            }
            if (i < index) pos += len;
        }
        const std::uint8_t* ptr = reinterpret_cast<const std::uint8_t*>(m_bytes.data() + pos);
        std::vector<std::uint8_t> buf(ptr, ptr + len);
        return types::TypeSerializer::deserialize(buf, col.type);
    } else {
        // Variable length. Find the index in var array.
        std::uint32_t var_idx = 0;
        for (std::size_t i = 0; i < index; ++i) {
            if (m_layout.column(i).fixed_length == 0 &&
                (m_varlen_offsets_include_nulls || !is_null(i))) {
                var_idx++;
            }
        }
        
        const std::byte* array_ptr = m_bytes.data() + m_var_offset_array;
        std::uint32_t current_offset = read_le32(array_ptr + var_idx * 4);
        
        // Find next offset to determine length
        std::uint32_t next_offset = static_cast<std::uint32_t>(m_bytes.size() - m_var_data_offset);
        
        std::uint32_t next_var_idx = var_idx + 1;
        
        for (std::size_t i = index + 1; i < m_layout.column_count(); ++i) {
             if (m_layout.column(i).fixed_length == 0 &&
                 (m_varlen_offsets_include_nulls || !is_null(i))) {
                 next_offset = read_le32(array_ptr + next_var_idx * 4);
                 break;
             }
        }
        
        std::uint32_t len = next_offset - current_offset;
        const std::uint8_t* ptr = reinterpret_cast<const std::uint8_t*>(m_bytes.data() + m_var_data_offset + current_offset);
        std::vector<std::uint8_t> buf(ptr, ptr + len);
        return types::TypeSerializer::deserialize(buf, col.type);
    }
}

types::ValueView RecordView::field_view(std::size_t index) const {
    if (is_null(index)) {
        return types::ValueView(); // Null view
    }
    
    const auto& col = m_layout.column(index);
    if (col.fixed_length > 0) {
        if (m_compact_ints) {
            if (is_compact_int_col(col)) {
                std::size_t pos = m_compact_int_data_offset;
                std::size_t start = pos;
                for (std::size_t i = 0; i <= index; ++i) {
                    const auto& c = m_layout.column(i);
                    if (!is_compact_int_col(c) || is_null(i)) continue;
                    start = pos;
                    (void)read_varint64(m_bytes.data(), m_bytes.size(), pos);
                }
                std::span<const std::byte> span(m_bytes.data() + start, pos - start);
                return types::ValueView(span, col.type);
            }
            std::size_t non_int_off = 0;
            for (std::size_t i = 0; i < index; ++i) {
                const auto& c = m_layout.column(i);
                if (c.fixed_length > 0 && !is_compact_int_col(c)) {
                    non_int_off += c.fixed_length;
                }
            }
            std::span<const std::byte> span(m_bytes.data() + m_fixed_data_offset + non_int_off, col.fixed_length);
            return types::ValueView(span, col.type);
        }
        // Fixed length
        std::span<const std::byte> span(m_bytes.data() + m_fixed_data_offset + col.offset, col.fixed_length);
        return types::ValueView(span, col.type);
    } else if (m_varlen_varint) {
        std::size_t pos = m_var_data_offset;
        std::uint32_t len = 0;
        for (std::size_t i = 0; i <= index; ++i) {
            if (m_layout.column(i).fixed_length != 0 || is_null(i)) continue;
            len = read_varint(m_bytes.data(), m_bytes.size(), pos);
            if (pos + len > m_bytes.size()) {
                throw std::runtime_error("Corrupted compact varlen field");
            }
            if (i < index) pos += len;
        }
        if (col.type == types::TypeID::Text || col.type == types::TypeID::VarChar || col.type == types::TypeID::Char) {
            std::string_view sv(reinterpret_cast<const char*>(m_bytes.data() + pos), len);
            return types::ValueView(sv, col.type);
        } else {
            std::span<const std::byte> span(m_bytes.data() + pos, len);
            return types::ValueView(span, col.type);
        }
    } else {
        // Variable length. Find the index in var array.
        std::uint32_t var_idx = 0;
        for (std::size_t i = 0; i < index; ++i) {
            if (m_layout.column(i).fixed_length == 0 &&
                (m_varlen_offsets_include_nulls || !is_null(i))) {
                var_idx++;
            }
        }
        
        const std::byte* array_ptr = m_bytes.data() + m_var_offset_array;
        std::uint32_t current_offset = read_le32(array_ptr + var_idx * 4);
        
        std::uint32_t next_offset = static_cast<std::uint32_t>(m_bytes.size() - m_var_data_offset);
        std::uint32_t next_var_idx = var_idx + 1;
        
        for (std::size_t i = index + 1; i < m_layout.column_count(); ++i) {
             if (m_layout.column(i).fixed_length == 0 &&
                 (m_varlen_offsets_include_nulls || !is_null(i))) {
                 next_offset = read_le32(array_ptr + next_var_idx * 4);
                 break;
             }
        }
        
        std::uint32_t len = next_offset - current_offset;
        
        if (col.type == types::TypeID::Text || col.type == types::TypeID::VarChar || col.type == types::TypeID::Char) {
            std::string_view sv(reinterpret_cast<const char*>(m_bytes.data() + m_var_data_offset + current_offset), len);
            return types::ValueView(sv, col.type);
        } else {
            std::span<const std::byte> span(m_bytes.data() + m_var_data_offset + current_offset, len);
            return types::ValueView(span, col.type);
        }
    }
}

} // namespace nemo::storage
