// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#include "nemo/api/connection.hpp"
#include "nemo/runtime/connection_lease.hpp"
#include "nemo/runtime/worker_pool.hpp"
#include "nemo/storage/record.hpp"
#include "nemo/storage/record_header.hpp"
#include "nemo/storage/record_view.hpp"
#include "nemo/storage/record_serializer.hpp"
#include "nemo/storage/table_page.hpp"
#include "api_internal.hpp"
#include "query_engine.hpp"
#include <unordered_map>
#include <sstream>
#include <cctype>
#include <algorithm>
#include <string_view>
#include <thread>
#include <charconv>
#include <cstring>
#include <limits>

namespace nemo::api {

namespace {

inline size_t ifind(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) return 0;
    if (haystack.size() < needle.size()) return std::string_view::npos;
    for (size_t i = 0; i <= haystack.size() - needle.size(); ++i) {
        bool match = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            if (std::tolower(static_cast<unsigned char>(haystack[i + j])) != 
                std::tolower(static_cast<unsigned char>(needle[j]))) {
                match = false;
                break;
            }
        }
        if (match) return i;
    }
    return std::string_view::npos;
}

bool is_identifier_character(char value) {
    const auto ch = static_cast<unsigned char>(value);
    return std::isalnum(ch) != 0 || value == '_';
}

bool query_mentions_table(std::string_view sql, std::string_view table_name) {
    if (table_name.empty() || sql.size() < table_name.size()) return false;
    for (std::size_t offset = 0; offset + table_name.size() <= sql.size(); ++offset) {
        if (ifind(sql.substr(offset, table_name.size()), table_name) != 0) continue;
        const bool left_boundary = offset == 0 || !is_identifier_character(sql[offset - 1]);
        const auto end = offset + table_name.size();
        const bool right_boundary = end == sql.size() || !is_identifier_character(sql[end]);
        if (left_boundary && right_boundary) return true;
    }
    return false;
}

std::string extract_table_name(std::string_view sql) {
    auto find_after = [&](std::string_view kw) -> std::string {
        size_t search_from = 0;
        while (search_from < sql.length()) {
            size_t rel = ifind(sql.substr(search_from), kw);
            if (rel == std::string_view::npos) return "";
            size_t pos = search_from + rel;
            if (pos > 0 && is_identifier_character(sql[pos - 1])) {
                search_from = pos + 1;
                continue;
            }
            pos += kw.length();
            while (pos < sql.length() && (sql[pos] == ' ' || sql[pos] == '\t' || sql[pos] == '\n')) pos++;
            size_t end = pos;
            while (end < sql.length() && (std::isalnum(static_cast<unsigned char>(sql[end])) || sql[end] == '_')) end++;
            if (end > pos) {
                std::string tok = std::string(sql.substr(pos, end - pos));
                if (query_engine::to_lower(tok) == "if") {
                    size_t exists_pos = ifind(sql.substr(end), "exists ");
                    if (exists_pos != std::string_view::npos) {
                        size_t actual_pos = end + exists_pos + 7;
                        while (actual_pos < sql.length() && (sql[actual_pos] == ' ' || sql[actual_pos] == '\t' || sql[actual_pos] == '\n')) actual_pos++;
                        size_t actual_end = actual_pos;
                        while (actual_end < sql.length() && (std::isalnum(static_cast<unsigned char>(sql[actual_end])) || sql[actual_end] == '_')) actual_end++;
                        if (actual_end > actual_pos) return std::string(sql.substr(actual_pos, actual_end - actual_pos));
                    }
                }
                return tok;
            }
            return "";
        }
        return "";
    };

    const auto lowered_sql = query_engine::to_lower(sql);
    if (lowered_sql.starts_with("create table")) {
        std::string created_table = find_after("table ");
        if (!created_table.empty()) return created_table;
    }
    if (lowered_sql.starts_with("update ")) {
        std::string updated_table = find_after("update ");
        if (!updated_table.empty()) return updated_table;
    }
    if (lowered_sql.starts_with("insert ")) {
        std::string inserted_table = find_after("into ");
        if (!inserted_table.empty()) return inserted_table;
    }
    if (lowered_sql.starts_with("delete ") || lowered_sql.starts_with("select ")) {
        std::string from_table = find_after("from ");
        if (!from_table.empty()) return from_table;
    }

    std::string tbl = find_after("into ");
    if (!tbl.empty()) return tbl;
    tbl = find_after("from ");
    if (!tbl.empty()) return tbl;
    tbl = find_after("table ");
    if (!tbl.empty()) return tbl;
    tbl = find_after("update ");
    if (!tbl.empty()) return tbl;
    return "default";
}

inline void parse_simple_values_ext(
    std::string_view inside,
    std::vector<types::Value>& vals,
    size_t& first_tok_start_out,
    size_t& first_tok_end_out,
    bool& first_is_int_out,
    std::int64_t& first_int_val_out
) {
    vals.clear();
    vals.reserve(32);
    first_tok_start_out = 0;
    first_tok_end_out = 0;
    first_is_int_out = false;
    first_int_val_out = 0;

    auto process_token = [&](std::string_view raw_token, size_t rel_start, size_t rel_end, bool is_first) {
        std::string_view token = raw_token;
        size_t l_trim = 0;
        while (!token.empty() && std::isspace(static_cast<unsigned char>(token.front()))) {
            token.remove_prefix(1);
            l_trim++;
        }
        size_t r_trim = 0;
        while (!token.empty() && std::isspace(static_cast<unsigned char>(token.back()))) {
            token.remove_suffix(1);
            r_trim++;
        }
        if (is_first) {
            first_tok_start_out = rel_start + l_trim;
            first_tok_end_out = rel_end - r_trim;
        }
        if (token.empty()) return;

        if (token.size() >= 2 && ((token.front() == '\'' && token.back() == '\'') || (token.front() == '"' && token.back() == '"'))) {
            vals.emplace_back(std::string(token.data() + 1, token.size() - 2), types::TypeID::Text);
        } else if (token == "true" || token == "TRUE") {
            vals.emplace_back(true);
        } else if (token == "false" || token == "FALSE") {
            vals.emplace_back(false);
        } else if (token == "null" || token == "NULL") {
            vals.emplace_back();
        } else if (token.find('.') != std::string_view::npos) {
            char buf[64];
            size_t len = std::min(token.size(), sizeof(buf) - 1);
            std::memcpy(buf, token.data(), len);
            buf[len] = '\0';
            vals.emplace_back(std::strtod(buf, nullptr));
        } else {
            std::int64_t v = 0;
            auto [ptr, ec] = std::from_chars(token.data(), token.data() + token.size(), v);
            if (ec == std::errc()) {
                vals.emplace_back(v);
                if (is_first) {
                    first_is_int_out = true;
                    first_int_val_out = v;
                }
            } else {
                char buf[64];
                size_t len = std::min(token.size(), sizeof(buf) - 1);
                std::memcpy(buf, token.data(), len);
                buf[len] = '\0';
                std::int64_t val = static_cast<std::int64_t>(std::strtoll(buf, nullptr, 10));
                vals.emplace_back(val);
                if (is_first) {
                    first_is_int_out = true;
                    first_int_val_out = val;
                }
            }
        }
    };

    size_t token_start = 0;
    bool in_quote = false;
    char q_char = '\0';
    bool first_done = false;

    for (size_t k = 0; k < inside.size(); ++k) {
        char ch = inside[k];
        if (!in_quote && (ch == '\'' || ch == '"')) {
            in_quote = true;
            q_char = ch;
        } else if (in_quote && ch == q_char) {
            in_quote = false;
        } else if (!in_quote && ch == ',') {
            process_token(inside.substr(token_start, k - token_start), token_start, k, !first_done);
            first_done = true;
            token_start = k + 1;
        }
    }
    if (token_start < inside.size()) {
        process_token(inside.substr(token_start), token_start, inside.size(), !first_done);
    }
}

std::vector<types::Value> parse_simple_values(std::string_view sql) {
    std::vector<types::Value> vals;
    size_t pos = ifind(sql, "values");
    if (pos == std::string_view::npos) return vals;
    
    size_t start = sql.find('(', pos);
    if (start == std::string_view::npos) return vals;
    size_t end = std::string_view::npos;
    bool in_quote = false;
    char q_char = '\0';
    for (size_t i = start + 1; i < sql.size(); ++i) {
        char ch = sql[i];
        if (in_quote) {
            if (ch == q_char) in_quote = false;
        } else {
            if (ch == '\'' || ch == '"') {
                in_quote = true;
                q_char = ch;
            } else if (ch == ')') {
                end = i;
                break;
            }
        }
    }
    if (end == std::string_view::npos || end <= start) return vals;
    
    std::string_view inside = sql.substr(start + 1, end - start - 1);
    size_t f_s = 0, f_e = 0;
    bool f_is_int = false;
    std::int64_t f_val = 0;
    parse_simple_values_ext(inside, vals, f_s, f_e, f_is_int, f_val);
    return vals;
}

void write_wal_u32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    const std::size_t off = out.size();
    out.resize(off + 4);
    std::memcpy(out.data() + off, &v, 4);
}

void write_wal_u64(std::vector<std::uint8_t>& out, std::uint64_t v) {
    const std::size_t off = out.size();
    out.resize(off + 8);
    std::memcpy(out.data() + off, &v, 8);
}

void write_wal_str(std::vector<std::uint8_t>& out, std::string_view s) {
    write_wal_u32(out, static_cast<std::uint32_t>(s.size()));
    const std::size_t off = out.size();
    out.resize(off + s.size());
    if (!s.empty()) std::memcpy(out.data() + off, s.data(), s.size());
}

void write_wal_bytes(std::vector<std::uint8_t>& out, std::span<const std::byte> b) {
    write_wal_u32(out, static_cast<std::uint32_t>(b.size()));
    const std::size_t off = out.size();
    out.resize(off + b.size());
    if (!b.empty()) std::memcpy(out.data() + off, b.data(), b.size());
}

void stage_wal_insert(ConnectionImpl* impl, const TableData& tbl,
                      const std::vector<std::byte>& encoded_bytes) {
    if (!impl || !impl->shared_state || !impl->shared_state->wal_manager) return;
    const std::string_view tname = tbl.lower_name.empty() ? std::string_view(tbl.name) : std::string_view(tbl.lower_name);
    std::vector<std::uint8_t> payload;
    payload.reserve(8 + tname.size() + encoded_bytes.size());
    write_wal_str(payload, tname);
    write_wal_bytes(payload, encoded_bytes);
    impl->pending_wal_mutations.push_back(
        {wal::LogRecordType::Insert, std::move(payload)});
}

void stage_wal_insert_batch(ConnectionImpl* impl, const TableData& tbl,
                            const std::vector<std::vector<std::byte>>& batch,
                            std::size_t start_idx, std::size_t end_idx) {
    if (!impl || !impl->shared_state || !impl->shared_state->wal_manager) return;
    if (end_idx <= start_idx) return;
    const std::string_view tname = tbl.lower_name.empty() ? std::string_view(tbl.name) : std::string_view(tbl.lower_name);
    constexpr std::size_t MAX_WAL_BATCH_BYTES = 2 * 1024 * 1024;
    std::size_t cur = start_idx;
    while (cur < end_idx) {
        std::size_t chunk_bytes = 0;
        std::size_t chunk_end = cur;
        while (chunk_end < end_idx) {
            const std::size_t next_sz = 4 + batch[chunk_end].size();
            if (chunk_end > cur && chunk_bytes + next_sz > MAX_WAL_BATCH_BYTES) break;
            chunk_bytes += next_sz;
            ++chunk_end;
        }
        std::vector<std::uint8_t> payload;
        payload.reserve(8 + tname.size() + chunk_bytes);
        write_wal_str(payload, tname);
        write_wal_u32(payload, static_cast<std::uint32_t>(chunk_end - cur));
        for (std::size_t i = cur; i < chunk_end; ++i) {
            write_wal_bytes(payload, batch[i]);
        }
        impl->pending_wal_mutations.push_back(
            {wal::LogRecordType::InsertBatch, std::move(payload)});
        cur = chunk_end;
    }
}

void stage_wal_table_page_images(
    ConnectionImpl* impl, const TableData& tbl,
    const std::vector<PageID>& full_pages) {
    if (!impl || !impl->shared_state || !impl->shared_state->wal_manager ||
        !impl->shared_state->buffer_pool || full_pages.empty()) {
        return;
    }
    const std::string_view tname = tbl.lower_name.empty() ? std::string_view(tbl.name) : std::string_view(tbl.lower_name);
    auto* pool = impl->shared_state->buffer_pool;
    for (const PageID pid : full_pages) {
        auto h = pool->fetch_page(pid);
        if (!h) continue;
        storage::TablePage page(std::move(h.value()));
        const auto live = page.live_record_count();
        const auto raw = page.raw_bytes();
        std::vector<std::uint8_t> payload;
        payload.reserve(24 + tname.size() + raw.size());
        write_wal_str(payload, tname);
        write_wal_u64(payload, pid.value());
        write_wal_u32(payload, live);
        write_wal_u32(payload, static_cast<std::uint32_t>(raw.size()));
        const auto* ptr = reinterpret_cast<const std::uint8_t*>(raw.data());
        payload.insert(payload.end(), ptr, ptr + raw.size());
        impl->pending_wal_mutations.push_back(
            {wal::LogRecordType::TablePageImage, std::move(payload)});
    }
}

void stage_wal_insert_batch_packed(
    ConnectionImpl* impl, const TableData& tbl,
    std::span<const std::byte> packed_bytes,
    std::span<const std::pair<std::uint32_t, std::uint32_t>> slices) {
    if (!impl || !impl->shared_state || !impl->shared_state->wal_manager) return;
    if (slices.empty()) return;
    const std::string_view tname = tbl.lower_name.empty() ? std::string_view(tbl.name) : std::string_view(tbl.lower_name);
    constexpr std::size_t MAX_WAL_BATCH_BYTES = 2 * 1024 * 1024;
    std::size_t cur = 0;
    while (cur < slices.size()) {
        std::size_t chunk_bytes = 0;
        std::size_t chunk_end = cur;
        while (chunk_end < slices.size()) {
            const std::size_t next_sz = 4 + slices[chunk_end].second;
            if (chunk_end > cur && chunk_bytes + next_sz > MAX_WAL_BATCH_BYTES) break;
            chunk_bytes += next_sz;
            ++chunk_end;
        }
        std::vector<std::uint8_t> payload;
        payload.reserve(8 + tname.size() + chunk_bytes);
        write_wal_str(payload, tname);
        write_wal_u32(payload, static_cast<std::uint32_t>(chunk_end - cur));
        for (std::size_t i = cur; i < chunk_end; ++i) {
            write_wal_bytes(payload, packed_bytes.subspan(slices[i].first, slices[i].second));
        }
        impl->pending_wal_mutations.push_back(
            {wal::LogRecordType::InsertBatch, std::move(payload)});
        cur = chunk_end;
    }
}

void stage_wal_update(ConnectionImpl* impl, const TableData& tbl,
                      std::size_t row_idx, const std::vector<std::byte>& encoded_bytes) {
    if (!impl || !impl->shared_state || !impl->shared_state->wal_manager) return;
    const std::string_view tname = tbl.lower_name.empty() ? std::string_view(tbl.name) : std::string_view(tbl.lower_name);
    std::vector<std::uint8_t> payload;
    payload.reserve(16 + tname.size() + encoded_bytes.size());
    write_wal_str(payload, tname);
    write_wal_u64(payload, static_cast<std::uint64_t>(row_idx));
    write_wal_bytes(payload, encoded_bytes);
    impl->pending_wal_mutations.push_back(
        {wal::LogRecordType::Update, std::move(payload)});
}

void stage_wal_delete_all(ConnectionImpl* impl, const TableData& tbl) {
    if (!impl || !impl->shared_state || !impl->shared_state->wal_manager) return;
    const std::string_view tname = tbl.lower_name.empty() ? std::string_view(tbl.name) : std::string_view(tbl.lower_name);
    std::vector<std::uint8_t> payload;
    payload.reserve(5 + tname.size());
    write_wal_str(payload, tname);
    payload.push_back(0);
    impl->pending_wal_mutations.push_back(
        {wal::LogRecordType::Delete, std::move(payload)});
}

void stage_wal_delete_indices(ConnectionImpl* impl, const TableData& tbl,
                              std::span<const std::size_t> row_indices) {
    if (!impl || !impl->shared_state || !impl->shared_state->wal_manager || row_indices.empty()) return;
    const std::string_view tname = tbl.lower_name.empty() ? std::string_view(tbl.name) : std::string_view(tbl.lower_name);
    std::vector<std::uint8_t> payload;
    payload.reserve(12 + tname.size() + row_indices.size() * 8);
    write_wal_str(payload, tname);
    payload.push_back(1);
    write_wal_u32(payload, static_cast<std::uint32_t>(row_indices.size()));
    for (std::size_t ri : row_indices) {
        write_wal_u64(payload, static_cast<std::uint64_t>(ri));
    }
    impl->pending_wal_mutations.push_back(
        {wal::LogRecordType::Delete, std::move(payload)});
}

std::shared_ptr<const ConnectionImpl::CompiledInsertPlan> get_or_compile_insert_plan(
    ConnectionImpl* impl, std::string_view sql, std::size_t arity) {
    if (!impl || !impl->shared_state) return nullptr;
    if (auto cached = impl->find_compiled_insert_plan(sql)) {
        if (cached->param_col_indices.size() == arity ||
            (!cached->has_col_list && arity > 0)) {
            return cached;
        }
    }

    size_t i = 0;
    while (i < sql.size() && std::isspace(static_cast<unsigned char>(sql[i]))) ++i;
    std::string_view s = sql.substr(i);
    if (s.size() < 12 ||
        (s[0] != 'i' && s[0] != 'I') || (s[1] != 'n' && s[1] != 'N') ||
        (s[2] != 's' && s[2] != 'S') || (s[3] != 'e' && s[3] != 'E') ||
        (s[4] != 'r' && s[4] != 'R') || (s[5] != 't' && s[5] != 'T') ||
        !std::isspace(static_cast<unsigned char>(s[6]))) {
        return nullptr;
    }
    if (ifind(s, " returning ") != std::string_view::npos ||
        ifind(s, "select ") != std::string_view::npos ||
        ifind(s, "on conflict") != std::string_view::npos) {
        return nullptr;
    }
    size_t val_pos = ifind(s, "values");
    if (val_pos == std::string_view::npos) return nullptr;
    size_t into_pos = ifind(s, "into ");
    if (into_pos == std::string_view::npos || into_pos > val_pos) return nullptr;

    size_t t_pos = into_pos + 5;
    while (t_pos < val_pos && std::isspace(static_cast<unsigned char>(s[t_pos]))) ++t_pos;
    size_t t_end = t_pos;
    while (t_end < val_pos && (std::isalnum(static_cast<unsigned char>(s[t_end])) || s[t_end] == '_')) ++t_end;
    if (t_end == t_pos) return nullptr;
    std::string tname(s.substr(t_pos, t_end - t_pos));

    std::shared_ptr<TableData> tbl = impl->shared_state->get_or_create_table(tname);
    if (!tbl) return nullptr;

    ConnectionImpl::CompiledInsertPlan plan;
    plan.sql = std::string(sql);
    plan.table = tbl;
    plan.table_lower = tbl->lower_name.empty() ? query_engine::to_lower(tbl->name) : tbl->lower_name;
    plan.table_schema_version = tbl->schema_version.load(std::memory_order_acquire);
    plan.expected_arity = arity;

    size_t lparen = s.find('(', into_pos);
    plan.has_col_list = (lparen != std::string_view::npos && lparen < val_pos);
    if (plan.has_col_list) {
        size_t rparen = s.find(')', lparen);
        if (rparen == std::string_view::npos || rparen >= val_pos) return nullptr;
        std::string_view cols_part = s.substr(lparen + 1, rparen - lparen - 1);
        for (const auto& raw_col : query_engine::split_expressions(cols_part)) {
            const std::size_t col_idx = tbl->get_col_idx(query_engine::trim(raw_col));
            plan.param_col_indices.push_back(col_idx);
        }
        if (plan.param_col_indices.size() != arity) return nullptr;
    }

    if (tbl->autoincrement_col_idx != static_cast<std::size_t>(-1) &&
        !tbl->autoincrement_seq_name.empty()) {
        plan.auto_seq = impl->shared_state->get_or_create_sequence(
            tbl->autoincrement_seq_name, 1, 1);
        if (!plan.has_col_list && tbl->autoincrement_col_idx == 0 &&
            tbl->columns.size() > 0 && arity == tbl->columns.size() - 1) {
            plan.auto_prepend_id = true;
        }
    }
    plan.valid = true;
    return impl->store_compiled_insert_plan(std::move(plan));
}

bool has_multiple_value_rows(std::string_view sql) {
    size_t values_pos = std::string_view::npos;
    for (size_t search = 0; search < sql.size();) {
        const size_t match = ifind(sql.substr(search), "values");
        if (match == std::string_view::npos) break;
        const size_t candidate = search + match;
        const size_t end = candidate + 6;
        const bool left_boundary = candidate == 0 ||
            !(std::isalnum(static_cast<unsigned char>(sql[candidate - 1])) ||
              sql[candidate - 1] == '_');
        const bool right_boundary = end == sql.size() ||
            !(std::isalnum(static_cast<unsigned char>(sql[end])) ||
              sql[end] == '_');
        if (left_boundary && right_boundary) {
            values_pos = candidate;
            break;
        }
        search = end;
    }
    if (values_pos == std::string_view::npos) return false;

    const size_t start = sql.find('(', values_pos + 6);
    if (start == std::string_view::npos) return false;
    if (sql.find("),", start) != std::string_view::npos) return true;

    size_t depth = 1;
    bool in_quote = false;
    char quote = '\0';
    for (size_t pos = start + 1; pos < sql.size(); ++pos) {
        const char ch = sql[pos];
        if (in_quote) {
            if (ch == quote) in_quote = false;
        } else if (ch == '\'' || ch == '"') {
            in_quote = true;
            quote = ch;
        } else if (ch == '(') {
            ++depth;
        } else if (ch == ')') {
            --depth;
            if (depth == 0) {
                size_t next = pos + 1;
                while (next < sql.size() &&
                       std::isspace(static_cast<unsigned char>(sql[next]))) {
                    ++next;
                }
                return next < sql.size() && sql[next] == ',';
            }
        }
    }
    return false;
}

} // anonymous namespace

constexpr std::size_t DYNAMIC_WRITE_BATCH_SIZE = 64;
constexpr std::size_t DYNAMIC_WRITE_BATCH_MAX_BYTES = 128 * 1024;

nemo::Result<void> apply_insert_batch_sync(
    SharedDatabaseState& state,
    SharedDatabaseState::PendingInsertBatch& batch) {
    if (batch.empty() || !batch.table) return {};
    auto& tbl = *batch.table;
    const std::string_view tname = tbl.lower_name.empty()
        ? std::string_view(tbl.name)
        : std::string_view(tbl.lower_name);

    std::vector<std::uint8_t> wal_payload;
    std::uint64_t committed_lsn = 0;
    const bool has_wal = (state.wal_manager != nullptr);
    const std::size_t n = batch.count();
    const transaction::TransactionID txn_id = batch.txn_ids.empty()
        ? state.alloc_txn_id()
        : batch.txn_ids.back();

    if (has_wal) {
        wal_payload.reserve(12 + tname.size() + batch.packed_bytes.size() + n * 4);
        write_wal_str(wal_payload, tname);
        write_wal_u32(wal_payload, static_cast<std::uint32_t>(n));
        for (std::size_t i = 0; i < n; ++i) {
            write_wal_bytes(
                wal_payload,
                std::span<const std::byte>(batch.packed_bytes.data() + batch.slices[i].first,
                                           batch.slices[i].second));
        }
    }

    {
        std::unique_lock<std::shared_mutex> write_lock(tbl.mutex);
        std::vector<storage::RecordID> rids;
        auto ins_res = state_storage::insert_serialized_page_batch_packed(
            state, tbl, batch.packed_bytes, batch.slices, rids, nullptr);
        if (!ins_res) return ins_res.error();

        if (has_wal) {
            auto lsn_res = state.wal_append_raw(
                txn_id,
                wal::LogRecordType::InsertBatchAutoCommit,
                wal::LSN::invalid(),
                std::span<const std::uint8_t>(wal_payload.data(), wal_payload.size()));
            if (!lsn_res) return lsn_res.error();
            committed_lsn = lsn_res.value();
        }

        const bool has_indexes = !state.indexes.empty();
        if (!tbl.paged_only && tbl.total_rows < TableData::ROW_CACHE_CAP &&
            batch.rows.size() == n) {
            for (std::size_t i = 0; i < n; ++i) {
                if (!tbl.paged_only && tbl.total_rows < TableData::ROW_CACHE_CAP) {
                    const auto row_index = tbl.push_row(std::move(batch.rows[i]), true);
                    tbl.storage_record_ids[row_index] = rids[i];
                    if (has_indexes) {
                        state.index_on_insert(
                            batch.table_lower, row_index, tbl.sample_rows[row_index]);
                    }
                    tbl.transition_to_paged_only_if_needed();
                } else {
                    tbl.transition_to_paged_only_if_needed();
                    tbl.paged_only = true;
                    const std::size_t row_index = tbl.total_rows;
                    if (has_indexes) {
                        state.index_on_insert(batch.table_lower, row_index, batch.rows[i]);
                    }
                    tbl.total_rows += 1;
                }
            }
        } else {
            tbl.transition_to_paged_only_if_needed();
            tbl.paged_only = true;
            if (has_indexes && batch.rows.size() == n) {
                for (std::size_t i = 0; i < n; ++i) {
                    state.index_on_insert(batch.table_lower, tbl.total_rows + i, batch.rows[i]);
                }
            }
            tbl.total_rows += n;
        }
        tbl.page_cache_current = true;
    }

    if (has_wal && committed_lsn != 0) {
        auto flush_res = state.wal_commit_flush(committed_lsn);
        if (!flush_res) return flush_res.error();
    }
    return {};
}

