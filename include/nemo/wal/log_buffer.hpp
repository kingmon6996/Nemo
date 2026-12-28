// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#ifndef NEMO_WAL_LOG_BUFFER_HPP
#define NEMO_WAL_LOG_BUFFER_HPP

#include "nemo/wal/log_record.hpp"
#include <vector>
#include <cstdint>
#include <mutex>
#include <span>

namespace nemo::wal {

// A thread-safe buffer for batching LogRecords before flushing to disk.
class LogBuffer {
public:
    explicit LogBuffer(std::size_t capacity = 1024 * 1024 * 4) // 4 MB default
        : m_capacity(capacity) {
        m_buffer.reserve(m_capacity);
    }

    // Appends a record to the buffer. Returns true if successful, false if the buffer is full.
    bool append(const LogRecord& record) {
        std::lock_guard<std::mutex> lock(m_mutex);
        
        std::uint32_t size = record.get_size();
        if (m_buffer.size() + size > m_capacity) {
            return false; // Full
        }
        
        record.serialize(m_buffer);
        return true;
    }

    // Zero-allocation append for raw payload spans (e.g. InsertAutoCommit fast path).
    bool append_raw(LSN lsn,
                    transaction::TransactionID txn_id,
                    LSN prev_lsn,
                    LSN undo_next_lsn,
                    LogRecordType type,
                    std::span<const std::uint8_t> payload) {
        std::lock_guard<std::mutex> lock(m_mutex);

        const std::size_t size = LogRecord::HEADER_SIZE + payload.size();
        if (m_buffer.size() + size > m_capacity) {
            return false;
        }

        LogRecord::serialize_raw(m_buffer, lsn, txn_id, prev_lsn, undo_next_lsn, type, payload);
        return true;
    }

    // Swaps the contents of this buffer with an empty one (used for double-buffering flush)
    void swap(std::vector<std::uint8_t>& empty_buffer) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_buffer.swap(empty_buffer);
    }

    bool is_empty() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_buffer.empty();
    }

    std::size_t size() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_buffer.size();
    }

    std::size_t capacity() const noexcept {
        return m_capacity;
    }
    
    void clear() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_buffer.clear();
    }

private:
    std::size_t m_capacity;
    std::vector<std::uint8_t> m_buffer;
    mutable std::mutex m_mutex;
};

} // namespace nemo::wal

#endif // NEMO_WAL_LOG_BUFFER_HPP
