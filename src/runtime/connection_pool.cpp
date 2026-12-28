// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#include "nemo/runtime/connection_pool.hpp"
#include "nemo/runtime/connection_lease.hpp"
#include <algorithm>
#include <vector>

namespace nemo::runtime {

ConnectionPool::ConnectionPool(std::shared_ptr<ConnectionManager> manager,
                               std::size_t max_connections,
                               std::size_t min_connections,
                               std::chrono::milliseconds idle_timeout)
    : m_manager(std::move(manager)),
      m_max_connections(std::max<std::size_t>(1, max_connections)),
      m_min_connections(std::min(m_max_connections, std::max<std::size_t>(1, min_connections))),
      m_idle_timeout(idle_timeout.count() > 0 ? idle_timeout : DEFAULT_IDLE_TIMEOUT) {}

void ConnectionPool::evict_expired_idle_locked(std::chrono::steady_clock::time_point now,
                                               std::vector<std::shared_ptr<Connection>>& to_close) {
    while (m_active_count + m_idle_connections.size() > m_min_connections &&
           !m_idle_connections.empty()) {
        const auto& oldest = m_idle_connections.front();
        if (now - oldest.idle_since < m_idle_timeout) break;
        to_close.push_back(std::move(m_idle_connections.front().conn));
        m_idle_connections.pop_front();
    }
}

std::shared_ptr<ConnectionLease> ConnectionPool::acquire(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(m_mutex);
    
    auto wait_cond = [this] {
        return m_shutdown || !m_idle_connections.empty() || m_active_count < m_max_connections;
    };
    
    if (timeout.count() > 0) {
        if (!m_cv.wait_for(lock, timeout, wait_cond)) {
            return nullptr; // Timeout
        }
    } else {
        m_cv.wait(lock, wait_cond);
    }
    
    if (m_shutdown) return nullptr;
    
    std::shared_ptr<Connection> conn;
    if (!m_idle_connections.empty()) {
        // Reuse the most recently used connection so older idle ones can expire cleanly.
        conn = std::move(m_idle_connections.back().conn);
        m_idle_connections.pop_back();
    } else {
        conn = m_manager->create_connection();
    }
    
    if (conn) {
        m_active_count++;
        conn->set_state(ConnectionState::BUSY);
        return std::make_shared<ConnectionLease>(shared_from_this(), std::move(conn));
    }
    return nullptr;
}

void ConnectionPool::release(std::shared_ptr<Connection> conn) {
    bool should_notify = false;
    std::vector<std::shared_ptr<Connection>> to_close;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) {
            if (m_active_count > 0) m_active_count--;
            m_manager->close_connection(conn->id());
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        conn->set_state(ConnectionState::IDLE);
        should_notify = (m_active_count >= m_max_connections) || m_idle_connections.empty();
        m_idle_connections.push_back(IdleEntry{std::move(conn), now});
        if (m_active_count > 0) m_active_count--;
        evict_expired_idle_locked(now, to_close);
    }
    for (auto& c : to_close) {
        m_manager->close_connection(c->id());
    }
    if (should_notify) {
        m_cv.notify_one();
    }
}

void ConnectionPool::shutdown() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_shutdown = true;
    for (auto& entry : m_idle_connections) {
        m_manager->close_connection(entry.conn->id());
    }
    m_idle_connections.clear();
    m_cv.notify_all();
}

std::size_t ConnectionPool::active_connections() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_active_count;
}

std::size_t ConnectionPool::idle_connections() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_idle_connections.size();
}

} // namespace nemo::runtime


