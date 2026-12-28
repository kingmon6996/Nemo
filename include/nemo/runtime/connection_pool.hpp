// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#ifndef NEMO_RUNTIME_CONNECTION_POOL_HPP
#define NEMO_RUNTIME_CONNECTION_POOL_HPP

#include "nemo/runtime/connection_manager.hpp"
#include <mutex>
#include <condition_variable>
#include <deque>
#include <chrono>
#include <vector>

namespace nemo::runtime {

class ConnectionLease;

class ConnectionPool : public std::enable_shared_from_this<ConnectionPool> {
public:
    static constexpr std::chrono::milliseconds DEFAULT_IDLE_TIMEOUT{30000};

    ConnectionPool(std::shared_ptr<ConnectionManager> manager,
                   std::size_t max_connections,
                   std::size_t min_connections = 1,
                   std::chrono::milliseconds idle_timeout = DEFAULT_IDLE_TIMEOUT);
    
    // Block until a connection is available or timeout occurs
    std::shared_ptr<ConnectionLease> acquire(std::chrono::milliseconds timeout = std::chrono::milliseconds(0));
    
    // Internal method to return a connection to the pool
    void release(std::shared_ptr<Connection> conn);

    void shutdown();

    std::size_t max_connections() const noexcept { return m_max_connections; }
    std::size_t min_connections() const noexcept { return m_min_connections; }
    std::size_t active_connections() const;
    std::size_t idle_connections() const;

private:
    struct IdleEntry {
        std::shared_ptr<Connection> conn;
        std::chrono::steady_clock::time_point idle_since;
    };

    void evict_expired_idle_locked(std::chrono::steady_clock::time_point now,
                                   std::vector<std::shared_ptr<Connection>>& to_close);

    std::shared_ptr<ConnectionManager> m_manager;
    std::size_t m_max_connections;
    std::size_t m_min_connections;
    std::chrono::milliseconds m_idle_timeout;
    
    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<IdleEntry> m_idle_connections;
    std::size_t m_active_count{0};
    bool m_shutdown{false};
};

} // namespace nemo::runtime

#endif // NEMO_RUNTIME_CONNECTION_POOL_HPP