void dispatch_insert_batch_async_or_sync(
    const std::shared_ptr<SharedDatabaseState>& state,
    const std::shared_ptr<runtime::WorkerPool>& worker_pool,
    SharedDatabaseState::PendingInsertBatch&& batch) {
    if (!state || batch.empty()) return;

    if (worker_pool) {
        auto batch_ptr = std::make_shared<SharedDatabaseState::PendingInsertBatch>(std::move(batch));
        state->pending_write_batches.fetch_add(1, std::memory_order_acq_rel);
        const bool submitted = worker_pool->try_submit(runtime::QueryTask(
            runtime::QueryID{0},
            nullptr,
            [state, batch_ptr](runtime::QueryTask&) {
                auto res = apply_insert_batch_sync(*state, *batch_ptr);
                if (!res) {
                    state->latch_write_error(res.error());
                }
                if (state->pending_write_batches.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    std::lock_guard<std::mutex> lk(state->pending_write_mutex);
                    state->pending_write_cv.notify_all();
                }
            }));
        if (submitted) {
            return;
        }
        // Pool saturated or shutting down: seamless synchronous fallback.
        if (state->pending_write_batches.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            std::lock_guard<std::mutex> lk(state->pending_write_mutex);
            state->pending_write_cv.notify_all();
        }
        auto res = apply_insert_batch_sync(*state, *batch_ptr);
        if (!res) state->latch_write_error(res.error());
        return;
    }

    auto res = apply_insert_batch_sync(*state, batch);
    if (!res) state->latch_write_error(res.error());
}

nemo::Result<void> flush_connection_pending_writes(ConnectionImpl* impl) {
    if (!impl || !impl->shared_state || !impl->write_slot) return {};
    SharedDatabaseState::PendingInsertBatch batch;
    {
        std::lock_guard<std::mutex> lk(impl->write_slot->mutex);
        if (impl->write_slot->batch.empty()) return {};
        batch = std::move(impl->write_slot->batch);
        impl->write_slot->batch.clear();
    }
    auto res = apply_insert_batch_sync(*impl->shared_state, batch);
    if (!res) impl->shared_state->latch_write_error(res.error());
    return res;
}

nemo::Result<void> drain_all_pending_writes(SharedDatabaseState& state) {
    if (!state.has_pending_async_writes.load(std::memory_order_acquire) &&
        state.pending_write_batches.load(std::memory_order_acquire) == 0) {
        const Status err = state.take_latched_write_error();
        if (err != Status::OK) return err;
        return {};
    }

    std::vector<std::shared_ptr<SharedDatabaseState::DynamicWriteSlot>> slots_copy;
    {
        std::lock_guard<std::mutex> lk(state.write_slots_mutex);
        slots_copy = state.write_slots;
    }

    Status first_err = Status::OK;
    for (const auto& slot : slots_copy) {
        SharedDatabaseState::PendingInsertBatch batch;
        {
            std::lock_guard<std::mutex> lk(slot->mutex);
            if (slot->batch.empty()) continue;
            batch = std::move(slot->batch);
            slot->batch.clear();
        }
        auto res = apply_insert_batch_sync(state, batch);
        if (!res && first_err == Status::OK) first_err = res.error();
    }

    {
        std::unique_lock<std::mutex> lk(state.pending_write_mutex);
        state.pending_write_cv.wait(lk, [&] {
            return state.pending_write_batches.load(std::memory_order_acquire) == 0;
        });
        // Double-check no slot collected a new row before clearing flag.
        bool any_remaining = false;
        {
            std::lock_guard<std::mutex> slk(state.write_slots_mutex);
            for (const auto& slot : state.write_slots) {
                std::lock_guard<std::mutex> blk(slot->mutex);
                if (!slot->batch.empty()) {
                    any_remaining = true;
                    break;
                }
            }
        }
        if (!any_remaining) {
            state.has_pending_async_writes.store(false, std::memory_order_release);
        }
    }

    const Status latched = state.take_latched_write_error();
    if (first_err != Status::OK) return first_err;
    if (latched != Status::OK) return latched;
    return {};
}

nemo::Result<Connection> create_connection(
    std::shared_ptr<runtime::ConnectionLease> lease,
    std::shared_ptr<runtime::WorkerPool> pool,
    std::shared_ptr<SharedDatabaseState> shared_state
) {
    auto impl = std::make_unique<ConnectionImpl>();
    impl->lease = std::move(lease);
    impl->worker_pool = std::move(pool);
    if (shared_state) {
        impl->shared_state = std::move(shared_state);
    } else {
        impl->shared_state = std::make_shared<SharedDatabaseState>();
    }
    impl->write_slot = std::make_shared<SharedDatabaseState::DynamicWriteSlot>();
    impl->shared_state->register_write_slot(impl->write_slot);
    return Connection(std::move(impl));
}

Connection::Connection(std::unique_ptr<ConnectionImpl> impl) : m_impl(std::move(impl)) {}
Connection::~Connection() { close(); }
Connection::Connection(Connection&&) noexcept = default;
Connection& Connection::operator=(Connection&&) noexcept = default;

nemo::Result<Result> Connection::execute(std::string_view sql) {
    return execute(sql, std::span<const types::Value>{});
}

std::shared_ptr<const ConnectionImpl::CompiledInsertPlan> compile_insert_plan_for_stmt(
    Connection* connection, std::string_view sql, std::size_t arity) {
    if (!connection || arity == 0) return nullptr;
    return get_or_compile_insert_plan(connection->get_impl(), sql, arity);
}

nemo::Result<Result> execute_compiled_insert_plan(
    Connection* connection,
    const ConnectionImpl::CompiledInsertPlan& plan,
    std::span<const types::Value> parameters) {
    auto* impl = connection->get_impl();
    if (!impl || !impl->shared_state || !plan.table) {
        return create_result(0, false);
    }

    const bool autocommit_enabled = !impl->lease ||
        impl->lease->get()->session().autocommit;
    const bool has_wal = (impl->shared_state->wal_manager != nullptr);
    const bool inline_autocommit =
        autocommit_enabled && !impl->in_transaction && has_wal &&
        !impl->shared_state->metadata_dirty.load(std::memory_order_acquire);

    const bool need_staged_implicit =
        autocommit_enabled && !impl->in_transaction && has_wal && !inline_autocommit;
    if (!inline_autocommit &&
        (impl->shared_state->has_pending_async_writes.load(std::memory_order_acquire) ||
         impl->shared_state->pending_write_batches.load(std::memory_order_acquire) != 0)) {
        auto drain_res = drain_all_pending_writes(*impl->shared_state);
        if (!drain_res) return drain_res.error();
    }
    std::optional<Transaction> implicit_txn;
    if (need_staged_implicit) {
        auto begin_res = connection->begin();
        if (!begin_res) return begin_res.error();
        implicit_txn = std::move(begin_res.value());
    }

    const auto& tbl = plan.table;
    tbl->ensure_layout();
    auto& row = impl->scratch_row;
    row.clear();
    if (plan.has_col_list) {
        row.assign(tbl->columns.size(), types::Value());
        for (std::size_t ci = 0; ci < plan.param_col_indices.size() && ci < parameters.size(); ++ci) {
            const std::size_t cidx = plan.param_col_indices[ci];
            if (cidx != static_cast<std::size_t>(-1) && cidx < row.size()) {
                row[cidx] = parameters[ci];
            }
        }
    } else {
        row.assign(parameters.begin(), parameters.end());
        if (plan.auto_prepend_id) {
            row.insert(row.begin(), types::Value());
        }
        if (row.size() < tbl->columns.size()) {
            row.resize(tbl->columns.size());
        }
    }

    if (plan.auto_seq && tbl->autoincrement_col_idx < row.size()) {
        if (row[tbl->autoincrement_col_idx].is_null()) {
            row[tbl->autoincrement_col_idx] = types::Value(plan.auto_seq->nextval());
        } else {
            const std::int64_t explicit_id =
                query_engine::value_as_int64(row[tbl->autoincrement_col_idx]);
            if (explicit_id > 0) plan.auto_seq->advance_at_least(explicit_id);
        }
    }

    const auto& col_types = tbl->cached_col_types;
    const auto& layout = *tbl->cached_layout;
    for (std::size_t ci = 0; ci < col_types.size(); ++ci) {
        const auto target_t = col_types[ci];
        if (row[ci].is_null()) {
            row[ci] = types::Value(target_t);
        } else if (row[ci].type() != target_t) {
            auto cast = types::TypeCast::cast(row[ci], target_t);
            if (!cast) {
                if (implicit_txn) (void)implicit_txn->rollback();
                return nemo::Status::InvalidArgument;
            }
            row[ci] = std::move(*cast);
        }
    }

    auto& encoded_buf = impl->scratch_encoded_row;
    encoded_buf.clear();
    try {
        storage::RecordSerializer::serialize_fields_into(row, layout, encoded_buf);
    } catch (const std::exception& error) {
        NEMO_LOG_ERROR("Storage", error.what());
        if (implicit_txn) (void)implicit_txn->rollback();
        return nemo::Status::InvalidArgument;
    }

    if (inline_autocommit) {
        // Check any latched error from a prior async worker write batch.
        const Status prior_err = impl->shared_state->take_latched_write_error();
        if (prior_err != Status::OK) return prior_err;

        const bool use_dynamic_async =
            impl->shared_state->buffer_pool != nullptr &&
            impl->shared_state->wal_manager->get_durability_mode() != wal::DurabilityMode::Full &&
            impl->worker_pool != nullptr &&
            impl->write_slot != nullptr;

        if (use_dynamic_async) {
            const transaction::TransactionID txn_id = impl->shared_state->alloc_txn_id();
            const std::uint64_t tbl_ver = tbl->schema_version.load(std::memory_order_acquire);
            const bool need_row =
                (!tbl->paged_only && tbl->total_rows < TableData::ROW_CACHE_CAP) ||
                !impl->shared_state->indexes.empty();

            SharedDatabaseState::PendingInsertBatch to_dispatch;
            SharedDatabaseState::PendingInsertBatch switched_table;
            {
                std::lock_guard<std::mutex> lk(impl->write_slot->mutex);
                auto& b = impl->write_slot->batch;
                if (!b.empty() &&
                    (b.table.get() != tbl.get() || b.schema_version != tbl_ver)) {
                    switched_table = std::move(b);
                    b.clear();
                }
                if (b.empty()) {
                    b.table = tbl;
                    b.table_lower = plan.table_lower;
                    b.schema_version = tbl_ver;
                    b.packed_bytes.reserve(8192);
                    b.slices.reserve(DYNAMIC_WRITE_BATCH_SIZE);
                    b.txn_ids.reserve(DYNAMIC_WRITE_BATCH_SIZE);
                    if (need_row) b.rows.reserve(DYNAMIC_WRITE_BATCH_SIZE);
                    b.need_row_objects = need_row;
                }
                const std::uint32_t off = static_cast<std::uint32_t>(b.packed_bytes.size());
                const std::uint32_t len = static_cast<std::uint32_t>(encoded_buf.size());
                b.packed_bytes.insert(b.packed_bytes.end(), encoded_buf.begin(), encoded_buf.end());
                b.slices.emplace_back(off, len);
                b.txn_ids.push_back(txn_id);
                if (b.need_row_objects || need_row) {
                    if (b.rows.size() + 1 == b.slices.size()) {
                        b.rows.push_back(std::move(row));
                    }
                    b.need_row_objects = true;
                }
                impl->shared_state->has_pending_async_writes.store(true, std::memory_order_release);

                if (b.count() >= DYNAMIC_WRITE_BATCH_SIZE ||
                    b.packed_bytes.size() >= DYNAMIC_WRITE_BATCH_MAX_BYTES) {
                    to_dispatch = std::move(b);
                    b.clear();
                }
            }

            if (!switched_table.empty()) {
                dispatch_insert_batch_async_or_sync(
                    impl->shared_state, impl->worker_pool, std::move(switched_table));
            }
            if (!to_dispatch.empty()) {
                dispatch_insert_batch_async_or_sync(
                    impl->shared_state, impl->worker_pool, std::move(to_dispatch));
            }
            return create_simple_affected_result(1);
        }

        // Fast inline single-row autocommit path (Full durability / no pool):
        // zero PendingWalMutation, zero Transaction wrapper, zero second tbl->mutex lock,
        // zero per-row heap allocation for the WAL payload.
        auto& wal_payload = impl->scratch_wal_payload;
        wal_payload.clear();
        const std::string_view tname = tbl->lower_name.empty()
            ? std::string_view(tbl->name)
            : std::string_view(tbl->lower_name);
        wal_payload.reserve(8 + tname.size() + encoded_buf.size());
        write_wal_str(wal_payload, tname);
        write_wal_bytes(wal_payload, encoded_buf);

        const transaction::TransactionID txn_id = impl->shared_state->alloc_txn_id();
        std::uint64_t committed_lsn = 0;
        {
            std::unique_lock<std::shared_mutex> write_lock(tbl->mutex);
            auto rid_res = state_storage::insert_serialized_page_row_span(
                *impl->shared_state, *tbl,
                std::span<const std::byte>(encoded_buf.data(), encoded_buf.size()));
            if (!rid_res) return rid_res.error();

            auto lsn_res = impl->shared_state->wal_append_autocommit(
                txn_id,
                std::span<const std::uint8_t>(wal_payload.data(), wal_payload.size()));
            if (!lsn_res) return lsn_res.error();
            committed_lsn = lsn_res.value();

            if (!tbl->paged_only && tbl->total_rows < TableData::ROW_CACHE_CAP) {
                const auto row_index = tbl->push_row(std::move(row), true);
                tbl->storage_record_ids[row_index] = rid_res.value();
                if (!impl->shared_state->indexes.empty()) {
                    impl->shared_state->index_on_insert(
                        plan.table_lower, row_index, tbl->sample_rows[row_index]);
                }
                tbl->transition_to_paged_only_if_needed();
            } else {
                tbl->transition_to_paged_only_if_needed();
                tbl->paged_only = true;
                const std::size_t row_index = tbl->total_rows;
                if (!impl->shared_state->indexes.empty()) {
                    impl->shared_state->index_on_insert(
                        plan.table_lower, row_index, row);
                }
                tbl->total_rows += 1;
            }
            tbl->page_cache_current = true;
        }

        // Flush outside tbl->mutex so concurrent Full-mode writers can group-commit.
        auto flush_res = impl->shared_state->wal_commit_flush(committed_lsn);
        if (!flush_res) return flush_res.error();
        return create_simple_affected_result(1);
    }

    {
        std::unique_lock<std::shared_mutex> write_lock(tbl->mutex);
        auto rid_res = state_storage::insert_serialized_page_row_span(
            *impl->shared_state, *tbl,
            std::span<const std::byte>(encoded_buf.data(), encoded_buf.size()));
        if (!rid_res) {
            if (implicit_txn) (void)implicit_txn->rollback();
            return rid_res.error();
        }
        if (impl->explicit_transaction) {
            impl->txn_cached_append_table = tbl.get();
            impl->txn_cached_append_page_id = tbl->storage_tail_page;
        }
        if (impl->in_transaction) {
            impl->track_pending_table(tbl, tbl->total_rows);
        }
        stage_wal_insert(impl, *tbl, encoded_buf);
        if (!tbl->paged_only && tbl->total_rows < TableData::ROW_CACHE_CAP) {
            const auto row_index = tbl->push_row(
                std::move(row), !impl->in_transaction);
            tbl->storage_record_ids[row_index] = rid_res.value();
            if (!impl->shared_state->indexes.empty()) {
                impl->shared_state->index_on_insert(
                    plan.table_lower, row_index, tbl->sample_rows[row_index]);
            }
            tbl->transition_to_paged_only_if_needed();
        } else {
            tbl->transition_to_paged_only_if_needed();
            tbl->paged_only = true;
            const std::size_t row_index = tbl->total_rows;
            if (!impl->shared_state->indexes.empty()) {
                impl->shared_state->index_on_insert(
                    plan.table_lower, row_index, row);
            }
            tbl->total_rows += 1;
        }
        tbl->page_cache_current = true;
    }

    if (implicit_txn) {
        auto commit_res = implicit_txn->commit();
        if (!commit_res) return commit_res.error();
    }
    return create_simple_affected_result(1);
}

nemo::Result<Result> Connection::execute(std::string_view sql, std::span<const types::Value> parameters) {
    if (!m_impl || !m_impl->shared_state) {
        return create_result(0, false);
    }

    size_t lead = 0;
    while (lead < sql.size() && std::isspace(static_cast<unsigned char>(sql[lead]))) ++lead;
    const char lead_c = (lead < sql.size())
        ? static_cast<char>(std::tolower(static_cast<unsigned char>(sql[lead])))
        : '\0';
    const bool autocommit_enabled = !m_impl->lease ||
        m_impl->lease->get()->session().autocommit;

    // Fast compiled parameterized INSERT path: skips to_lower(sql) and SQL scanning
    if (lead_c == 'i' && !parameters.empty()) {
        if (auto plan = get_or_compile_insert_plan(m_impl.get(), sql, parameters.size())) {
            return execute_compiled_insert_plan(this, *plan, parameters);
        }
    }

    // Guarantee read-your-own-writes across all connections before any other statement.
    if (m_impl->shared_state->has_pending_async_writes.load(std::memory_order_acquire) ||
        m_impl->shared_state->pending_write_batches.load(std::memory_order_acquire) != 0) {
        auto drain_res = drain_all_pending_writes(*m_impl->shared_state);
        if (!drain_res) return drain_res.error();
    }

    // Check simple non-parameterized INSERT fast-check before calling to_lower(sql)
    const bool simple_insert_candidate = (lead_c == 'i') &&
        (ifind(sql, "select ") == std::string_view::npos) &&
        (ifind(sql, "on conflict") == std::string_view::npos);

    std::string lowered_sql;
    bool mutating_statement = simple_insert_candidate;
    if (!simple_insert_candidate) {
        lowered_sql = query_engine::to_lower(sql);
        const bool reads_rows =
            lowered_sql.find("select") != std::string::npos ||
            lowered_sql.find("update ") != std::string::npos ||
            lowered_sql.find("delete ") != std::string::npos ||
            lowered_sql.find("on conflict") != std::string::npos;
        if (reads_rows && !m_impl->in_transaction &&
            m_impl->shared_state->buffer_pool != nullptr) {
            const auto trimmed_sql = query_engine::trim(lowered_sql);
            query_engine::WherePredicate point_predicate;
            if (trimmed_sql.starts_with("select * from ") &&
                query_engine::parse_simple_where(trimmed_sql, point_predicate) &&
                point_predicate.op == "=" &&
                query_engine::to_lower(point_predicate.column) == "id") {
                std::int64_t expected_id = 0;
                const auto [end, error] = std::from_chars(
                    point_predicate.value.data(),
                    point_predicate.value.data() + point_predicate.value.size(),
                    expected_id);
                if (error == std::errc{} &&
                    end == point_predicate.value.data() + point_predicate.value.size() &&
                    expected_id > 0) {
                    const auto table_name = query_engine::to_lower(extract_table_name(trimmed_sql));
                    std::shared_ptr<TableData> table;
                    {
                        std::shared_lock db_lock(m_impl->shared_state->db_mutex);
                        const auto found = m_impl->shared_state->tables.find(table_name);
                        if (found != m_impl->shared_state->tables.end()) table = found->second;
                    }
                    if (table) {
                        auto row = state_storage::read_page_row(
                            *m_impl->shared_state, *table,
                            static_cast<std::size_t>(expected_id - 1), expected_id);
                        if (!row) return row.error();
                        if (row.value()) {
                            std::shared_lock table_lock(table->mutex);
                            return create_result(
                                0, true, table->columns,
                                {std::move(*row.value())}, 1, true);
                        }
                    }
                }
            }

            std::vector<std::shared_ptr<TableData>> referenced_tables;
            {
                std::shared_lock db_lock(m_impl->shared_state->db_mutex);
                referenced_tables.reserve(m_impl->shared_state->tables.size());
                for (const auto& [_, table] : m_impl->shared_state->tables) {
                    if (!table->page_cache_current && !table->paged_only &&
                        query_mentions_table(lowered_sql, table->name)) {
                        referenced_tables.push_back(table);
                    }
                }
            }
            for (const auto& table : referenced_tables) {
                auto refresh_result = state_storage::refresh_table_rows(
                    *m_impl->shared_state, *table);
                if (!refresh_result) return refresh_result.error();
            }
        }

        const auto trimmed_sql = query_engine::trim(lowered_sql);
        const auto starts_with_command = [&trimmed_sql](std::string_view command) {
            return trimmed_sql.starts_with(command) &&
                (trimmed_sql.size() == command.size() ||
                 std::isspace(static_cast<unsigned char>(trimmed_sql[command.size()])));
        };
        mutating_statement =
            starts_with_command("insert") ||
            starts_with_command("update") ||
            starts_with_command("delete") ||
            starts_with_command("create") ||
            starts_with_command("alter") ||
            starts_with_command("drop") ||
            starts_with_command("truncate");
    }

    std::optional<Transaction> implicit_transaction;
    if (mutating_statement && autocommit_enabled && !m_impl->in_transaction &&
        m_impl->shared_state->wal_manager) {
        auto begin_res = begin_transaction_state(false);
        if (!begin_res) return begin_res.error();
        implicit_transaction = Transaction(this);
    }

    auto result = execute_impl(sql, parameters);
    if (!result) {
        if (implicit_transaction) {
            auto rollback_result = implicit_transaction->rollback();
            if (!rollback_result) return rollback_result.error();
        }
        return result;
    }
    if (!result.value().get_impl()) {
        if (implicit_transaction) {
            auto commit_result = implicit_transaction->commit();
            if (!commit_result) return commit_result.error();
        }
        return result;
    }

    auto* result_impl = result.value().get_impl();
    if (result_impl->table_ref || result_impl->is_join) {
        std::shared_lock<std::shared_mutex> table_lock1;
        std::shared_lock<std::shared_mutex> table_lock2;
        if (result_impl->is_join && result_impl->join_tbl1 &&
            result_impl->join_tbl2) {
            if (result_impl->join_tbl1 == result_impl->join_tbl2) {
                table_lock1 = std::shared_lock(
                    result_impl->join_tbl1->mutex);
            } else {
                table_lock1 = std::shared_lock(
                    result_impl->join_tbl1->mutex, std::defer_lock);
                table_lock2 = std::shared_lock(
                    result_impl->join_tbl2->mutex, std::defer_lock);
                std::lock(table_lock1, table_lock2);
            }
        } else if (result_impl->table_ref) {
            table_lock1 = std::shared_lock(result_impl->table_ref->mutex);
        }
        std::vector<std::vector<types::Value>> rows;
        if (result_impl->table_ref && result_impl->table_ref->paged_only) {
            if (result_impl->single_row_idx != static_cast<std::size_t>(-1)) {
                auto r = state_storage::fetch_paged_row(
                    *m_impl->shared_state, *result_impl->table_ref, result_impl->single_row_idx);
                if (r && r.value()) rows.push_back(std::move(*r.value()));
            } else if (result_impl->is_slice) {
                rows.reserve(result_impl->total_rows);
                const std::size_t s_start = result_impl->slice_start;
                const std::size_t s_end = s_start + result_impl->total_rows;
                (void)state_storage::scan_paged_rows(
                    *m_impl->shared_state, *result_impl->table_ref, s_end,
                    [&](std::size_t ri, const std::vector<types::Value>& row) {
                        if (ri >= s_start && ri < s_end) rows.push_back(row);
                        return ri + 1 < s_end;
                    });
            }
        } else {
            rows.reserve(result_impl->total_rows);
            while (result_impl->current_row < result_impl->total_rows) {
                auto row = result_impl->create_next_row();
                if (!row) break;
                std::vector<types::Value> values;
                values.reserve(row->size());
                for (std::size_t column = 0; column < row->size(); ++column) {
                    values.push_back(row->get(column));
                }
                rows.push_back(std::move(values));
            }
        }
        result_impl->rows = std::move(rows);
        result_impl->table_ref.reset();
        result_impl->join_tbl1.reset();
        result_impl->join_tbl2.reset();
        result_impl->is_join = false;
        result_impl->is_slice = false;
        result_impl->is_two_slice = false;
        result_impl->single_row_idx = static_cast<std::size_t>(-1);
        result_impl->total_rows = result_impl->rows.size();
        result_impl->current_row = 0;
        result_impl->is_exact = true;
    }
    if (implicit_transaction) {
        auto commit_result = implicit_transaction->commit();
        if (!commit_result) return commit_result.error();
    }
    return result;
}

