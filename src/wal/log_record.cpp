// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#include "nemo/wal/log_record.hpp"
#include <array>
#include <cstring>
#include <stdexcept>

namespace nemo::wal {
namespace {

constexpr std::array<std::uint32_t, 256> make_crc32_table() noexcept {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t c = i;
        for (int j = 0; j < 8; ++j) {
            c = (c >> 1) ^ ((c & 1U) ? 0xEDB88320U : 0U);
        }
        table[i] = c;
    }
    return table;
}

constexpr auto CRC32_TABLE = make_crc32_table();

std::uint32_t crc32_update(std::uint32_t crc, const std::uint8_t* buf, std::size_t size) noexcept {
    for (std::size_t i = 0; i < size; ++i) {
        crc = (crc >> 8) ^ CRC32_TABLE[(crc ^ buf[i]) & 0xFFU];
    }
    return crc;
}

std::uint32_t compute_record_checksum(
    LSN lsn, transaction::TransactionID txn_id, LSN prev_lsn,
    LSN undo_next_lsn, LogRecordType type,
    std::span<const std::uint8_t> payload) noexcept {
    std::uint8_t header_buf[LogRecord::HEADER_SIZE - 4];
    std::uint64_t lsn_val = lsn.value();
    std::uint64_t prev_lsn_val = prev_lsn.value();
    std::uint64_t undo_next_lsn_val = undo_next_lsn.value();
    std::uint32_t payload_len = static_cast<std::uint32_t>(payload.size());

    std::size_t pos = 0;
    auto write = [&](const void* src, std::size_t len) {
        std::memcpy(header_buf + pos, src, len);
        pos += len;
    };
    write(&lsn_val, sizeof(lsn_val));
    write(&txn_id, sizeof(txn_id));
    write(&prev_lsn_val, sizeof(prev_lsn_val));
    write(&undo_next_lsn_val, sizeof(undo_next_lsn_val));
    write(&type, sizeof(type));
    write(&payload_len, sizeof(payload_len));

    std::uint32_t crc = 0xFFFFFFFFU;
    crc = crc32_update(crc, header_buf, pos);
    if (!payload.empty()) {
        crc = crc32_update(crc, payload.data(), payload.size());
    }
    return ~crc;
}

} // namespace

void LogRecord::calculate_checksum() {
    m_checksum = compute_record_checksum(
        m_lsn, m_txn_id, m_prev_lsn, m_undo_next_lsn, m_type, m_payload);
}

bool LogRecord::verify_checksum() const {
    return m_checksum == compute_record_checksum(
        m_lsn, m_txn_id, m_prev_lsn, m_undo_next_lsn, m_type, m_payload);
}

void LogRecord::serialize_raw(std::vector<std::uint8_t>& out,
                              LSN lsn,
                              transaction::TransactionID txn_id,
                              LSN prev_lsn,
                              LSN undo_next_lsn,
                              LogRecordType type,
                              std::span<const std::uint8_t> payload) {
    const std::uint32_t checksum = compute_record_checksum(
        lsn, txn_id, prev_lsn, undo_next_lsn, type, payload);

    std::uint64_t lsn_val = lsn.value();
    std::uint64_t prev_lsn_val = prev_lsn.value();
    std::uint64_t undo_next_lsn_val = undo_next_lsn.value();
    std::uint32_t payload_len = static_cast<std::uint32_t>(payload.size());

    const std::size_t old_size = out.size();
    out.resize(old_size + HEADER_SIZE + payload_len);
    std::uint8_t* dst = out.data() + old_size;
    auto write = [&dst](const void* src, std::size_t len) {
        std::memcpy(dst, src, len);
        dst += len;
    };

    write(&lsn_val, sizeof(lsn_val));
    write(&txn_id, sizeof(txn_id));
    write(&prev_lsn_val, sizeof(prev_lsn_val));
    write(&undo_next_lsn_val, sizeof(undo_next_lsn_val));
    write(&type, sizeof(type));
    write(&payload_len, sizeof(payload_len));
    write(&checksum, sizeof(checksum));

    if (payload_len > 0) {
        std::memcpy(dst, payload.data(), payload_len);
    }
}

void LogRecord::serialize(std::vector<std::uint8_t>& out) const {
    const_cast<LogRecord*>(this)->calculate_checksum();
    serialize_raw(out, m_lsn, m_txn_id, m_prev_lsn, m_undo_next_lsn, m_type, m_payload);
}

std::size_t LogRecord::deserialize(const std::uint8_t* data, std::size_t size) {
    if (size < HEADER_SIZE) return 0;
    
    const std::uint8_t* ptr = data;
    const auto read = [&ptr](void* dst, std::size_t len) {
        std::memcpy(dst, ptr, len);
        ptr += len;
    };
    
    std::uint64_t lsn_val, prev_lsn_val, undo_next_lsn_val;
    std::uint32_t payload_len;
    
    read(&lsn_val, sizeof(lsn_val));
    read(&m_txn_id, sizeof(m_txn_id));
    read(&prev_lsn_val, sizeof(prev_lsn_val));
    read(&undo_next_lsn_val, sizeof(undo_next_lsn_val));
    read(&m_type, sizeof(m_type));
    read(&payload_len, sizeof(payload_len));
    read(&m_checksum, sizeof(m_checksum));
    
    m_lsn = LSN(lsn_val);
    m_prev_lsn = LSN(prev_lsn_val);
    m_undo_next_lsn = LSN(undo_next_lsn_val);
    
    if (size < HEADER_SIZE + payload_len) {
        return 0; // Incomplete record
    }
    
    m_payload.resize(payload_len);
    if (payload_len > 0) {
        read(m_payload.data(), payload_len);
    }
    
    return HEADER_SIZE + payload_len;
}

} // namespace nemo::wal
