// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#ifndef NEMO_RUNTIME_WORKER_POOL_HPP
#define NEMO_RUNTIME_WORKER_POOL_HPP

#include "nemo/runtime/worker.hpp"
#include <vector>
#include <deque>
#include <mutex>
#include <condition_variable>
#include <chrono>

namespace nemo::runtime {

class WorkerPool {
public:
    static constexpr std::chrono::milliseconds DEFAULT_IDLE_TIMEOUT{15000};

    // Demand-driven elastic pool: starts at min_workers (default 1) and scales
    // up to max_workers strictly on queue pressure, never by CPU count.
    WorkerPool(std::size_t min_workers,
               std::size_t max_workers,
               std::size_t max_queue_size,
               RuntimeMetrics& metrics,
               std::chrono::milliseconds idle_timeout = DEFAULT_IDLE_TIMEOUT);

    // Fixed-limit compatibility constructor: starts at 1 and scales up to num_workers.
    WorkerPool(std::size_t num_workers, std::size_t max_queue_size, RuntimeMetrics& metrics);
    ~WorkerPool();

    // Start min_workers threads (1 by default)
    void start();
    
    // Shutdown the pool gracefully
    void shutdown();

    // Submit a task. Blocks if the queue is full and blocking is required.
    bool submit(QueryTask task, bool block_if_full = true);
    
    // Try to submit without blocking. Returns false if queue is full.
    bool try_submit(QueryTask task);
    
    // Current live worker count (scales between min_workers and max_workers)
    std::size_t size() const;
    std::size_t min_workers() const noexcept { return m_min_workers; }
    std::size_t max_workers() const;
    std::size_t active_workers() const;
    std::size_t queued_tasks() const;

    void set_idle_timeout(std::chrono::milliseconds timeout);
    void set_max_workers(std::size_t max_workers);
    
    // For workers to pull tasks
    bool wait_for_task(QueryTask& out_task, std::uint32_t worker_id);

private:
    void spawn_worker_locked(std::vector<std::unique_ptr<Worker>>& to_reap);
    void collect_retired_locked(std::vector<std::unique_ptr<Worker>>& out_to_join);

    std::size_t m_min_workers;
    std::size_t m_max_workers;
    std::size_t m_max_queue_size;
    RuntimeMetrics& m_metrics;
    std::chrono::milliseconds m_idle_timeout;
    
    std::vector<std::unique_ptr<Worker>> m_workers;
    std::vector<std::uint32_t> m_retired_ids;
    std::uint32_t m_next_worker_id{0};
    std::size_t m_live_workers{0};
    bool m_started{false};
    
    mutable std::mutex m_mutex;
    std::condition_variable m_cv_tasks;
    std::condition_variable m_cv_capacity;
    std::deque<QueryTask> m_tasks;
    std::atomic<std::size_t> m_active_workers_count{0};
    bool m_shutdown{false};
    
    friend class Worker;
    void notify_worker_active() { m_active_workers_count.fetch_add(1, std::memory_order_relaxed); }
    void notify_worker_idle() { m_active_workers_count.fetch_sub(1, std::memory_order_relaxed); }
};

} // namespace nemo::runtime

#endif // NEMO_RUNTIME_WORKER_POOL_HPP