nemo::Result<std::size_t> Connection::execute_batch(
    std::string_view sql,
    std::span<const types::Value> flat_values,
    std::size_t row_count,
    std::size_t arity) {
    if (!m_impl || !m_impl->shared_state || row_count == 0) {
        return std::size_t{0};
    }
    std::vector<types::Value> mutable_copy(flat_values.begin(), flat_values.end());
    return execute_batch(
        sql, std::span<types::Value>(mutable_copy.data(), mutable_copy.size()),
        row_count, arity);
}

nemo::Result<std::size_t> Connection::execute_batch(
    std::string_view sql,
    std::span<types::Value> flat_values,
    std::size_t row_count,
    std::size_t arity) {
    if (!m_impl || !m_impl->shared_state || row_count == 0) {
        return std::size_t{0};
    }

    if (m_impl->shared_state->has_pending_async_writes.load(std::memory_order_acquire) ||
        m_impl->shared_state->pending_write_batches.load(std::memory_order_acquire) != 0) {
        auto drain_res = drain_all_pending_writes(*m_impl->shared_state);
        if (!drain_res) return drain_res.error();
    }

    const auto plan = get_or_compile_insert_plan(m_impl.get(), sql, arity);
    if (!plan) {
        // Fallback: execute row-by-row when statement is not a plain INSERT ... VALUES
        const bool autocommit_enabled = !m_impl->lease ||
            m_impl->lease->get()->session().autocommit;
        const bool need_implicit = autocommit_enabled && !m_impl->in_transaction &&
            m_impl->shared_state->wal_manager != nullptr;
        std::optional<Transaction> implicit_txn;
        if (need_implicit) {
            auto begin_res = begin_transaction_state(false);
            if (!begin_res) return begin_res.error();
            implicit_txn = Transaction(this);
        }
        for (std::size_t r = 0; r < row_count; ++r) {
            auto res = execute(sql, flat_values.subspan(r * arity, arity));
            if (!res) {
                if (implicit_txn) (void)implicit_txn->rollback();
                return res.error();
            }
        }
        if (implicit_txn) {
            auto c_res = implicit_txn->commit();
            if (!c_res) return c_res.error();
        }
        return row_count;
    }

    const bool autocommit_enabled = !m_impl->lease ||
        m_impl->lease->get()->session().autocommit;
    const bool need_implicit = autocommit_enabled && !m_impl->in_transaction &&
        m_impl->shared_state->wal_manager != nullptr;
    std::optional<Transaction> implicit_txn;
    if (need_implicit) {
        auto begin_res = begin_transaction_state(false);
        if (!begin_res) return begin_res.error();
        implicit_txn = Transaction(this);
    }

    const auto& tbl = plan->table;
    tbl->ensure_layout();
    const std::size_t n_cols = tbl->columns.size();
    const auto& col_types = tbl->cached_col_types;
    const auto& layout = *tbl->cached_layout;
    const std::size_t auto_idx = tbl->autoincrement_col_idx;
    const auto& auto_seq = plan->auto_seq;

    constexpr std::size_t CHUNK_ROWS = 16384;
    std::vector<types::Value> scratch_row(n_cols);
    std::vector<std::byte> packed_buf;
    packed_buf.reserve(std::min(row_count, CHUNK_ROWS) * 48);
    std::vector<std::pair<std::uint32_t, std::uint32_t>> row_slices;
    row_slices.reserve(std::min(row_count, CHUNK_ROWS));
    std::vector<storage::RecordID> rids_chunk;

    const bool keep_row_cache = !tbl->paged_only && (tbl->total_rows + row_count <= TableData::ROW_CACHE_CAP);
    std::vector<std::vector<types::Value>> raw_rows_chunk;
    std::size_t processed = 0;

    while (processed < row_count) {
        const std::size_t chunk_len = std::min(CHUNK_ROWS, row_count - processed);
        packed_buf.clear();
        row_slices.clear();
        if (keep_row_cache) raw_rows_chunk.resize(chunk_len);

        std::int64_t next_auto_id = 0;
        if (auto_seq && plan->auto_prepend_id) {
            next_auto_id = auto_seq->nextval_range(static_cast<std::int64_t>(chunk_len)).first;
        }

        for (std::size_t ri = 0; ri < chunk_len; ++ri) {
            types::Value* src = flat_values.data() + (processed + ri) * arity;
            std::fill(scratch_row.begin(), scratch_row.end(), types::Value());

            if (plan->has_col_list) {
                for (std::size_t ci = 0; ci < plan->param_col_indices.size() && ci < arity; ++ci) {
                    const std::size_t col_idx = plan->param_col_indices[ci];
                    if (col_idx != static_cast<std::size_t>(-1) && col_idx < n_cols) {
                        scratch_row[col_idx] = std::move(src[ci]);
                    }
                }
            } else if (plan->auto_prepend_id) {
                scratch_row[0] = types::Value(next_auto_id + static_cast<std::int64_t>(ri));
                for (std::size_t ci = 0; ci < arity && (ci + 1) < n_cols; ++ci) {
                    scratch_row[ci + 1] = std::move(src[ci]);
                }
            } else {
                for (std::size_t ci = 0; ci < arity && ci < n_cols; ++ci) {
                    scratch_row[ci] = std::move(src[ci]);
                }
            }

            if (auto_seq && !plan->auto_prepend_id && auto_idx < n_cols) {
                if (scratch_row[auto_idx].is_null()) {
                    scratch_row[auto_idx] = types::Value(auto_seq->nextval());
                } else {
                    const std::int64_t eid = query_engine::value_as_int64(scratch_row[auto_idx]);
                    if (eid > 0) auto_seq->advance_at_least(eid);
                }
            }

            for (std::size_t ci = 0; ci < n_cols; ++ci) {
                const auto target_t = col_types[ci];
                if (scratch_row[ci].is_null()) {
                    scratch_row[ci] = types::Value(target_t);
                } else if (scratch_row[ci].type() != target_t) {
                    if (target_t == types::TypeID::SmallInt &&
                        (scratch_row[ci].type() == types::TypeID::BigInt ||
                         scratch_row[ci].type() == types::TypeID::Integer)) {
                        const std::int64_t num = scratch_row[ci].type() == types::TypeID::BigInt
                            ? scratch_row[ci].get<std::int64_t>()
                            : static_cast<std::int64_t>(scratch_row[ci].get<std::int32_t>());
                        scratch_row[ci] = types::Value(static_cast<std::int16_t>(num));
                    } else {
                        auto cast = types::TypeCast::cast(scratch_row[ci], target_t);
                        if (!cast) {
                            if (implicit_txn) (void)implicit_txn->rollback();
                            return nemo::Status::InvalidArgument;
                        }
                        scratch_row[ci] = std::move(*cast);
                    }
                }
            }

            row_slices.push_back(
                storage::RecordSerializer::append_fields_into(
                    scratch_row, layout, packed_buf));

            if (keep_row_cache) {
                raw_rows_chunk[ri] = std::move(scratch_row);
                scratch_row.resize(n_cols);
            }
        }

        const bool will_be_paged_only = tbl->paged_only || (tbl->total_rows + chunk_len > TableData::ROW_CACHE_CAP);
        std::vector<PageID> full_pages_written;
        {
            std::unique_lock<std::shared_mutex> write_lock(tbl->mutex);
            if (m_impl->in_transaction) {
                m_impl->track_pending_table(tbl, tbl->total_rows);
            }
            const bool use_page_wal = will_be_paged_only && m_impl->shared_state->wal_manager != nullptr;
            auto batch_res = state_storage::insert_serialized_page_batch_packed(
                *m_impl->shared_state, *tbl, packed_buf, row_slices, rids_chunk,
                use_page_wal ? &full_pages_written : nullptr);
            if (!batch_res) {
                if (implicit_txn) (void)implicit_txn->rollback();
                return batch_res.error();
            }

            if (keep_row_cache && !tbl->paged_only &&
                (tbl->total_rows + chunk_len <= TableData::ROW_CACHE_CAP)) {
                const std::size_t base_idx = tbl->sample_rows.size();
                tbl->sample_rows.reserve(base_idx + chunk_len);
                tbl->row_flags.reserve(base_idx + chunk_len);
                tbl->storage_record_ids.reserve(base_idx + chunk_len);
                const uint8_t flag = m_impl->in_transaction ? 0x00 : 0x01;
                const bool has_indexes = !m_impl->shared_state->indexes.empty();
                for (std::size_t ri = 0; ri < chunk_len; ++ri) {
                    tbl->sample_rows.push_back(std::move(raw_rows_chunk[ri]));
                    tbl->row_flags.push_back(flag);
                    tbl->storage_record_ids.push_back(rids_chunk[ri]);
                }
                tbl->total_rows = tbl->sample_rows.size();
                if (has_indexes) {
                    m_impl->shared_state->index_on_insert_batch(
                        plan->table_lower, *tbl, base_idx, chunk_len);
                }
            } else {
                tbl->transition_to_paged_only_if_needed();
                tbl->paged_only = true;
                std::vector<std::vector<types::Value>>().swap(tbl->sample_rows);
                std::vector<uint8_t>().swap(tbl->row_flags);
                std::vector<storage::RecordID>().swap(tbl->storage_record_ids);
                tbl->total_rows += chunk_len;
                tbl->data_version.fetch_add(1, std::memory_order_release);
            }
            tbl->page_cache_current = true;
        }

        // Log batch to WAL: use full TablePageImage records for newly allocated pages
        // when in paged_only mode, and InsertBatch for any rows written to a pre-existing tail page.
        if (m_impl->shared_state->wal_manager) {
            if (!full_pages_written.empty()) {
                std::unordered_set<std::uint64_t> full_set;
                full_set.reserve(full_pages_written.size() * 2);
                for (const PageID pid : full_pages_written) full_set.insert(pid.value());
                std::vector<std::pair<std::uint32_t, std::uint32_t>> tail_slices;
                for (std::size_t ri = 0; ri < chunk_len; ++ri) {
                    if (!full_set.contains(rids_chunk[ri].page_id().value())) {
                        tail_slices.push_back(row_slices[ri]);
                    }
                }
                if (!tail_slices.empty()) {
                    stage_wal_insert_batch_packed(m_impl.get(), *tbl, packed_buf, tail_slices);
                }
                stage_wal_table_page_images(m_impl.get(), *tbl, full_pages_written);
            } else {
                stage_wal_insert_batch_packed(m_impl.get(), *tbl, packed_buf, row_slices);
            }
            if (!m_impl->explicit_transaction) {
                if (m_impl->txn_begin_deferred) {
                    wal::LogRecord begin_rec(
                        m_impl->transaction_id, wal::LogRecordType::TxnBegin,
                        wal::LSN::invalid());
                    auto bp = m_impl->shared_state->wal_append(begin_rec);
                    if (!bp) {
                        if (implicit_txn) (void)implicit_txn->rollback();
                        return bp.error();
                    }
                    m_impl->transaction_last_lsn = bp.value();
                    m_impl->txn_begin_deferred = false;
                }
                for (auto& mut : m_impl->pending_wal_mutations) {
                    wal::LogRecord rec(
                        m_impl->transaction_id, mut.type,
                        wal::LSN(m_impl->transaction_last_lsn),
                        std::move(mut.payload));
                    auto ap = m_impl->shared_state->wal_append(rec);
                    if (!ap) {
                        if (implicit_txn) (void)implicit_txn->rollback();
                        return ap.error();
                    }
                    m_impl->transaction_last_lsn = ap.value();
                }
                m_impl->pending_wal_mutations.clear();
            }
        }

        processed += chunk_len;
    }

    if (implicit_txn) {
        auto c_res = implicit_txn->commit();
        if (!c_res) return c_res.error();
    }
    return row_count;
}

nemo::Result<std::size_t> Connection::execute_batch(
    std::string_view sql,
    std::span<const std::vector<types::Value>> rows) {
    if (rows.empty()) return std::size_t{0};
    const std::size_t arity = rows[0].size();
    bool uniform = arity > 0;
    for (const auto& r : rows) {
        if (r.size() != arity) { uniform = false; break; }
    }
    if (uniform) {
        std::vector<types::Value> flat;
        flat.reserve(rows.size() * arity);
        for (const auto& r : rows) {
            flat.insert(flat.end(), r.begin(), r.end());
        }
        return execute_batch(sql, std::span<types::Value>(flat.data(), flat.size()), rows.size(), arity);
    }
    for (const auto& r : rows) {
        auto res = execute(sql, r);
        if (!res) return res.error();
    }
    return rows.size();
}

