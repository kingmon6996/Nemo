// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#include "api_internal.hpp"

#include "nemo/storage/page_header.hpp"
#include "nemo/storage/page_handle.hpp"
#include "nemo/storage/serialization.hpp"
#include "nemo/storage/record_serializer.hpp"
#include "nemo/storage/record_deserializer.hpp"
#include "nemo/storage/record_header.hpp"
#include "nemo/storage/slot.hpp"
#include "nemo/storage/table_page.hpp"
#include "nemo/catalog/catalog_serializer.hpp"
#include "nemo/catalog/schema.hpp"
#include "nemo/catalog/table_metadata.hpp"
#include "nemo/types/type_serializer.hpp"
#include "nemo/logging/logger.hpp"
#include "nemo/wal/log_reader.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <limits>
#include <queue>
#include <stdexcept>
#include <unordered_set>

namespace nemo::api::state_storage {
namespace {

constexpr std::array<std::byte, 8> STATE_MAGIC{
    std::byte{0x4E}, std::byte{0x45}, std::byte{0x4D}, std::byte{0x4F},
    std::byte{0x53}, std::byte{0x54}, std::byte{0x41}, std::byte{0x31}};
constexpr std::array<std::byte, 4> PAGE_MAGIC{
    std::byte{0x4E}, std::byte{0x53}, std::byte{0x54}, std::byte{0x31}};
constexpr std::uint32_t FORMAT_VERSION = 3;
constexpr std::size_t PAGE_LINK_SIZE = 24;
constexpr std::uint32_t MAX_ITEMS = 100'000'000;
constexpr std::uint32_t MAX_FIELD_SIZE = 64 * 1024 * 1024;
constexpr std::uint64_t MAX_STATE_SIZE = 16ULL * 1024ULL * 1024ULL * 1024ULL;

class Writer {
public:
    void u8(std::uint8_t value) {
        m_bytes.push_back(static_cast<std::byte>(value));
    }

    void u16(std::uint16_t value) {
        const auto offset = m_bytes.size();
        m_bytes.resize(offset + 2);
        storage::write_u16_le(m_bytes, offset, value);
    }

    void u32(std::uint32_t value) {
        const auto offset = m_bytes.size();
        m_bytes.resize(offset + 4);
        storage::write_u32_le(m_bytes, offset, value);
    }

    void u64(std::uint64_t value) {
        const auto offset = m_bytes.size();
        m_bytes.resize(offset + 8);
        storage::write_u64_le(m_bytes, offset, value);
    }

    void i64(std::int64_t value) {
        u64(static_cast<std::uint64_t>(value));
    }

    void record_id(const storage::RecordID& value) {
        u64(value.page_id().value());
        u32(value.slot_id());
    }

    void string(const std::string& value) {
        if (value.size() > MAX_FIELD_SIZE) {
            throw std::length_error("State string exceeds format limit");
        }
        u32(static_cast<std::uint32_t>(value.size()));
        bytes(std::as_bytes(std::span(value.data(), value.size())));
    }

    void value(const types::Value& value) {
        u16(static_cast<std::uint16_t>(value.type()));
        u8(value.is_null() ? 1 : 0);
        const auto encoded = value.is_null()
            ? std::vector<std::uint8_t>{}
            : types::TypeSerializer::serialize(value);
        if (encoded.size() > MAX_FIELD_SIZE) {
            throw std::length_error("State value exceeds format limit");
        }
        u32(static_cast<std::uint32_t>(encoded.size()));
        bytes(std::as_bytes(std::span(encoded.data(), encoded.size())));
    }

    void bytes(std::span<const std::byte> bytes) {
        if (bytes.size() > MAX_STATE_SIZE - m_bytes.size()) {
            throw std::length_error("State exceeds format limit");
        }
        m_bytes.insert(m_bytes.end(), bytes.begin(), bytes.end());
    }

    const std::vector<std::byte>& data() const noexcept {
        return m_bytes;
    }

private:
    std::vector<std::byte> m_bytes;
};

class Reader {
public:
    explicit Reader(std::span<const std::byte> bytes) : m_bytes(bytes) {}

    std::uint8_t u8() {
        require(1);
        return static_cast<std::uint8_t>(m_bytes[m_offset++]);
    }

    std::uint16_t u16() {
        require(2);
        const auto value = storage::read_u16_le(m_bytes, m_offset);
        m_offset += 2;
        return value;
    }

    std::uint32_t u32() {
        require(4);
        const auto value = storage::read_u32_le(m_bytes, m_offset);
        m_offset += 4;
        return value;
    }

    std::uint64_t u64() {
        require(8);
        const auto value = storage::read_u64_le(m_bytes, m_offset);
        m_offset += 8;
        return value;
    }

    std::int64_t i64() {
        return static_cast<std::int64_t>(u64());
    }

    storage::RecordID record_id() {
        const PageID page_id(u64());
        const auto slot_id = u32();
        if (!page_id.is_valid() || slot_id == storage::RecordID::INVALID_SLOT) {
            throw std::runtime_error("Invalid record identifier in database state");
        }
        return storage::RecordID(page_id, slot_id);
    }

    std::string string() {
        const auto size = u32();
        if (size > MAX_FIELD_SIZE) throw std::runtime_error("Invalid state string size");
        require(size);
        std::string result(reinterpret_cast<const char*>(m_bytes.data() + m_offset), size);
        m_offset += size;
        return result;
    }

    types::Value value() {
        const auto type_raw = u16();
        const auto null_marker = u8();
        const auto size = u32();
        if (null_marker > 1 || size > MAX_FIELD_SIZE) {
            throw std::runtime_error("Invalid state value header");
        }
        const auto type = static_cast<types::TypeID>(type_raw);
        if (type >= types::TypeID::Invalid) {
            throw std::runtime_error("Invalid type in database state");
        }
        require(size);
        if (null_marker != 0) {
            if (size != 0) throw std::runtime_error("Null state value has payload");
            return types::Value(type);
        }
        std::vector<std::uint8_t> encoded(size);
        if (size != 0) {
            std::memcpy(encoded.data(), m_bytes.data() + m_offset, size);
        }
        m_offset += size;
        return types::TypeSerializer::deserialize(encoded, type);
    }

    bool empty() const noexcept {
        return m_offset == m_bytes.size();
    }

private:
    void require(std::size_t size) const {
        if (size > m_bytes.size() - m_offset) {
            throw std::runtime_error("Truncated database state");
        }
    }

