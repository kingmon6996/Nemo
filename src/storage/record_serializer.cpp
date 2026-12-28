// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#include "nemo/storage/record_serializer.hpp"
#include "nemo/storage/record_header.hpp"
#include "nemo/types/type_serializer.hpp"
#include <cstring>
#include <bit>
#include <stdexcept>

namespace nemo::storage {


namespace {

template <typename T>
inline void write_fixed_le(std::byte* dst, T val) noexcept {
    if constexpr (std::endian::native == std::endian::big) {
        auto* p = reinterpret_cast<std::uint8_t*>(&val);
        for (std::size_t i = 0; i < sizeof(T) / 2; ++i) {
            std::swap(p[i], p[sizeof(T) - 1 - i]);
        }
    }
    std::memcpy(dst, &val, sizeof(T));
}

inline void write_varint(std::vector<std::byte>& buf, std::uint32_t value) {
    if (value < 0x80u) {
        buf.push_back(static_cast<std::byte>(value));
        return;
    }
    std::byte tmp[5];
    std::size_t n = 0;
    while (value >= 0x80u) {
        tmp[n++] = static_cast<std::byte>((value & 0x7Fu) | 0x80u);
        value >>= 7;
    }
    tmp[n++] = static_cast<std::byte>(value);
    buf.insert(buf.end(), tmp, tmp + n);
}

inline void write_varint64(std::vector<std::byte>& buf, std::uint64_t value) {
    if (value < 0x80ULL) {
        buf.push_back(static_cast<std::byte>(value));
        return;
    }
    std::byte tmp[10];
    std::size_t n = 0;
    while (value >= 0x80ULL) {
        tmp[n++] = static_cast<std::byte>((value & 0x7FULL) | 0x80ULL);
        value >>= 7;
    }
    tmp[n++] = static_cast<std::byte>(value);
    buf.insert(buf.end(), tmp, tmp + n);
}

inline bool is_compact_int_col(const TupleLayout::Column& col) noexcept {
    return col.fixed_length > 0 &&
           (col.type == types::TypeID::SmallInt ||
            col.type == types::TypeID::Integer ||
            col.type == types::TypeID::BigInt);
}

std::pair<std::uint32_t, std::uint32_t> append_fields_impl(
                                      std::span<const types::Value> fields,
                                      const TupleLayout& layout,
                                      std::vector<std::byte>& buffer,
                                      bool compact) {
    const std::size_t col_count = layout.column_count();
    if (fields.size() != col_count) {
        throw std::invalid_argument("Record field count does not match layout");
    }

    const std::size_t base_offset = buffer.size();
    const std::size_t hdr_size = compact ? RecordHeader::COMPACT_HEADER_SIZE : sizeof(RecordHeader);

    bool has_nulls = false;
    bool use_compact_ints = false;
    std::size_t compact_non_int_fixed_bytes = 0;
    std::size_t est_var_bytes = 0;
    const bool has_varlen = layout.variable_count() > 0;
    for (std::size_t i = 0; i < col_count; ++i) {
        const auto& col = layout.column(i);
        const auto& f = fields[i];
        if (compact && is_compact_int_col(col)) {
            use_compact_ints = true;
        } else if (col.fixed_length > 0) {
            compact_non_int_fixed_bytes += col.fixed_length;
        }
        if (f.is_null()) {
            has_nulls = true;
        } else if (col.fixed_length == 0) {
            const auto t = f.type();
            if (t == types::TypeID::Text || t == types::TypeID::VarChar || t == types::TypeID::Char) {
                est_var_bytes += f.get<std::string>().size() + 2;
            } else if (t == types::TypeID::Bytea) {
                est_var_bytes += f.get<std::vector<std::uint8_t>>().size() + 2;
            } else {
                est_var_bytes += 32;
            }
        } else if (compact && is_compact_int_col(col)) {
            est_var_bytes += 4;
        }
    }

    const std::size_t null_bitmap_bytes = has_nulls ? ((col_count + 7) / 8) : 0;
    const std::size_t fixed_area_bytes = use_compact_ints ? compact_non_int_fixed_bytes : layout.fixed_part_size();
    const std::size_t var_offsets_bytes = (!compact && has_varlen) ? (layout.variable_count() * sizeof(std::uint32_t)) : 0;
    const std::size_t fixed_area_rel = hdr_size + null_bitmap_bytes;
    const std::size_t var_offset_array_rel = fixed_area_rel + fixed_area_bytes;
    const std::size_t var_data_rel = var_offset_array_rel + var_offsets_bytes;

    if (buffer.capacity() < base_offset + var_data_rel + est_var_bytes) {
        buffer.reserve(std::max(buffer.capacity() * 2, base_offset + var_data_rel + est_var_bytes));
    }
    buffer.resize(base_offset + var_data_rel, std::byte{0});

    // 1. Write NULL bitmap in-place if needed
    if (has_nulls) {
        std::byte* bitmap = buffer.data() + base_offset + hdr_size;
        for (std::size_t i = 0; i < col_count; ++i) {
            if (fields[i].is_null()) {
                bitmap[i / 8] |= static_cast<std::byte>(1 << (i % 8));
            }
        }
    }

    // 2. Write fixed-size fields in-place without temporary heap vectors
    std::byte* fixed_ptr = buffer.data() + base_offset + fixed_area_rel;
    std::size_t non_int_cursor = 0;
    for (std::size_t i = 0; i < col_count; ++i) {
        const auto& col = layout.column(i);
        const auto& val = fields[i];
        if (col.fixed_length == 0) continue;
        if (use_compact_ints && is_compact_int_col(col)) continue;
        std::byte* dst = use_compact_ints ? (fixed_ptr + non_int_cursor) : (fixed_ptr + col.offset);
        non_int_cursor += col.fixed_length;
        if (val.is_null()) continue;
        switch (val.type()) {
            case types::TypeID::Boolean:
                if (col.fixed_length != 1) throw std::runtime_error("Fixed length serialization mismatch");
                dst[0] = static_cast<std::byte>(val.get<bool>() ? 1 : 0);
                break;
            case types::TypeID::SmallInt:
                if (col.fixed_length != sizeof(std::int16_t)) throw std::runtime_error("Fixed length serialization mismatch");
                write_fixed_le(dst, val.get<std::int16_t>());
                break;
            case types::TypeID::Integer:
                if (col.fixed_length != sizeof(std::int32_t)) throw std::runtime_error("Fixed length serialization mismatch");
                write_fixed_le(dst, val.get<std::int32_t>());
                break;
            case types::TypeID::BigInt:
                if (col.fixed_length != sizeof(std::int64_t)) throw std::runtime_error("Fixed length serialization mismatch");
                write_fixed_le(dst, val.get<std::int64_t>());
                break;
            case types::TypeID::Real:
                if (col.fixed_length != sizeof(float)) throw std::runtime_error("Fixed length serialization mismatch");
                write_fixed_le(dst, val.get<float>());
                break;
            case types::TypeID::Double:
                if (col.fixed_length != sizeof(double)) throw std::runtime_error("Fixed length serialization mismatch");
                write_fixed_le(dst, val.get<double>());
                break;
            default: {
                auto bytes = types::TypeSerializer::serialize(val);
                if (bytes.size() != col.fixed_length) {
                    throw std::runtime_error("Fixed length serialization mismatch");
                }
                std::memcpy(dst, bytes.data(), bytes.size());
                break;
            }
        }
    }

    // 2b. Compact zigzag LEB128 varint stream for non-null integer columns
    if (use_compact_ints) {
        for (std::size_t i = 0; i < col_count; ++i) {
            const auto& col = layout.column(i);
            if (!is_compact_int_col(col)) continue;
            const auto& val = fields[i];
            if (val.is_null()) continue;
            std::int64_t iv = 0;
            switch (val.type()) {
                case types::TypeID::SmallInt: iv = static_cast<std::int64_t>(val.get<std::int16_t>()); break;
                case types::TypeID::Integer: iv = static_cast<std::int64_t>(val.get<std::int32_t>()); break;
                case types::TypeID::BigInt: iv = val.get<std::int64_t>(); break;
                default: break;
            }
            write_varint64(buffer, RecordHeader::zigzag_encode_i64(iv));
        }
    }

    // 3. Write variable-size fields:
    //    - compact mode: inline LEB128 varint length + bytes per non-null varlen field
    //    - full mode: fixed 4-byte offset table + concatenated bytes
    if (has_varlen) {
        if (compact) {
            for (std::size_t i = 0; i < col_count; ++i) {
                const auto& col = layout.column(i);
                if (col.fixed_length != 0) continue;
                const auto& val = fields[i];
                if (val.is_null()) continue;
                const auto vt = val.type();
                if (vt == types::TypeID::Char || vt == types::TypeID::VarChar || vt == types::TypeID::Text) {
                    const auto& str = val.get<std::string>();
                    write_varint(buffer, static_cast<std::uint32_t>(str.size()));
                    if (!str.empty()) {
                        const auto* bptr = reinterpret_cast<const std::byte*>(str.data());
                        buffer.insert(buffer.end(), bptr, bptr + str.size());
                    }
                } else if (vt == types::TypeID::Bytea) {
                    const auto& b = val.get<std::vector<std::uint8_t>>();
                    write_varint(buffer, static_cast<std::uint32_t>(b.size()));
                    if (!b.empty()) {
                        const auto* bptr = reinterpret_cast<const std::byte*>(b.data());
                        buffer.insert(buffer.end(), bptr, bptr + b.size());
                    }
                } else {
                    auto bytes = types::TypeSerializer::serialize(val);
                    write_varint(buffer, static_cast<std::uint32_t>(bytes.size()));
                    if (!bytes.empty()) {
                        const auto* bptr = reinterpret_cast<const std::byte*>(bytes.data());
                        buffer.insert(buffer.end(), bptr, bptr + bytes.size());
                    }
                }
            }
        } else {
            std::uint32_t var_idx = 0;
            std::uint32_t current_var_data_offset = 0;

            for (std::size_t i = 0; i < col_count; ++i) {
                const auto& col = layout.column(i);
                if (col.fixed_length != 0) continue;

                std::byte* off_ptr = buffer.data() + base_offset + var_offset_array_rel + (var_idx * 4);
                write_fixed_le(off_ptr, current_var_data_offset);

                const auto& val = fields[i];
                if (!val.is_null()) {
                    const auto vt = val.type();
                    if (vt == types::TypeID::Char || vt == types::TypeID::VarChar || vt == types::TypeID::Text) {
                        const auto& str = val.get<std::string>();
                        if (!str.empty()) {
                            const auto* bptr = reinterpret_cast<const std::byte*>(str.data());
                            buffer.insert(buffer.end(), bptr, bptr + str.size());
                            current_var_data_offset += static_cast<std::uint32_t>(str.size());
                        }
                    } else if (vt == types::TypeID::Bytea) {
                        const auto& b = val.get<std::vector<std::uint8_t>>();
                        if (!b.empty()) {
                            const auto* bptr = reinterpret_cast<const std::byte*>(b.data());
                            buffer.insert(buffer.end(), bptr, bptr + b.size());
                            current_var_data_offset += static_cast<std::uint32_t>(b.size());
                        }
                    } else {
                        auto bytes = types::TypeSerializer::serialize(val);
                        if (!bytes.empty()) {
                            const auto* bptr = reinterpret_cast<const std::byte*>(bytes.data());
                            buffer.insert(buffer.end(), bptr, bptr + bytes.size());
                            current_var_data_offset += static_cast<std::uint32_t>(bytes.size());
                        }
                    }
                }
                ++var_idx;
            }
        }
    }

    // 4. Backfill header
    const std::uint32_t rec_len = static_cast<std::uint32_t>(buffer.size() - base_offset);
    if (compact) {
        std::uint16_t flags = RecordHeader::FLAG_COMPACT_HEADER;
        if (has_nulls) flags = static_cast<std::uint16_t>(flags | RecordHeader::FLAG_HAS_NULLS);
        if (use_compact_ints) flags = static_cast<std::uint16_t>(flags | RecordHeader::FLAG_COMPACT_INTS);
        if (has_varlen) {
            flags = static_cast<std::uint16_t>(flags | RecordHeader::FLAG_HAS_VARLEN | RecordHeader::FLAG_VARLEN_VARINT);
        }
        write_fixed_le(buffer.data() + base_offset, rec_len);
        write_fixed_le(buffer.data() + base_offset + 4, flags);
    } else {
        RecordHeader header;
        header.size = rec_len;
        header.set_has_nulls(has_nulls);
        header.set_has_varlen(has_varlen);
        header.set_varlen_offsets_include_nulls(has_varlen);
        if constexpr (std::endian::native == std::endian::big) {
            auto* p32 = reinterpret_cast<std::uint8_t*>(&header.size);
            std::swap(p32[0], p32[3]);
            std::swap(p32[1], p32[2]);
            auto* p16 = reinterpret_cast<std::uint8_t*>(&header.flags);
            std::swap(p16[0], p16[1]);
        }
        std::memcpy(buffer.data() + base_offset, &header, sizeof(RecordHeader));
    }
    return {static_cast<std::uint32_t>(base_offset), rec_len};
}

} // namespace

std::pair<std::uint32_t, std::uint32_t> RecordSerializer::append_fields_into(
                                      std::span<const types::Value> fields,
                                      const TupleLayout& layout,
                                      std::vector<std::byte>& buffer) {
    return append_fields_impl(fields, layout, buffer, true);
}

void RecordSerializer::serialize_fields_into(std::span<const types::Value> fields,
                                             const TupleLayout& layout,
                                             std::vector<std::byte>& buffer) {
    buffer.clear();
    (void)append_fields_impl(fields, layout, buffer, true);
}

std::vector<std::byte> RecordSerializer::serialize(const Record& record, const TupleLayout& layout) {
    std::vector<std::byte> buffer;
    // Keep full RecordHeader for TableHeap MVCC compatibility
    (void)append_fields_impl(record.fields(), layout, buffer, false);
    return buffer;
}

} // namespace nemo::storage