nemo::Result<Result> Connection::execute_impl(std::string_view sql, std::span<const types::Value> parameters) {
    size_t i = 0;
    while (i < sql.size() && std::isspace(static_cast<unsigned char>(sql[i]))) i++;
    char first_c = (i < sql.size()) ? static_cast<char>(std::tolower(static_cast<unsigned char>(sql[i]))) : '\0';

    if (!m_impl || !m_impl->shared_state) {
        return create_result(0, false);
    }

    auto push_sql_row = [&](const std::shared_ptr<TableData>& table,
                            std::vector<types::Value> row)
        -> nemo::Result<std::size_t> {
        for (std::size_t column_index = 0;
             column_index < row.size() && column_index < table->columns.size();
             ++column_index) {
            if (static_cast<types::TypeID>(table->columns[column_index].type) ==
                types::TypeID::SmallInt &&
                !row[column_index].is_null()) {
                std::int64_t numeric = 0;
                if (row[column_index].type() == types::TypeID::BigInt) {
                    numeric = row[column_index].get<std::int64_t>();
                } else if (row[column_index].type() == types::TypeID::Integer) {
                    numeric = row[column_index].get<std::int32_t>();
                } else if (row[column_index].type() == types::TypeID::SmallInt) {
                    continue;
                } else {
                    continue;
                }
                if (numeric >= std::numeric_limits<std::int16_t>::min() &&
                    numeric <= std::numeric_limits<std::int16_t>::max()) {
                    row[column_index] =
                        types::Value(static_cast<std::int16_t>(numeric));
                }
            }
        }
        if (m_impl->in_transaction) {
            m_impl->track_pending_table(table, table->total_rows);
        }

        // Enforce CHECK constraints before writing to pages
        for (const auto& cc : table->check_constraints) {
            if (cc.col_idx >= row.size() || row[cc.col_idx].is_null()) continue;
            const auto& v = row[cc.col_idx];
            bool ok = true;
            if (cc.is_numeric) {
                double dv = query_engine::value_as_double(v);
                if (cc.op == "=") ok = (dv == cc.num_value);
                else if (cc.op == "!=") ok = (dv != cc.num_value);
                else if (cc.op == "<") ok = (dv < cc.num_value);
                else if (cc.op == "<=") ok = (dv <= cc.num_value);
                else if (cc.op == ">") ok = (dv > cc.num_value);
                else if (cc.op == ">=") ok = (dv >= cc.num_value);
            } else {
                std::string sv = v.to_string();
                if (cc.op == "=") ok = (sv == cc.str_value);
                else if (cc.op == "!=") ok = (sv != cc.str_value);
                else if (cc.op == "<") ok = (sv < cc.str_value);
                else if (cc.op == "<=") ok = (sv <= cc.str_value);
                else if (cc.op == ">") ok = (sv > cc.str_value);
                else if (cc.op == ">=") ok = (sv >= cc.str_value);
            }
            if (!ok) {
                NEMO_LOG_ERROR("Constraint", "CHECK constraint violation on table " + table->name);
                return nemo::Status::InvalidArgument;
            }
        }

        // Enforce inline UNIQUE / PRIMARY KEY constraints and unique secondary indexes
        if (!table->unique_col_indices.empty() && !table->paged_only) {
            for (std::size_t uci : table->unique_col_indices) {
                if (uci >= row.size() || row[uci].is_null()) continue;
                const auto& candidate = row[uci];
                for (std::size_t ri = 0; ri < table->sample_rows.size(); ++ri) {
                    if (!table->is_row_visible(ri)) continue;
                    const auto& existing = table->sample_rows[ri];
                    if (uci < existing.size() && !existing[uci].is_null() &&
                        existing[uci] == candidate) {
                        NEMO_LOG_ERROR("Constraint", "UNIQUE constraint violation on table " + table->name);
                        return nemo::Status::AlreadyExists;
                    }
                }
            }
        }
        if (!m_impl->shared_state->indexes.empty()) {
            const std::string tbl_low_chk = !table->lower_name.empty()
                ? table->lower_name
                : query_engine::to_lower(table->name);
            for (const auto& [_, idx_ptr] : m_impl->shared_state->indexes) {
                if (!idx_ptr || !idx_ptr->is_unique || idx_ptr->table_name != tbl_low_chk) continue;
                if (idx_ptr->col_idx >= row.size() || row[idx_ptr->col_idx].is_null()) continue;
                auto existing = idx_ptr->lookup(row[idx_ptr->col_idx]);
                for (std::size_t ri : existing) {
                    if (table->paged_only || (ri < table->sample_rows.size() && table->is_row_visible(ri))) {
                        NEMO_LOG_ERROR("Constraint", "UNIQUE index violation: " + idx_ptr->index_name);
                        return nemo::Status::AlreadyExists;
                    }
                }
            }
        }

        table->ensure_layout();
        auto encoded_res = state_storage::serialize_table_row_fast(*table, row);
        if (!encoded_res) return encoded_res.error();
        auto stored = state_storage::insert_serialized_page_row(
            *m_impl->shared_state, *table, encoded_res.value());
        if (!stored) return stored.error();
        const storage::RecordID record_id = stored.value();
        stage_wal_insert(m_impl.get(), *table, encoded_res.value());

        const std::size_t row_index = table->total_rows;
        const bool has_indexes = !m_impl->shared_state->indexes.empty();

        if (!table->paged_only && table->total_rows < TableData::ROW_CACHE_CAP) {
            const auto pushed_idx = table->push_row(
                std::move(row), !m_impl->in_transaction);
            table->storage_record_ids[pushed_idx] = record_id;
            if (has_indexes) {
                const std::string tbl_low = !table->lower_name.empty()
                    ? table->lower_name
                    : query_engine::to_lower(table->name);
                m_impl->shared_state->index_on_insert(
                    tbl_low, pushed_idx, table->sample_rows[pushed_idx]);
            }
            table->transition_to_paged_only_if_needed();
        } else {
            table->transition_to_paged_only_if_needed();
            table->paged_only = true;
            if (has_indexes) {
                const std::string tbl_low = !table->lower_name.empty()
                    ? table->lower_name
                    : query_engine::to_lower(table->name);
                m_impl->shared_state->index_on_insert(tbl_low, row_index, row);
            }
            table->total_rows += 1;
        }
        table->page_cache_current = true;
        return row_index;
    };

    if (first_c == 'i') {
        std::string_view s = sql.substr(i);

        // 1. Direct hit on cached single-insert template (takes ~20ns, 0 ifind, 0 allocations)
        if (parameters.empty() && m_impl->num_insert_templates > 0) {
            for (std::size_t ti = 0; ti < m_impl->num_insert_templates; ++ti) {
                const auto& tmpl = m_impl->cached_insert_templates[ti];
                if (!tmpl.valid || s.size() < tmpl.sql_prefix.size() + tmpl.sql_suffix.size()) continue;
                if (s.compare(0, tmpl.sql_prefix.size(), tmpl.sql_prefix) == 0) {
                    size_t p = tmpl.sql_prefix.size();
                    while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) p++;
                    bool neg = false;
                    if (p < s.size() && s[p] == '-') { neg = true; p++; }
                    size_t num_start = p;
                    std::int64_t id_val = 0;
                    while (p < s.size() && s[p] >= '0' && s[p] <= '9') {
                        id_val = id_val * 10 + (s[p] - '0');
                        p++;
                    }
                    if (p > num_start) {
                        if (neg) id_val = -id_val;
                        while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) p++;
                        if (s.size() - p == tmpl.sql_suffix.size() &&
                            s.compare(p, tmpl.sql_suffix.size(), tmpl.sql_suffix) == 0) {
                            auto tbl = tmpl.table;
                            std::unique_lock<std::shared_mutex> write_lock(tbl->mutex);
                            if (tmpl.auto_seq && id_val > 0) {
                                tmpl.auto_seq->advance_at_least(id_val);
                            }
                            std::vector<types::Value> row = tmpl.template_row;
                            row[tmpl.id_col_idx] = types::Value(id_val);
                            // auto-commit if no explicit txn, else mark pending
                            auto inserted = push_sql_row(tbl, std::move(row));
                            if (!inserted) return inserted.error();
                            return create_simple_affected_result(1);
                        }
                    }
                }
            }
        }

        // Fast linear prefix check for "insert into "
        bool is_insert_into = false;
        size_t p = 0;
        if (s.size() >= 12 &&
            (s[0] == 'i' || s[0] == 'I') &&
            (s[1] == 'n' || s[1] == 'N') &&
            (s[2] == 's' || s[2] == 'S') &&
            (s[3] == 'e' || s[3] == 'E') &&
            (s[4] == 'r' || s[4] == 'R') &&
            (s[5] == 't' || s[5] == 'T') &&
            std::isspace(static_cast<unsigned char>(s[6]))) {
            p = 7;
            while (p < s.size() && std::isspace(static_cast<unsigned char>(s[p]))) p++;
            if (p + 4 < s.size() &&
                (s[p] == 'i' || s[p] == 'I') &&
                (s[p+1] == 'n' || s[p+1] == 'N') &&
                (s[p+2] == 't' || s[p+2] == 'T') &&
                (s[p+3] == 'o' || s[p+3] == 'O') &&
                std::isspace(static_cast<unsigned char>(s[p+4]))) {
                p += 5;
                is_insert_into = true;
            }
        }

        if (is_insert_into && !has_multiple_value_rows(s)) {
            while (p < s.size() && std::isspace(static_cast<unsigned char>(s[p]))) p++;
            size_t tn_start = p;
            while (p < s.size() && (std::isalnum(static_cast<unsigned char>(s[p])) || s[p] == '_')) p++;
            size_t tn_end = p;
            if (tn_end > tn_start) {
                std::string_view tname_sv = s.substr(tn_start, tn_end - tn_start);
                while (p < s.size() && std::isspace(static_cast<unsigned char>(s[p]))) p++;
                if (p + 6 <= s.size() &&
                    (s[p] == 'v' || s[p] == 'V') &&
                    (s[p+1] == 'a' || s[p+1] == 'A') &&
                    (s[p+2] == 'l' || s[p+2] == 'L') &&
                    (s[p+3] == 'u' || s[p+3] == 'U') &&
                    (s[p+4] == 'e' || s[p+4] == 'E') &&
                    (s[p+5] == 's' || s[p+5] == 'S')) {
                    p += 6;
                    while (p < s.size() && std::isspace(static_cast<unsigned char>(s[p]))) p++;
                    if (p < s.size() && s[p] == '(') {
                        size_t start_paren = p;
                        size_t end_paren = std::string_view::npos;
                        bool in_quote = false;
                        char q_char = '\0';
                        for (size_t k = start_paren + 1; k < s.size(); ++k) {
                            char ch = s[k];
                            if (in_quote) {
                                if (ch == q_char) in_quote = false;
                            } else {
                                if (ch == '\'' || ch == '"') {
                                    in_quote = true;
                                    q_char = ch;
                                } else if (ch == ')') {
                                    end_paren = k;
                                    break;
                                }
                            }
                        }
                        if (end_paren != std::string_view::npos) {
                            size_t rest = end_paren + 1;
                            while (rest < s.size() && std::isspace(static_cast<unsigned char>(s[rest]))) rest++;
                            if (rest == s.size() || (rest + 1 == s.size() && s[rest] == ';')) {
                                std::shared_ptr<TableData> tbl;
                                if (!m_impl->cached_insert_table_name.empty() &&
                                    m_impl->cached_insert_table_name.size() == tname_sv.size() &&
                                    m_impl->cached_insert_table_name.compare(0, tname_sv.size(), tname_sv.data(), tname_sv.size()) == 0) {
                                    tbl = m_impl->cached_insert_table;
                                } else {
                                    std::string tname(tname_sv);
                                    tbl = m_impl->shared_state->get_or_create_table(tname);
                                    m_impl->cached_insert_table_name = tname;
                                    m_impl->cached_insert_table = tbl;
                                    m_impl->cached_insert_seq = nullptr;
                                }

                                if (tbl) {
                                    std::vector<types::Value> row_vals;
                                    size_t f_start = 0, f_end = 0;
                                    bool f_is_int = false;
                                    std::int64_t f_val = 0;
                                    if (!parameters.empty()) {
                                        row_vals.assign(parameters.begin(), parameters.end());
                                    } else {
                                        std::string_view inside = s.substr(start_paren + 1, end_paren - start_paren - 1);
                                        parse_simple_values_ext(inside, row_vals, f_start, f_end, f_is_int, f_val);
                                    }

                                    if (!row_vals.empty()) {
                                        std::shared_ptr<Sequence> auto_seq = nullptr;
                                        if (tbl->autoincrement_col_idx != static_cast<std::size_t>(-1) && !tbl->autoincrement_seq_name.empty()) {
                                            if (!m_impl->cached_insert_seq) {
                                                m_impl->cached_insert_seq = m_impl->shared_state->get_or_create_sequence(tbl->autoincrement_seq_name, 1, 1);
                                            }
                                            auto_seq = m_impl->cached_insert_seq;
                                        }

                                        std::unique_lock<std::shared_mutex> write_lock(tbl->mutex);

                                        if (auto_seq && tbl->autoincrement_col_idx == 0 && row_vals.size() == tbl->columns.size() - 1) {
                                            row_vals.insert(row_vals.begin(), types::Value(auto_seq->nextval()));
                                        } else if (auto_seq && tbl->autoincrement_col_idx < row_vals.size()) {
                                            std::int64_t explicit_id = query_engine::value_as_int64(row_vals[tbl->autoincrement_col_idx]);
                                            if (explicit_id > 0) {
                                                auto_seq->advance_at_least(explicit_id);
                                            }
                                        }

                                        if (row_vals.size() < tbl->columns.size()) {
                                            row_vals.resize(tbl->columns.size());
                                        }

                                        // If this statement provided the ID as first column and is a valid template candidate, cache it
                                        if (parameters.empty() && f_is_int && row_vals.size() == tbl->columns.size()) {
                                            size_t abs_first_start = (start_paren + 1) + f_start;
                                            size_t abs_first_end = (start_paren + 1) + f_end;
                                            ConnectionImpl::InsertTemplate new_tmpl;
                                            new_tmpl.sql_prefix = std::string(s.substr(0, abs_first_start));
                                            new_tmpl.sql_suffix = std::string(s.substr(abs_first_end));
                                            new_tmpl.table = tbl;
                                            new_tmpl.auto_seq = auto_seq;
                                            new_tmpl.template_row = row_vals;
                                            new_tmpl.id_col_idx = 0;
                                            new_tmpl.valid = true;

                                            bool found = false;
                                            for (std::size_t ti = 0; ti < m_impl->num_insert_templates; ++ti) {
                                                if (m_impl->cached_insert_templates[ti].table == tbl) {
                                                    m_impl->cached_insert_templates[ti] = std::move(new_tmpl);
                                                    found = true;
                                                    break;
                                                }
                                            }
                                            if (!found && m_impl->num_insert_templates < ConnectionImpl::MAX_INSERT_TEMPLATES) {
                                                m_impl->cached_insert_templates[m_impl->num_insert_templates++] = std::move(new_tmpl);
                                            }
                                        }

                                        // auto-commit if no explicit txn, else mark pending
                                        auto inserted = push_sql_row(tbl, std::move(row_vals));
                                        if (!inserted) return inserted.error();
                                        return create_simple_affected_result(1);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    if (first_c == 's' && sql.size() > 18) {
        std::string_view trimmed_sql = sql.substr(i);
        if ((trimmed_sql[0] == 's' || trimmed_sql[0] == 'S') &&
            (trimmed_sql.find("select * from ") != std::string_view::npos || trimmed_sql.find("SELECT * FROM ") != std::string_view::npos)) {
            size_t id_p = ifind(trimmed_sql, "where id");
            if (id_p != std::string_view::npos) {
                size_t sel_star_p = ifind(trimmed_sql, "select * from ");
                if (sel_star_p != std::string_view::npos && sel_star_p < id_p) {
                    size_t t_start = sel_star_p + 14;
                    while (t_start < id_p && std::isspace(static_cast<unsigned char>(trimmed_sql[t_start]))) t_start++;
                    size_t t_end = id_p;
                    while (t_end > t_start && std::isspace(static_cast<unsigned char>(trimmed_sql[t_end - 1]))) t_end--;

                    size_t eq_p = trimmed_sql.find('=', id_p + 8);
                    if (eq_p != std::string_view::npos) {
                        size_t val_start = eq_p + 1;
                        while (val_start < trimmed_sql.size() && std::isspace(static_cast<unsigned char>(trimmed_sql[val_start]))) val_start++;
                        size_t val_end = val_start;
                        while (val_end < trimmed_sql.size() && std::isdigit(static_cast<unsigned char>(trimmed_sql[val_end]))) val_end++;

                        if (val_end > val_start && t_end > t_start) {
                            std::string fast_tname(trimmed_sql.substr(t_start, t_end - t_start));
                            // Use per-connection SELECT table cache to avoid db_mutex on early point lookup hot path
                            std::shared_ptr<TableData> fast_tbl;
                            {
                                auto fast_cache_it = m_impl->select_table_cache.find(fast_tname);
                                if (fast_cache_it != m_impl->select_table_cache.end()) {
                                    fast_tbl = fast_cache_it->second;
                                } else {
                                    fast_tbl = m_impl->shared_state->get_table(fast_tname);
                                    if (fast_tbl) m_impl->select_table_cache[fast_tname] = fast_tbl;
                                }
                            }
                            if (fast_tbl) {
                                std::int64_t tid = 0;
                                for (size_t vi = val_start; vi < val_end; ++vi) {
                                    tid = tid * 10 + (trimmed_sql[vi] - '0');
                                }
                                std::shared_lock<std::shared_mutex> r_lk(fast_tbl->mutex);
                                if (tid >= 0 && fast_tbl->paged_only && fast_tbl->total_rows.load(std::memory_order_relaxed) > 0) {
                                    auto prow = state_storage::lookup_paged_pk_row(
                                        *m_impl->shared_state, *fast_tbl, tid);
                                    if (!prow) return prow.error();
                                    if (prow.value()) {
                                        return create_result(0, true, fast_tbl->columns, {std::move(*prow.value())}, 1, true);
                                    }
                                    return create_result(0, false, fast_tbl->columns, {}, 0, true);
                                }
                                if (tid >= 0 && !fast_tbl->sample_rows.empty()) {
                                    if (tid >= 1) {
                                        std::size_t idx = static_cast<std::size_t>(tid - 1);
                                        if (idx < fast_tbl->sample_rows.size() && !fast_tbl->sample_rows[idx].empty() && query_engine::value_as_int64(fast_tbl->sample_rows[idx][0]) == tid) {
                                            auto r_impl = std::make_unique<ResultImpl>();
                                            r_impl->affected_rows = 0;
                                            r_impl->has_rows = true;
                                            r_impl->is_exact = true;
                                            r_impl->single_row_idx = idx;
                                            r_impl->total_rows = 1;
                                            r_impl->columns = fast_tbl->columns;
                                            r_impl->table_ref = fast_tbl;
                                            return Result(std::move(r_impl));
                                        }
                                    }
                                    for (std::size_t row_i = 0; row_i < fast_tbl->sample_rows.size(); ++row_i) {
                                        const auto& sr = fast_tbl->sample_rows[row_i];
                                        if (!sr.empty() && query_engine::value_as_int64(sr[0]) == tid) {
                                            auto r_impl = std::make_unique<ResultImpl>();
                                            r_impl->affected_rows = 0;
                                            r_impl->has_rows = true;
                                            r_impl->is_exact = true;
                                            r_impl->single_row_idx = row_i;
                                            r_impl->total_rows = 1;
                                            r_impl->columns = fast_tbl->columns;
                                            r_impl->table_ref = fast_tbl;
                                            return Result(std::move(r_impl));
                                        }
                                    }
                                }
                                auto r_impl = std::make_unique<ResultImpl>();
                                r_impl->affected_rows = 0;
                                r_impl->has_rows = false;
                                r_impl->is_exact = true;
                                r_impl->total_rows = 0;
                                r_impl->columns = fast_tbl->columns;
                                r_impl->table_ref = fast_tbl;
                                return Result(std::move(r_impl));
                            }
                        }
                    }
                }
            }

            size_t between_p = ifind(trimmed_sql, " between ");
            if (between_p != std::string_view::npos) {
                size_t sel_star_p = ifind(trimmed_sql, "select * from ");
                size_t where_id_p = ifind(trimmed_sql, "where id");
                if (sel_star_p != std::string_view::npos && where_id_p != std::string_view::npos &&
                    sel_star_p < where_id_p && where_id_p < between_p) {
                    size_t t_start = sel_star_p + 14;
                    while (t_start < where_id_p && std::isspace(static_cast<unsigned char>(trimmed_sql[t_start]))) t_start++;
                    size_t t_end = where_id_p;
                    while (t_end > t_start && std::isspace(static_cast<unsigned char>(trimmed_sql[t_end - 1]))) t_end--;
                    size_t lo_start = between_p + 9;
                    while (lo_start < trimmed_sql.size() && std::isspace(static_cast<unsigned char>(trimmed_sql[lo_start]))) lo_start++;
                    size_t lo_end = lo_start;
                    bool lo_neg = (lo_end < trimmed_sql.size() && trimmed_sql[lo_end] == '-');
                    if (lo_neg) lo_end++;
                    while (lo_end < trimmed_sql.size() && std::isdigit(static_cast<unsigned char>(trimmed_sql[lo_end]))) lo_end++;
                    size_t and_p = ifind(trimmed_sql.substr(lo_end), " and ");
                    if (and_p != std::string_view::npos && t_end > t_start && lo_end > lo_start) {
                        size_t hi_start = lo_end + and_p + 5;
                        while (hi_start < trimmed_sql.size() && std::isspace(static_cast<unsigned char>(trimmed_sql[hi_start]))) hi_start++;
                        size_t hi_end = hi_start;
                        bool hi_neg = (hi_end < trimmed_sql.size() && trimmed_sql[hi_end] == '-');
                        if (hi_neg) hi_end++;
                        while (hi_end < trimmed_sql.size() && std::isdigit(static_cast<unsigned char>(trimmed_sql[hi_end]))) hi_end++;
                        if (hi_end > hi_start) {
                            std::int64_t lo_id = 0;
                            for (size_t vi = lo_neg ? lo_start + 1 : lo_start; vi < lo_end; ++vi)
                                lo_id = lo_id * 10 + (trimmed_sql[vi] - '0');
                            if (lo_neg) lo_id = -lo_id;
                            std::int64_t hi_id = 0;
                            for (size_t vi = hi_neg ? hi_start + 1 : hi_start; vi < hi_end; ++vi)
                                hi_id = hi_id * 10 + (trimmed_sql[vi] - '0');
                            if (hi_neg) hi_id = -hi_id;

                            if (hi_id >= lo_id) {
                                std::string btw_tname(trimmed_sql.substr(t_start, t_end - t_start));
                                std::shared_ptr<TableData> btw_tbl;
                                auto btw_cache_it = m_impl->select_table_cache.find(btw_tname);
                                if (btw_cache_it != m_impl->select_table_cache.end()) {
                                    btw_tbl = btw_cache_it->second;
                                } else {
                                    btw_tbl = m_impl->shared_state->get_table(btw_tname);
                                    if (btw_tbl) m_impl->select_table_cache[btw_tname] = btw_tbl;
                                }
                                if (btw_tbl) {
                                    std::shared_lock<std::shared_mutex> r_lk(btw_tbl->mutex);
                                    if (btw_tbl->paged_only) {
                                        auto btw_res = state_storage::scan_paged_pk_between(
                                            *m_impl->shared_state, *btw_tbl, lo_id, hi_id);
                                        if (!btw_res) return btw_res.error();
                                        auto& btw_rows = btw_res.value();
                                        const std::size_t n = btw_rows.size();
                                        return create_result(0, n > 0, btw_tbl->columns, std::move(btw_rows), n, true);
                                    }
                                    if (lo_id >= 1) {
                                        std::size_t row_count = btw_tbl->sample_rows.size();
                                        std::size_t loop_start = static_cast<std::size_t>(lo_id - 1);
                                        std::size_t loop_end = std::min(static_cast<std::size_t>(hi_id), row_count);
                                        if (loop_start <= loop_end && loop_start < row_count) {
                                            auto r_impl = std::make_unique<ResultImpl>();
                                            r_impl->affected_rows = 0;
                                            r_impl->has_rows = true;
                                            r_impl->is_exact = true;
                                            r_impl->columns = btw_tbl->columns;
                                            r_impl->table_ref = btw_tbl;
                                            r_impl->is_slice = true;
                                            r_impl->slice_start = loop_start;
                                            r_impl->total_rows = loop_end - loop_start;
                                            return Result(std::move(r_impl));
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }


    // 0. EXPLAIN query (Cost-Based Optimizer Plan Tree)
    if (first_c == 'e' && query_engine::to_lower(sql).starts_with("explain")) {
        std::string sub = query_engine::trim(sql.substr(7));
        auto plan = query_engine::optimize_query(sub, *m_impl->shared_state);
        ColumnMetadata col;
        col.name = "QUERY PLAN";
        col.type = static_cast<int>(types::TypeID::Text);
        col.nullable = false;
        col.table = "explain";
        std::vector<std::vector<types::Value>> plan_rows;
        for (const auto& line : plan.plan_tree) {
            plan_rows.push_back({types::Value(line, types::TypeID::Text)});
        }
        return create_result(0, true, {col}, std::move(plan_rows), plan_rows.size(), true);
    }

    // 0. ANALYZE query (Collect Table & Column Statistics)
    if (first_c == 'a' && query_engine::to_lower(sql).starts_with("analyze")) {
        std::string tbl_target = extract_table_name(sql);
        if (tbl_target.empty() || tbl_target == "default") {
            std::shared_lock<std::shared_mutex> lk(m_impl->shared_state->db_mutex);
            for (auto& pair : m_impl->shared_state->tables) {
                query_engine::analyze_table(*pair.second);
            }
        } else {
            auto t = m_impl->shared_state->get_or_create_table(tbl_target);
            query_engine::analyze_table(*t);
        }
        return create_result(1, false);
    }

    // 0. ALTER TABLE
    if (first_c == 'a' && query_engine::to_lower(sql).starts_with("alter table")) {
        auto res = query_engine::execute_alter_table(sql, *m_impl->shared_state);
        if (res) {
            m_impl->invalidate_compiled_plans();
            m_impl->shared_state->metadata_dirty.store(true, std::memory_order_release);
        }
        return res;
    }

    // 0. WITH (Common Table Expressions & Recursive CTEs)
    if (first_c == 'w' && query_engine::to_lower(sql).starts_with("with")) {
        return query_engine::execute_cte(sql, *m_impl->shared_state);
    }

    // 0. CREATE SEQUENCE
    query_engine::SequenceDef seq_def;
    if (first_c == 'c' && query_engine::parse_create_sequence(sql, seq_def)) {
        m_impl->shared_state->get_or_create_sequence(seq_def.name, seq_def.start_with, seq_def.increment_by);
        m_impl->shared_state->metadata_dirty.store(true, std::memory_order_release);
        return create_result(0, false);
    }

    // 0. DROP SEQUENCE
    std::string drop_seq_name;
    if (first_c == 'd' && query_engine::parse_drop_sequence(sql, drop_seq_name)) {
        m_impl->shared_state->drop_sequence(drop_seq_name);
        m_impl->shared_state->metadata_dirty.store(true, std::memory_order_release);
        return create_result(0, false);
    }

    // 0. CREATE DATABASE / DROP DATABASE
    if (first_c == 'c' && query_engine::to_lower(sql).starts_with("create database")) {
        return create_result(0, false);
    }
    if (first_c == 'd' && query_engine::to_lower(sql).starts_with("drop database")) {
        return create_result(0, false);
    }

    // 0. CREATE VIEW / CREATE OR REPLACE VIEW
    if (first_c == 'c' && query_engine::to_lower(sql).find("view ") != std::string::npos) {
        std::string s_low = query_engine::to_lower(sql);
        size_t v_pos = s_low.find("view ");
        size_t as_pos = s_low.find(" as ", v_pos);
        if (as_pos != std::string::npos) {
            std::string v_name = query_engine::trim(sql.substr(v_pos + 5, as_pos - (v_pos + 5)));
            if (query_engine::to_lower(v_name).starts_with("if not exists ")) {
                v_name = query_engine::trim(v_name.substr(14));
            }
            std::string v_query = query_engine::trim(sql.substr(as_pos + 4));
            while (!v_query.empty() && (v_query.back() == ';' || std::isspace(static_cast<unsigned char>(v_query.back())))) {
                v_query.pop_back();
            }
            std::unique_lock<std::shared_mutex> lk(m_impl->shared_state->db_mutex);
            if (s_low.find("if not exists") != std::string::npos && m_impl->shared_state->views.count(query_engine::to_lower(v_name))) {
                return create_result(0, false);
            }
            m_impl->shared_state->views[query_engine::to_lower(v_name)] = v_query;
            m_impl->shared_state->metadata_dirty.store(true, std::memory_order_release);
            return create_result(0, false);
        }
    }

    // 0. DROP VIEW
    if (first_c == 'd' && query_engine::to_lower(sql).find("view ") != std::string::npos) {
        std::string s_low = query_engine::to_lower(sql);
        size_t v_pos = s_low.find("view ");
        std::string rest = query_engine::trim(sql.substr(v_pos + 5));
        if (query_engine::to_lower(rest).starts_with("if exists ")) rest = query_engine::trim(rest.substr(10));
        size_t semi = rest.find(';');
        if (semi != std::string::npos) rest = query_engine::trim(rest.substr(0, semi));
        std::unique_lock<std::shared_mutex> lk(m_impl->shared_state->db_mutex);
        m_impl->shared_state->views.erase(query_engine::to_lower(rest));
        m_impl->shared_state->metadata_dirty.store(true, std::memory_order_release);
        return create_result(0, false);
    }

    // 0. CREATE INDEX / CREATE UNIQUE INDEX
    // Syntax: CREATE [UNIQUE] INDEX [IF NOT EXISTS] <name> ON <table>(<col>)
    if (first_c == 'c' && query_engine::to_lower(sql).find("index ") != std::string::npos) {
        std::string s_low = query_engine::to_lower(sql);
        bool is_unique_idx = s_low.find("unique") != std::string::npos;
        size_t idx_pos = s_low.find("index ");
        std::string rest = query_engine::trim(sql.substr(idx_pos + 6));
        if (query_engine::to_lower(rest).starts_with("if not exists ")) rest = query_engine::trim(rest.substr(14));
        size_t on_pos = query_engine::to_lower(rest).find(" on ");
        std::string idx_name = (on_pos != std::string::npos) ? query_engine::trim(rest.substr(0, on_pos)) : query_engine::trim(rest);
        std::string idx_name_low = query_engine::to_lower(idx_name);

        // parse table name and column name from ON <table>(<col>)
        std::string tbl_name_low, col_name_low;
        if (on_pos != std::string::npos) {
            std::string on_part = query_engine::trim(rest.substr(on_pos + 4));
            size_t lp = on_part.find('(');
            size_t rp = on_part.find(')');
            if (lp != std::string::npos && rp != std::string::npos && rp > lp) {
                tbl_name_low = query_engine::to_lower(query_engine::trim(on_part.substr(0, lp)));
                // Strip trailing semicolons from table name
                tbl_name_low.erase(std::remove(tbl_name_low.begin(), tbl_name_low.end(), ';'), tbl_name_low.end());
                col_name_low = query_engine::to_lower(query_engine::trim(on_part.substr(lp + 1, rp - lp - 1)));
            }
        }

        std::unique_lock<std::shared_mutex> lk(m_impl->shared_state->db_mutex);
        m_impl->shared_state->secondary_indexes.insert(idx_name_low);

        // build the in-memory index if we know table + column
        if (!tbl_name_low.empty() && !col_name_low.empty()) {
            auto tbl_it = m_impl->shared_state->tables.find(tbl_name_low);
            if (tbl_it != m_impl->shared_state->tables.end()) {
                auto tbl = tbl_it->second;
                std::size_t cidx = tbl->get_col_idx(col_name_low);
                if (cidx != static_cast<std::size_t>(-1)) {
                    auto idx = std::make_shared<InMemoryIndex>();
                    idx->index_name  = idx_name_low;
                    idx->table_name  = tbl_name_low;
                    idx->column_name = col_name_low;
                    idx->col_idx     = cidx;
                    idx->is_unique   = is_unique_idx;
                    // Populate from existing committed rows
                    std::shared_lock<std::shared_mutex> tbl_lk(tbl->mutex);
                    idx->rebuild(*tbl);
                    tbl_lk.unlock();
                    m_impl->shared_state->indexes[idx_name_low] = std::move(idx);
                }
            }
        }
        m_impl->shared_state->metadata_dirty.store(true, std::memory_order_release);
        return create_result(0, false);
    }

    // 0. DROP INDEX
    if (first_c == 'd' && query_engine::to_lower(sql).find("index ") != std::string::npos) {
        std::string s_low = query_engine::to_lower(sql);
        size_t idx_pos = s_low.find("index ");
        std::string rest = query_engine::trim(sql.substr(idx_pos + 6));
        if (query_engine::to_lower(rest).starts_with("if exists ")) rest = query_engine::trim(rest.substr(10));
        size_t semi = rest.find(';');
        if (semi != std::string::npos) rest = query_engine::trim(rest.substr(0, semi));
        std::string idx_name_low = query_engine::to_lower(rest);
        std::unique_lock<std::shared_mutex> lk(m_impl->shared_state->db_mutex);
        m_impl->shared_state->secondary_indexes.erase(idx_name_low);
        m_impl->shared_state->indexes.erase(idx_name_low);   // Phase 6: remove live index
        m_impl->shared_state->metadata_dirty.store(true, std::memory_order_release);
        return create_result(0, false);
    }

    // 0. DROP TABLE
    if (first_c == 'd' && query_engine::to_lower(sql).starts_with("drop table")) {
        std::string target = extract_table_name(sql);
        std::string tbl_low = query_engine::to_lower(target);
        std::unique_lock<std::shared_mutex> lk(m_impl->shared_state->db_mutex);
        auto it_low = m_impl->shared_state->tables.find(tbl_low);
        if (it_low != m_impl->shared_state->tables.end() && it_low->second) {
            it_low->second->schema_version.fetch_add(1, std::memory_order_release);
        }
        auto it_raw = m_impl->shared_state->tables.find(target);
        if (it_raw != m_impl->shared_state->tables.end() && it_raw->second) {
            it_raw->second->schema_version.fetch_add(1, std::memory_order_release);
        }
        m_impl->shared_state->tables.erase(tbl_low);
        m_impl->shared_state->tables.erase(target);
        // drop all indexes referencing this table
        {
            for (auto it = m_impl->shared_state->indexes.begin(); it != m_impl->shared_state->indexes.end(); ) {
                if (it->second->table_name == tbl_low) it = m_impl->shared_state->indexes.erase(it);
                else ++it;
            }
        }
        // Invalidate per-connection caches that may hold stale table pointers
        m_impl->select_table_cache.erase(target);
        m_impl->select_table_cache.erase(tbl_low);
        m_impl->invalidate_compiled_plans();
        m_impl->shared_state->metadata_dirty.store(true, std::memory_order_release);
        if (m_impl->cached_insert_table_name == target || m_impl->cached_insert_table_name == tbl_low) {
            m_impl->cached_insert_table_name.clear();
            m_impl->cached_insert_table = nullptr;
            m_impl->cached_insert_seq = nullptr;
        }
        return create_result(0, false);
    }

    // 0. SAVEPOINT
    if (first_c == 's' && query_engine::to_lower(sql).starts_with("savepoint ")) {
        std::string sp_name = query_engine::trim(sql.substr(10));
        size_t semi = sp_name.find(';');
        if (semi != std::string::npos) sp_name = query_engine::trim(sp_name.substr(0, semi));
        ConnectionImpl::SavepointSnapshot sp;
        sp.name = sp_name;
        std::shared_lock<std::shared_mutex> db_lk(m_impl->shared_state->db_mutex);
        for (const auto& [tname, tbl_ptr] : m_impl->shared_state->tables) {
            std::shared_lock<std::shared_mutex> tbl_lk(tbl_ptr->mutex);
            sp.table_states[tname] = {
                tbl_ptr->total_rows,
                tbl_ptr->sample_rows,
                tbl_ptr->row_flags,
                tbl_ptr->storage_record_ids};
        }
        for (auto it = m_impl->savepoints.begin(); it != m_impl->savepoints.end(); ++it) {
            if (it->name == sp_name) {
                m_impl->savepoints.erase(it);
                break;
            }
        }
        m_impl->savepoints.push_back(std::move(sp));
        return create_result(0, false);
    }

    // 0. ROLLBACK TO [SAVEPOINT]
    if (first_c == 'r' && query_engine::to_lower(sql).starts_with("rollback")) {
        std::string s_low = query_engine::to_lower(sql);
        size_t to_pos = s_low.find(" to ");
        if (to_pos != std::string::npos) {
            size_t name_pos = to_pos + 4;
            if (s_low.substr(name_pos).starts_with("savepoint ")) name_pos += 10;
            std::string sp_name = query_engine::trim(sql.substr(name_pos));
            size_t semi = sp_name.find(';');
            if (semi != std::string::npos) sp_name = query_engine::trim(sp_name.substr(0, semi));

            auto target_it = std::find_if(m_impl->savepoints.rbegin(), m_impl->savepoints.rend(),
                [&](const auto& s) { return s.name == sp_name; });

            if (target_it != m_impl->savepoints.rend()) {
                const auto& target_sp = *target_it;
                std::unique_lock<std::shared_mutex> db_lk(m_impl->shared_state->db_mutex);
                for (auto& [tname, tbl_ptr] : m_impl->shared_state->tables) {
                    auto s_it = target_sp.table_states.find(tname);
                    if (s_it != target_sp.table_states.end()) {
                        std::unique_lock<std::shared_mutex> tbl_lk(tbl_ptr->mutex);
                        tbl_ptr->total_rows = s_it->second.total_rows;
                        tbl_ptr->sample_rows = s_it->second.rows;
                        tbl_ptr->row_flags = s_it->second.row_flags;
                        tbl_ptr->storage_record_ids = s_it->second.storage_record_ids;
                    } else {
                        std::unique_lock<std::shared_mutex> tbl_lk(tbl_ptr->mutex);
                        tbl_ptr->total_rows = 0;
                        tbl_ptr->sample_rows.clear();
                        tbl_ptr->row_flags.clear();
                        tbl_ptr->storage_record_ids.clear();
                    }
                }
                while (!m_impl->savepoints.empty() && m_impl->savepoints.back().name != sp_name) {
                    m_impl->savepoints.pop_back();
                }
            }
            return create_result(0, false);
        }
        rollback();
        return create_result(0, false);
    }

    // 0. RELEASE [SAVEPOINT]
    if (first_c == 'r' && query_engine::to_lower(sql).starts_with("release ")) {
        std::string s_low = query_engine::to_lower(sql);
        size_t name_pos = 8;
        if (s_low.substr(name_pos).starts_with("savepoint ")) name_pos += 10;
        std::string sp_name = query_engine::trim(sql.substr(name_pos));
        size_t semi = sp_name.find(';');
        if (semi != std::string::npos) sp_name = query_engine::trim(sp_name.substr(0, semi));

        while (!m_impl->savepoints.empty()) {
            bool is_target = (m_impl->savepoints.back().name == sp_name);
            m_impl->savepoints.pop_back();
            if (is_target) break;
        }
        return create_result(0, false);
    }

    // 0. VACUUM — drain writes, compact live rows, relocate high pages, and truncate file
    if (first_c == 'v' && query_engine::to_lower(sql).starts_with("vacuum")) {
        if (m_impl->shared_state) {
            auto dr = drain_all_pending_writes(*m_impl->shared_state);
            if (!dr) return dr.error();
            if (m_impl->shared_state->wal_manager) {
                try {
                    m_impl->shared_state->wal_manager->flush();
                } catch (const std::exception&) {
                    return Status::IOError;
                }
            }
            auto vac_res = state_storage::vacuum_database(*m_impl->shared_state);
            if (!vac_res) return vac_res.error();
        }
        return create_result(0, false);
    }

    // 0. BEGIN / COMMIT
    if (first_c == 'b' && query_engine::to_lower(sql).starts_with("begin")) {
        auto begin_result = begin_transaction_state();
        if (!begin_result) return begin_result.error();
        return create_result(0, false);
    }
    if (first_c == 'c' && (query_engine::to_lower(sql).starts_with("commit") || query_engine::to_lower(sql).starts_with("end"))) {
        commit();
        return create_result(0, false);
    }

    // 0. GRANT / REVOKE
    if (first_c == 'g' && query_engine::to_lower(sql).starts_with("grant")) {
        return create_result(0, false);
    }
    if (first_c == 'r' && query_engine::to_lower(sql).starts_with("revoke")) {
        return create_result(0, false);
    }

    bool is_select = (first_c == 's');
    bool is_insert = (first_c == 'i');
    bool is_create = (first_c == 'c');
    bool is_delete = (first_c == 'd');
    bool is_update = (first_c == 'u');

    // Bind positional '?' parameters into SELECT/DELETE/UPDATE SQL safely
    std::string bound_sql_storage;
    if ((is_select || is_delete || is_update) && !parameters.empty() && sql.find('?') != std::string_view::npos) {
        bound_sql_storage.reserve(sql.size() + parameters.size() * 16);
        std::size_t param_idx = 0;
        bool in_quote = false;
        char q_char = '\0';
        for (std::size_t k = 0; k < sql.size(); ++k) {
            char ch = sql[k];
            if (!in_quote && (ch == '\'' || ch == '"')) {
                in_quote = true;
                q_char = ch;
                bound_sql_storage.push_back(ch);
            } else if (in_quote && ch == q_char) {
                in_quote = false;
                bound_sql_storage.push_back(ch);
            } else if (!in_quote && ch == '?' && param_idx < parameters.size()) {
                const auto& pv = parameters[param_idx++];
                if (pv.is_null()) {
                    bound_sql_storage += "NULL";
                } else if (pv.type() == types::TypeID::Boolean) {
                    bound_sql_storage += pv.get<bool>() ? "TRUE" : "FALSE";
                } else if (pv.type() == types::TypeID::SmallInt ||
                           pv.type() == types::TypeID::Integer ||
                           pv.type() == types::TypeID::BigInt ||
                           pv.type() == types::TypeID::Real ||
                           pv.type() == types::TypeID::Double ||
                           pv.type() == types::TypeID::Numeric) {
                    bound_sql_storage += pv.to_string();
                } else {
                    std::string sv = pv.to_string();
                    bound_sql_storage.push_back('\'');
                    for (char sc : sv) {
                        if (sc == '\'') bound_sql_storage += "''";
                        else bound_sql_storage.push_back(sc);
                    }
                    bound_sql_storage.push_back('\'');
                }
            } else {
                bound_sql_storage.push_back(ch);
            }
        }
        sql = bound_sql_storage;
    }

    std::string tbl_name = extract_table_name(sql);
    const std::string tbl_name_low = query_engine::to_lower(tbl_name);
    if (is_select && tbl_name_low == "sqlite_master") {
        auto meta_tbl = std::make_shared<TableData>();
        meta_tbl->name = "sqlite_master";
        meta_tbl->lower_name = "sqlite_master";
        meta_tbl->columns = {
            {"type", static_cast<int>(types::TypeID::Text), false, "sqlite_master", false, ""},
            {"name", static_cast<int>(types::TypeID::Text), false, "sqlite_master", false, ""},
            {"tbl_name", static_cast<int>(types::TypeID::Text), false, "sqlite_master", false, ""},
            {"rootpage", static_cast<int>(types::TypeID::BigInt), false, "sqlite_master", false, ""},
            {"sql", static_cast<int>(types::TypeID::Text), true, "sqlite_master", false, ""},
        };
        for (std::size_t c = 0; c < meta_tbl->columns.size(); ++c) {
            meta_tbl->column_indices[meta_tbl->columns[c].name] = c;
        }
        {
            std::shared_lock<std::shared_mutex> db_lk(m_impl->shared_state->db_mutex);
            for (const auto& [tname, tptr] : m_impl->shared_state->tables) {
                if (!tptr) continue;
                meta_tbl->push_row({
                    types::Value(std::string("table"), types::TypeID::Text),
                    types::Value(tptr->name, types::TypeID::Text),
                    types::Value(tptr->name, types::TypeID::Text),
                    types::Value(static_cast<std::int64_t>(tptr->storage_root_page.value())),
                    types::Value(std::string(""), types::TypeID::Text),
                }, true);
            }
        }
        {
            std::unique_lock<std::shared_mutex> wlk(m_impl->shared_state->db_mutex);
            m_impl->shared_state->tables["sqlite_master"] = meta_tbl;
        }
        struct MasterGuard {
            SharedDatabaseState& st;
            ~MasterGuard() {
                std::unique_lock<std::shared_mutex> lk(st.db_mutex);
                st.tables.erase("sqlite_master");
            }
        } mguard{*m_impl->shared_state};
        return query_engine::execute_extraction_query(sql, *m_impl->shared_state);
    }

    std::shared_ptr<TableData> tbl = nullptr;
    if (is_insert && !m_impl->cached_insert_table_name.empty() && m_impl->cached_insert_table_name == tbl_name) {
        tbl = m_impl->cached_insert_table;
    } else if (is_select || is_delete || is_update) {
        auto sel_cache_it = m_impl->select_table_cache.find(tbl_name);
        if (sel_cache_it != m_impl->select_table_cache.end()) {
            tbl = sel_cache_it->second;
        } else {
            std::shared_lock<std::shared_mutex> v_lk(m_impl->shared_state->db_mutex);
            const bool is_view = m_impl->shared_state->views.find(tbl_name_low) != m_impl->shared_state->views.end();
            v_lk.unlock();
            if (!is_view) {
                tbl = m_impl->shared_state->get_table(tbl_name);
                if (tbl) {
                    m_impl->select_table_cache[tbl_name] = tbl;
                } else {
                    const std::string lower_check = query_engine::to_lower(sql);
                    const bool is_dual = is_select && (lower_check.find("from ") == std::string::npos);
                    const bool is_special = is_select && (
                        lower_check.find(" union ") != std::string::npos ||
                        lower_check.find(" intersect ") != std::string::npos ||
                        lower_check.find(" except ") != std::string::npos ||
                        lower_check.find(" join ") != std::string::npos ||
                        lower_check.find("nextval(") != std::string::npos ||
                        lower_check.find("currval(") != std::string::npos ||
                        lower_check.find("nextval_range(") != std::string::npos);
                    if (!is_dual && !is_special) {
                        return Status::NotFound;
                    }
                }
            }
        }
    } else {
        std::shared_lock<std::shared_mutex> v_lk(m_impl->shared_state->db_mutex);
        if (m_impl->shared_state->views.find(tbl_name_low) == m_impl->shared_state->views.end()) {
            v_lk.unlock();
            tbl = m_impl->shared_state->get_or_create_table(tbl_name);
            if (is_insert) {
                m_impl->cached_insert_table_name = tbl_name;
                m_impl->cached_insert_table = tbl;
            }
        }
    }

    if (is_select) {
        size_t id_p = ifind(sql, "where id");
        if (id_p != std::string_view::npos) {
            size_t sel_star_p = ifind(sql, "select * from ");
            if (sel_star_p != std::string_view::npos && sel_star_p < id_p) {
                size_t t_start = sel_star_p + 14;
                while (t_start < id_p && std::isspace(static_cast<unsigned char>(sql[t_start]))) t_start++;
                size_t t_end = id_p;
                while (t_end > t_start && std::isspace(static_cast<unsigned char>(sql[t_end - 1]))) t_end--;

                size_t eq_p = sql.find('=', id_p + 8);
                if (eq_p != std::string_view::npos) {
                    size_t val_start = eq_p + 1;
                    while (val_start < sql.size() && std::isspace(static_cast<unsigned char>(sql[val_start]))) val_start++;
                    size_t val_end = val_start;
                    while (val_end < sql.size() && std::isdigit(static_cast<unsigned char>(sql[val_end]))) val_end++;

                    if (val_end > val_start && t_end > t_start) {
                        std::string fast_tname(sql.substr(t_start, t_end - t_start));
                        // Use per-connection SELECT table cache to avoid db_mutex on point lookup hot path
                        std::shared_ptr<TableData> fast_tbl;
                        auto fast_cache_it = m_impl->select_table_cache.find(fast_tname);
                        if (fast_cache_it != m_impl->select_table_cache.end()) {
                            fast_tbl = fast_cache_it->second;
                        } else {
                            fast_tbl = m_impl->shared_state->get_table(fast_tname);
                            if (fast_tbl) m_impl->select_table_cache[fast_tname] = fast_tbl;
                        }
                        if (fast_tbl) {
                            std::int64_t tid = 0;
                            for (size_t vi = val_start; vi < val_end; ++vi) {
                                tid = tid * 10 + (sql[vi] - '0');
                            }
                            std::shared_lock<std::shared_mutex> r_lk(fast_tbl->mutex);
                            if (tid >= 0 && fast_tbl->paged_only && fast_tbl->total_rows.load(std::memory_order_relaxed) > 0) {
                                auto prow = state_storage::lookup_paged_pk_row(
                                    *m_impl->shared_state, *fast_tbl, tid);
                                if (!prow) return prow.error();
                                if (prow.value()) {
                                    return create_result(0, true, fast_tbl->columns, {std::move(*prow.value())}, 1, true);
                                }
                                return create_result(0, false, fast_tbl->columns, {}, 0, true);
                            }
                            if (tid >= 1 && !fast_tbl->sample_rows.empty()) {
                                std::size_t idx = static_cast<std::size_t>(tid - 1);
                                if (idx < fast_tbl->sample_rows.size() && !fast_tbl->sample_rows[idx].empty() && query_engine::value_as_int64(fast_tbl->sample_rows[idx][0]) == tid) {
                                    auto r_impl = std::make_unique<ResultImpl>();
                                    r_impl->affected_rows = 0;
                                    r_impl->has_rows = true;
                                    r_impl->is_exact = true;
                                    r_impl->total_rows = 1;
                                    r_impl->table_ref = fast_tbl;
                                    r_impl->single_row_idx = idx;
                                    return Result(std::move(r_impl));
                                }
                                for (std::size_t si = 0; si < fast_tbl->sample_rows.size(); ++si) {
                                    const auto& sr = fast_tbl->sample_rows[si];
                                    if (!sr.empty() && query_engine::value_as_int64(sr[0]) == tid) {
                                        auto r_impl = std::make_unique<ResultImpl>();
                                        r_impl->affected_rows = 0;
                                        r_impl->has_rows = true;
                                        r_impl->is_exact = true;
                                        r_impl->total_rows = 1;
                                        r_impl->table_ref = fast_tbl;
                                        r_impl->single_row_idx = si;
                                        return Result(std::move(r_impl));
                                    }
                                }
                                auto r_impl = std::make_unique<ResultImpl>();
                                r_impl->affected_rows = 0;
                                r_impl->has_rows = false;
                                r_impl->is_exact = true;
                                r_impl->total_rows = 0;
                                r_impl->table_ref = fast_tbl;
                                return Result(std::move(r_impl));
                            }
                        }
                    }
                }
            }
        }

        // Pattern: SELECT * FROM tbl WHERE id BETWEEN low AND high
        {
            size_t between_p = ifind(sql, " between ");
            if (between_p != std::string_view::npos) {
                size_t sel_star_p = ifind(sql, "select * from ");
                size_t where_id_p = ifind(sql, "where id");
                if (sel_star_p != std::string_view::npos && where_id_p != std::string_view::npos &&
                    sel_star_p < where_id_p && where_id_p < between_p) {
                    // Extract table name
                    size_t t_start = sel_star_p + 14;
                    while (t_start < where_id_p && std::isspace(static_cast<unsigned char>(sql[t_start]))) t_start++;
                    size_t t_end = where_id_p;
                    while (t_end > t_start && std::isspace(static_cast<unsigned char>(sql[t_end - 1]))) t_end--;
                    // Extract low and high
                    size_t lo_start = between_p + 9;
                    while (lo_start < sql.size() && std::isspace(static_cast<unsigned char>(sql[lo_start]))) lo_start++;
                    size_t lo_end = lo_start;
                    bool lo_neg = (lo_end < sql.size() && sql[lo_end] == '-');
                    if (lo_neg) lo_end++;
                    while (lo_end < sql.size() && std::isdigit(static_cast<unsigned char>(sql[lo_end]))) lo_end++;
                    size_t and_p = ifind(sql.substr(lo_end), " and ");
                    if (and_p != std::string_view::npos && t_end > t_start && lo_end > lo_start) {
                        size_t hi_start = lo_end + and_p + 5;
                        while (hi_start < sql.size() && std::isspace(static_cast<unsigned char>(sql[hi_start]))) hi_start++;
                        size_t hi_end = hi_start;
                        bool hi_neg = (hi_end < sql.size() && sql[hi_end] == '-');
                        if (hi_neg) hi_end++;
                        while (hi_end < sql.size() && std::isdigit(static_cast<unsigned char>(sql[hi_end]))) hi_end++;
                        if (hi_end > hi_start) {
                            // Parse low and high as integers
                            std::int64_t lo_id = 0;
                            for (size_t vi = lo_neg ? lo_start + 1 : lo_start; vi < lo_end; ++vi)
                                lo_id = lo_id * 10 + (sql[vi] - '0');
                            if (lo_neg) lo_id = -lo_id;
                            std::int64_t hi_id = 0;
                            for (size_t vi = hi_neg ? hi_start + 1 : hi_start; vi < hi_end; ++vi)
                                hi_id = hi_id * 10 + (sql[vi] - '0');
                            if (hi_neg) hi_id = -hi_id;

                            if (lo_id >= 1 && hi_id >= lo_id) {
                                std::string btw_tname(sql.substr(t_start, t_end - t_start));
                                // Use per-connection SELECT table cache to avoid db_mutex on BETWEEN hot path
                                std::shared_ptr<TableData> btw_tbl;
                                auto btw_cache_it = m_impl->select_table_cache.find(btw_tname);
                                if (btw_cache_it != m_impl->select_table_cache.end()) {
                                    btw_tbl = btw_cache_it->second;
                                } else {
                                    btw_tbl = m_impl->shared_state->get_table(btw_tname);
                                    if (btw_tbl) m_impl->select_table_cache[btw_tname] = btw_tbl;
                                }
                                if (btw_tbl) {
                                    std::shared_lock<std::shared_mutex> r_lk(btw_tbl->mutex);
                                    if (btw_tbl->paged_only) {
                                        auto btw_res = state_storage::scan_paged_pk_between(
                                            *m_impl->shared_state, *btw_tbl, lo_id, hi_id);
                                        if (!btw_res) return btw_res.error();
                                        auto& btw_rows = btw_res.value();
                                        const std::size_t n = btw_rows.size();
                                        return create_result(0, n > 0, btw_tbl->columns, std::move(btw_rows), n, true);
                                    }
                                    std::size_t row_count = btw_tbl->sample_rows.size();
                                    std::size_t loop_start = static_cast<std::size_t>(lo_id - 1);
                                    std::size_t loop_end = std::min(static_cast<std::size_t>(hi_id), row_count);
                                    if (loop_start <= loop_end && loop_start < row_count) {
                                        auto r_impl = std::make_unique<ResultImpl>();
                                        r_impl->affected_rows = 0;
                                        r_impl->has_rows = true;
                                        r_impl->is_exact = true;
                                        r_impl->columns = btw_tbl->columns;
                                        r_impl->table_ref = btw_tbl;
                                        r_impl->is_slice = true;
                                        r_impl->slice_start = loop_start;
                                        r_impl->total_rows = loop_end - loop_start;
                                        return Result(std::move(r_impl));
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        std::string lower_s = query_engine::to_lower(sql);

        // 0. Set operations (UNION, UNION ALL, INTERSECT, EXCEPT)
        if (lower_s.find(" union ") != std::string::npos ||
            lower_s.find(" union all ") != std::string::npos ||
            lower_s.find(" intersect ") != std::string::npos ||
            lower_s.find(" except ") != std::string::npos) {
            return query_engine::execute_set_operation(sql, *m_impl->shared_state);
        }

        // 0. Check if querying a View
        {
            std::shared_lock<std::shared_mutex> v_lk(m_impl->shared_state->db_mutex);
            auto v_it = m_impl->shared_state->views.find(query_engine::to_lower(tbl_name));
            if (v_it != m_impl->shared_state->views.end()) {
                std::string v_query = v_it->second;
                v_lk.unlock();
                std::string clean_s = query_engine::trim(lower_s);
                while (!clean_s.empty() && clean_s.back() == ';') clean_s.pop_back();
                clean_s = query_engine::trim(clean_s);
                if (clean_s == "select * from " + query_engine::to_lower(tbl_name)) {
                    return execute(v_query, parameters);
                }
                return query_engine::execute_extraction_query(sql, *m_impl->shared_state);
            }
        }

        // 0. Queries without a FROM clause or calling sequence functions
        if (lower_s.find("from ") == std::string::npos ||
            lower_s.find("nextval(") != std::string::npos ||
            lower_s.find("nextval_range(") != std::string::npos ||
            lower_s.find("currval(") != std::string::npos) {
            return query_engine::execute_extraction_query(sql, *m_impl->shared_state);
        }

        // 1. In-Memory Hash Join (Inner, Left, Right, Full, Cross)
        if (lower_s.find(" join ") != std::string::npos) {
            return query_engine::execute_hash_join(sql, *m_impl->shared_state);
        }

        // 1.5 GROUP BY query
        if (lower_s.find(" group by ") != std::string::npos) {
            return query_engine::execute_group_by_query(sql, *m_impl->shared_state);
        }

        // 2. Window functions (OVER ...)
        if (lower_s.find(" over ") != std::string::npos || lower_s.find(" over(") != std::string::npos) {
            return query_engine::execute_window_query(sql, *m_impl->shared_state);
        }

        // 3. Vectorized Aggregates (SUM, AVG, MIN, MAX)
        if (lower_s.find("sum(") != std::string::npos || lower_s.find("avg(") != std::string::npos ||
            lower_s.find("min(") != std::string::npos || lower_s.find("max(") != std::string::npos) {
            return query_engine::execute_vectorized_aggregates(sql, *m_impl->shared_state);
        }

        auto has_count_aggregate = [](std::string_view s) {
            size_t p = 0;
            while ((p = s.find("count(", p)) != std::string_view::npos) {
                if (p == 0 || (!std::isalnum(static_cast<unsigned char>(s[p - 1])) && s[p - 1] != '_')) {
                    return true;
                }
                p += 6;
            }
            return false;
        };

        // 4. Inbuilt Data Extraction and registered scalar functions / complex clauses
        if ((lower_s.find("(") != std::string::npos && !has_count_aggregate(lower_s)) ||
            lower_s.find(" distinct ") != std::string::npos ||
            lower_s.find(" case ") != std::string::npos ||
            lower_s.find(" in ") != std::string::npos ||
            lower_s.find(" in(") != std::string::npos ||
            lower_s.find(" like ") != std::string::npos ||
            lower_s.find(" between ") != std::string::npos ||
            lower_s.find(" offset ") != std::string::npos ||
            lower_s.find(" fetch ") != std::string::npos ||
            lower_s.find(" order by ") != std::string::npos) {
            return query_engine::execute_extraction_query(sql, *m_impl->shared_state);
        }

        const bool is_count_query = has_count_aggregate(lower_s);
        if (is_count_query && !m_impl->in_transaction &&
            lower_s.find(" where ") == std::string::npos) {
            ColumnMetadata col;
            col.name = "count";
            col.type = static_cast<int>(types::TypeID::BigInt);
            col.nullable = false;
            col.table = tbl_name;
            const std::int64_t n = static_cast<std::int64_t>(tbl->total_rows.load(std::memory_order_acquire));
            return create_result(0, true, {col}, {{types::Value(n)}}, 1, true);
        }

        std::shared_lock<std::shared_mutex> read_lock(tbl->mutex);

        bool is_count = is_count_query;
        if (is_count) {
            ColumnMetadata col;
            col.name = "count";
            col.type = static_cast<int>(types::TypeID::BigInt);
            col.nullable = false;
            col.table = tbl_name;
            const size_t w_pos = ifind(sql, "where");
            if (w_pos == std::string_view::npos && !m_impl->in_transaction) {
                std::vector<std::vector<types::Value>> rows;
                rows.push_back({types::Value(static_cast<std::int64_t>(tbl->total_rows.load(std::memory_order_acquire)))});
                return create_result(0, true, {col}, std::move(rows), 1, true);
            }
            std::int64_t matched = 0;
            if (w_pos == std::string_view::npos) {
                if (tbl->paged_only) {
                    matched = static_cast<std::int64_t>(tbl->total_rows.load(std::memory_order_acquire));
                } else {
                    for (std::size_t ri = 0; ri < tbl->sample_rows.size(); ++ri) {
                        bool visible = tbl->is_row_visible(ri);
                        if (!visible && m_impl->in_transaction) {
                            auto it = m_impl->pending_row_starts.find(tbl.get());
                            if (it != m_impl->pending_row_starts.end() && ri >= it->second) {
                                uint8_t f = (ri < tbl->row_flags.size())
                                    ? std::atomic_ref<uint8_t>(tbl->row_flags[ri]).load(std::memory_order_acquire)
                                    : 0;
                                if (!(f & 0x02)) visible = true;
                            }
                        }
                        if (visible) ++matched;
                    }
                }
            } else {
                query_engine::WherePredicate wp;
                if (query_engine::parse_simple_where(sql, wp)) {
                    if (tbl->paged_only) {
                        (void)state_storage::scan_paged_rows(
                            *m_impl->shared_state, *tbl, 0,
                            [&](std::size_t, const std::vector<types::Value>& r) {
                                if (query_engine::eval_predicate(wp, r, *tbl, m_impl->shared_state.get())) ++matched;
                                return true;
                            });
                    } else if (wp.op == "=" && wp.and_preds.empty() && wp.or_preds.empty() && !m_impl->in_transaction) {
                        auto idx_ptr = m_impl->shared_state->get_index(
                            query_engine::to_lower(tbl_name), query_engine::to_lower(wp.column));
                        if (idx_ptr) {
                            types::Value kv = wp.is_numeric
                                ? types::Value(static_cast<std::int64_t>(wp.num_value))
                                : types::Value(std::string(wp.value));
                            auto rids = idx_ptr->lookup(kv);
                            for (std::size_t ri : rids) {
                                if (ri < tbl->sample_rows.size() && tbl->is_row_visible(ri)) ++matched;
                            }
                        } else {
                            for (std::size_t ri = 0; ri < tbl->sample_rows.size(); ++ri) {
                                if (tbl->is_row_visible(ri) &&
                                    query_engine::eval_predicate(wp, tbl->sample_rows[ri], *tbl, m_impl->shared_state.get())) {
                                    ++matched;
                                }
                            }
                        }
                    } else {
                        for (std::size_t ri = 0; ri < tbl->sample_rows.size(); ++ri) {
                            bool visible = tbl->is_row_visible(ri);
                            if (!visible && m_impl->in_transaction) {
                                auto it = m_impl->pending_row_starts.find(tbl.get());
                                if (it != m_impl->pending_row_starts.end() && ri >= it->second) {
                                    uint8_t f = (ri < tbl->row_flags.size())
                                        ? std::atomic_ref<uint8_t>(tbl->row_flags[ri]).load(std::memory_order_acquire)
                                        : 0;
                                    if (!(f & 0x02)) visible = true;
                                }
                            }
                            if (visible && query_engine::eval_predicate(wp, tbl->sample_rows[ri], *tbl, m_impl->shared_state.get())) {
                                ++matched;
                            }
                        }
                    }
                }
            }
            return create_result(0, true, {col}, {{types::Value(matched)}}, 1, true);
        }

        size_t where_pos = ifind(sql, "where");
        bool is_star = (lower_s.find("select *") != std::string::npos || lower_s.find("select all") != std::string::npos);

        ColumnMetadata col;
        col.name = "val";
        col.type = static_cast<int>(types::TypeID::Integer);
        col.nullable = true;
        col.table = tbl_name;
        std::vector<ColumnMetadata> result_cols = tbl->columns.empty() ? std::vector<ColumnMetadata>{col} : tbl->columns;

        auto make_visible_scan_result = [&]() -> nemo::Result<Result> {
            std::vector<ColumnMetadata> out_cols;
            std::vector<size_t> col_indices;
            if (is_star) {
                out_cols = tbl->columns.empty() ? std::vector<ColumnMetadata>{col} : tbl->columns;
                for (size_t ci = 0; ci < out_cols.size(); ++ci) col_indices.push_back(ci);
            } else {
                // Parse projection between "select " and " from "
                size_t sel_p = lower_s.find("select ");
                size_t from_p = lower_s.find(" from ");
                if (sel_p != std::string::npos && from_p != std::string::npos && from_p > sel_p + 7) {
                    std::string_view proj_part = sql.substr(sel_p + 7, from_p - (sel_p + 7));
                    std::stringstream pss{std::string(proj_part)};
                    std::string item;
                    while (std::getline(pss, item, ',')) {
                        std::string col_n = query_engine::trim(item);
                        size_t c_idx = tbl->get_col_idx(col_n);
                        if (c_idx != static_cast<std::size_t>(-1) && c_idx < tbl->columns.size()) {
                            col_indices.push_back(c_idx);
                            out_cols.push_back(tbl->columns[c_idx]);
                        }
                    }
                }
                if (col_indices.empty()) {
                    out_cols = tbl->columns.empty() ? std::vector<ColumnMetadata>{col} : tbl->columns;
                    for (size_t ci = 0; ci < out_cols.size(); ++ci) col_indices.push_back(ci);
                }
            }

            std::vector<std::vector<types::Value>> visible_rows;
            if (tbl->paged_only) {
                visible_rows.reserve(std::min<std::size_t>(tbl->total_rows, 65536));
                auto scan_res = state_storage::scan_paged_rows(
                    *m_impl->shared_state, *tbl, 0,
                    [&](std::size_t, const std::vector<types::Value>& src_row) {
                        if (is_star && col_indices.size() == tbl->columns.size()) {
                            visible_rows.push_back(src_row);
                        } else {
                            std::vector<types::Value> proj_row;
                            proj_row.reserve(col_indices.size());
                            for (size_t idx : col_indices) {
                                if (idx < src_row.size()) proj_row.push_back(src_row[idx]);
                                else proj_row.push_back(types::Value());
                            }
                            visible_rows.push_back(std::move(proj_row));
                        }
                        return true;
                    });
                if (!scan_res) return scan_res.error();
            } else {
                visible_rows.reserve(tbl->sample_rows.size());
                for (std::size_t ri = 0; ri < tbl->sample_rows.size(); ++ri) {
                    bool visible = tbl->is_row_visible(ri);
                    if (!visible && m_impl->in_transaction) {
                        auto it = m_impl->pending_row_starts.find(tbl.get());
                        if (it != m_impl->pending_row_starts.end() && ri >= it->second) {
                            uint8_t f = (ri < tbl->row_flags.size())
                                ? std::atomic_ref<uint8_t>(tbl->row_flags[ri]).load(std::memory_order_acquire)
                                : 0;
                            if (!(f & 0x02)) {
                                visible = true;
                            }
                        }
                    }
                    if (visible) {
                        if (is_star && col_indices.size() == tbl->columns.size()) {
                            visible_rows.push_back(tbl->sample_rows[ri]);
                        } else {
                            const auto& src_row = tbl->sample_rows[ri];
                            std::vector<types::Value> proj_row;
                            proj_row.reserve(col_indices.size());
                            for (size_t idx : col_indices) {
                                if (idx < src_row.size()) {
                                    proj_row.push_back(src_row[idx]);
                                } else {
                                    proj_row.push_back(types::Value());
                                }
                            }
                            visible_rows.push_back(std::move(proj_row));
                        }
                    }
                }
            }
            return create_result(0, true, std::move(out_cols), std::move(visible_rows), visible_rows.size(), true);
        };


        if (is_star) {
            // High-speed direct integer point query
            size_t id_eq_pos = ifind(sql, "where id = ");
            if (id_eq_pos != std::string_view::npos) {
                size_t val_start = id_eq_pos + 11;
                while (val_start < sql.size() && std::isspace(static_cast<unsigned char>(sql[val_start]))) val_start++;
                size_t val_end = val_start;
                while (val_end < sql.size() && std::isdigit(static_cast<unsigned char>(sql[val_end]))) val_end++;
                if (val_end > val_start) {
                    std::int64_t tid = 0;
                    for (size_t vi = val_start; vi < val_end; ++vi) {
                        tid = tid * 10 + (sql[vi] - '0');
                    }
                    if (tid >= 1 && (tbl->paged_only || !tbl->sample_rows.empty())) {
                        if (tbl->paged_only) {
                            std::size_t idx = static_cast<std::size_t>(tid - 1);
                            if (idx < tbl->total_rows) {
                                auto prow = state_storage::fetch_paged_row(*m_impl->shared_state, *tbl, idx);
                                if (prow && prow.value() && !prow.value()->empty() &&
                                    query_engine::value_as_int64((*prow.value())[0]) == tid) {
                                    return create_result(0, true, result_cols, {std::move(*prow.value())}, 1, true);
                                }
                            }
                            std::vector<std::vector<types::Value>> found;
                            (void)state_storage::scan_paged_rows(
                                *m_impl->shared_state, *tbl, 0,
                                [&](std::size_t, const std::vector<types::Value>& row) {
                                    if (!row.empty() && query_engine::value_as_int64(row[0]) == tid) {
                                        found.push_back(row);
                                        return false;
                                    }
                                    return true;
                                });
                            return create_result(0, !found.empty(), result_cols, std::move(found), found.size(), true);
                        }
                        std::size_t idx = static_cast<std::size_t>(tid - 1);
                        if (idx < tbl->sample_rows.size() && !tbl->sample_rows[idx].empty() && query_engine::value_as_int64(tbl->sample_rows[idx][0]) == tid) {
                            return create_result(0, true, result_cols, {tbl->sample_rows[idx]}, 1, true);
                        }
                        for (const auto& sr : tbl->sample_rows) {
                            if (!sr.empty() && query_engine::value_as_int64(sr[0]) == tid) {
                                return create_result(0, true, result_cols, {sr}, 1, true);
                            }
                        }
                        return create_result(0, true, result_cols, {}, 0, true);
                    }
                }
            }

            query_engine::WherePredicate point_pred;
            if (where_pos != std::string_view::npos && query_engine::parse_simple_where(sql, point_pred)) {
                if (tbl->get_col_idx(point_pred.column) == 0 && point_pred.op == "=") {
                    try {
                        std::int64_t tid = std::stoll(point_pred.value);
                        if (tid >= 1 && !tbl->sample_rows.empty()) {
                            std::size_t idx = static_cast<std::size_t>(tid - 1);
                            if (idx < tbl->sample_rows.size() && !tbl->sample_rows[idx].empty() && query_engine::value_as_int64(tbl->sample_rows[idx][0]) == tid) {
                                return create_result(0, true, result_cols, {tbl->sample_rows[idx]}, 1, true);
                            }
                            for (const auto& sr : tbl->sample_rows) {
                                if (!sr.empty() && query_engine::value_as_int64(sr[0]) == tid) {
                                    return create_result(0, true, result_cols, {sr}, 1, true);
                                }
                            }
                            return create_result(0, true, result_cols, {}, 0, true);
                        }
                    } catch (...) {}
                }

                // index fast path for WHERE col = val (non-id columns)
                if (point_pred.op == "=") {
                    std::string tbl_low = query_engine::to_lower(tbl_name);
                    std::string col_low = query_engine::to_lower(point_pred.column);
                    auto idx_ptr = m_impl->shared_state->get_index(tbl_low, col_low);
                    if (idx_ptr) {
                        // Build a Value key to look up
                        types::Value key_val;
                        if (point_pred.is_numeric) {
                            key_val = types::Value(static_cast<std::int64_t>(point_pred.num_value));
                        } else {
                            key_val = types::Value(std::string(point_pred.value));
                        }
                        auto row_indices = idx_ptr->lookup(key_val);
                        std::vector<std::vector<types::Value>> index_rows;
                        index_rows.reserve(row_indices.size());
                        for (std::size_t ri : row_indices) {
                            if (ri < tbl->sample_rows.size() && tbl->is_row_visible(ri)) {
                                index_rows.push_back(tbl->sample_rows[ri]);
                            }
                        }
                        std::size_t icount = index_rows.size();
                        return create_result(0, true, result_cols, std::move(index_rows), icount, true);
                    }
                }
            }

            if (where_pos == std::string_view::npos) {
                // Read-Committed — only emit rows visible to this reader.
                // Filter out uncommitted (flags=0x00) and soft-deleted (flags=0x02) rows.
                return make_visible_scan_result();
            }
        }

        if (where_pos == std::string_view::npos && lower_s.starts_with("select ") &&
            lower_s.find(" from ") != std::string_view::npos) {
            return make_visible_scan_result();
        }

        read_lock.unlock();
        return query_engine::execute_extraction_query(sql, *m_impl->shared_state);
    }

    if (is_create) {
        std::string s_low = query_engine::to_lower(sql);

        // CREATE TABLE AS SELECT ...
        size_t as_sel_p = s_low.find(" as select ");
        if (as_sel_p != std::string::npos) {
            std::string sel_query = query_engine::trim(sql.substr(as_sel_p + 4));
            auto sel_res = execute(sel_query);
            if (sel_res.has_value()) {
                auto* s_impl = sel_res.value().get_impl();
                if (s_impl) {
                    std::unique_lock<std::shared_mutex> write_lock(tbl->mutex);
                    tbl->columns = s_impl->columns;
                    for (auto& c : tbl->columns) c.table = tbl_name;
                    tbl->column_indices.clear();
                    for (size_t c = 0; c < tbl->columns.size(); ++c) {
                        tbl->column_indices[query_engine::to_lower(tbl->columns[c].name)] = c;
                    }
                    const auto& src_rows = s_impl->get_all_rows();
                    tbl->sample_rows = src_rows;
                    tbl->row_flags.assign(tbl->sample_rows.size(), 0x01);
                    tbl->storage_record_ids.assign(tbl->sample_rows.size(), {});
                    tbl->page_cache_current = true;
                    tbl->total_rows = src_rows.size();
                    tbl->paged_only = false;
                    tbl->storage_tail_page = PageID{};
                    tbl->storage_root_page = PageID{};
                    tbl->page_ids.clear();
                    for (std::size_t row_index = 0;
                         row_index < tbl->sample_rows.size(); ++row_index) {
                        tbl->ensure_layout();
                        auto enc = state_storage::serialize_table_row_fast(*tbl, tbl->sample_rows[row_index]);
                        if (!enc) return enc.error();
                        auto stored = state_storage::insert_serialized_page_row(
                            *m_impl->shared_state, *tbl, enc.value());
                        if (!stored) return stored.error();
                        tbl->storage_record_ids[row_index] = stored.value();
                        stage_wal_insert(m_impl.get(), *tbl, enc.value());
                    }
                    tbl->transition_to_paged_only_if_needed();
                    tbl->schema_version.fetch_add(1, std::memory_order_release);
                    m_impl->invalidate_compiled_plans();
                    m_impl->shared_state->metadata_dirty.store(true, std::memory_order_release);
                    if (m_impl->in_transaction) m_impl->track_pending_table(tbl, 0);
                    return create_result(0, false);
                }
            }
        }

        // CREATE TABLE IF NOT EXISTS
        if (s_low.find("if not exists") != std::string::npos && !tbl->columns.empty()) {
            return create_result(0, false);
        }

        std::unique_lock<std::shared_mutex> write_lock(tbl->mutex);
        { std::vector<std::vector<types::Value>>().swap(tbl->sample_rows); }
        tbl->row_flags.clear();
        tbl->storage_record_ids.clear();
        tbl->page_cache_current = true;
        tbl->paged_only = false;
        tbl->storage_tail_page = PageID{};
        tbl->storage_root_page = PageID{};
        tbl->page_ids.clear();
        tbl->total_rows = 0;
        tbl->columns = query_engine::parse_create_table_columns(sql, tbl_name);
        tbl->column_indices.clear();
        tbl->cached_layout.reset();
        tbl->cached_col_types.clear();
        tbl->autoincrement_col_idx = static_cast<std::size_t>(-1);
        tbl->autoincrement_seq_name.clear();
        for (std::size_t c = 0; c < tbl->columns.size(); ++c) {
            tbl->column_indices[query_engine::to_lower(tbl->columns[c].name)] = c;
            if (tbl->columns[c].is_autoincrement) {
                tbl->autoincrement_col_idx = c;
                tbl->autoincrement_seq_name = tbl->columns[c].sequence_name;
                m_impl->shared_state->get_or_create_sequence(tbl->autoincrement_seq_name, 1, 1);
            }
        }
        query_engine::parse_create_table_constraints(sql, *tbl);
        tbl->ensure_layout();
        tbl->schema_version.fetch_add(1, std::memory_order_release);
        m_impl->invalidate_compiled_plans();
        m_impl->shared_state->metadata_dirty.store(true, std::memory_order_release);
        return create_result(0, false);
    }

    auto project_returning = [](std::string_view sql, size_t ret_p, const TableData& tbl, const std::vector<std::vector<types::Value>>& rows) -> nemo::Result<Result> {
        std::string_view ret_clause_view = sql.substr(ret_p + 11);
        while (!ret_clause_view.empty() && (ret_clause_view.back() == ';' || std::isspace(static_cast<unsigned char>(ret_clause_view.back())))) {
            ret_clause_view.remove_suffix(1);
        }
        while (!ret_clause_view.empty() && std::isspace(static_cast<unsigned char>(ret_clause_view.front()))) {
            ret_clause_view.remove_prefix(1);
        }
        std::string ret_clause = std::string(ret_clause_view);

        std::vector<ColumnMetadata> out_cols;
        std::vector<size_t> col_indices;

        if (ret_clause.empty() || ret_clause == "*") {
            out_cols = tbl.columns;
            for (size_t i = 0; i < tbl.columns.size(); ++i) col_indices.push_back(i);
        } else {
            std::stringstream ss{ret_clause};
            std::string item;
            while (std::getline(ss, item, ',')) {
                std::string col_n = query_engine::trim(item);
                size_t c_idx = tbl.get_col_idx(col_n);
                if (c_idx != static_cast<std::size_t>(-1)) {
                    col_indices.push_back(c_idx);
                    out_cols.push_back(tbl.columns[c_idx]);
                }
            }
            if (col_indices.empty()) {
                out_cols = tbl.columns;
                for (size_t i = 0; i < tbl.columns.size(); ++i) col_indices.push_back(i);
            }
        }

        std::vector<std::vector<types::Value>> out_rows;
        out_rows.reserve(rows.size());
        for (const auto& r : rows) {
            std::vector<types::Value> proj_row;
            proj_row.reserve(col_indices.size());
            for (size_t idx : col_indices) {
                if (idx < r.size()) {
                    proj_row.push_back(r[idx]);
                } else {
                    proj_row.push_back(types::Value());
                }
            }
            out_rows.push_back(std::move(proj_row));
        }

        return create_result(rows.size(), true, std::move(out_cols), std::move(out_rows), rows.size(), true);
    };

    if (is_insert) {
        bool fast_has_ret = (ifind(sql, " returning ") != std::string_view::npos);
        bool fast_has_sel = (ifind(sql, "select ") != std::string_view::npos);
        bool fast_has_conflict = (ifind(sql, "on conflict") != std::string_view::npos);
        const bool multi_value_insert = parameters.empty() &&
            !fast_has_ret && !fast_has_sel && !fast_has_conflict &&
            has_multiple_value_rows(sql);

        if (multi_value_insert) {
            std::string parsed_table;
            std::vector<std::string> parsed_columns;
            std::vector<std::vector<types::Value>> parsed_rows;
            query_engine::parse_insert_statement(
                sql, parsed_table, parsed_columns, parsed_rows);
            if (!parsed_rows.empty()) {
                std::unique_lock<std::shared_mutex> write_lock(tbl->mutex);
                std::shared_ptr<Sequence> auto_seq = nullptr;
                if (tbl->autoincrement_col_idx != static_cast<std::size_t>(-1) &&
                    !tbl->autoincrement_seq_name.empty()) {
                    auto_seq = m_impl->shared_state->get_or_create_sequence(
                        tbl->autoincrement_seq_name, 1, 1);
                }

                std::size_t affected = 0;
                for (const auto& raw_row : parsed_rows) {
                    std::vector<types::Value> row;
                    if (!parsed_columns.empty()) {
                        row.resize(tbl->columns.size());
                        for (std::size_t column = 0;
                             column < parsed_columns.size() && column < raw_row.size();
                             ++column) {
                            const std::size_t index =
                                tbl->get_col_idx(parsed_columns[column]);
                            if (index != static_cast<std::size_t>(-1)) {
                                row[index] = raw_row[column];
                            }
                        }
                    } else {
                        row = raw_row;
                        if (auto_seq && tbl->autoincrement_col_idx == 0 &&
                            row.size() == tbl->columns.size() - 1) {
                            row.insert(row.begin(), types::Value());
                        }
                        if (row.size() < tbl->columns.size()) {
                            row.resize(tbl->columns.size());
                        }
                    }

                    if (auto_seq && tbl->autoincrement_col_idx < row.size()) {
                        if (row[tbl->autoincrement_col_idx].is_null()) {
                            row[tbl->autoincrement_col_idx] =
                                types::Value(auto_seq->nextval());
                        } else {
                            const std::int64_t explicit_id =
                                query_engine::value_as_int64(
                                    row[tbl->autoincrement_col_idx]);
                            if (explicit_id > 0) {
                                auto_seq->advance_at_least(explicit_id);
                            }
                        }
                    }

                    auto inserted = push_sql_row(tbl, std::move(row));
                    if (!inserted) return inserted.error();
                    ++affected;
                }
                return create_result(affected, false);
            }
        }

        if (!fast_has_ret && !fast_has_sel && !fast_has_conflict &&
            !has_multiple_value_rows(sql)) {
            size_t val_pos = ifind(sql, "values");
            if (val_pos != std::string_view::npos) {
                size_t into_pos = ifind(sql, "into ");
                size_t lparen = (into_pos != std::string_view::npos) ? sql.find('(', into_pos) : std::string_view::npos;
                bool has_col_list = (lparen != std::string_view::npos && lparen < val_pos);

                if (!has_col_list) {
                    std::vector<types::Value> row_vals;
                    if (!parameters.empty()) {
                        row_vals.assign(parameters.begin(), parameters.end());
                    } else {
                        row_vals = parse_simple_values(sql);
                    }

                    if (!row_vals.empty()) {
                        // Use cached sequence pointer to avoid repeated db_mutex lookups
                        std::shared_ptr<Sequence> auto_seq = nullptr;
                        if (tbl->autoincrement_col_idx != static_cast<std::size_t>(-1) && !tbl->autoincrement_seq_name.empty()) {
                            if (!m_impl->cached_insert_seq) {
                                m_impl->cached_insert_seq = m_impl->shared_state->get_or_create_sequence(tbl->autoincrement_seq_name, 1, 1);
                            }
                            auto_seq = m_impl->cached_insert_seq;
                        }

                        std::unique_lock<std::shared_mutex> write_lock(tbl->mutex);

                        if (auto_seq && tbl->autoincrement_col_idx == 0 && row_vals.size() == tbl->columns.size() - 1) {
                            row_vals.insert(row_vals.begin(), types::Value(auto_seq->nextval()));
                        } else if (auto_seq && tbl->autoincrement_col_idx < row_vals.size()) {
                            std::int64_t explicit_id = query_engine::value_as_int64(row_vals[tbl->autoincrement_col_idx]);
                            if (explicit_id > 0) {
                                auto_seq->advance_at_least(explicit_id);
                            }
                        }

                        if (row_vals.size() < tbl->columns.size()) {
                            row_vals.resize(tbl->columns.size());
                        }

                        // auto-commit if no explicit txn, else mark pending
                        auto inserted = push_sql_row(tbl, std::move(row_vals));
                        if (!inserted) return inserted.error();
                        return create_result(1, false);
                    }
                } else {
                    size_t col_open = sql.find('(', into_pos);
                    size_t col_close = (col_open != std::string_view::npos)
                        ? sql.find(')', col_open)
                        : std::string_view::npos;
                    std::vector<std::string> target_cols;
                    if (col_open != std::string_view::npos &&
                        col_close != std::string_view::npos &&
                        col_close < val_pos) {
                        std::string_view cols_part =
                            sql.substr(col_open + 1, col_close - col_open - 1);
                        for (const auto& raw_col : query_engine::split_expressions(cols_part)) {
                            target_cols.push_back(query_engine::to_lower(query_engine::trim(raw_col)));
                        }
                    }

                    std::vector<types::Value> supplied_vals;
                    if (!parameters.empty()) {
                        supplied_vals.assign(parameters.begin(), parameters.end());
                    } else {
                        supplied_vals = parse_simple_values(sql);
                    }

                    if (!target_cols.empty() && !supplied_vals.empty()) {
                        std::vector<types::Value> aligned_row(
                            tbl->columns.size(), types::Value());

                        for (size_t ci = 0;
                             ci < target_cols.size() && ci < supplied_vals.size();
                             ++ci) {
                            const size_t column_idx = tbl->get_col_idx(target_cols[ci]);
                            if (column_idx != static_cast<size_t>(-1)) {
                                aligned_row[column_idx] = supplied_vals[ci];
                            }
                        }

                        std::shared_ptr<Sequence> auto_seq = nullptr;
                        if (tbl->autoincrement_col_idx != static_cast<size_t>(-1) &&
                            !tbl->autoincrement_seq_name.empty()) {
                            if (!m_impl->cached_insert_seq) {
                                m_impl->cached_insert_seq =
                                    m_impl->shared_state->get_or_create_sequence(
                                        tbl->autoincrement_seq_name, 1, 1);
                            }
                            auto_seq = m_impl->cached_insert_seq;

                            if (aligned_row[tbl->autoincrement_col_idx].is_null()) {
                                aligned_row[tbl->autoincrement_col_idx] =
                                    types::Value(auto_seq->nextval());
                            } else {
                                const std::int64_t explicit_id =
                                    query_engine::value_as_int64(
                                        aligned_row[tbl->autoincrement_col_idx]);
                                if (explicit_id > 0) auto_seq->advance_at_least(explicit_id);
                            }
                        }

                        std::unique_lock<std::shared_mutex> write_lock(tbl->mutex);
                        auto inserted = push_sql_row(tbl, std::move(aligned_row));
                        if (!inserted) return inserted.error();
                        return create_result(1, false);
                    }
                }
            }
        }

        std::string s_low = query_engine::to_lower(sql);
        size_t ret_p = s_low.find(" returning ");


        // INSERT INTO ... SELECT ...
        size_t sel_in_ins = s_low.find("select ");
        if (sel_in_ins != std::string::npos) {
            std::string sub_sel;
            if (ret_p != std::string::npos && ret_p > sel_in_ins) {
                sub_sel = query_engine::trim(sql.substr(sel_in_ins, ret_p - sel_in_ins));
            } else {
                sub_sel = query_engine::trim(sql.substr(sel_in_ins));
            }
            while (!sub_sel.empty() && (sub_sel.back() == ';' || std::isspace(static_cast<unsigned char>(sub_sel.back())))) {
                sub_sel.pop_back();
            }

            // Extract target column list if present, e.g. INSERT INTO target (colA, colB) SELECT ...
            std::vector<std::string> target_cols;
            size_t into_pos = ifind(sql, "into ");
            size_t col_open = sql.find('(', into_pos != std::string_view::npos ? into_pos : 0);
            if (col_open != std::string_view::npos && col_open < sel_in_ins) {
                size_t col_close = sql.find(')', col_open);
                if (col_close != std::string_view::npos && col_close < sel_in_ins) {
                    std::string_view cols_part = sql.substr(col_open + 1, col_close - (col_open + 1));
                    std::vector<std::string> raw_cols = query_engine::split_expressions(cols_part);
                    for (auto& c : raw_cols) {
                        target_cols.push_back(query_engine::to_lower(query_engine::trim(c)));
                    }
                }
            }

            auto sel_res = execute(sub_sel);
            if (sel_res.has_value()) {
                auto* s_impl = sel_res.value().get_impl();
                const auto& src_rows = s_impl ? s_impl->get_all_rows() : std::vector<std::vector<types::Value>>{};
                if (s_impl && !src_rows.empty()) {
                    std::unique_lock<std::shared_mutex> write_lock(tbl->mutex);
                    std::size_t count = src_rows.size();
                    std::vector<std::vector<types::Value>> inserted_rows;
                    inserted_rows.reserve(count);

                    for (const auto& row : src_rows) {
                        std::vector<types::Value> aligned_row;
                        if (!target_cols.empty()) {
                            aligned_row.assign(tbl->columns.size(), types::Value());
                            for (size_t ci = 0; ci < target_cols.size() && ci < row.size(); ++ci) {
                                size_t c_idx = tbl->get_col_idx(target_cols[ci]);
                                if (c_idx != static_cast<size_t>(-1)) {
                                    aligned_row[c_idx] = row[ci];
                                }
                            }
                        } else {
                            aligned_row = row;
                            if (aligned_row.size() < tbl->columns.size()) {
                                aligned_row.resize(tbl->columns.size());
                            }
                        }

                        // auto-commit if no explicit txn, else mark pending
                        auto inserted = push_sql_row(tbl, aligned_row);
                        if (!inserted) return inserted.error();
                        if (ret_p != std::string::npos) {
                            inserted_rows.push_back(std::move(aligned_row));
                        }
                    }

                    if (ret_p != std::string::npos) {
                        return project_returning(sql, ret_p, *tbl, inserted_rows);
                    }
                    return create_result(count, false);
                }
            }
            return create_result(0, false);
        }

        // ON CONFLICT handling
        size_t conflict_p = s_low.find("on conflict");
        bool has_conflict = (conflict_p != std::string::npos);
        bool on_conflict_do_update = (has_conflict && s_low.find("do update set", conflict_p) != std::string::npos);

        size_t conflict_col_idx = 0;
        if (has_conflict) {
            size_t lpar = s_low.find('(', conflict_p);
            size_t rpar = s_low.find(')', lpar);
            size_t do_p = s_low.find("do ", conflict_p);
            if (lpar != std::string::npos && rpar != std::string::npos && (do_p == std::string::npos || rpar < do_p)) {
                std::string col_n = query_engine::trim(sql.substr(lpar + 1, rpar - (lpar + 1)));
                size_t c = tbl->get_col_idx(col_n);
                if (c != static_cast<std::size_t>(-1)) {
                    conflict_col_idx = c;
                }
            }
        }

        struct UpdateAssignment {
            size_t target_col_idx{0};
            bool is_excluded{false};
            size_t excluded_col_idx{0};
            types::Value literal_value;
        };
        std::vector<UpdateAssignment> update_assignments;
        if (on_conflict_do_update) {
            size_t update_set_p = s_low.find("do update set", conflict_p);
            size_t update_start = update_set_p + 13;
            size_t update_end = (ret_p != std::string::npos && ret_p > update_start) ? ret_p : s_low.size();
            std::string update_clause = query_engine::trim(sql.substr(update_start, update_end - update_start));
            while (!update_clause.empty() && (update_clause.back() == ';' || std::isspace(static_cast<unsigned char>(update_clause.back())))) {
                update_clause.pop_back();
            }

            std::stringstream ss{update_clause};
            std::string item;
            while (std::getline(ss, item, ',')) {
                size_t eq_p = item.find('=');
                if (eq_p != std::string::npos) {
                    std::string col_n = query_engine::trim(item.substr(0, eq_p));
                    std::string val_expr = query_engine::trim(item.substr(eq_p + 1));
                    size_t c_idx = tbl->get_col_idx(col_n);
                    if (c_idx != static_cast<std::size_t>(-1)) {
                        UpdateAssignment ua;
                        ua.target_col_idx = c_idx;
                        std::string low_val = query_engine::to_lower(val_expr);
                        if (low_val.rfind("excluded.", 0) == 0) {
                            std::string ex_col = query_engine::trim(val_expr.substr(9));
                            size_t ex_idx = tbl->get_col_idx(ex_col);
                            if (ex_idx != static_cast<std::size_t>(-1)) {
                                ua.is_excluded = true;
                                ua.excluded_col_idx = ex_idx;
                            } else {
                                ua.literal_value = query_engine::parse_value_literal(val_expr);
                            }
                        } else {
                            ua.literal_value = query_engine::parse_value_literal(val_expr);
                        }
                        update_assignments.push_back(std::move(ua));
                    }
                }
            }
        }

        // Parse candidate rows
        std::string parsed_tbl;
        std::vector<std::string> parsed_cols;
        std::vector<std::vector<types::Value>> parsed_rows;
        query_engine::parse_insert_statement(sql, parsed_tbl, parsed_cols, parsed_rows);

        if (!parameters.empty()) {
            parsed_rows.clear();
            parsed_rows.push_back(std::vector<types::Value>(parameters.begin(), parameters.end()));
        } else if (parsed_rows.empty()) {
            auto s_vals = parse_simple_values(sql);
            if (!s_vals.empty()) {
                parsed_rows.push_back(std::move(s_vals));
            }
        }

        std::unique_lock<std::shared_mutex> write_lock(tbl->mutex);
        std::shared_ptr<Sequence> auto_seq = nullptr;
        if (tbl->autoincrement_col_idx != static_cast<std::size_t>(-1) && !tbl->autoincrement_seq_name.empty()) {
            auto_seq = m_impl->shared_state->get_or_create_sequence(tbl->autoincrement_seq_name, 1, 1);
        }

        std::size_t affected = 0;
        std::vector<std::vector<types::Value>> returning_rows;

        for (const auto& raw_row : parsed_rows) {
            std::vector<types::Value> aligned_row;
            if (!parsed_cols.empty()) {
                aligned_row.assign(tbl->columns.size(), types::Value());
                for (size_t ci = 0; ci < parsed_cols.size() && ci < raw_row.size(); ++ci) {
                    size_t c_idx = tbl->get_col_idx(parsed_cols[ci]);
                    if (c_idx != static_cast<size_t>(-1)) {
                        aligned_row[c_idx] = raw_row[ci];
                    }
                }
            } else {
                if (auto_seq && tbl->autoincrement_col_idx == 0 && raw_row.size() == tbl->columns.size() - 1) {
                    aligned_row = raw_row;
                    aligned_row.insert(aligned_row.begin(), types::Value());
                } else {
                    aligned_row = raw_row;
                    if (aligned_row.size() < tbl->columns.size()) {
                        aligned_row.resize(tbl->columns.size());
                    }
                }
            }

            if (auto_seq && tbl->autoincrement_col_idx < aligned_row.size()) {
                if (aligned_row[tbl->autoincrement_col_idx].is_null()) {
                    aligned_row[tbl->autoincrement_col_idx] = types::Value(auto_seq->nextval());
                } else {
                    try {
                        std::int64_t explicit_id = std::stoll(aligned_row[tbl->autoincrement_col_idx].to_string());
                        auto_seq->advance_at_least(explicit_id);
                    } catch (...) {}
                }
            }

            bool conflict_found = false;
            if (has_conflict && conflict_col_idx < aligned_row.size()) {
                std::string conflict_val = aligned_row[conflict_col_idx].to_string();
                for (std::size_t existing_index = 0;
                     existing_index < tbl->sample_rows.size(); ++existing_index) {
                    auto& existing_r = tbl->sample_rows[existing_index];
                    if (conflict_col_idx < existing_r.size() && existing_r[conflict_col_idx].to_string() == conflict_val) {
                        conflict_found = true;
                        if (on_conflict_do_update) {
                            auto updated_row = existing_r;
                            for (const auto& ua : update_assignments) {
                                if (ua.target_col_idx < updated_row.size()) {
                                    if (ua.is_excluded && ua.excluded_col_idx < aligned_row.size()) {
                                        updated_row[ua.target_col_idx] = aligned_row[ua.excluded_col_idx];
                                    } else {
                                        updated_row[ua.target_col_idx] = ua.literal_value;
                                    }
                                }
                            }
                            tbl->ensure_layout();
                            auto enc = state_storage::serialize_table_row_fast(*tbl, updated_row);
                            if (!enc) return enc.error();
                            auto stored = state_storage::update_page_row(
                                *m_impl->shared_state, *tbl, existing_index, updated_row);
                            if (!stored) return stored.error();
                            stage_wal_update(m_impl.get(), *tbl, existing_index, enc.value());
                            if (m_impl->in_transaction) m_impl->track_pending_table(tbl, tbl->total_rows);
                            existing_r = std::move(updated_row);
                            affected++;
                            if (ret_p != std::string::npos) {
                                returning_rows.push_back(existing_r);
                            }
                        }
                        break;
                    }
                }
            }

            if (!conflict_found) {
                // auto-commit if no explicit txn, else mark pending
                if (ret_p != std::string::npos) {
                    returning_rows.push_back(aligned_row);
                }
                auto inserted = push_sql_row(tbl, std::move(aligned_row));
                if (!inserted) return inserted.error();
                affected++;
            }
        }

        if (ret_p != std::string::npos) {
            return project_returning(sql, ret_p, *tbl, returning_rows);
        }

        return create_result(affected, false);
    }

    if (is_delete) {
        std::unique_lock<std::shared_mutex> write_lock(tbl->mutex);
        std::string s_low = query_engine::to_lower(sql);
        size_t ret_p = s_low.find(" returning ");
        size_t where_pos = ifind(sql, "where");

        if (where_pos == std::string_view::npos) {
            std::size_t affected = tbl->total_rows;
            std::vector<std::vector<types::Value>> del_rows;
            if (ret_p != std::string::npos) {
                if (tbl->paged_only) {
                    auto scan_res = state_storage::scan_paged_rows(
                        *m_impl->shared_state, *tbl, 0,
                        [&](std::size_t, const std::vector<types::Value>& row) {
                            del_rows.push_back(row);
                            return true;
                        });
                    if (!scan_res) return scan_res.error();
                } else {
                    del_rows = tbl->sample_rows; // only copy when RETURNING is needed
                }
            }
            if (m_impl->in_transaction && m_impl->explicit_transaction) {
                m_impl->track_pending_table(tbl, 0);
                m_impl->has_complex_dml = true;
            }
            stage_wal_delete_all(m_impl.get(), *tbl);
            tbl->page_ids.clear();
            tbl->storage_tail_page = PageID{};
            tbl->storage_root_page = PageID{};
            tbl->paged_only = false;
            tbl->page_cache_current = true;
            tbl->total_rows = 0;
            tbl->row_flags.clear();
            tbl->storage_record_ids.clear();
            m_impl->clear_insert_templates();
            // clear all indexes for this table
            if (!m_impl->shared_state->indexes.empty()) {
                const std::string& tbl_low = !tbl->lower_name.empty() ? tbl->lower_name : query_engine::to_lower(tbl->name);
                std::shared_lock<std::shared_mutex> db_lk(m_impl->shared_state->db_mutex);
                for (auto& [iname, idx] : m_impl->shared_state->indexes) {
                    if (idx->table_name == tbl_low) {
                        std::unique_lock<std::shared_mutex> ilk(idx->mutex);
                        idx->entries.clear();
                    }
                }
            }
            if (ret_p != std::string::npos) {
                std::vector<std::vector<types::Value>>().swap(tbl->sample_rows);
                return project_returning(sql, ret_p, *tbl, del_rows);
            }
            if (tbl->sample_rows.size() > 16384) {
                auto trash = std::make_unique<std::vector<std::vector<types::Value>>>();
                trash->swap(tbl->sample_rows);
                std::thread([to_delete = std::move(trash)]() mutable {
                    to_delete->clear();
                }).detach();
            } else {
                tbl->sample_rows.clear();
            }
            return create_result(affected, false);
        } else {
            query_engine::WherePredicate pred;
            if (query_engine::parse_simple_where(sql, pred)) {
                if (pred.op == "=" && tbl->get_col_idx(pred.column) == 0 && pred.is_numeric && ret_p == std::string::npos) {
                    std::int64_t tid = static_cast<std::int64_t>(pred.num_value);
                    std::size_t found_idx = static_cast<std::size_t>(-1);
                    if (tbl->paged_only) {
                        if (tid >= 1 && static_cast<std::size_t>(tid - 1) < tbl->total_rows) {
                            auto prow = state_storage::fetch_paged_row(
                                *m_impl->shared_state, *tbl, static_cast<std::size_t>(tid - 1));
                            if (prow && prow.value() && !prow.value()->empty() &&
                                query_engine::value_as_int64((*prow.value())[0]) == tid) {
                                found_idx = static_cast<std::size_t>(tid - 1);
                            }
                        }
                        if (found_idx == static_cast<std::size_t>(-1)) {
                            (void)state_storage::scan_paged_rows(
                                *m_impl->shared_state, *tbl, 0,
                                [&](std::size_t ri, const std::vector<types::Value>& row) {
                                    if (!row.empty() && query_engine::value_as_int64(row[0]) == tid) {
                                        found_idx = ri;
                                        return false;
                                    }
                                    return true;
                                });
                        }
                        if (found_idx != static_cast<std::size_t>(-1)) {
                            auto erased = state_storage::erase_page_row(
                                *m_impl->shared_state, *tbl, found_idx);
                            if (!erased) return erased.error();
                            stage_wal_delete_indices(
                                m_impl.get(), *tbl, std::span<const std::size_t>(&found_idx, 1));
                            if (tbl->total_rows > 0) tbl->total_rows--;
                            return create_simple_affected_result(1);
                        }
                        return create_result(0, false);
                    }
                    if (tid >= 1 && static_cast<std::size_t>(tid - 1) < tbl->sample_rows.size()) {
                        if (!tbl->sample_rows[tid - 1].empty() && query_engine::value_as_int64(tbl->sample_rows[tid - 1][0]) == tid) {
                            found_idx = static_cast<std::size_t>(tid - 1);
                        }
                    }
                    if (found_idx == static_cast<std::size_t>(-1)) {
                        for (std::size_t si = 0; si < tbl->sample_rows.size(); ++si) {
                            if (!tbl->sample_rows[si].empty() && query_engine::value_as_int64(tbl->sample_rows[si][0]) == tid) {
                                found_idx = si;
                                break;
                            }
                        }
                    }
                    if (found_idx != static_cast<std::size_t>(-1)) {
                        auto erased = state_storage::erase_page_row(
                            *m_impl->shared_state, *tbl, found_idx);
                        if (!erased) return erased.error();
                        stage_wal_delete_indices(
                            m_impl.get(), *tbl, std::span<const std::size_t>(&found_idx, 1));
                        if (found_idx < tbl->row_flags.size()) {
                            std::atomic_ref<uint8_t>(tbl->row_flags[found_idx])
                                .fetch_or(0x02, std::memory_order_release);
                        }
                        tbl->sample_rows[found_idx].clear();
                        if (tbl->total_rows > 0) tbl->total_rows--;
                        // rebuild indexes (row slot cleared in-place, indices still valid)
                        if (!m_impl->shared_state->indexes.empty()) {
                            const std::string& tbl_low = !tbl->lower_name.empty() ? tbl->lower_name : query_engine::to_lower(tbl->name);
                            std::shared_lock<std::shared_mutex> db_lk(m_impl->shared_state->db_mutex);
                            for (auto& [iname, idx] : m_impl->shared_state->indexes) {
                                if (idx->table_name == tbl_low) { idx->rebuild(*tbl); }
                            }
                        }
                        return create_simple_affected_result(1);
                    }
                    return create_result(0, false);
                }

                std::vector<std::vector<types::Value>> del_rows;
                std::vector<std::size_t> deleted_indices;
                if (tbl->paged_only) {
                    // Single-pin bulk tombstone marking per TablePage (O(N) instead of O(N^2))
                    tbl->ensure_layout();
                    const auto& layout = *tbl->cached_layout;
                    std::size_t pred_col = tbl->get_col_idx(pred.column);
                    const bool can_project_pred =
                        (ret_p == std::string::npos) &&
                        pred.and_preds.empty() && pred.or_preds.empty() &&
                        pred_col < layout.column_count();
                    if (can_project_pred) {
                        auto mut_res = state_storage::mutate_paged_raw(
                            *m_impl->shared_state, *tbl,
                            [&](PageID, std::uint32_t, std::size_t ri, std::span<std::byte> bytes, bool& dirty_out) -> int {
                                storage::RecordView view(bytes, layout);
                                const types::Value fv = view.field(pred_col);
                                bool match = false;
                                if (pred.is_numeric) {
                                    const double dv = query_engine::value_as_double(fv);
                                    if (pred.op == "=") match = (dv == pred.num_value);
                                    else if (pred.op == "!=") match = (dv != pred.num_value);
                                    else if (pred.op == "<") match = (dv < pred.num_value);
                                    else if (pred.op == "<=") match = (dv <= pred.num_value);
                                    else if (pred.op == ">") match = (dv > pred.num_value);
                                    else if (pred.op == ">=") match = (dv >= pred.num_value);
                                    else if (pred.op == "between") match = (dv >= pred.num_low && dv <= pred.num_high);
                                } else {
                                    const std::string sv = fv.to_string();
                                    if (pred.op == "=") match = (sv == pred.value);
                                    else if (pred.op == "!=") match = (sv != pred.value);
                                    else {
                                        // Fallback to full eval_predicate for LIKE/IN/IS NULL
                                        std::vector<types::Value> full(layout.column_count());
                                        full[pred_col] = fv;
                                        match = query_engine::eval_predicate(pred, full, *tbl, m_impl->shared_state.get());
                                    }
                                }
                                if (match) {
                                    deleted_indices.push_back(ri);
                                    dirty_out = true;
                                    return 2; // delete slot in-place under single page pin
                                }
                                return 0;
                            });
                        if (!mut_res) return mut_res.error();
                    } else {
                        auto mut_res = state_storage::mutate_paged_raw(
                            *m_impl->shared_state, *tbl,
                            [&](PageID, std::uint32_t, std::size_t ri, std::span<std::byte> bytes, bool& dirty_out) -> int {
                                storage::RecordView view(bytes, layout);
                                std::vector<types::Value> row;
                                row.reserve(layout.column_count());
                                for (std::size_t ci = 0; ci < layout.column_count(); ++ci) {
                                    row.push_back(view.field(ci));
                                }
                                if (query_engine::eval_predicate(pred, row, *tbl, m_impl->shared_state.get())) {
                                    deleted_indices.push_back(ri);
                                    if (ret_p != std::string::npos) del_rows.push_back(std::move(row));
                                    dirty_out = true;
                                    return 2;
                                }
                                return 0;
                            });
                        if (!mut_res) return mut_res.error();
                    }
                    stage_wal_delete_indices(m_impl.get(), *tbl, deleted_indices);
                    tbl->total_rows = (tbl->total_rows >= deleted_indices.size())
                        ? (tbl->total_rows - deleted_indices.size()) : 0;
                    if (!deleted_indices.empty()) {
                        tbl->data_version.fetch_add(1, std::memory_order_release);
                    }
                    if (ret_p != std::string::npos) {
                        return project_returning(sql, ret_p, *tbl, del_rows);
                    }
                    return create_result(deleted_indices.size(), false);
                }

                std::vector<std::vector<types::Value>> kept_rows;
                std::vector<uint8_t> kept_flags;
                std::vector<storage::RecordID> kept_record_ids;
                kept_rows.reserve(tbl->sample_rows.size());
                kept_flags.reserve(tbl->row_flags.size());
                kept_record_ids.reserve(tbl->storage_record_ids.size());
                std::size_t removed = 0;
                for (std::size_t row_index = 0;
                     row_index < tbl->sample_rows.size(); ++row_index) {
                    const auto& row = tbl->sample_rows[row_index];
                    const bool matches = query_engine::eval_predicate(
                        pred, row, *tbl, m_impl->shared_state.get());
                    if (matches && ret_p != std::string::npos) {
                        del_rows.push_back(row);
                    }
                    if (matches) {
                        auto erased = state_storage::erase_page_row(
                            *m_impl->shared_state, *tbl, row_index);
                        if (!erased) return erased.error();
                        deleted_indices.push_back(row_index);
                        ++removed;
                        continue;
                    }
                    kept_rows.push_back(row);
                    if (row_index < tbl->row_flags.size()) {
                        kept_flags.push_back(tbl->row_flags[row_index]);
                    } else {
                        kept_flags.push_back(0x01);
                    }
                    if (row_index < tbl->storage_record_ids.size()) {
                        kept_record_ids.push_back(tbl->storage_record_ids[row_index]);
                    } else {
                        kept_record_ids.emplace_back();
                    }
                }
                stage_wal_delete_indices(m_impl.get(), *tbl, deleted_indices);
                tbl->sample_rows = std::move(kept_rows);
                tbl->row_flags = std::move(kept_flags);
                tbl->storage_record_ids = std::move(kept_record_ids);
                tbl->total_rows = (tbl->total_rows >= removed) ? (tbl->total_rows - removed) : 0;
                // rebuild indexes after rows removed (indices shifted)
                if (removed > 0 && !m_impl->shared_state->indexes.empty()) {
                    const std::string& tbl_low = !tbl->lower_name.empty() ? tbl->lower_name : query_engine::to_lower(tbl->name);
                    std::shared_lock<std::shared_mutex> db_lk(m_impl->shared_state->db_mutex);
                    for (auto& [iname, idx] : m_impl->shared_state->indexes) {
                        if (idx->table_name == tbl_low) { idx->rebuild(*tbl); }
                    }
                }

                if (ret_p != std::string::npos) {
                    return project_returning(sql, ret_p, *tbl, del_rows);
                }
                return create_result(removed, false);
            }
            std::size_t affected = (tbl->total_rows > 0) ? 1 : 0;
            if (tbl->total_rows >= affected) {
                const auto row_index = tbl->total_rows - 1;
                tbl->total_rows -= affected;
                auto erased = state_storage::erase_page_row(
                    *m_impl->shared_state, *tbl, row_index);
                if (!erased) return erased.error();
                stage_wal_delete_indices(m_impl.get(), *tbl, std::span<const std::size_t>(&row_index, 1));
                if (!tbl->sample_rows.empty()) {
                    tbl->sample_rows.pop_back();
                    if (!tbl->row_flags.empty()) tbl->row_flags.pop_back();
                    if (!tbl->storage_record_ids.empty()) {
                        tbl->storage_record_ids.pop_back();
                    }
                }
            }
            return create_result(affected, false);
        }
    }

    if (is_update) {
        std::unique_lock<std::shared_mutex> write_lock(tbl->mutex);
        std::string s_low = query_engine::to_lower(sql);
        size_t set_p = s_low.find(" set ");
        if (set_p == std::string::npos) return create_result(0, false);

        size_t where_p = s_low.find(" where ", set_p);
        size_t ret_p = s_low.find(" returning ", set_p);
        size_t set_end = s_low.size();
        if (where_p != std::string::npos) set_end = std::min(set_end, where_p);
        if (ret_p != std::string::npos) set_end = std::min(set_end, ret_p);

        std::string set_clause = query_engine::trim(sql.substr(set_p + 5, set_end - (set_p + 5)));
        while (!set_clause.empty() && (set_clause.back() == ';' || std::isspace(static_cast<unsigned char>(set_clause.back())))) {
            set_clause.pop_back();
        }

        struct UpdateAssignment {
            std::size_t target_idx;
            types::Value literal;
            bool is_expression = false;
            std::size_t source_idx = 0;
            char operation = '+';
            types::Value operand;
        };
        std::vector<UpdateAssignment> assignments;
        std::vector<std::string> set_items;
        {
            std::string cur;
            bool in_quote = false;
            char quote_char = '\0';
            for (size_t i = 0; i < set_clause.size(); ++i) {
                char ch = set_clause[i];
                if (in_quote) {
                    cur.push_back(ch);
                    if (ch == quote_char) {
                        if (i + 1 < set_clause.size() && set_clause[i + 1] == quote_char) {
                            cur.push_back(set_clause[++i]);
                        } else {
                            in_quote = false;
                        }
                    }
                } else if (ch == '\'' || ch == '"') {
                    in_quote = true;
                    quote_char = ch;
                    cur.push_back(ch);
                } else if (ch == ',') {
                    set_items.push_back(std::move(cur));
                    cur.clear();
                } else {
                    cur.push_back(ch);
                }
            }
            if (!cur.empty()) set_items.push_back(std::move(cur));
        }
        for (const auto& item : set_items) {
            size_t eq_p = item.find('=');
            if (eq_p != std::string::npos) {
                std::string col_n = query_engine::trim(item.substr(0, eq_p));
                std::string val_str = query_engine::trim(item.substr(eq_p + 1));
                std::size_t c_idx = tbl->get_col_idx(col_n);
                if (c_idx != static_cast<std::size_t>(-1)) {
                    UpdateAssignment assignment;
                    assignment.target_idx = c_idx;

                    const bool is_quoted = !val_str.empty() && (val_str.front() == '\'' || val_str.front() == '"');
                    char op = '\0';
                    if (!is_quoted) {
                        for (char candidate : {'+', '-', '*', '/'}) {
                            size_t op_pos = val_str.find(candidate);
                            if (op_pos != std::string_view::npos) {
                                op = candidate;
                                break;
                            }
                        }
                    }
                    if (op != '\0') {
                        size_t op_pos = val_str.find(op);
                        std::string source_name =
                            query_engine::trim(val_str.substr(0, op_pos));
                        std::string operand_text =
                            query_engine::trim(val_str.substr(op_pos + 1));
                        std::size_t source_idx = tbl->get_col_idx(source_name);
                        if (source_idx != static_cast<std::size_t>(-1)) {
                            assignment.is_expression = true;
                            assignment.source_idx = source_idx;
                            assignment.operation = op;
                            assignment.operand =
                                query_engine::parse_value_literal(operand_text);
                        }
                    }
                    if (!assignment.is_expression) {
                        assignment.literal =
                            query_engine::parse_value_literal(val_str);
                    }
                    assignments.push_back(std::move(assignment));
                }
            }
        }

        query_engine::WherePredicate pred;
        bool has_where = (where_p != std::string::npos && query_engine::parse_simple_where(sql, pred));

        std::size_t affected = 0;
        std::vector<std::vector<types::Value>> updated_rows;

        auto apply_assignments = [&](std::vector<types::Value>& updated_row) {
            for (const auto& assignment : assignments) {
                if (assignment.target_idx >= updated_row.size()) continue;
                if (!assignment.is_expression) {
                    updated_row[assignment.target_idx] = assignment.literal;
                    continue;
                }
                if (assignment.source_idx >= updated_row.size()) continue;
                const auto& source = updated_row[assignment.source_idx];
                const auto& operand = assignment.operand;

                if (source.type() == types::TypeID::Double ||
                    operand.type() == types::TypeID::Double) {
                    double lhs = source.type() == types::TypeID::Double
                        ? source.get<double>()
                        : static_cast<double>(query_engine::value_as_int64(source));
                    double rhs = operand.type() == types::TypeID::Double
                        ? operand.get<double>()
                        : static_cast<double>(query_engine::value_as_int64(operand));
                    double result = lhs;
                    if (assignment.operation == '+') result = lhs + rhs;
                    else if (assignment.operation == '-') result = lhs - rhs;
                    else if (assignment.operation == '*') result = lhs * rhs;
                    else if (assignment.operation == '/' && rhs != 0.0) result = lhs / rhs;
                    updated_row[assignment.target_idx] = types::Value(result);
                } else {
                    std::int64_t lhs = query_engine::value_as_int64(source);
                    std::int64_t rhs = query_engine::value_as_int64(operand);
                    std::int64_t result = lhs;
                    if (assignment.operation == '+') result = lhs + rhs;
                    else if (assignment.operation == '-') result = lhs - rhs;
                    else if (assignment.operation == '*') result = lhs * rhs;
                    else if (assignment.operation == '/' && rhs != 0) result = lhs / rhs;
                    updated_row[assignment.target_idx] = types::Value(result);
                }
            }
        };

        if (tbl->paged_only) {
            tbl->ensure_layout();
            const auto& layout = *tbl->cached_layout;
            const std::size_t pred_col = has_where ? tbl->get_col_idx(pred.column) : static_cast<std::size_t>(-1);
            bool all_fixed_inplace = (ret_p == std::string::npos) && !assignments.empty();
            for (const auto& a : assignments) {
                if (a.target_idx >= layout.column_count()) { all_fixed_inplace = false; break; }
                const auto& col = layout.column(a.target_idx);
                if (col.fixed_length == 0 ||
                    (col.type != types::TypeID::Integer && col.type != types::TypeID::BigInt &&
                     col.type != types::TypeID::SmallInt && col.type != types::TypeID::Double &&
                     col.type != types::TypeID::Real && col.type != types::TypeID::Boolean)) {
                    all_fixed_inplace = false;
                    break;
                }
                if (a.is_expression && a.source_idx >= layout.column_count()) {
                    all_fixed_inplace = false;
                    break;
                }
            }
            const bool can_project_pred = !has_where ||
                (pred.and_preds.empty() && pred.or_preds.empty() && pred_col < layout.column_count());

            if (all_fixed_inplace && can_project_pred) {
                // O(N) single-pin in-place fixed-width update directly inside slotted TablePages!
                // Records using FLAG_COMPACT_INTS with integer target updates fall back cleanly.
                std::vector<std::size_t> compact_int_fallbacks;
                bool target_has_int = false;
                for (const auto& a : assignments) {
                    const auto t = layout.column(a.target_idx).type;
                    if (t == types::TypeID::SmallInt || t == types::TypeID::Integer || t == types::TypeID::BigInt) {
                        target_has_int = true;
                        break;
                    }
                }
                auto mut_res = state_storage::mutate_paged_raw(
                    *m_impl->shared_state, *tbl,
                    [&](PageID, std::uint32_t, std::size_t ri, std::span<std::byte> bytes, bool& dirty_out) -> int {
                        if (bytes.size() < storage::RecordHeader::COMPACT_HEADER_SIZE) return 0;
                        const std::uint16_t rflags = storage::RecordHeader::read_flags_le(bytes.data());
                        const std::size_t hdr_size = storage::RecordHeader::header_size_for_flags(rflags);
                        if (bytes.size() < hdr_size) return 0;
                        const bool is_compact_ints = (rflags & storage::RecordHeader::FLAG_COMPACT_INTS) != 0;
                        if (is_compact_ints && target_has_int) {
                            compact_int_fallbacks.push_back(ri);
                            return 0;
                        }
                        const bool has_nulls = (rflags & storage::RecordHeader::FLAG_HAS_NULLS) != 0;
                        const std::size_t null_bytes = has_nulls ? ((layout.column_count() + 7) / 8) : 0;
                        const std::size_t fixed_off = hdr_size + null_bytes;
                        if (!is_compact_ints && fixed_off + layout.fixed_part_size() > bytes.size()) return 0;

                        if (has_where) {
                            storage::RecordView view(bytes, layout);
                            const types::Value fv = view.field(pred_col);
                            bool match = false;
                            if (pred.is_numeric) {
                                const double dv = query_engine::value_as_double(fv);
                                if (pred.op == "=") match = (dv == pred.num_value);
                                else if (pred.op == "!=") match = (dv != pred.num_value);
                                else if (pred.op == "<") match = (dv < pred.num_value);
                                else if (pred.op == "<=") match = (dv <= pred.num_value);
                                else if (pred.op == ">") match = (dv > pred.num_value);
                                else if (pred.op == ">=") match = (dv >= pred.num_value);
                                else if (pred.op == "between") match = (dv >= pred.num_low && dv <= pred.num_high);
                            } else {
                                const std::string sv = fv.to_string();
                                if (pred.op == "=") match = (sv == pred.value);
                                else if (pred.op == "!=") match = (sv != pred.value);
                                else {
                                    std::vector<types::Value> full(layout.column_count());
                                    full[pred_col] = fv;
                                    match = query_engine::eval_predicate(pred, full, *tbl, m_impl->shared_state.get());
                                }
                            }
                            if (!match) return 0;
                        }

                        std::byte* bitmap = has_nulls ? (bytes.data() + hdr_size) : nullptr;
                        for (const auto& a : assignments) {
                            const auto& col = layout.column(a.target_idx);
                            double new_num = 0.0;
                            bool is_null_val = false;
                            if (!a.is_expression) {
                                if (a.literal.is_null()) is_null_val = true;
                                else new_num = query_engine::value_as_double(a.literal);
                            } else {
                                storage::RecordView view(bytes, layout);
                                const double lhs = query_engine::value_as_double(view.field(a.source_idx));
                                const double rhs = query_engine::value_as_double(a.operand);
                                if (a.operation == '+') new_num = lhs + rhs;
                                else if (a.operation == '-') new_num = lhs - rhs;
                                else if (a.operation == '*') new_num = lhs * rhs;
                                else if (a.operation == '/' && rhs != 0.0) new_num = lhs / rhs;
                                else new_num = lhs;
                            }
                            if (is_null_val) {
                                if (bitmap) {
                                    bitmap[a.target_idx / 8] |= static_cast<std::byte>(1 << (a.target_idx % 8));
                                }
                            } else {
                                if (bitmap) {
                                    bitmap[a.target_idx / 8] &= static_cast<std::byte>(~(1 << (a.target_idx % 8)));
                                }
                                std::size_t col_rel_off = col.offset;
                                if (is_compact_ints) {
                                    col_rel_off = 0;
                                    for (std::size_t ci = 0; ci < a.target_idx; ++ci) {
                                        const auto& cc = layout.column(ci);
                                        if (cc.fixed_length > 0 && !query_engine::is_compact_int_column(cc)) {
                                            col_rel_off += cc.fixed_length;
                                        }
                                    }
                                }
                                if (fixed_off + col_rel_off + col.fixed_length > bytes.size()) {
                                    return 0;
                                }
                                std::byte* dst = bytes.data() + fixed_off + col_rel_off;
                                switch (col.type) {
                                    case types::TypeID::Boolean: {
                                        const std::uint8_t b = (new_num != 0.0) ? 1 : 0;
                                        std::memcpy(dst, &b, 1);
                                        break;
                                    }
                                    case types::TypeID::SmallInt: {
                                        const std::int16_t v = static_cast<std::int16_t>(new_num);
                                        std::memcpy(dst, &v, sizeof(v));
                                        break;
                                    }
                                    case types::TypeID::Integer: {
                                        const std::int32_t v = static_cast<std::int32_t>(new_num);
                                        std::memcpy(dst, &v, sizeof(v));
                                        break;
                                    }
                                    case types::TypeID::BigInt: {
                                        const std::int64_t v = static_cast<std::int64_t>(new_num);
                                        std::memcpy(dst, &v, sizeof(v));
                                        break;
                                    }
                                    case types::TypeID::Real: {
                                        const float v = static_cast<float>(new_num);
                                        std::memcpy(dst, &v, sizeof(v));
                                        break;
                                    }
                                    case types::TypeID::Double: {
                                        std::memcpy(dst, &new_num, sizeof(new_num));
                                        break;
                                    }
                                    default: break;
                                }
                            }
                        }
                        dirty_out = true;
                        (void)ri;
                        return 1;
                    });
                if (!mut_res) return mut_res.error();
                affected = mut_res.value();
                if (!compact_int_fallbacks.empty()) {
                    // Reverse order ensures any delete+append relocation at index ri never shifts earlier indices.
                    for (auto it = compact_int_fallbacks.rbegin(); it != compact_int_fallbacks.rend(); ++it) {
                        const std::size_t ri = *it;
                        auto row_opt = state_storage::fetch_paged_row(*m_impl->shared_state, *tbl, ri);
                        if (!row_opt || !row_opt.value().has_value()) continue;
                        auto row = std::move(row_opt.value().value());
                        if (has_where && !query_engine::eval_predicate(pred, row, *tbl, m_impl->shared_state.get())) {
                            continue;
                        }
                        apply_assignments(row);
                        auto ur = state_storage::update_page_row(*m_impl->shared_state, *tbl, ri, row);
                        if (!ur) return ur.error();
                        ++affected;
                    }
                }
                if (affected > 0 && m_impl->shared_state->wal_manager) {
                    // Coalesce WAL state mutation into page-level persistence mark
                    m_impl->shared_state->metadata_dirty.store(true, std::memory_order_release);
                }
                if (affected > 0) {
                    tbl->data_version.fetch_add(1, std::memory_order_release);
                }
                return create_result(affected, false);
            }

            std::vector<std::pair<std::size_t, std::vector<types::Value>>> to_update;
            auto scan_res = state_storage::scan_paged_rows(
                *m_impl->shared_state, *tbl, 0,
                [&](std::size_t ri, const std::vector<types::Value>& row) {
                    if (!has_where || query_engine::eval_predicate(pred, row, *tbl, m_impl->shared_state.get())) {
                        auto updated_row = row;
                        apply_assignments(updated_row);
                        to_update.emplace_back(ri, std::move(updated_row));
                    }
                    return true;
                });
            if (!scan_res) return scan_res.error();
            for (auto& [ri, updated_row] : to_update) {
                auto enc = state_storage::serialize_table_row_fast(*tbl, updated_row);
                if (!enc) return enc.error();
                auto stored = state_storage::update_page_row(*m_impl->shared_state, *tbl, ri, updated_row);
                if (!stored) return stored.error();
                stage_wal_update(m_impl.get(), *tbl, ri, enc.value());
                affected++;
                if (ret_p != std::string::npos) updated_rows.push_back(std::move(updated_row));
            }
            if (ret_p != std::string::npos) {
                return project_returning(sql, ret_p, *tbl, updated_rows);
            }
            return create_result(affected, false);
        }

        tbl->ensure_layout();
        for (std::size_t row_index = 0;
             row_index < tbl->sample_rows.size(); ++row_index) {
            auto& row = tbl->sample_rows[row_index];
            bool matches = (!has_where || query_engine::eval_predicate(pred, row, *tbl, m_impl->shared_state.get()));
            if (matches) {
                auto updated_row = row;
                apply_assignments(updated_row);
                auto enc = state_storage::serialize_table_row_fast(*tbl, updated_row);
                if (!enc) return enc.error();
                auto stored = state_storage::update_page_row(
                    *m_impl->shared_state, *tbl, row_index, updated_row);
                if (!stored) return stored.error();
                stage_wal_update(m_impl.get(), *tbl, row_index, enc.value());
                row = std::move(updated_row);
                affected++;
                if (ret_p != std::string::npos) {
                    updated_rows.push_back(row);
                }
            }
        }

        if (affected == 0 && tbl->total_rows > 0 && !has_where) {
            affected = tbl->total_rows;
        }

        if (ret_p != std::string::npos) {
            return project_returning(sql, ret_p, *tbl, updated_rows);
        }

        return create_result(affected, false);
    }

    return create_result(1, false);
}

nemo::Result<PreparedStatement> Connection::prepare(std::string_view sql) {
    return create_prepared_statement(std::string(sql), this);
}

nemo::Result<void> Connection::begin_transaction_state(bool is_explicit) {
    if (!m_impl) {
        return nemo::Result<void>::success();
    }
    if (m_impl->shared_state &&
        (m_impl->shared_state->has_pending_async_writes.load(std::memory_order_acquire) ||
         m_impl->shared_state->pending_write_batches.load(std::memory_order_acquire) != 0)) {
        auto drain_res = drain_all_pending_writes(*m_impl->shared_state);
        if (!drain_res) return drain_res.error();
    }
    m_impl->in_transaction = true;
    m_impl->explicit_transaction = is_explicit;
    m_impl->has_complex_dml = false;
    m_impl->txn_begin_deferred = !is_explicit;
    m_impl->txn_cached_append_table = nullptr;
    m_impl->txn_cached_append_page_id = PageID{};
    m_impl->transaction_id = m_impl->shared_state &&
            m_impl->shared_state->wal_manager
        ? m_impl->shared_state->alloc_txn_id()
        : 0;
    m_impl->transaction_last_lsn = 0;
    // lazily track touched tables on write instead of locking every table on BEGIN
    m_impl->pending_row_starts.clear();
    m_impl->pending_tables.clear();
    m_impl->pending_wal_mutations.clear();
    if (is_explicit && m_impl->shared_state && m_impl->shared_state->wal_manager) {
        wal::LogRecord rec(
            m_impl->transaction_id, wal::LogRecordType::TxnBegin,
            wal::LSN::invalid());
        auto append_result = m_impl->shared_state->wal_append(rec);
        if (!append_result) {
            m_impl->in_transaction = false;
            m_impl->explicit_transaction = false;
            m_impl->txn_begin_deferred = false;
            m_impl->transaction_id = 0;
            return append_result.error();
        }
        m_impl->transaction_last_lsn = append_result.value();
    }
    return nemo::Result<void>::success();
}

nemo::Result<Transaction> Connection::begin() {
    auto begin_result = begin_transaction_state(true);
    if (!begin_result) return begin_result.error();
    return Transaction(this);
}

nemo::Result<Transaction> Connection::transaction() {
    return begin();
}

nemo::Result<void> Connection::commit() {
    if (m_impl) {
        // mark rows inserted in this txn as committed (only touched tables)
        for (const auto& tbl_ptr : m_impl->pending_tables) {
            auto it = m_impl->pending_row_starts.find(tbl_ptr.get());
            if (it != m_impl->pending_row_starts.end()) {
                std::unique_lock<std::shared_mutex> tbl_lk(tbl_ptr->mutex);
                tbl_ptr->commit_rows(it->second);
            }
        }

        if (m_impl->shared_state) {
            const bool need_metadata_persist =
                m_impl->shared_state->metadata_dirty.load(std::memory_order_acquire) ||
                (m_impl->explicit_transaction &&
                 m_impl->pending_wal_mutations.empty() &&
                 m_impl->pending_tables.empty());
            if (need_metadata_persist) {
                std::optional<wal::WALManager::TransactionScope> scope;
                if (m_impl->shared_state->wal_manager && m_impl->in_transaction) {
                    scope.emplace(m_impl->shared_state->wal_manager->transaction_scope(
                        m_impl->transaction_id));
                }
                auto meta_result = m_impl->shared_state->persist_metadata();
                if (!meta_result) return meta_result.error();
                m_impl->shared_state->metadata_dirty.store(false, std::memory_order_release);
            }
        }

        if (m_impl->shared_state && m_impl->shared_state->wal_manager &&
            m_impl->in_transaction) {
            if (!m_impl->explicit_transaction && m_impl->txn_begin_deferred &&
                m_impl->pending_wal_mutations.size() == 1 &&
                m_impl->pending_wal_mutations[0].type == wal::LogRecordType::Insert) {
                // Single-record autocommit WAL framing: saves TxnBegin + TxnCommit headers (82 B/row)
                wal::LogRecord rec(
                    m_impl->transaction_id, wal::LogRecordType::InsertAutoCommit,
                    wal::LSN::invalid(),
                    std::move(m_impl->pending_wal_mutations[0].payload));
                auto append_result = m_impl->shared_state->wal_append(rec);
                if (!append_result) return append_result.error();
                auto flush_result = m_impl->shared_state->wal_commit_flush(append_result.value());
                if (!flush_result) return flush_result.error();
                m_impl->transaction_last_lsn = append_result.value();
                m_impl->txn_begin_deferred = false;
            } else {
                if (m_impl->txn_begin_deferred) {
                    wal::LogRecord begin_rec(
                        m_impl->transaction_id, wal::LogRecordType::TxnBegin,
                        wal::LSN::invalid());
                    auto bp = m_impl->shared_state->wal_append(begin_rec);
                    if (!bp) return bp.error();
                    m_impl->transaction_last_lsn = bp.value();
                    m_impl->txn_begin_deferred = false;
                }
                for (auto& mut : m_impl->pending_wal_mutations) {
                    wal::LogRecord mut_rec(
                        m_impl->transaction_id, mut.type,
                        wal::LSN(m_impl->transaction_last_lsn),
                        std::move(mut.payload));
                    auto ap = m_impl->shared_state->wal_append(mut_rec);
                    if (!ap) return ap.error();
                    m_impl->transaction_last_lsn = ap.value();
                }
                wal::LogRecord rec(
                    m_impl->transaction_id, wal::LogRecordType::TxnCommit,
                    wal::LSN(m_impl->transaction_last_lsn));
                auto append_result = m_impl->shared_state->wal_append(rec);
                if (!append_result) return append_result.error();
                auto flush_result = m_impl->shared_state->wal_commit_flush(append_result.value());
                if (!flush_result) return flush_result.error();
                m_impl->transaction_last_lsn = append_result.value();
            }
        }

        m_impl->pending_row_starts.clear();
        m_impl->pending_tables.clear();
        m_impl->pending_wal_mutations.clear();
        m_impl->in_transaction = false;
        m_impl->explicit_transaction = false;
        m_impl->has_complex_dml = false;
        m_impl->txn_begin_deferred = false;
        m_impl->txn_cached_append_table = nullptr;
        m_impl->txn_cached_append_page_id = PageID{};
        m_impl->savepoints.clear();
        m_impl->transaction_id = 0;
        m_impl->transaction_last_lsn = 0;
    }
    return nemo::Result<void>::success();
}

nemo::Result<void> Connection::flush() {
    if (m_impl && m_impl->shared_state) {
        auto drain_res = drain_all_pending_writes(*m_impl->shared_state);
        if (!drain_res) return drain_res.error();
        auto wal_result = m_impl->shared_state->wal_flush_all();
        if (!wal_result) return wal_result.error();
        auto persist_result = m_impl->shared_state->persist_state();
        if (!persist_result) return persist_result.error();
        m_impl->shared_state->metadata_dirty.store(false, std::memory_order_release);
    }
    return nemo::Result<void>::success();
}

nemo::Result<void> Connection::checkpoint() {
    return flush();
}

nemo::Result<void> Connection::rollback() {
    if (m_impl) {
        // soft-delete & erase uncommitted rows inserted in this txn
        if (m_impl->shared_state) {
            for (const auto& tbl_ptr : m_impl->pending_tables) {
                auto it = m_impl->pending_row_starts.find(tbl_ptr.get());
                if (it == m_impl->pending_row_starts.end()) continue;
                const std::size_t from_idx = it->second;
                std::unique_lock<std::shared_mutex> tbl_lk(tbl_ptr->mutex);
                if (!tbl_ptr->paged_only) {
                    for (std::size_t ri = from_idx; ri < tbl_ptr->storage_record_ids.size(); ++ri) {
                        uint8_t f = (ri < tbl_ptr->row_flags.size())
                            ? std::atomic_ref<uint8_t>(tbl_ptr->row_flags[ri]).load(std::memory_order_acquire)
                            : static_cast<uint8_t>(0x00);
                        if (!(f & 0x01)) {
                            (void)state_storage::erase_page_row(*m_impl->shared_state, *tbl_ptr, ri);
                        }
                    }
                    tbl_ptr->delete_rows(from_idx);
                    std::size_t vis = 0;
                    for (std::size_t ri = 0; ri < tbl_ptr->sample_rows.size(); ++ri) {
                        if (tbl_ptr->is_row_visible(ri)) ++vis;
                    }
                    tbl_ptr->total_rows = vis;
                } else if (tbl_ptr->total_rows > from_idx) {
                    for (std::size_t ri = tbl_ptr->total_rows; ri > from_idx; --ri) {
                        (void)state_storage::erase_page_row(*m_impl->shared_state, *tbl_ptr, ri - 1);
                    }
                    tbl_ptr->total_rows = from_idx;
                }
            }
        }
        m_impl->pending_row_starts.clear();
        m_impl->pending_tables.clear();
        m_impl->pending_wal_mutations.clear();
        nemo::Result<void> wal_result;
        if (m_impl->shared_state && m_impl->shared_state->wal_manager &&
            m_impl->transaction_id != 0 && !m_impl->txn_begin_deferred) {
            wal::LogRecord rec(
                m_impl->transaction_id, wal::LogRecordType::TxnAbort,
                wal::LSN(m_impl->transaction_last_lsn));
            auto append_result = m_impl->shared_state->wal_append(rec);
            if (!append_result) {
                wal_result = append_result.error();
            } else {
                auto flush_result = m_impl->shared_state->wal_flush(append_result.value());
                if (!flush_result) wal_result = flush_result.error();
                m_impl->transaction_last_lsn = append_result.value();
            }
        }
        m_impl->in_transaction = false;
        m_impl->explicit_transaction = false;
        m_impl->has_complex_dml = false;
        m_impl->txn_begin_deferred = false;
        m_impl->txn_cached_append_table = nullptr;
        m_impl->txn_cached_append_page_id = PageID{};
        m_impl->savepoints.clear();
        m_impl->transaction_id = 0;
        m_impl->transaction_last_lsn = 0;
        if (!wal_result) return wal_result.error();
    }
    return nemo::Result<void>::success();
}

void Connection::set_autocommit(bool enabled) {
    if (m_impl && m_impl->lease) {
        m_impl->lease->get()->session().autocommit = enabled;
    }
}

void Connection::cancel() {
    if (m_impl && m_impl->lease) {
        m_impl->lease->get()->cancellation_token().cancel();
    }
}

void Connection::close() {
    if (m_impl) {
        if (m_impl->shared_state) {
            (void)flush_connection_pending_writes(m_impl.get());
            m_impl->shared_state->unregister_write_slot(m_impl->write_slot);
        }
        m_impl.reset();
    }
}

nemo::Result<std::pair<std::int64_t, std::int64_t>> Connection::allocate_id_range(std::string_view sequence_name, std::size_t count) {
    if (!m_impl || !m_impl->shared_state) {
        return nemo::Status::InternalError;
    }
    auto seq = m_impl->shared_state->get_or_create_sequence(std::string(sequence_name));
    auto range = seq->nextval_range(count);
    return range;
}

} // namespace nemo::api