    std::span<const std::byte> m_bytes;
    std::size_t m_offset{0};
};

template <typename Map>
std::vector<std::string> sorted_string_keys(const Map& map) {
    std::vector<std::string> keys;
    keys.reserve(map.size());
    for (const auto& entry : map) keys.push_back(entry.first);
    std::sort(keys.begin(), keys.end());
    return keys;
}

bool serialize_state(const SharedDatabaseState& state, Writer& writer) {
    std::shared_lock db_lock(state.db_mutex);
    writer.bytes(STATE_MAGIC);
    writer.u32(FORMAT_VERSION);
    const std::uint64_t persisted_lsn = state.wal_manager
        ? state.wal_manager->get_flushed_lsn().value()
        : state.last_persisted_lsn.load(std::memory_order_acquire);
    writer.u64(persisted_lsn);

    if (state.sequences.size() > MAX_ITEMS || state.tables.size() > MAX_ITEMS ||
        state.views.size() > MAX_ITEMS || state.indexes.size() > MAX_ITEMS) {
        return false;
    }

    writer.u32(static_cast<std::uint32_t>(state.sequences.size()));
    for (const auto& name : sorted_string_keys(state.sequences)) {
        const auto& sequence = state.sequences.at(name);
        std::lock_guard seq_lock(sequence->mutex);
        writer.string(sequence->name);
        writer.i64(sequence->current_val);
        writer.i64(sequence->start_with);
        writer.i64(sequence->increment_by);
        writer.i64(sequence->min_val);
        writer.i64(sequence->max_val);
        writer.u8(sequence->is_cycle ? 1 : 0);
        writer.u8(sequence->is_called ? 1 : 0);
    }

    writer.u32(static_cast<std::uint32_t>(state.views.size()));
    for (const auto& name : sorted_string_keys(state.views)) {
        writer.string(name);
        writer.string(state.views.at(name));
    }

    writer.u32(static_cast<std::uint32_t>(state.tables.size()));
    for (const auto& name : sorted_string_keys(state.tables)) {
        const auto& table = state.tables.at(name);
        std::shared_lock table_lock(table->mutex);
        writer.string(table->name);
        writer.u64(table->autoincrement_col_idx);
        writer.string(table->autoincrement_seq_name);
        if (table->columns.size() > MAX_ITEMS) return false;
        writer.u32(static_cast<std::uint32_t>(table->columns.size()));
        for (const auto& column : table->columns) {
            writer.string(column.name);
            writer.u32(static_cast<std::uint32_t>(column.type));
            writer.u8(column.nullable ? 1 : 0);
            writer.string(column.table);
            writer.u8(column.is_autoincrement ? 1 : 0);
            writer.string(column.sequence_name);
        }

        writer.u64(table->storage_root_page.value());
        writer.u64(table->storage_tail_page.value());
        const bool store_page_chain_only =
            table->paged_only || table->sample_rows.size() > TableData::ROW_CACHE_CAP;
        writer.u8(store_page_chain_only ? 1 : 0);
        if (store_page_chain_only) {
            writer.u64(static_cast<std::uint64_t>(table->total_rows));
        } else {
            std::uint32_t visible_rows = 0;
            for (std::size_t row = 0; row < table->sample_rows.size(); ++row) {
                if (table->is_row_visible(row)) {
                    if (visible_rows == MAX_ITEMS) return false;
                    ++visible_rows;
                }
            }
            if (table->storage_record_ids.size() != table->sample_rows.size()) return false;
            writer.u32(visible_rows);
            for (std::size_t row = 0; row < table->sample_rows.size(); ++row) {
                if (!table->is_row_visible(row)) continue;
                const auto& record_id = table->storage_record_ids[row];
                if (!record_id.is_valid()) return false;
                writer.record_id(record_id);
            }
        }
    }

    writer.u32(static_cast<std::uint32_t>(state.indexes.size()));
    for (const auto& name : sorted_string_keys(state.indexes)) {
        const auto& index = state.indexes.at(name);
        writer.string(index->index_name);
        writer.string(index->table_name);
        writer.string(index->column_name);
        writer.u8(index->is_unique ? 1 : 0);
    }
    return true;
}

bool load_state_bytes(
    std::span<const std::byte> bytes,
    std::uint64_t& persisted_lsn_out,
    std::unordered_map<std::string, std::shared_ptr<Sequence>>& sequences,
    std::unordered_map<std::string, std::shared_ptr<TableData>>& tables,
    std::unordered_map<std::string, std::string>& views,
    std::unordered_map<std::string, std::shared_ptr<InMemoryIndex>>& indexes) {
    if (bytes.size() < STATE_MAGIC.size() ||
        !std::equal(STATE_MAGIC.begin(), STATE_MAGIC.end(), bytes.begin())) {
        return false;
    }
    Reader reader(bytes.subspan(STATE_MAGIC.size()));
    const auto version = reader.u32();
    if (version != 1 && version != 2 && version != FORMAT_VERSION) return false;
    persisted_lsn_out = (version >= 3) ? reader.u64() : 0;

    const auto sequence_count = reader.u32();
    if (sequence_count > MAX_ITEMS) return false;
    sequences.clear();
    for (std::uint32_t i = 0; i < sequence_count; ++i) {
        auto sequence = std::make_shared<Sequence>();
        sequence->name = reader.string();
        sequence->current_val = reader.i64();
        sequence->start_with = reader.i64();
        sequence->increment_by = reader.i64();
        sequence->min_val = reader.i64();
        sequence->max_val = reader.i64();
        const auto cycle = reader.u8();
        const auto called = reader.u8();
        if (cycle > 1 || called > 1) return false;
        sequence->is_cycle = cycle != 0;
        sequence->is_called = called != 0;
        if (!sequences.emplace(sequence->name, std::move(sequence)).second) return false;
    }

    const auto view_count = reader.u32();
    if (view_count > MAX_ITEMS) return false;
    views.clear();
    for (std::uint32_t i = 0; i < view_count; ++i) {
        auto name = reader.string();
        auto sql = reader.string();
        if (!views.emplace(std::move(name), std::move(sql)).second) return false;
    }

    const auto table_count = reader.u32();
    if (table_count > MAX_ITEMS) return false;
    tables.clear();
    for (std::uint32_t i = 0; i < table_count; ++i) {
        auto table = std::make_shared<TableData>();
        table->name = reader.string();
        table->lower_name.reserve(table->name.size());
        for (const auto ch : table->name) {
            table->lower_name.push_back(static_cast<char>(
                std::tolower(static_cast<unsigned char>(ch))));
        }
        const auto auto_idx = reader.u64();
        if (auto_idx > std::numeric_limits<std::size_t>::max()) return false;
        table->autoincrement_col_idx = static_cast<std::size_t>(auto_idx);
        table->autoincrement_seq_name = reader.string();
        const auto column_count = reader.u32();
        if (column_count > MAX_ITEMS) return false;
        table->columns.reserve(column_count);
        for (std::uint32_t column_idx = 0; column_idx < column_count; ++column_idx) {
            ColumnMetadata column;
            column.name = reader.string();
            const auto type = reader.u32();
            if (type > static_cast<std::uint32_t>(types::TypeID::Invalid)) return false;
            column.type = static_cast<int>(type);
            const auto nullable = reader.u8();
            if (nullable > 1) return false;
            column.nullable = nullable != 0;
            column.table = reader.string();
            const auto autoincrement = reader.u8();
            if (autoincrement > 1) return false;
            column.is_autoincrement = autoincrement != 0;
            column.sequence_name = reader.string();
            table->column_indices[column.name] = column_idx;
            std::string lower;
            lower.reserve(column.name.size());
            for (const auto ch : column.name) {
                lower.push_back(static_cast<char>(
                    std::tolower(static_cast<unsigned char>(ch))));
            }
            table->column_indices[lower] = column_idx;
            table->columns.push_back(std::move(column));
        }

        const auto row_count = version == 1 ? reader.u32() : 0;
        if (row_count > MAX_ITEMS) return false;
        if (version == 1) {
            table->sample_rows.reserve(row_count);
            table->row_flags.reserve(row_count);
            for (std::uint32_t row_idx = 0; row_idx < row_count; ++row_idx) {
                const auto value_count = reader.u32();
                if (value_count > MAX_ITEMS) return false;
                std::vector<types::Value> row;
                row.reserve(value_count);
                for (std::uint32_t value_idx = 0; value_idx < value_count; ++value_idx) {
                    row.push_back(reader.value());
                }
                table->sample_rows.push_back(std::move(row));
                table->row_flags.push_back(0x01);
            }
            table->total_rows = table->sample_rows.size();
        } else {
            table->storage_root_page = PageID(reader.u64());
            table->storage_tail_page = (version >= 3) ? PageID(reader.u64()) : PageID{};
            const std::uint8_t paged_chain_only = (version >= 3) ? reader.u8() : 0;
            if (paged_chain_only > 1) return false;
            if (paged_chain_only != 0) {
                table->paged_only = true;
                table->total_rows = static_cast<std::size_t>(reader.u64());
            } else {
                const auto record_count = reader.u32();
                if (record_count > MAX_ITEMS) return false;
                table->storage_record_ids.reserve(record_count);
                for (std::uint32_t row_idx = 0; row_idx < record_count; ++row_idx) {
                    table->storage_record_ids.push_back(reader.record_id());
                }
                const bool empty_root = (table->storage_root_page.value() == 0 || !table->storage_root_page.is_valid());
                if ((record_count == 0) != empty_root) return false;
                table->total_rows = record_count;
            }
        }
        table->page_cache_current = true;
        if (!tables.emplace(table->name, std::move(table)).second) return false;
    }

    const auto index_count = reader.u32();
    if (index_count > MAX_ITEMS) return false;
    indexes.clear();
    for (std::uint32_t i = 0; i < index_count; ++i) {
        auto index = std::make_shared<InMemoryIndex>();
        index->index_name = reader.string();
        index->table_name = reader.string();
        index->column_name = reader.string();
        const auto unique = reader.u8();
        if (unique > 1) return false;
        index->is_unique = unique != 0;
        const auto table_it = tables.find(index->table_name);
        if (table_it == tables.end()) return false;
        index->col_idx = table_it->second->get_col_idx(index->column_name);
        if (index->col_idx == static_cast<std::size_t>(-1)) return false;
        if (version == 1) {
            std::shared_lock table_lock(table_it->second->mutex);
            index->rebuild(*table_it->second);
        }
        if (!indexes.emplace(index->index_name, std::move(index)).second) return false;
    }
    return reader.empty();
}

bool read_chain(storage::BufferPool* pool, PageID root, std::vector<PageID>& pages) {
    std::unordered_set<std::uint64_t> seen;
    for (PageID page_id = root; page_id.is_valid();) {
        if (!seen.insert(page_id.value()).second) return false;
        auto handle = pool->fetch_page(page_id);
        if (!handle) return false;
        const auto header = handle.value().get().read_header();
        if (header.page_id != page_id || header.page_type != storage::PageType::Metadata ||
            header.payload_size < PAGE_LINK_SIZE ||
            header.payload_size > handle.value().get().payload_span().size()) {
            return false;
        }
        const auto payload = handle.value().get().payload_span();
        if (!std::equal(PAGE_MAGIC.begin(), PAGE_MAGIC.end(), payload.begin())) return false;
        const auto chunk_size = storage::read_u32_le(payload, 4);
        if (chunk_size > header.payload_size - PAGE_LINK_SIZE) return false;
        pages.push_back(page_id);
        page_id = PageID(storage::read_u64_le(payload, 8));
    }
    return !pages.empty();
}

bool collect_table_pages(storage::BufferPool* pool, PageID root,
                         std::vector<PageID>& pages) {
    std::unordered_set<std::uint64_t> seen;
    for (PageID page_id = root; page_id.is_valid();) {
        if (page_id.value() == 0 || !seen.insert(page_id.value()).second) return false;
        auto handle = pool->fetch_page(page_id);
        if (!handle) return false;
        storage::TablePage page(std::move(handle.value()));
        if (page.page_id() != page_id) return false;
        pages.push_back(page_id);
        page_id = page.next_page_id();
    }
    return true;
}

nemo::Result<std::vector<std::byte>> serialize_table_row_fast_impl(
    TableData& table, const std::vector<types::Value>& values) {
    if (values.size() != table.columns.size()) {
        NEMO_LOG_ERROR("Storage", "SQL row width does not match table schema");
        return nemo::Status::InvalidArgument;
    }
    table.ensure_layout();
    const auto& layout = *table.cached_layout;
    const auto& col_types = table.cached_col_types;
    bool all_exact_non_null = true;
    for (std::size_t column_index = 0; column_index < values.size(); ++column_index) {
        const auto type = col_types[column_index];
        if (type >= types::TypeID::Invalid) return nemo::Status::Corruption;
        if (values[column_index].is_null() || values[column_index].type() != type) {
            all_exact_non_null = false;
            break;
        }
    }
    if (all_exact_non_null) {
        try {
            std::vector<std::byte> encoded;
            storage::RecordSerializer::serialize_fields_into(values, layout, encoded);
            return encoded;
        } catch (const std::exception& error) {
            NEMO_LOG_ERROR("Storage", error.what());
            return nemo::Status::InvalidArgument;
        }
    }

    std::vector<types::Value> normalized_values;
    normalized_values.reserve(values.size());
    for (std::size_t column_index = 0; column_index < values.size(); ++column_index) {
        const auto type = col_types[column_index];
        if (type >= types::TypeID::Invalid) return nemo::Status::Corruption;
        if (values[column_index].is_null()) {
            normalized_values.emplace_back(type);
        } else if (values[column_index].type() == type) {
            normalized_values.push_back(values[column_index]);
        } else if (type == types::TypeID::SmallInt) {
            std::int64_t numeric = 0;
            if (values[column_index].type() == types::TypeID::BigInt) {
                numeric = values[column_index].get<std::int64_t>();
            } else if (values[column_index].type() == types::TypeID::Integer) {
                numeric = values[column_index].get<std::int32_t>();
            } else {
                auto cast = types::TypeCast::cast(values[column_index], type);
                if (!cast) {
                    NEMO_LOG_ERROR("Storage", "SQL row value cannot be cast to SMALLINT");
                    return nemo::Status::InvalidArgument;
                }
                normalized_values.push_back(std::move(*cast));
                continue;
            }
            if (numeric < std::numeric_limits<std::int16_t>::min() ||
                numeric > std::numeric_limits<std::int16_t>::max()) {
                NEMO_LOG_ERROR("Storage", "SMALLINT value is out of range");
                return nemo::Status::InvalidArgument;
            }
            normalized_values.emplace_back(static_cast<std::int16_t>(numeric));
        } else {
            auto cast = types::TypeCast::cast(values[column_index], type);
            if (!cast) {
                NEMO_LOG_ERROR("Storage", "SQL row value cannot be cast to its column type");
                return nemo::Status::InvalidArgument;
            }
            normalized_values.push_back(std::move(*cast));
        }
    }
    try {
        std::vector<std::byte> encoded;
        storage::RecordSerializer::serialize_fields_into(normalized_values, layout, encoded);
        return encoded;
    } catch (const std::exception& error) {
        NEMO_LOG_ERROR("Storage", error.what());
        return nemo::Status::InvalidArgument;
    }
}

nemo::Result<std::vector<std::byte>> serialize_table_row(
    const TableData& table, const std::vector<types::Value>& values) {
    return serialize_table_row_fast_impl(const_cast<TableData&>(table), values);
}

nemo::Result<storage::RecordID> append_table_record_span(
    SharedDatabaseState& state, TableData& table,
    std::span<const std::byte> record_bytes) {
    auto* pool = state.buffer_pool;
    if (pool == nullptr) return storage::RecordID{};

    // O(1) append via cached tail page when available
    PageID current = table.storage_tail_page.is_valid()
        ? table.storage_tail_page
        : table.storage_root_page;
    if (!current.is_valid() || current.value() == 0) {
        auto allocated = pool->allocate_page();
        if (!allocated) return allocated.error();
        PageID root;
        {
            storage::TablePage page(std::move(allocated.value()));
            page.init();
            root = page.page_id();
            auto inserted = page.insert(record_bytes);
            if (!inserted) {
                NEMO_LOG_ERROR("Storage", "Unable to insert SQL row into a new table page");
                return inserted.error();
            }
            table.storage_root_page = root;
            table.storage_tail_page = root;
            table.page_ids.push_back(root);
            return inserted.value();
        }
    }

    PageID last = current;
    while (current.is_valid()) {
        PageID next;
        {
            auto handle = pool->fetch_page(current);
            if (!handle) return handle.error();
            storage::TablePage page(std::move(handle.value()));
            auto inserted = page.insert(record_bytes);
            if (!inserted && inserted.error() == nemo::Status::InternalError) {
                auto compacted = page.compact();
                if (!compacted) return compacted.error();
                inserted = page.insert(record_bytes);
            }
            if (inserted) {
                table.storage_tail_page = current;
                return inserted.value();
            }
            if (inserted.error() != nemo::Status::InternalError) return inserted.error();
            next = page.next_page_id();
            last = current;
        }
        if (!next.is_valid()) break;
        current = next;
    }

    auto allocated = pool->allocate_page();
    if (!allocated) return allocated.error();
    PageID new_page_id;
    storage::RecordID new_record_id;
    {
        storage::TablePage page(std::move(allocated.value()));
        page.init();
        page.set_prev_page_id(last);
        new_page_id = page.page_id();
        auto inserted = page.insert(record_bytes);
        if (!inserted) return inserted.error();
        new_record_id = inserted.value();
    }
    auto last_handle = pool->fetch_page(last);
    if (!last_handle) return last_handle.error();
    storage::TablePage last_page(std::move(last_handle.value()));
    last_page.set_next_page_id(new_page_id);
    table.storage_tail_page = new_page_id;
    table.page_ids.push_back(new_page_id);
    return new_record_id;
}

nemo::Result<storage::RecordID> append_table_record(
    SharedDatabaseState& state, TableData& table,
    const std::vector<std::byte>& record_bytes) {
    return append_table_record_span(
        state, table, std::span<const std::byte>(record_bytes.data(), record_bytes.size()));
}

nemo::Result<std::vector<PageID>> persist_table_rows(
    SharedDatabaseState& state, storage::BufferPool* pool) {
    (void)pool;
    std::vector<PageID> old_pages;
    std::shared_lock db_lock(state.db_mutex);
    for (const auto& name : sorted_string_keys(state.tables)) {
        const auto& table = state.tables.at(name);
        std::unique_lock table_lock(table->mutex);
        if (table->paged_only) {
            table->page_cache_current = true;
            continue;
        }
        // Check if all visible rows already have valid RecordIDs in TablePages
        bool all_backed = !table->sample_rows.empty() &&
            table->storage_record_ids.size() == table->sample_rows.size() &&
            table->storage_root_page.is_valid();
        if (all_backed) {
            for (std::size_t row_index = 0; row_index < table->sample_rows.size(); ++row_index) {
                if (table->is_row_visible(row_index) &&
                    !table->storage_record_ids[row_index].is_valid()) {
                    all_backed = false;
                    break;
                }
            }
        }
        if (all_backed || table->sample_rows.empty()) {
            table->page_cache_current = true;
            continue;
        }

        // Only backfill rows that are visible and lack a valid RecordID (e.g. legacy migration)
        if (table->storage_record_ids.size() < table->sample_rows.size()) {
            table->storage_record_ids.resize(table->sample_rows.size());
        }
        for (std::size_t row_index = 0; row_index < table->sample_rows.size(); ++row_index) {
            if (!table->is_row_visible(row_index)) continue;
            if (table->storage_record_ids[row_index].is_valid()) continue;
            auto encoded = serialize_table_row_fast_impl(*table, table->sample_rows[row_index]);
            if (!encoded) return encoded.error();
            auto rid = append_table_record(state, *table, encoded.value());
            if (!rid) return rid.error();
            table->storage_record_ids[row_index] = rid.value();
        }
        table->page_cache_current = true;
    }
    return old_pages;
}

nemo::Result<void> erase_record(
    SharedDatabaseState& state, const storage::RecordID& record_id) {
    if (!record_id.is_valid() || state.buffer_pool == nullptr) return {};
    auto handle = state.buffer_pool->fetch_page(record_id.page_id());
    if (!handle) return handle.error();
    storage::TablePage page(std::move(handle.value()));
    return page.erase(record_id);
}

nemo::Result<void> persist_catalog(SharedDatabaseState& state,
                                   storage::BufferPool* pool) {
    auto root_page = state.disk_manager->get_database_header().catalog_root_page;
    if (root_page.value() == 0) {
        auto root = pool->allocate_page();
        if (!root) return root.error();
        root_page = root.value().get().id();
        state.disk_manager->set_catalog_root_page(root_page);
    }

    std::unordered_map<std::uint32_t, catalog::SchemaMetadata> schemas;
    std::unordered_map<std::uint32_t, catalog::TableMetadata> tables;
    std::unordered_map<std::uint32_t, catalog::IndexMetadata> indexes;
    std::unordered_map<std::string, std::uint32_t> table_ids;
    std::unordered_map<std::string, std::vector<std::uint32_t>> column_ids;
    std::uint32_t next_column = 1;
    std::uint32_t next_table = 1;
    std::uint32_t next_index = 1;

    catalog::SchemaMetadata main_schema;
    main_schema.schema_id = catalog::SchemaID(1);
    main_schema.name = "main";
    schemas.emplace(1, std::move(main_schema));

    {
        std::shared_lock db_lock(state.db_mutex);
        for (const auto& name : sorted_string_keys(state.tables)) {
            const auto& source = state.tables.at(name);
            std::shared_lock table_lock(source->mutex);
            catalog::TableMetadata table;
            table.table_id = catalog::TableID(next_table);
            table.schema_id = catalog::SchemaID(1);
            table.name = source->name;
            table.first_page_id = source->storage_root_page;
            auto& table_column_ids = column_ids[name];
            table_column_ids.reserve(source->columns.size());
            for (std::size_t i = 0; i < source->columns.size(); ++i) {
                const auto& column = source->columns[i];
                const auto type = static_cast<types::TypeID>(column.type);
                if (type >= types::TypeID::Invalid) return nemo::Status::Corruption;
                table_column_ids.push_back(next_column);
                table.schema.add_column(catalog::Column(
                    next_column++, column.name, type, static_cast<std::uint32_t>(i),
                    column.nullable));
            }
            table_ids.emplace(name, next_table);
            tables.emplace(next_table, std::move(table));
            ++next_table;
        }

        for (const auto& name : sorted_string_keys(state.indexes)) {
            const auto& source = state.indexes.at(name);
            const auto table_id = table_ids.find(source->table_name);
            const auto table = state.tables.find(source->table_name);
            if (table_id == table_ids.end() || table == state.tables.end() ||
                source->col_idx >= table->second->columns.size() ||
                source->col_idx >= column_ids[source->table_name].size()) {
                return nemo::Status::Corruption;
            }
            catalog::IndexMetadata index;
            index.index_id = nemo::IndexID(next_index);
            index.schema_id = catalog::SchemaID(1);
            index.table_id = nemo::TableID(table_id->second);
            index.name = source->index_name;
            index.indexed_columns.push_back(
                column_ids[source->table_name][source->col_idx]);
            index.is_unique = source->is_unique;
            indexes.emplace(next_index, std::move(index));
            ++next_index;
        }
    }

    return catalog::CatalogSerializer::save(
        pool, root_page, schemas, tables, indexes,
        2, next_table, next_column, next_index, 1);
}

} // namespace

nemo::Result<void> refresh_table_rows(SharedDatabaseState& state, TableData& table) {
    if (state.buffer_pool == nullptr) return {};
    {
        std::shared_lock table_lock(table.mutex);
        if (table.paged_only || table.page_cache_current) {
            return {};
        }
    }

    std::string table_name = table.lower_name;
    if (table_name.empty()) {
        table_name.reserve(table.name.size());
        for (const auto ch : table.name) {
            table_name.push_back(static_cast<char>(
                std::tolower(static_cast<unsigned char>(ch))));
        }
    }

    bool rows_replaced = false;
    for (;;) {
        std::vector<std::vector<types::Value>> cached_rows;
        std::vector<std::uint8_t> cached_flags;
        std::vector<storage::RecordID> source_ids;
        std::vector<std::vector<types::Value>> loaded_rows;
        std::vector<storage::RecordID> loaded_ids;
        bool cache_matches = false;
        {
            std::shared_lock table_lock(table.mutex);
            if (table.paged_only || table.page_cache_current) return {};
            cached_rows = table.sample_rows;
            cached_flags = table.row_flags;
            source_ids = table.storage_record_ids;

            storage::TupleLayout layout;
            for (const auto& column : table.columns) {
                const auto type = static_cast<types::TypeID>(column.type);
                if (type >= types::TypeID::Invalid) return nemo::Status::Corruption;
                layout.add_column(type);
            }
            loaded_rows.reserve(source_ids.size());
            loaded_ids.reserve(source_ids.size());
            for (const auto& record_id : source_ids) {
                if (!record_id.is_valid()) continue;
                auto handle = state.buffer_pool->fetch_page(record_id.page_id());
                if (!handle) return handle.error();
                if (handle.value().get().read_header().page_type != storage::PageType::Table) {
                    return nemo::Status::Corruption;
                }
                storage::TablePage page(std::move(handle.value()));
                auto record_bytes = page.get(record_id);
                if (!record_bytes) return nemo::Status::Corruption;
                storage::Record record;
                try {
                    record = storage::RecordDeserializer::deserialize(
                        record_bytes.value(), layout);
                } catch (const std::exception& error) {
                    NEMO_LOG_ERROR("Storage", error.what());
                    return nemo::Status::Corruption;
                }
                if (record.field_count() != table.columns.size()) {
                    return nemo::Status::Corruption;
                }
                loaded_rows.push_back(record.fields());
                loaded_ids.push_back(record_id);
            }

            const bool flags_are_visible =
                cached_flags.size() == cached_rows.size() &&
                std::all_of(cached_flags.begin(), cached_flags.end(),
                    [](std::uint8_t flags) { return (flags & 0x03) == 0x01; });
            if (loaded_rows == cached_rows && flags_are_visible &&
                source_ids.size() == cached_rows.size()) {
                cache_matches = true;
            }
        }

        {
            std::unique_lock table_lock(table.mutex);
            if (table.storage_record_ids != source_ids ||
                table.sample_rows != cached_rows ||
                table.row_flags != cached_flags) {
                continue;
            }
            if (cache_matches) {
                table.page_cache_current = true;
                return {};
            }
            table.sample_rows = std::move(loaded_rows);
            table.storage_record_ids = std::move(loaded_ids);
            table.row_flags.assign(table.sample_rows.size(), 0x01);
            table.total_rows = table.sample_rows.size();
            table.page_cache_current = true;
            rows_replaced = true;
        }
        break;
    }

    if (!rows_replaced) return {};
    std::vector<std::shared_ptr<InMemoryIndex>> table_indexes;
    {
        std::shared_lock db_lock(state.db_mutex);
        for (const auto& [_, index] : state.indexes) {
            if (index->table_name == table_name) table_indexes.push_back(index);
        }
    }
    {
        std::shared_lock table_lock(table.mutex);
        for (const auto& index : table_indexes) index->rebuild(table);
    }
    return {};
}

nemo::Result<std::optional<std::vector<types::Value>>> read_page_row(
    SharedDatabaseState& state, TableData& table, std::size_t row_index,
    std::int64_t expected_id) {
    if (state.buffer_pool == nullptr) return std::optional<std::vector<types::Value>>{};
    std::shared_lock table_lock(table.mutex);
    if (table.get_col_idx("id") != 0 ||
        row_index >= table.storage_record_ids.size() ||
        (!table.paged_only && !table.is_row_visible(row_index))) {
        return std::optional<std::vector<types::Value>>{};
    }

    const auto record_id = table.storage_record_ids[row_index];
    if (!record_id.is_valid()) return std::optional<std::vector<types::Value>>{};

    storage::TupleLayout layout;
    for (const auto& column : table.columns) {
        const auto type = static_cast<types::TypeID>(column.type);
        if (type >= types::TypeID::Invalid) return nemo::Status::Corruption;
        layout.add_column(type);
    }
    auto handle = state.buffer_pool->fetch_page(record_id.page_id());
    if (!handle) return handle.error();
    if (handle.value().get().read_header().page_type != storage::PageType::Table) {
        return nemo::Status::Corruption;
    }
    storage::TablePage page(std::move(handle.value()));
    auto record_bytes = page.get(record_id);
    if (!record_bytes) return nemo::Status::Corruption;
    storage::Record record;
    try {
        record = storage::RecordDeserializer::deserialize(record_bytes.value(), layout);
    } catch (const std::exception& error) {
        NEMO_LOG_ERROR("Storage", error.what());
        return nemo::Status::Corruption;
    }
    if (record.field_count() != table.columns.size() || record.field_count() == 0) {
        return nemo::Status::Corruption;
    }
    auto id_value = types::TypeCast::cast(record.field(0), types::TypeID::BigInt);
    if (!id_value || id_value->is_null() ||
        id_value->get<std::int64_t>() != expected_id) {
        return std::optional<std::vector<types::Value>>{};
    }
    return std::optional<std::vector<types::Value>>(record.fields());
}

nemo::Result<std::vector<std::byte>> serialize_table_row_fast(
    TableData& table, const std::vector<types::Value>& values) {
    return serialize_table_row_fast_impl(table, values);
}

nemo::Result<storage::RecordID> insert_serialized_page_row(
    SharedDatabaseState& state, TableData& table,
    const std::vector<std::byte>& encoded_bytes) {
    if (state.buffer_pool == nullptr) return storage::RecordID{};
    return append_table_record(state, table, encoded_bytes);
}

nemo::Result<storage::RecordID> insert_serialized_page_row_span(
    SharedDatabaseState& state, TableData& table,
    std::span<const std::byte> encoded_bytes) {
    if (state.buffer_pool == nullptr) return storage::RecordID{};
    return append_table_record_span(state, table, encoded_bytes);
}

nemo::Result<void> insert_serialized_page_batch(
    SharedDatabaseState& state, TableData& table,
    const std::vector<std::vector<std::byte>>& encoded_batch,
    std::vector<storage::RecordID>& out_record_ids) {
    out_record_ids.clear();
    out_record_ids.resize(encoded_batch.size());
    auto* pool = state.buffer_pool;
    if (pool == nullptr || encoded_batch.empty()) return {};

    PageID current = table.storage_tail_page.is_valid()
        ? table.storage_tail_page
        : table.storage_root_page;

    std::size_t idx = 0;
    if (!current.is_valid() || current.value() == 0) {
        auto allocated = pool->allocate_page();
        if (!allocated) return allocated.error();
        storage::TablePage page(std::move(allocated.value()));
        page.init();
        current = page.page_id();
        table.storage_root_page = current;
        table.storage_tail_page = current;
        table.page_ids.push_back(current);

        while (idx < encoded_batch.size()) {
            auto ins = page.insert(encoded_batch[idx]);
            if (!ins) {
                if (ins.error() != nemo::Status::InternalError) return ins.error();
                break;
            }
            out_record_ids[idx++] = ins.value();
        }
    }

    while (idx < encoded_batch.size()) {
        PageID next_id{};
        {
            auto handle = pool->fetch_page(current);
            if (!handle) return handle.error();
            storage::TablePage page(std::move(handle.value()));
            while (idx < encoded_batch.size()) {
                auto ins = page.insert(encoded_batch[idx]);
                if (!ins && ins.error() == nemo::Status::InternalError) {
                    auto compacted = page.compact();
                    if (!compacted) return compacted.error();
                    ins = page.insert(encoded_batch[idx]);
                }
                if (!ins) {
                    if (ins.error() != nemo::Status::InternalError) return ins.error();
                    break;
                }
                out_record_ids[idx++] = ins.value();
            }
            if (idx >= encoded_batch.size()) {
                table.storage_tail_page = current;
                break;
            }
            next_id = page.next_page_id();
        }

        if (next_id.is_valid()) {
            current = next_id;
            continue;
        }

        auto allocated = pool->allocate_page();
        if (!allocated) return allocated.error();
        PageID new_page_id;
        {
            storage::TablePage next_page(std::move(allocated.value()));
            next_page.init();
            next_page.set_prev_page_id(current);
            new_page_id = next_page.page_id();
            auto last_handle = pool->fetch_page(current);
            if (!last_handle) return last_handle.error();
            storage::TablePage last_page(std::move(last_handle.value()));
            last_page.set_next_page_id(new_page_id);
            table.storage_tail_page = new_page_id;
            table.page_ids.push_back(new_page_id);
            while (idx < encoded_batch.size()) {
                auto ins = next_page.insert(encoded_batch[idx]);
                if (!ins) {
                    if (ins.error() != nemo::Status::InternalError) return ins.error();
                    break;
                }
                out_record_ids[idx++] = ins.value();
            }
        }
        current = new_page_id;
    }

    return {};
}

nemo::Result<void> insert_serialized_page_batch_packed(
    SharedDatabaseState& state, TableData& table,
    std::span<const std::byte> packed_bytes,
    std::span<const std::pair<std::uint32_t, std::uint32_t>> slices,
    std::vector<storage::RecordID>& out_record_ids,
    std::vector<PageID>* out_full_pages) {
    out_record_ids.clear();
    out_record_ids.resize(slices.size());
    auto* pool = state.buffer_pool;
    if (pool == nullptr || slices.empty()) return {};

    PageID current = table.storage_tail_page.is_valid()
        ? table.storage_tail_page
        : table.storage_root_page;

    std::size_t idx = 0;
    auto slice_span = [&](std::size_t i) -> std::span<const std::byte> {
        return packed_bytes.subspan(slices[i].first, slices[i].second);
    };

    if (!current.is_valid() || current.value() == 0) {
        auto allocated = pool->allocate_page();
        if (!allocated) return allocated.error();
        storage::TablePage page(std::move(allocated.value()));
        page.init();
        current = page.page_id();
        table.storage_root_page = current;
        table.storage_tail_page = current;
        table.page_ids.push_back(current);

        while (idx < slices.size()) {
            auto ins = page.insert(slice_span(idx));
            if (!ins) {
                if (ins.error() != nemo::Status::InternalError) return ins.error();
                break;
            }
            out_record_ids[idx++] = ins.value();
        }
        if (out_full_pages && idx < slices.size()) {
            out_full_pages->push_back(current);
        }
    }

    while (idx < slices.size()) {
        PageID next_id{};
        {
            auto handle = pool->fetch_page(current);
            if (!handle) return handle.error();
            storage::TablePage page(std::move(handle.value()));
            const std::size_t before_idx = idx;
            while (idx < slices.size()) {
                auto ins = page.insert(slice_span(idx));
                if (!ins && ins.error() == nemo::Status::InternalError) {
                    auto compacted = page.compact();
                    if (!compacted) return compacted.error();
                    ins = page.insert(slice_span(idx));
                }
                if (!ins) {
                    if (ins.error() != nemo::Status::InternalError) return ins.error();
                    break;
                }
                out_record_ids[idx++] = ins.value();
            }
            if (idx >= slices.size()) {
                table.storage_tail_page = current;
                if (out_full_pages && idx > before_idx) {
                    out_full_pages->push_back(current);
                }
                break;
            }
            next_id = page.next_page_id();
        }

        if (next_id.is_valid()) {
            current = next_id;
            continue;
        }

        auto allocated = pool->allocate_page();
        if (!allocated) return allocated.error();
        PageID new_page_id;
        {
            storage::TablePage next_page(std::move(allocated.value()));
            next_page.init();
            next_page.set_prev_page_id(current);
            new_page_id = next_page.page_id();
            auto last_handle = pool->fetch_page(current);
            if (!last_handle) return last_handle.error();
            storage::TablePage last_page(std::move(last_handle.value()));
            last_page.set_next_page_id(new_page_id);
            table.storage_tail_page = new_page_id;
            table.page_ids.push_back(new_page_id);
            while (idx < slices.size()) {
                auto ins = next_page.insert(slice_span(idx));
                if (!ins) {
                    if (ins.error() != nemo::Status::InternalError) return ins.error();
                    break;
                }
                out_record_ids[idx++] = ins.value();
            }
        }
        if (out_full_pages) {
            out_full_pages->push_back(new_page_id);
        }
        current = new_page_id;
    }

    return {};
}

nemo::Result<storage::RecordID> insert_page_row(
    SharedDatabaseState& state, TableData& table,
    const std::vector<types::Value>& row) {
    if (state.buffer_pool == nullptr) return storage::RecordID{};
    auto encoded = serialize_table_row_fast_impl(table, row);
    if (!encoded) return encoded.error();
    return append_table_record(state, table, encoded.value());
}

nemo::Result<void> update_page_row(
    SharedDatabaseState& state, TableData& table, std::size_t row_index,
    const std::vector<types::Value>& row) {
    if (state.buffer_pool == nullptr) return {};
    auto encoded = serialize_table_row_fast_impl(table, row);
    if (!encoded) return encoded.error();
    storage::RecordID found_rid;
    if (!table.paged_only) {
        if (table.storage_record_ids.size() <= row_index) {
            table.storage_record_ids.resize(row_index + 1);
        }
        found_rid = table.storage_record_ids[row_index];
    } else if (table.storage_root_page.is_valid()) {
        std::size_t seen = 0;
        for (PageID pid = table.storage_root_page; pid.is_valid();) {
            auto handle = state.buffer_pool->fetch_page(pid);
            if (!handle) return handle.error();
            storage::TablePage page(std::move(handle.value()));
            const auto live = page.live_record_count();
            if (seen + live <= row_index) {
                seen += live;
                pid = page.next_page_id();
                continue;
            }
            const auto sc = page.slot_count();
            for (std::uint32_t slot = 0; slot < sc; ++slot) {
                storage::RecordID cand(pid, slot);
                auto rb = page.get(cand);
                if (!rb) continue;
                if (seen == row_index) {
                    found_rid = cand;
                    break;
                }
                ++seen;
            }
            break;
        }
    }
    if (!found_rid.is_valid()) {
        auto inserted = append_table_record(state, table, encoded.value());
        if (!inserted) return inserted.error();
        if (!table.paged_only && row_index < table.storage_record_ids.size()) {
            table.storage_record_ids[row_index] = inserted.value();
        }
        table.page_cache_current = true;
        return {};
    }

    nemo::Result<void> updated;
    {
        auto handle = state.buffer_pool->fetch_page(found_rid.page_id());
        if (!handle) return handle.error();
        storage::TablePage page(std::move(handle.value()));
        updated = page.update(found_rid, encoded.value());
    }
    if (updated) {
        table.page_cache_current = true;
        return {};
    }
    if (updated.error() != nemo::Status::InternalError) return updated.error();

    const auto old_record_id = found_rid;
    auto inserted = append_table_record(state, table, encoded.value());
    if (!inserted) return inserted.error();
    auto erased = erase_record(state, old_record_id);
    if (!erased) return erased.error();
    if (!table.paged_only && row_index < table.storage_record_ids.size()) {
        table.storage_record_ids[row_index] = inserted.value();
    }
    table.page_cache_current = true;
    return {};
}

nemo::Result<void> erase_page_row(
    SharedDatabaseState& state, TableData& table, std::size_t row_index) {
    if (!table.paged_only) {
        if (row_index >= table.storage_record_ids.size()) return {};
        auto& record_id = table.storage_record_ids[row_index];
        auto result = erase_record(state, record_id);
        if (!result) return result;
        record_id = storage::RecordID{};
        table.page_cache_current = true;
        return {};
    }
    if (state.buffer_pool == nullptr || !table.storage_root_page.is_valid()) return {};
    std::size_t seen = 0;
    for (PageID pid = table.storage_root_page; pid.is_valid();) {
        storage::RecordID target_rid;
        PageID next_pid{};
        {
            auto handle = state.buffer_pool->fetch_page(pid);
            if (!handle) return handle.error();
            storage::TablePage page(std::move(handle.value()));
            const auto live = page.live_record_count();
            if (seen + live <= row_index) {
                seen += live;
                pid = page.next_page_id();
                continue;
            }
            const auto sc = page.slot_count();
            for (std::uint32_t slot = 0; slot < sc; ++slot) {
                storage::RecordID cand(pid, slot);
                if (!page.get(cand)) continue;
                if (seen == row_index) {
                    target_rid = cand;
                    break;
                }
                ++seen;
            }
            next_pid = page.next_page_id();
        }
        if (target_rid.is_valid()) {
            auto erased = erase_record(state, target_rid);
            if (!erased) return erased.error();
            table.page_cache_current = true;
            return {};
        }
        pid = next_pid;
    }
    return {};
}

namespace {

nemo::Result<void> write_metadata_and_catalog_chain(SharedDatabaseState& state, bool flush_all_pages) {
    auto& disk = *state.disk_manager;
    auto& pool = *state.buffer_pool;
    auto catalog_result = persist_catalog(state, &pool);
    if (!catalog_result) return catalog_result;

    Writer writer;
    if (!serialize_state(state, writer) || writer.data().size() > MAX_STATE_SIZE) {
        return nemo::Status::InvalidArgument;
    }
    PageID root = disk.get_database_header().metadata_root_page;
    if (root.value() == 0) {
        auto allocated = pool.allocate_page();
        if (!allocated) return allocated.error();
        root = allocated.value().get().id();
        disk.set_metadata_root_page(root);
    }

    std::vector<PageID> pages;
    if (!read_chain(&pool, root, pages)) {
        auto root_handle = pool.fetch_page(root);
        if (!root_handle) return root_handle.error();
        const auto root_header = root_handle.value().get().read_header();
        if (root_header.page_type != storage::PageType::Invalid) {
            return nemo::Status::Corruption;
        }
        pages.push_back(root);
    }

    auto root_handle = pool.fetch_page(root);
    if (!root_handle) return root_handle.error();
    const auto payload_size = root_handle.value().get().payload_span().size();
    if (payload_size <= PAGE_LINK_SIZE) return nemo::Status::InvalidState;
    const auto chunk_capacity = payload_size - PAGE_LINK_SIZE;
    const auto& bytes = writer.data();
    const auto needed_pages = std::max<std::size_t>(
        1, (bytes.size() + chunk_capacity - 1) / chunk_capacity);
    while (pages.size() < needed_pages) {
        auto allocated = pool.allocate_page();
        if (!allocated) return allocated.error();
        pages.push_back(allocated.value().get().id());
    }

    std::size_t offset = 0;
    for (std::size_t i = 0; i < needed_pages; ++i) {
        auto handle = pool.fetch_page(pages[i]);
        if (!handle) return handle.error();
        auto& page = handle.value().get_mut();
        auto header = page.read_header();
        header.page_type = storage::PageType::Metadata;
        header.header_version = 1;
        auto payload = page.payload_span();
        const auto chunk_size = std::min(chunk_capacity, bytes.size() - offset);
        std::copy(PAGE_MAGIC.begin(), PAGE_MAGIC.end(), payload.begin());
        storage::write_u32_le(payload, 4, static_cast<std::uint32_t>(chunk_size));
        const PageID next = i + 1 < needed_pages ? pages[i + 1] : PageID{};
        storage::write_u64_le(payload, 8, next.value());
        storage::write_u64_le(payload, 16, static_cast<std::uint64_t>(bytes.size()));
        if (chunk_size != 0) {
            std::memcpy(payload.data() + PAGE_LINK_SIZE, bytes.data() + offset, chunk_size);
        }
        std::fill(payload.begin() + static_cast<std::ptrdiff_t>(PAGE_LINK_SIZE + chunk_size),
                  payload.end(), std::byte{0});
        offset += chunk_size;
        header.payload_size = static_cast<std::uint32_t>(PAGE_LINK_SIZE + chunk_size);
        page.write_header(header);
        handle.value().mark_dirty();
    }

    for (std::size_t i = needed_pages; i < pages.size(); ++i) {
        auto result = disk.deallocate_page(pages[i]);
        if (!result) return result;
    }
    if (flush_all_pages) {
        auto flush_result = pool.flush_all();
        if (!flush_result) return flush_result;
        return disk.flush();
    } else {
        for (const auto pid : pages) {
            auto f_res = pool.flush_page(pid);
            if (!f_res) return f_res;
        }
        const PageID cat_root = disk.get_database_header().catalog_root_page;
        if (cat_root.value() != 0 && cat_root.is_valid()) {
            auto f_res = pool.flush_page(cat_root);
            if (!f_res) return f_res;
        }
        return {};
    }
}

} // namespace

nemo::Result<void> persist_metadata_only(SharedDatabaseState& state) {
    if (state.buffer_pool == nullptr || state.disk_manager == nullptr) {
        return state.db_path.empty() ? nemo::Result<void>{}
                                     : nemo::Result<void>{nemo::Status::InvalidState};
    }
    try {
        return write_metadata_and_catalog_chain(state, false);
    } catch (const std::exception& error) {
        NEMO_LOG_ERROR("Storage", error.what());
        return nemo::Status::InvalidArgument;
    }
}

nemo::Result<void> persist_pages(SharedDatabaseState& state) {
    if (state.buffer_pool == nullptr || state.disk_manager == nullptr) {
        return state.db_path.empty() ? nemo::Result<void>{}
                                     : nemo::Result<void>{nemo::Status::InvalidState};
    }
    try {
        auto& disk = *state.disk_manager;
        auto& pool = *state.buffer_pool;
        auto old_table_pages = persist_table_rows(state, &pool);
        if (!old_table_pages) return old_table_pages.error();
        auto res = write_metadata_and_catalog_chain(state, true);
        if (!res) return res;
        for (const auto page_id : old_table_pages.value()) {
            auto deallocate_result = disk.deallocate_page(page_id);
            if (!deallocate_result) return deallocate_result;
        }
        if (state.wal_manager) {
            state.last_persisted_lsn.store(
                state.wal_manager->get_flushed_lsn().value(), std::memory_order_release);
        }
        return disk.flush();
    } catch (const std::exception& error) {
        NEMO_LOG_ERROR("Storage", error.what());
        return nemo::Status::InvalidArgument;
    }
}

nemo::Result<void> load_pages(SharedDatabaseState& state) {
    if (state.buffer_pool == nullptr || state.disk_manager == nullptr) {
        return nemo::Status::InvalidState;
    }
    const PageID root = state.disk_manager->get_database_header().metadata_root_page;
    if (root.value() == 0) return {};

    try {
        std::vector<PageID> pages;
        if (!read_chain(state.buffer_pool, root, pages)) {
            NEMO_LOG_ERROR("Storage", "Invalid SQL-state metadata page chain");
            return nemo::Status::Corruption;
        }
        std::vector<std::byte> bytes;
        std::uint64_t expected_size = 0;
        for (const auto page_id : pages) {
            auto handle = state.buffer_pool->fetch_page(page_id);
            if (!handle) return handle.error();
            const auto payload = handle.value().get().payload_span();
            const auto header = handle.value().get().read_header();
            const auto chunk_size = storage::read_u32_le(payload, 4);
            const auto total_size = storage::read_u64_le(payload, 16);
            if (total_size == 0 || total_size > MAX_STATE_SIZE ||
                chunk_size > header.payload_size - PAGE_LINK_SIZE ||
                (expected_size != 0 && total_size != expected_size) ||
                chunk_size > total_size - bytes.size()) {
                return nemo::Status::Corruption;
            }
            expected_size = total_size;
            bytes.insert(bytes.end(),
                payload.begin() + static_cast<std::ptrdiff_t>(PAGE_LINK_SIZE),
                payload.begin() + static_cast<std::ptrdiff_t>(PAGE_LINK_SIZE + chunk_size));
            if (bytes.size() == expected_size) break;
        }
        if (expected_size == 0 || bytes.size() != expected_size) return nemo::Status::Corruption;

        std::uint64_t persisted_lsn = 0;
        std::unordered_map<std::string, std::shared_ptr<Sequence>> sequences;
        std::unordered_map<std::string, std::shared_ptr<TableData>> tables;
        std::unordered_map<std::string, std::string> views;
        std::unordered_map<std::string, std::shared_ptr<InMemoryIndex>> indexes;
        if (!load_state_bytes(bytes, persisted_lsn, sequences, tables, views, indexes)) {
            NEMO_LOG_ERROR("Storage", "Invalid SQL-state metadata payload");
            return nemo::Status::Corruption;
        }

        const PageID catalog_root =
            state.disk_manager->get_database_header().catalog_root_page;
        if (catalog_root.value() != 0 && catalog_root.is_valid()) {
            std::unordered_map<std::uint32_t, catalog::SchemaMetadata> schemas;
            std::unordered_map<std::uint32_t, catalog::TableMetadata> catalog_tables;
            std::unordered_map<std::uint32_t, catalog::IndexMetadata> catalog_indexes;
            std::uint32_t next_schema = 0;
            std::uint32_t next_table = 0;
            std::uint32_t next_column = 0;
            std::uint32_t next_index = 0;
            std::uint32_t next_constraint = 0;
            auto catalog_result = catalog::CatalogSerializer::load(
                state.buffer_pool, catalog_root, schemas, catalog_tables, catalog_indexes,
                next_schema, next_table, next_column, next_index, next_constraint);
            if (!catalog_result) {
                NEMO_LOG_ERROR("Storage", "Catalog page chain could not be decoded");
                return nemo::Status::Corruption;
            }
            if (catalog_tables.size() != tables.size()) {
                NEMO_LOG_ERROR("Storage", "Catalog table count does not match SQL state");
                return nemo::Status::Corruption;
            }
            for (const auto& [_, catalog_table] : catalog_tables) {
                const auto table = tables.find(catalog_table.name);
                if (table == tables.end() ||
                    table->second->storage_root_page != catalog_table.first_page_id ||
                    table->second->columns.size() != catalog_table.schema.column_count()) {
                    NEMO_LOG_ERROR("Storage", "Catalog table metadata does not match SQL state");
                    return nemo::Status::Corruption;
                }
            }
        }

        for (const auto& [_, table] : tables) {
            table->ensure_layout();
            if (table->paged_only) {
                if (table->storage_root_page.is_valid() && table->storage_root_page.value() != 0) {
                    if (!collect_table_pages(state.buffer_pool, table->storage_root_page, table->page_ids)) {
                        return nemo::Status::Corruption;
                    }
                    if (!table->page_ids.empty()) {
                        table->storage_tail_page = table->page_ids.back();
                    }
                }
                table->page_cache_current = true;
                continue;
            }

            const auto& layout = *table->cached_layout;
            std::unordered_set<std::uint64_t> seen_pages;
            table->sample_rows.reserve(table->storage_record_ids.size());
            table->row_flags.reserve(table->storage_record_ids.size());
            for (const auto& record_id : table->storage_record_ids) {
                auto handle = state.buffer_pool->fetch_page(record_id.page_id());
                if (!handle) return handle.error();
                if (handle.value().get().read_header().page_type != storage::PageType::Table) {
                    NEMO_LOG_ERROR("Storage", "SQL row identifier refers to a non-table page");
                    return nemo::Status::Corruption;
                }
                if (seen_pages.insert(record_id.page_id().value()).second) {
                    table->page_ids.push_back(record_id.page_id());
                }
                storage::TablePage page(std::move(handle.value()));
                auto record_bytes = page.get(record_id);
                if (!record_bytes) {
                    NEMO_LOG_ERROR("Storage", "SQL row identifier is not present in its table page");
                    return nemo::Status::Corruption;
                }
                auto record = storage::RecordDeserializer::deserialize(
                    record_bytes.value(), layout);
                if (record.field_count() != table->columns.size()) {
                    return nemo::Status::Corruption;
                }
                table->sample_rows.push_back(record.fields());
                table->row_flags.push_back(0x01);
            }
            if (!table->page_ids.empty() && !table->storage_tail_page.is_valid()) {
                table->storage_tail_page = table->page_ids.back();
            }
            table->total_rows = table->sample_rows.size();
            table->page_cache_current = true;
        }

        for (const auto& [_, index] : indexes) {
            const auto table = tables.find(index->table_name);
            if (table == tables.end()) return nemo::Status::Corruption;
            std::shared_lock table_lock(table->second->mutex);
            if (!table->second->paged_only) {
                index->rebuild(*table->second);
            }
        }

        std::unique_lock lock(state.db_mutex);
        state.sequences.swap(sequences);
        state.tables.swap(tables);
        state.views.swap(views);
        state.indexes.swap(indexes);
        state.secondary_indexes.clear();
        for (const auto& [name, _] : state.indexes) {
            state.secondary_indexes.insert(name);
        }
        state.last_persisted_lsn.store(persisted_lsn, std::memory_order_release);
        return {};
    } catch (const std::exception& error) {
        NEMO_LOG_ERROR("Storage", error.what());
        return nemo::Status::Corruption;
    }
}

nemo::Result<std::optional<std::vector<types::Value>>> fetch_paged_row(
    SharedDatabaseState& state, const TableData& table, std::size_t row_index) {
    if (state.buffer_pool == nullptr) return std::optional<std::vector<types::Value>>{};
    if (!table.paged_only && row_index < table.sample_rows.size()) {
        return std::optional<std::vector<types::Value>>(table.sample_rows[row_index]);
    }
    if (row_index < table.storage_record_ids.size()) {
        const auto rid = table.storage_record_ids[row_index];
        if (!rid.is_valid()) return std::optional<std::vector<types::Value>>{};
        auto handle = state.buffer_pool->fetch_page(rid.page_id());
        if (!handle) return handle.error();
        storage::TablePage page(std::move(handle.value()));
        auto rb = page.get(rid);
        if (!rb) return std::optional<std::vector<types::Value>>{};
        const_cast<TableData&>(table).ensure_layout();
        auto rec = storage::RecordDeserializer::deserialize(rb.value(), *table.cached_layout);
        return std::optional<std::vector<types::Value>>(rec.fields());
    }
    // Fallback: scan page chain up to row_index live rows
    const_cast<TableData&>(table).ensure_layout();
    std::size_t seen = 0;
    for (PageID pid = table.storage_root_page; pid.is_valid();) {
        auto handle = state.buffer_pool->fetch_page(pid);
        if (!handle) return handle.error();
        storage::TablePage page(std::move(handle.value()));
        const auto live = page.live_record_count();
        if (seen + live <= row_index) {
            seen += live;
            pid = page.next_page_id();
            continue;
        }
        const auto sc = page.slot_count();
        for (std::uint32_t slot = 0; slot < sc; ++slot) {
            auto rb = page.get(storage::RecordID(pid, slot));
            if (!rb) continue;
            if (seen == row_index) {
                auto rec = storage::RecordDeserializer::deserialize(rb.value(), *table.cached_layout);
                return std::optional<std::vector<types::Value>>(rec.fields());
            }
            ++seen;
        }
        pid = page.next_page_id();
    }
    return std::optional<std::vector<types::Value>>{};
}

namespace {

inline bool read_pk_col0_i64(
    std::span<const std::byte> bytes,
    const storage::TupleLayout& layout,
    std::int64_t& out) noexcept {
    if (layout.column_count() == 0 || bytes.size() < storage::RecordHeader::COMPACT_HEADER_SIZE) {
        return false;
    }
    const auto& col0 = layout.column(0);
    if (col0.fixed_length == 0 ||
        (col0.type != types::TypeID::SmallInt &&
         col0.type != types::TypeID::Integer &&
         col0.type != types::TypeID::BigInt)) {
        return false;
    }
    const std::uint16_t flags = storage::RecordHeader::read_flags_le(bytes.data());
    const std::size_t hdr_size = storage::RecordHeader::header_size_for_flags(flags);
    if (bytes.size() < hdr_size) return false;
    const bool has_nulls = (flags & storage::RecordHeader::FLAG_HAS_NULLS) != 0;
    if (has_nulls) {
        if (hdr_size >= bytes.size()) return false;
        if ((static_cast<std::uint8_t>(bytes[hdr_size]) & 1u) != 0) return false;
    }
    const std::size_t null_bytes = has_nulls ? ((layout.column_count() + 7) / 8) : 0;
    if ((flags & storage::RecordHeader::FLAG_COMPACT_INTS) != 0) {
        std::size_t non_int_fixed = 0;
        for (std::size_t i = 0; i < layout.column_count(); ++i) {
            const auto& c = layout.column(i);
            if (c.fixed_length > 0 &&
                c.type != types::TypeID::SmallInt &&
                c.type != types::TypeID::Integer &&
                c.type != types::TypeID::BigInt) {
                non_int_fixed += c.fixed_length;
            }
        }
        std::size_t pos = hdr_size + null_bytes + non_int_fixed;
        std::uint64_t zz = 0;
        unsigned shift = 0;
        while (pos < bytes.size() && shift < 70) {
            const std::uint8_t b = std::to_integer<std::uint8_t>(bytes[pos++]);
            zz |= static_cast<std::uint64_t>(b & 0x7Fu) << shift;
            if ((b & 0x80u) == 0) {
                out = storage::RecordHeader::zigzag_decode_i64(zz);
                return true;
            }
            shift += 7;
        }
        return false;
    }
    const std::size_t off = hdr_size + null_bytes + col0.offset;
    if (off + col0.fixed_length > bytes.size()) return false;
    const std::byte* ptr = bytes.data() + off;
    if (col0.type == types::TypeID::BigInt) {
        std::memcpy(&out, ptr, sizeof(std::int64_t));
        return true;
    }
    if (col0.type == types::TypeID::Integer) {
        std::int32_t v = 0;
        std::memcpy(&v, ptr, sizeof(std::int32_t));
        out = static_cast<std::int64_t>(v);
        return true;
    }
    std::int16_t v = 0;
    std::memcpy(&v, ptr, sizeof(std::int16_t));
    out = static_cast<std::int64_t>(v);
    return true;
}

void ensure_sparse_pk_index(SharedDatabaseState& state, TableData& table) {
    const std::uint64_t cur_ver = table.data_version.load(std::memory_order_acquire);
    std::lock_guard<std::mutex> lk(table.sparse_pk_mutex);
    if (table.sparse_pk_version == cur_ver && !table.sparse_pk_index.empty()) return;

    table.ensure_layout();
    const auto& layout = *table.cached_layout;
    table.sparse_pk_index.clear();
    table.sparse_pk_monotonic = false;
    if (state.buffer_pool == nullptr || !table.storage_root_page.is_valid() ||
        layout.column_count() == 0) {
        table.sparse_pk_version = cur_ver;
        return;
    }
    const auto col0_t = layout.column(0).type;
    if (col0_t != types::TypeID::SmallInt &&
        col0_t != types::TypeID::Integer &&
        col0_t != types::TypeID::BigInt) {
        table.sparse_pk_version = cur_ver;
        return;
    }

    bool monotonic = true;
    bool has_prev_max = false;
    std::int64_t prev_max = 0;
    table.sparse_pk_index.reserve(table.page_ids.size());

    for (PageID pid = table.storage_root_page; pid.is_valid();) {
        auto h = state.buffer_pool->fetch_page(pid);
        if (!h) break;
        storage::TablePage page(std::move(h.value()));
        const PageID next = page.next_page_id();
        const auto sc = page.slot_count();
        std::span<const std::byte> rb;
        bool has_any = false;
        std::int64_t p_min = 0;
        std::int64_t p_max = 0;
        for (std::uint32_t slot = 0; slot < sc; ++slot) {
            if (!page.get_slot_if_live(slot, rb)) continue;
            std::int64_t id = 0;
            if (!read_pk_col0_i64(rb, layout, id)) {
                monotonic = false;
                break;
            }
            if (!has_any) {
                p_min = id;
                p_max = id;
                has_any = true;
            } else {
                if (id < p_min) p_min = id;
                if (id > p_max) p_max = id;
            }
        }
        if (!monotonic) break;
        if (has_any) {
            if (has_prev_max && p_min < prev_max) {
                monotonic = false;
                break;
            }
            table.sparse_pk_index.push_back(TableData::SparsePkPageEntry{p_min, p_max, pid});
            prev_max = p_max;
            has_prev_max = true;
        }
        pid = next;
    }

    if (!monotonic) {
        table.sparse_pk_index.clear();
    }
    table.sparse_pk_monotonic = monotonic && !table.sparse_pk_index.empty();
    table.sparse_pk_version = cur_ver;
}

} // namespace

nemo::Result<std::optional<std::vector<types::Value>>> lookup_paged_pk_row(
    SharedDatabaseState& state, TableData& table, std::int64_t target_id) {
    if (state.buffer_pool == nullptr || !table.storage_root_page.is_valid()) {
        return std::optional<std::vector<types::Value>>{};
    }
    table.ensure_layout();
    const auto& layout = *table.cached_layout;
    ensure_sparse_pk_index(state, table);

    std::vector<PageID> candidate_pages;
    {
        std::lock_guard<std::mutex> lk(table.sparse_pk_mutex);
        if (table.sparse_pk_monotonic && !table.sparse_pk_index.empty()) {
            const auto& idx = table.sparse_pk_index;
            auto it = std::lower_bound(
                idx.begin(), idx.end(), target_id,
                [](const TableData::SparsePkPageEntry& e, std::int64_t v) {
                    return e.max_id < v;
                });
            while (it != idx.end() && it->min_id <= target_id) {
                candidate_pages.push_back(it->page_id);
                ++it;
            }
            if (candidate_pages.empty()) {
                return std::optional<std::vector<types::Value>>{};
            }
        }
    }

    if (!candidate_pages.empty()) {
        for (PageID pid : candidate_pages) {
            auto h = state.buffer_pool->fetch_page(pid);
            if (!h) return h.error();
            storage::TablePage page(std::move(h.value()));
            const auto sc = page.slot_count();
            std::span<const std::byte> rb;
            for (std::uint32_t slot = 0; slot < sc; ++slot) {
                if (!page.get_slot_if_live(slot, rb)) continue;
                std::int64_t id = 0;
                if (read_pk_col0_i64(rb, layout, id) && id == target_id) {
                    auto rec = storage::RecordDeserializer::deserialize(rb, layout);
                    return std::optional<std::vector<types::Value>>(rec.fields());
                }
            }
        }
        return std::optional<std::vector<types::Value>>{};
    }

    // Fallback linear scan for non-monotonic or non-integer PK tables.
    for (PageID pid = table.storage_root_page; pid.is_valid();) {
        auto h = state.buffer_pool->fetch_page(pid);
        if (!h) return h.error();
        storage::TablePage page(std::move(h.value()));
        const PageID next = page.next_page_id();
        const auto sc = page.slot_count();
        std::span<const std::byte> rb;
        for (std::uint32_t slot = 0; slot < sc; ++slot) {
            if (!page.get_slot_if_live(slot, rb)) continue;
            std::int64_t id = 0;
            if (read_pk_col0_i64(rb, layout, id) && id == target_id) {
                auto rec = storage::RecordDeserializer::deserialize(rb, layout);
                return std::optional<std::vector<types::Value>>(rec.fields());
            }
        }
        pid = next;
    }
    return std::optional<std::vector<types::Value>>{};
}

nemo::Result<std::vector<std::vector<types::Value>>> scan_paged_pk_between(
    SharedDatabaseState& state, TableData& table, std::int64_t lo_id, std::int64_t hi_id) {
    std::vector<std::vector<types::Value>> out;
    if (state.buffer_pool == nullptr || !table.storage_root_page.is_valid() || hi_id < lo_id) {
        return out;
    }
    table.ensure_layout();
    const auto& layout = *table.cached_layout;
    ensure_sparse_pk_index(state, table);

    std::vector<PageID> candidate_pages;
    bool used_index = false;
    {
        std::lock_guard<std::mutex> lk(table.sparse_pk_mutex);
        if (table.sparse_pk_monotonic && !table.sparse_pk_index.empty()) {
            used_index = true;
            const auto& idx = table.sparse_pk_index;
            auto it = std::lower_bound(
                idx.begin(), idx.end(), lo_id,
                [](const TableData::SparsePkPageEntry& e, std::int64_t v) {
                    return e.max_id < v;
                });
            while (it != idx.end() && it->min_id <= hi_id) {
                candidate_pages.push_back(it->page_id);
                ++it;
            }
        }
    }

    if (used_index) {
        for (PageID pid : candidate_pages) {
            auto h = state.buffer_pool->fetch_page(pid);
            if (!h) return h.error();
            storage::TablePage page(std::move(h.value()));
            const auto sc = page.slot_count();
            std::span<const std::byte> rb;
            for (std::uint32_t slot = 0; slot < sc; ++slot) {
                if (!page.get_slot_if_live(slot, rb)) continue;
                std::int64_t id = 0;
                if (read_pk_col0_i64(rb, layout, id) && id >= lo_id && id <= hi_id) {
                    auto rec = storage::RecordDeserializer::deserialize(rb, layout);
                    out.push_back(rec.fields());
                }
            }
        }
        return out;
    }

    for (PageID pid = table.storage_root_page; pid.is_valid();) {
        auto h = state.buffer_pool->fetch_page(pid);
        if (!h) return h.error();
        storage::TablePage page(std::move(h.value()));
        const PageID next = page.next_page_id();
        const auto sc = page.slot_count();
        std::span<const std::byte> rb;
        for (std::uint32_t slot = 0; slot < sc; ++slot) {
            if (!page.get_slot_if_live(slot, rb)) continue;
            std::int64_t id = 0;
            if (read_pk_col0_i64(rb, layout, id) && id >= lo_id && id <= hi_id) {
                auto rec = storage::RecordDeserializer::deserialize(rb, layout);
                out.push_back(rec.fields());
            }
        }
        pid = next;
    }
    return out;
}

nemo::Result<void> scan_paged_raw(
    SharedDatabaseState& state, const TableData& table,
    const std::function<bool(PageID page_id, std::uint32_t slot_id, std::size_t row_index, std::span<const std::byte> bytes)>& callback) {
    if (state.buffer_pool == nullptr || !table.storage_root_page.is_valid()) return {};
    std::size_t row_idx = 0;
    for (PageID pid = table.storage_root_page; pid.is_valid();) {
        auto handle = state.buffer_pool->fetch_page(pid);
        if (!handle) return handle.error();
        storage::TablePage page(std::move(handle.value()));
        const auto sc = page.slot_count();
        const PageID next = page.next_page_id();
        std::span<const std::byte> rb;
        for (std::uint32_t slot = 0; slot < sc; ++slot) {
            if (!page.get_slot_if_live(slot, rb)) continue;
            if (!callback(pid, slot, row_idx++, rb)) return {};
        }
        pid = next;
    }
    return {};
}

nemo::Result<std::size_t> mutate_paged_raw(
    SharedDatabaseState& state, TableData& table,
    const std::function<int(PageID page_id, std::uint32_t slot_id, std::size_t row_index, std::span<std::byte> bytes, bool& dirty_out)>& callback) {
    if (state.buffer_pool == nullptr || !table.storage_root_page.is_valid()) return std::size_t{0};
    std::size_t row_idx = 0;
    std::size_t mutated = 0;
    for (PageID pid = table.storage_root_page; pid.is_valid();) {
        auto handle = state.buffer_pool->fetch_page(pid);
        if (!handle) return handle.error();
        storage::TablePage page(std::move(handle.value()));
        const auto sc = page.slot_count();
        const PageID next = page.next_page_id();
        bool page_dirty = false;
        std::span<std::byte> rb;
        for (std::uint32_t slot = 0; slot < sc; ++slot) {
            if (!page.get_slot_mutable_if_live(slot, rb)) continue;
            bool row_dirty = false;
            const int action = callback(pid, slot, row_idx++, rb, row_dirty);
            if (action == 1) {
                if (row_dirty) page_dirty = true;
                ++mutated;
            } else if (action == 2) {
                if (page.erase_slot_if_live(slot)) {
                    page_dirty = true;
                    ++mutated;
                }
            } else if (action < 0) {
                if (page_dirty) {
                    page.mark_dirty();
                    table.page_cache_current = true;
                }
                return mutated;
            }
        }
        if (page_dirty) {
            page.mark_dirty();
            table.page_cache_current = true;
        }
        pid = next;
    }
    return mutated;
}

nemo::Result<void> scan_paged_rows(
    SharedDatabaseState& state, const TableData& table,
    std::size_t max_rows,
    const std::function<bool(std::size_t row_index, const std::vector<types::Value>& row)>& callback) {
    if (!table.paged_only && !table.sample_rows.empty()) {
        std::size_t emitted = 0;
        for (std::size_t i = 0; i < table.sample_rows.size(); ++i) {
            if (!table.is_row_visible(i)) continue;
            if (!callback(i, table.sample_rows[i])) break;
            if (max_rows > 0 && ++emitted >= max_rows) break;
        }
        return {};
    }
    if (state.buffer_pool == nullptr || !table.storage_root_page.is_valid()) return {};
    const_cast<TableData&>(table).ensure_layout();
    const auto& layout = *table.cached_layout;
    std::size_t row_idx = 0;
    std::size_t emitted = 0;
    for (PageID pid = table.storage_root_page; pid.is_valid();) {
        auto handle = state.buffer_pool->fetch_page(pid);
        if (!handle) return handle.error();
        storage::TablePage page(std::move(handle.value()));
        const auto sc = page.slot_count();
        const PageID next = page.next_page_id();
        for (std::uint32_t slot = 0; slot < sc; ++slot) {
            auto rb = page.get(storage::RecordID(pid, slot));
            if (!rb) continue;
            auto rec = storage::RecordDeserializer::deserialize(rb.value(), layout);
            const bool cont = callback(row_idx++, rec.fields());
            ++emitted;
            if (!cont || (max_rows > 0 && emitted >= max_rows)) return {};
        }
        pid = next;
    }
    return {};
}

nemo::Result<void> replay_committed_wal(
    SharedDatabaseState& state, const std::string& wal_dir,
    std::uint64_t after_lsn) {
    wal::LogReader reader(wal_dir);
    if (!reader.initialize() || !reader.seek_to_first()) {
        return {};
    }

    std::unordered_set<transaction::TransactionID> committed_txns;
    bool has_auto_commit_records = false;
    while (auto rec_opt = reader.read_next()) {
        const auto& rec = *rec_opt;
        if (rec.get_lsn().value() <= after_lsn) continue;
        if (rec.get_type() == wal::LogRecordType::TxnCommit) {
            committed_txns.insert(rec.get_txn_id());
        } else if (rec.get_type() == wal::LogRecordType::InsertAutoCommit ||
                   rec.get_type() == wal::LogRecordType::InsertBatchAutoCommit) {
            has_auto_commit_records = true;
        }
    }
    if (committed_txns.empty() && !has_auto_commit_records) return {};

    if (!reader.seek_to_first()) return {};
    auto read_u32_p = [](const std::uint8_t* p, std::size_t& off, std::size_t sz, std::uint32_t& out) -> bool {
        if (off + 4 > sz) return false;
        std::memcpy(&out, p + off, 4);
        off += 4;
        return true;
    };
    auto read_u64_p = [](const std::uint8_t* p, std::size_t& off, std::size_t sz, std::uint64_t& out) -> bool {
        if (off + 8 > sz) return false;
        std::memcpy(&out, p + off, 8);
        off += 8;
        return true;
    };
    auto read_bytes_p = [&](const std::uint8_t* p, std::size_t& off, std::size_t sz, std::vector<std::byte>& out) -> bool {
        std::uint32_t len = 0;
        if (!read_u32_p(p, off, sz, len) || off + len > sz) return false;
        out.resize(len);
        if (len > 0) std::memcpy(out.data(), p + off, len);
        off += len;
        return true;
    };
    auto read_str_p = [&](const std::uint8_t* p, std::size_t& off, std::size_t sz, std::string& out) -> bool {
        std::uint32_t len = 0;
        if (!read_u32_p(p, off, sz, len) || off + len > sz) return false;
        out.assign(reinterpret_cast<const char*>(p + off), len);
        off += len;
        return true;
    };

    while (auto rec_opt = reader.read_next()) {
        const auto& rec = *rec_opt;
        if (rec.get_lsn().value() <= after_lsn) continue;
        const auto type = rec.get_type();
        if (type != wal::LogRecordType::InsertAutoCommit &&
            type != wal::LogRecordType::InsertBatchAutoCommit &&
            !committed_txns.contains(rec.get_txn_id())) continue;

        const auto& payload = rec.get_payload();
        const std::uint8_t* p = payload.data();
        const std::size_t sz = payload.size();
        std::size_t off = 0;

        if (type == wal::LogRecordType::Insert || type == wal::LogRecordType::InsertAutoCommit) {
            std::string tbl_name;
            std::vector<std::byte> row_bytes;
            if (!read_str_p(p, off, sz, tbl_name) || !read_bytes_p(p, off, sz, row_bytes)) continue;
            auto tbl = state.get_table(tbl_name);
            if (!tbl) continue;
            std::unique_lock lk(tbl->mutex);
            tbl->ensure_layout();
            auto record = storage::RecordDeserializer::deserialize(row_bytes, *tbl->cached_layout);
            auto rid = append_table_record(state, *tbl, row_bytes);
            if (!rid) return rid.error();
            if (tbl->autoincrement_col_idx < record.field_count() && !tbl->autoincrement_seq_name.empty()) {
                auto seq = state.get_sequence(tbl->autoincrement_seq_name);
                if (seq) {
                    const auto& idv = record.field(tbl->autoincrement_col_idx);
                    if (idv.type() == types::TypeID::BigInt) seq->advance_at_least(idv.get<std::int64_t>());
                    else if (idv.type() == types::TypeID::Integer) seq->advance_at_least(idv.get<std::int32_t>());
                }
            }
            if (!tbl->paged_only) {
                const auto row_idx = tbl->push_row(record.fields(), true);
                tbl->storage_record_ids[row_idx] = rid.value();
                state.index_on_insert(tbl->lower_name, row_idx, tbl->sample_rows[row_idx]);
                tbl->transition_to_paged_only_if_needed();
            } else {
                tbl->total_rows++;
            }
            tbl->page_cache_current = true;
        } else if (type == wal::LogRecordType::TablePageImage) {
            std::string tbl_name;
            std::uint64_t pid_raw = 0;
            std::uint32_t live_count = 0;
            std::vector<std::byte> page_bytes;
            if (!read_str_p(p, off, sz, tbl_name) ||
                !read_u64_p(p, off, sz, pid_raw) ||
                !read_u32_p(p, off, sz, live_count) ||
                !read_bytes_p(p, off, sz, page_bytes)) continue;
            auto tbl = state.get_table(tbl_name);
            if (!tbl || !state.buffer_pool || page_bytes.empty()) continue;
            const PageID pid(pid_raw);
            auto wr = state.buffer_pool->write_recovery_page(pid, page_bytes);
            if (!wr) return wr.error();
            std::unique_lock lk(tbl->mutex);
            tbl->paged_only = true;
            if (!tbl->storage_root_page.is_valid() || tbl->storage_root_page.value() == 0) {
                tbl->storage_root_page = pid;
            }
            if (tbl->page_ids.empty() || tbl->page_ids.back() != pid) {
                tbl->page_ids.push_back(pid);
            }
            tbl->storage_tail_page = pid;
            tbl->total_rows += live_count;
            tbl->page_cache_current = true;
        } else if (type == wal::LogRecordType::InsertBatch ||
                   type == wal::LogRecordType::InsertBatchAutoCommit) {
            std::string tbl_name;
            std::uint32_t count = 0;
            if (!read_str_p(p, off, sz, tbl_name) || !read_u32_p(p, off, sz, count)) continue;
            auto tbl = state.get_table(tbl_name);
            if (!tbl) continue;
            std::vector<std::vector<std::byte>> batch(count);
            for (std::uint32_t bi = 0; bi < count; ++bi) {
                if (!read_bytes_p(p, off, sz, batch[bi])) { batch.resize(bi); break; }
            }
            std::unique_lock lk(tbl->mutex);
            tbl->ensure_layout();
            std::vector<storage::RecordID> rids;
            auto ins_res = insert_serialized_page_batch(state, *tbl, batch, rids);
            if (!ins_res) return ins_res.error();
            for (std::size_t bi = 0; bi < batch.size(); ++bi) {
                auto record = storage::RecordDeserializer::deserialize(batch[bi], *tbl->cached_layout);
                if (!tbl->paged_only) {
                    const auto row_idx = tbl->push_row(record.fields(), true);
                    tbl->storage_record_ids[row_idx] = rids[bi];
                    state.index_on_insert(tbl->lower_name, row_idx, tbl->sample_rows[row_idx]);
                    tbl->transition_to_paged_only_if_needed();
                } else {
                    tbl->total_rows++;
                }
            }
            tbl->page_cache_current = true;
        } else if (type == wal::LogRecordType::Update) {
            std::string tbl_name;
            std::uint64_t row_idx = 0;
            std::vector<std::byte> row_bytes;
            if (!read_str_p(p, off, sz, tbl_name) ||
                !read_u64_p(p, off, sz, row_idx) ||
                !read_bytes_p(p, off, sz, row_bytes)) continue;
            auto tbl = state.get_table(tbl_name);
            if (!tbl) continue;
            std::unique_lock lk(tbl->mutex);
            tbl->ensure_layout();
            auto record = storage::RecordDeserializer::deserialize(row_bytes, *tbl->cached_layout);
            auto upd = update_page_row(state, *tbl, static_cast<std::size_t>(row_idx), record.fields());
            if (!upd) return upd.error();
            if (!tbl->paged_only && row_idx < tbl->sample_rows.size()) {
                tbl->sample_rows[row_idx] = record.fields();
            }
        } else if (type == wal::LogRecordType::Delete) {
            std::string tbl_name;
            if (!read_str_p(p, off, sz, tbl_name) || off >= sz) continue;
            const std::uint8_t mode = p[off++];
            auto tbl = state.get_table(tbl_name);
            if (!tbl) continue;
            std::unique_lock lk(tbl->mutex);
            if (mode == 0) {
                for (std::size_t ri = 0; ri < tbl->storage_record_ids.size(); ++ri) {
                    (void)erase_page_row(state, *tbl, ri);
                }
                tbl->sample_rows.clear();
                tbl->row_flags.clear();
                tbl->storage_record_ids.clear();
                tbl->total_rows = 0;
            } else if (mode == 1) {
                std::uint32_t cnt = 0;
                if (!read_u32_p(p, off, sz, cnt)) continue;
                for (std::uint32_t k = 0; k < cnt; ++k) {
                    std::uint64_t ri = 0;
                    if (!read_u64_p(p, off, sz, ri)) break;
                    (void)erase_page_row(state, *tbl, static_cast<std::size_t>(ri));
                    if (ri < tbl->row_flags.size()) {
                        std::atomic_ref<uint8_t>(tbl->row_flags[ri]).fetch_or(0x02, std::memory_order_release);
                    }
                    if (!tbl->paged_only && ri < tbl->sample_rows.size()) tbl->sample_rows[ri].clear();
                    if (tbl->total_rows > 0) tbl->total_rows--;
                }
            }
        }
    }
    return {};
}

namespace {

struct RecordIDKey {
    std::uint64_t page_id;
    std::uint32_t slot_id;
    bool operator==(const RecordIDKey& other) const noexcept {
        return page_id == other.page_id && slot_id == other.slot_id;
    }
};

struct RecordIDKeyHash {
    std::size_t operator()(const RecordIDKey& k) const noexcept {
        std::uint64_t h = k.page_id * 0x9E3779B97F4A7C15ULL;
        h ^= static_cast<std::uint64_t>(k.slot_id) + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
        return static_cast<std::size_t>(h);
    }
};

bool read_catalog_chain(storage::BufferPool* pool, PageID root, std::vector<PageID>& pages) {
    static constexpr std::array<std::byte, 4> CAT_MAGIC{
        std::byte{0x4E}, std::byte{0x43}, std::byte{0x41}, std::byte{0x54}};
    std::unordered_set<std::uint64_t> seen;
    for (PageID page_id = root; page_id.is_valid();) {
        if (!seen.insert(page_id.value()).second) return false;
        auto handle = pool->fetch_page(page_id);
        if (!handle) return false;
        const auto header = handle.value().get().read_header();
        if (header.page_id != page_id || header.payload_size < PAGE_LINK_SIZE ||
            header.payload_size > handle.value().get().payload_span().size()) {
            return false;
        }
        const auto payload = handle.value().get().payload_span();
        if (!std::equal(CAT_MAGIC.begin(), CAT_MAGIC.end(), payload.begin())) return false;
        pages.push_back(page_id);
        page_id = PageID(storage::read_u64_le(payload, 8));
    }
    return !pages.empty();
}

} // namespace

nemo::Result<std::uint64_t> compact_table_pages(
    SharedDatabaseState& state, TableData& table) {
    if (!table.paged_only) {
        table.compact();
    }
    auto* pool = state.buffer_pool;
    auto* disk = state.disk_manager;
    if (pool == nullptr || disk == nullptr) return std::uint64_t{0};

    if (!table.storage_root_page.is_valid() || table.storage_root_page.value() == 0) {
        table.page_ids.clear();
        table.storage_root_page = PageID{};
        table.storage_tail_page = PageID{};
        table.total_rows = 0;
        table.page_cache_current = true;
        return std::uint64_t{0};
    }

    std::vector<PageID> old_pages;
    if (!collect_table_pages(pool, table.storage_root_page, old_pages)) {
        return nemo::Status::Corruption;
    }
    if (old_pages.empty()) {
        table.page_ids.clear();
        table.storage_root_page = PageID{};
        table.storage_tail_page = PageID{};
        table.total_rows = 0;
        table.page_cache_current = true;
        return std::uint64_t{0};
    }

    const std::size_t page_size = disk->page_size();
    const std::size_t phys_hdr_size = storage::PageHeader::SIZE + sizeof(storage::TablePageHeader);
    const std::size_t logical_delta = sizeof(storage::PageHeader) - storage::PageHeader::SIZE;
    const std::size_t payload_cap = page_size - phys_hdr_size;

    // Quick pass: skip rewriting when zero tombstones, zero empty pages, and < 1 page free.
    std::uint64_t total_deleted_slots = 0;
    std::uint64_t total_empty_pages = 0;
    std::uint64_t total_free_bytes = 0;
    std::uint64_t total_live_records = 0;
    for (PageID pid : old_pages) {
        auto handle = pool->fetch_page(pid);
        if (!handle) return handle.error();
        storage::TablePage page(std::move(handle.value()));
        const auto sc = page.slot_count();
        const auto live = page.live_record_count();
        total_live_records += live;
        if (sc > live) total_deleted_slots += (sc - live);
        if (live == 0) ++total_empty_pages;
        total_free_bytes += page.free_space();
    }

    if (total_deleted_slots == 0 && total_empty_pages == 0 &&
        (old_pages.size() <= 1 || total_free_bytes < payload_cap)) {
        table.page_ids = std::move(old_pages);
        table.storage_root_page = table.page_ids.front();
        table.storage_tail_page = table.page_ids.back();
        table.total_rows = static_cast<std::size_t>(total_live_records);
        table.page_cache_current = true;
        return std::uint64_t{0};
    }

    std::unordered_map<RecordIDKey, std::size_t, RecordIDKeyHash> old_rid_to_row;
    if (!table.paged_only) {
        old_rid_to_row.reserve(table.storage_record_ids.size());
        for (std::size_t ri = 0; ri < table.storage_record_ids.size(); ++ri) {
            const auto& rid = table.storage_record_ids[ri];
            if (rid.is_valid()) {
                old_rid_to_row.emplace(
                    RecordIDKey{rid.page_id().value(), rid.slot_id()}, ri);
            }
        }
    }

    // Staging buffer for packing live rows tightly using exact TablePage layout.
    std::vector<std::byte> dest_buf(page_size, std::byte{0});
    std::uint32_t dest_slot_count = 0;
    std::uint32_t dest_phys_lower = static_cast<std::uint32_t>(phys_hdr_size);
    std::uint32_t dest_phys_upper = static_cast<std::uint32_t>(page_size);
    std::uint32_t dest_live = 0;
    std::vector<std::pair<std::size_t, std::uint32_t>> dest_row_slots;

    auto reset_dest = [&]() {
        std::fill(dest_buf.begin(), dest_buf.end(), std::byte{0});
        dest_slot_count = 0;
        dest_phys_lower = static_cast<std::uint32_t>(phys_hdr_size);
        dest_phys_upper = static_cast<std::uint32_t>(page_size);
        dest_live = 0;
        dest_row_slots.clear();
    };

    auto dest_free = [&]() -> std::size_t {
        return dest_phys_upper >= dest_phys_lower
            ? static_cast<std::size_t>(dest_phys_upper - dest_phys_lower)
            : 0;
    };

    std::vector<PageID> new_pages;
    new_pages.reserve(old_pages.size());
    std::unordered_set<std::uint64_t> reused_ids;
    reused_ids.reserve(old_pages.size());
    std::size_t write_idx = 0;

    auto flush_dest = [&](std::size_t max_read_idx) -> nemo::Result<void> {
        if (dest_live == 0) return {};
        PageID target_pid{};
        if (write_idx <= max_read_idx && write_idx < old_pages.size()) {
            target_pid = old_pages[write_idx++];
        } else {
            auto alloc = pool->allocate_page();
            if (!alloc) return alloc.error();
            target_pid = alloc.value().get().id();
        }

        storage::PageHeader generic_hdr{};
        generic_hdr.page_id = target_pid;
        generic_hdr.page_type = storage::PageType::Table;
        generic_hdr.header_version = 1;
        generic_hdr.payload_size = static_cast<std::uint32_t>(page_size - storage::PageHeader::SIZE);
        generic_hdr.serialize(std::span<std::byte>(dest_buf.data(), storage::PageHeader::SIZE));

        auto* tbl_hdr = reinterpret_cast<storage::TablePageHeader*>(
            dest_buf.data() + storage::PageHeader::SIZE);
        tbl_hdr->next_page_id = PageID{};
        tbl_hdr->prev_page_id = new_pages.empty() ? PageID{} : new_pages.back();
        tbl_hdr->slot_count = dest_slot_count;
        tbl_hdr->free_space_lower_bound = static_cast<std::uint32_t>(dest_phys_lower + logical_delta);
        tbl_hdr->free_space_upper_bound = static_cast<std::uint32_t>(dest_phys_upper + logical_delta);
        tbl_hdr->live_record_count = dest_live;

        auto handle = pool->fetch_page(target_pid);
        if (!handle) return handle.error();
        auto& page = handle.value().get_mut();
        std::memcpy(page.data().data(), dest_buf.data(), page_size);
        handle.value().mark_dirty();

        if (!table.paged_only) {
            for (const auto& [ri, new_slot] : dest_row_slots) {
                if (ri < table.storage_record_ids.size()) {
                    table.storage_record_ids[ri] = storage::RecordID(target_pid, new_slot);
                }
            }
        }
        new_pages.push_back(target_pid);
        reused_ids.insert(target_pid.value());
        reset_dest();
        return {};
    };

    reset_dest();
    std::vector<std::byte> read_data;
    struct ReadSlice {
        std::uint32_t off;
        std::uint32_t len;
        std::uint32_t old_slot;
    };
    std::vector<ReadSlice> read_slices;
    std::uint64_t live_count = 0;

    for (std::size_t read_idx = 0; read_idx < old_pages.size(); ++read_idx) {
        const PageID pid = old_pages[read_idx];
        read_data.clear();
        read_slices.clear();
        {
            auto handle = pool->fetch_page(pid);
            if (!handle) return handle.error();
            storage::TablePage page(std::move(handle.value()));
            const auto sc = page.slot_count();
            std::span<const std::byte> rb;
            for (std::uint32_t slot = 0; slot < sc; ++slot) {
                if (!page.get_slot_if_live(slot, rb)) continue;
                const auto off = static_cast<std::uint32_t>(read_data.size());
                read_data.insert(read_data.end(), rb.begin(), rb.end());
                read_slices.push_back(ReadSlice{off, static_cast<std::uint32_t>(rb.size()), slot});
            }
        }

        for (const auto& s : read_slices) {
            const std::size_t need = s.len + sizeof(storage::Slot);
            if (need > dest_free() && dest_live > 0) {
                auto fr = flush_dest(read_idx);
                if (!fr) return fr.error();
            }
            if (need > dest_free()) {
                return nemo::Status::InternalError;
            }
            dest_phys_upper -= s.len;
            if (s.len > 0) {
                std::memcpy(dest_buf.data() + dest_phys_upper, read_data.data() + s.off, s.len);
            }
            auto* slots = reinterpret_cast<storage::Slot*>(
                dest_buf.data() + storage::PageHeader::SIZE + sizeof(storage::TablePageHeader));
            const std::uint32_t new_slot = dest_slot_count++;
            const std::uint32_t logical_off = static_cast<std::uint32_t>(dest_phys_upper + logical_delta);
            slots[new_slot].set(logical_off, s.len, storage::Slot::FLAG_LIVE);
            dest_phys_lower += static_cast<std::uint32_t>(sizeof(storage::Slot));
            ++dest_live;
            ++live_count;

            if (!table.paged_only) {
                auto it = old_rid_to_row.find(RecordIDKey{pid.value(), s.old_slot});
                if (it != old_rid_to_row.end()) {
                    dest_row_slots.emplace_back(it->second, new_slot);
                }
            }
        }
    }

    if (dest_live > 0) {
        auto fr = flush_dest(old_pages.size() - 1);
        if (!fr) return fr.error();
    }

    // Relink next_page_id / prev_page_id across the compacted chain.
    for (std::size_t i = 0; i < new_pages.size(); ++i) {
        auto handle = pool->fetch_page(new_pages[i]);
        if (!handle) return handle.error();
        storage::TablePage page(std::move(handle.value()));
        page.set_prev_page_id(i > 0 ? new_pages[i - 1] : PageID{});
        page.set_next_page_id(i + 1 < new_pages.size() ? new_pages[i + 1] : PageID{});
    }

    std::uint64_t freed_pages = 0;
    for (PageID old_pid : old_pages) {
        if (!reused_ids.contains(old_pid.value())) {
            auto dr = disk->release_validated_page(old_pid);
            if (!dr) return dr.error();
            ++freed_pages;
        }
    }

    table.storage_root_page = new_pages.empty() ? PageID{} : new_pages.front();
    table.storage_tail_page = new_pages.empty() ? PageID{} : new_pages.back();
    table.page_ids = std::move(new_pages);
    table.total_rows = static_cast<std::size_t>(live_count);
    table.page_cache_current = true;
    table.data_version.fetch_add(1, std::memory_order_release);
    return freed_pages;
}

nemo::Result<std::uint64_t> vacuum_database(SharedDatabaseState& state) {
    auto* pool = state.buffer_pool;
    auto* disk = state.disk_manager;
    if (pool == nullptr || disk == nullptr) return std::uint64_t{0};

    std::unique_lock<std::shared_mutex> db_lock(state.db_mutex);

    // 1. Compact live rows inside every table and purge deleted in-memory rows.
    std::uint64_t freed = 0;
    std::vector<std::shared_ptr<TableData>> all_tables;
    all_tables.reserve(state.tables.size());
    for (const auto& [_, tbl] : state.tables) {
        all_tables.push_back(tbl);
    }

    for (const auto& tbl : all_tables) {
        std::unique_lock<std::shared_mutex> tbl_lock(tbl->mutex);
        auto res = compact_table_pages(state, *tbl);
        if (!res) return res.error();
        freed += res.value();
    }

    // Rebuild in-memory indexes for non-paged_only tables whose rows compacted.
    if (!state.indexes.empty()) {
        for (const auto& [_, idx] : state.indexes) {
            auto t_it = state.tables.find(idx->table_name);
            if (t_it != state.tables.end() && !t_it->second->paged_only) {
                std::shared_lock<std::shared_mutex> tbl_lock(t_it->second->mutex);
                idx->rebuild(*t_it->second);
            }
        }
    }

    // 2. Relocate high table/metadata/catalog pages into lowest free pages so
    //    truncate_unused_tail_pages() can physically shrink data.nm.
    auto free_vec = disk->free_page_snapshot();
    if (!free_vec.empty()) {
        std::priority_queue<std::uint64_t, std::vector<std::uint64_t>, std::greater<std::uint64_t>> free_heap;
        std::unordered_set<std::uint64_t> free_set;
        free_set.reserve(free_vec.size());
        for (PageID pid : free_vec) {
            free_heap.push(pid.value());
            free_set.insert(pid.value());
        }

        const std::size_t page_size = disk->page_size();
        std::vector<std::byte> copy_buf(page_size);

        struct TablePageRef {
            TableData* tbl;
            std::size_t idx;
            PageID pid;
        };
        std::vector<TablePageRef> movable_table_pages;
        for (const auto& tbl : all_tables) {
            for (std::size_t i = 0; i < tbl->page_ids.size(); ++i) {
                movable_table_pages.push_back(TablePageRef{tbl.get(), i, tbl->page_ids[i]});
            }
        }
        std::sort(movable_table_pages.begin(), movable_table_pages.end(),
                  [](const TablePageRef& a, const TablePageRef& b) {
                      return a.pid.value() > b.pid.value();
                  });

        std::unordered_map<TableData*, std::unordered_map<std::uint64_t, PageID>> moved_rids;
        for (const auto& ref : movable_table_pages) {
            if (free_heap.empty() || ref.pid.value() <= free_heap.top()) break;
            const PageID dst(free_heap.top());
            free_heap.pop();
            free_set.erase(dst.value());
            free_set.insert(ref.pid.value());
            free_heap.push(ref.pid.value());

            PageID prev_pid{};
            PageID next_pid{};
            {
                auto src_h = pool->fetch_page(ref.pid);
                if (!src_h) return src_h.error();
                const auto& src_page = src_h.value().get();
                std::memcpy(copy_buf.data(), src_page.data().data(), page_size);
                const auto* tbl_hdr = reinterpret_cast<const storage::TablePageHeader*>(
                    copy_buf.data() + storage::PageHeader::SIZE);
                prev_pid = tbl_hdr->prev_page_id;
                next_pid = tbl_hdr->next_page_id;
            }
            {
                auto dst_h = pool->fetch_for_overwrite(dst);
                if (!dst_h) return dst_h.error();
                auto& dst_page = dst_h.value().get_mut();
                std::memcpy(dst_page.data().data(), copy_buf.data(), page_size);
                auto hdr = dst_page.read_header();
                hdr.page_id = dst;
                dst_page.write_header(hdr);
                dst_h.value().mark_dirty();
            }
            if (prev_pid.is_valid()) {
                auto ph = pool->fetch_page(prev_pid);
                if (!ph) return ph.error();
                storage::TablePage prev_page(std::move(ph.value()));
                prev_page.set_next_page_id(dst);
            }
            if (next_pid.is_valid()) {
                auto nh = pool->fetch_page(next_pid);
                if (!nh) return nh.error();
                storage::TablePage next_page(std::move(nh.value()));
                next_page.set_prev_page_id(dst);
            }
            ref.tbl->page_ids[ref.idx] = dst;
            if (ref.tbl->storage_root_page == ref.pid) ref.tbl->storage_root_page = dst;
            if (ref.tbl->storage_tail_page == ref.pid) ref.tbl->storage_tail_page = dst;
            ref.tbl->data_version.fetch_add(1, std::memory_order_release);
            if (!ref.tbl->paged_only) {
                moved_rids[ref.tbl].emplace(ref.pid.value(), dst);
            }
        }
        for (const auto& [tbl, map] : moved_rids) {
            for (auto& rid : tbl->storage_record_ids) {
                auto it = map.find(rid.page_id().value());
                if (it != map.end()) {
                    rid = storage::RecordID(it->second, rid.slot_id());
                }
            }
            tbl->data_version.fetch_add(1, std::memory_order_release);
        }

        auto relocate_link_chain = [&](std::vector<PageID>& chain, bool is_catalog) -> nemo::Result<void> {
            bool changed = false;
            for (std::size_t i = 0; i < chain.size(); ++i) {
                if (free_heap.empty() || chain[i].value() <= free_heap.top()) continue;
                const PageID old_pid = chain[i];
                const PageID dst(free_heap.top());
                free_heap.pop();
                free_set.erase(dst.value());
                free_set.insert(old_pid.value());
                free_heap.push(old_pid.value());

                {
                    auto src_h = pool->fetch_page(old_pid);
                    if (!src_h) return src_h.error();
                    std::memcpy(copy_buf.data(), src_h.value().get().data().data(), page_size);
                }
                {
                    auto dst_h = pool->fetch_for_overwrite(dst);
                    if (!dst_h) return dst_h.error();
                    auto& dst_page = dst_h.value().get_mut();
                    std::memcpy(dst_page.data().data(), copy_buf.data(), page_size);
                    auto hdr = dst_page.read_header();
                    hdr.page_id = dst;
                    dst_page.write_header(hdr);
                    dst_h.value().mark_dirty();
                }
                chain[i] = dst;
                changed = true;
            }
            if (changed) {
                for (std::size_t i = 0; i < chain.size(); ++i) {
                    auto h = pool->fetch_page(chain[i]);
                    if (!h) return h.error();
                    const PageID next = (i + 1 < chain.size()) ? chain[i + 1] : PageID{};
                    storage::write_u64_le(h.value().get_mut().payload_span(), 8, next.value());
                    h.value().mark_dirty();
                }
                if (is_catalog) disk->set_catalog_root_page(chain.front());
                else disk->set_metadata_root_page(chain.front());
            }
            return {};
        };

        const PageID meta_root = disk->get_database_header().metadata_root_page;
        if (meta_root.value() != 0 && meta_root.is_valid()) {
            std::vector<PageID> meta_pages;
            if (read_chain(pool, meta_root, meta_pages)) {
                auto rr = relocate_link_chain(meta_pages, false);
                if (!rr) return rr.error();
            }
        }
        const PageID cat_root = disk->get_database_header().catalog_root_page;
        if (cat_root.value() != 0 && cat_root.is_valid()) {
            std::vector<PageID> cat_pages;
            if (read_catalog_chain(pool, cat_root, cat_pages)) {
                auto rr = relocate_link_chain(cat_pages, true);
                if (!rr) return rr.error();
            }
        }

        std::vector<PageID> updated_free;
        updated_free.reserve(free_set.size());
        for (const auto v : free_set) updated_free.push_back(PageID(v));
        auto rest = disk->restore_free_pages(std::move(updated_free));
        if (!rest) return rest.error();
    }

    db_lock.unlock();

    // 3. Persist updated table/metadata pointers, flush all pages, relocate bitmap, truncate EOF.
    auto meta_res = persist_metadata_only(state);
    if (!meta_res) return meta_res.error();
    auto flush_res = pool->flush_all();
    if (!flush_res) return flush_res.error();
    auto bm_res = disk->relocate_free_page_bitmap_low();
    if (!bm_res) return bm_res.error();
    auto trunc_res = disk->truncate_unused_tail_pages();
    if (!trunc_res) return trunc_res.error();
    pool->evict_pages_from(disk->get_database_header().next_page_id);
    auto df_res = disk->flush();
    if (!df_res) return df_res.error();

    state.metadata_dirty.store(false, std::memory_order_release);
    if (state.wal_manager) {
        state.last_persisted_lsn.store(
            state.wal_manager->get_flushed_lsn().value(), std::memory_order_release);
    }
    return freed + trunc_res.value();
}

} // namespace nemo::api::state_storage
