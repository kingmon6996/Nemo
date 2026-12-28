// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#ifndef NEMO_STORAGE_RECORD_SERIALIZER_HPP
#define NEMO_STORAGE_RECORD_SERIALIZER_HPP

#include "nemo/storage/record.hpp"
#include "nemo/storage/tuple_layout.hpp"
#include <vector>
#include <span>
#include <cstddef>

namespace nemo::storage {

class RecordSerializer {
public:
    // Serialize a full record according to a specified tuple layout.
    static std::vector<std::byte> serialize(const Record& record, const TupleLayout& layout);
    static void serialize_fields_into(std::span<const types::Value> fields,
                                      const TupleLayout& layout,
                                      std::vector<std::byte>& buffer);
    static std::pair<std::uint32_t, std::uint32_t> append_fields_into(
                                      std::span<const types::Value> fields,
                                      const TupleLayout& layout,
                                      std::vector<std::byte>& buffer);
};

} // namespace nemo::storage

#endif // NEMO_STORAGE_RECORD_SERIALIZER_HPP
