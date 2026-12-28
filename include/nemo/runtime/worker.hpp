// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#ifndef NEMO_RUNTIME_WORKER_HPP
#define NEMO_RUNTIME_WORKER_HPP

#include "nemo/runtime/task.hpp"
#include "nemo/runtime/runtime_metrics.hpp"
#include "nemo/runtime/memory_resource.hpp"
#include <thread>
#include <atomic>
#include <memory>
#include <exception>

namespace nemo::runtime {

class WorkerPool;

class Worker {
public:
    Worker(std::uint32_t id, WorkerPool* pool, RuntimeMetrics& metrics);
    ~Worker();
    
    // Non-copyable, non-movable
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;
    
    std::uint32_t id() const noexcept { return m_id; }
    
    // Start the worker thread
    void start();
    
    // Request the worker to stop and join its thread
    void stop();

    bool is_finished() const noexcept { return m_finished.load(std::memory_order_acquire); }

private:
    void loop();
    
    std::uint32_t m_id;
    WorkerPool* m_pool;
    RuntimeMetrics& m_metrics;
    
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_finished{false};
    std::unique_ptr<std::thread> m_thread;
    
    // Each worker has a local QueryMemoryResource to reuse memory blocks.
    // In a real system, this could be an arena allocator.
    std::unique_ptr<QueryMemoryResource> m_query_memory;
};

} // namespace nemo::runtime

#endif // NEMO_RUNTIME_WORKER_HPP
