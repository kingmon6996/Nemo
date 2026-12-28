// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#include "nemo/runtime/worker.hpp"
#include "nemo/runtime/worker_pool.hpp"
#include <iostream>

namespace nemo::runtime {

Worker::Worker(std::uint32_t id, WorkerPool* pool, RuntimeMetrics& metrics)
    : m_id(id), m_pool(pool), m_metrics(metrics) {
    // 256 MB default query limit for the local memory resource.
    m_query_memory = std::make_unique<QueryMemoryResource>(256 * 1024 * 1024);
}

Worker::~Worker() {
    stop();
}

void Worker::start() {
    if (!m_running.exchange(true, std::memory_order_acq_rel)) {
        m_finished.store(false, std::memory_order_release);
        m_thread = std::make_unique<std::thread>(&Worker::loop, this);
    }
}

void Worker::stop() {
    m_running.store(false, std::memory_order_release);
    if (m_thread && m_thread->joinable()) {
        if (std::this_thread::get_id() != m_thread->get_id()) {
            m_thread->join();
        }
        m_thread.reset();
    }
}

void Worker::loop() {
    while (m_running.load(std::memory_order_acquire)) {
        QueryTask task(QueryID{0}, nullptr, nullptr);
        
        if (!m_pool->wait_for_task(task, m_id)) {
            break;
        }
        
        try {
            // Check cancellation before execution
            if (task.connection() && task.connection()->cancellation_token().is_cancelled()) {
                m_metrics.cancelled_queries.fetch_add(1, std::memory_order_relaxed);
            } else {
                task.execute();
                m_metrics.successful_queries.fetch_add(1, std::memory_order_relaxed);
            }
        } catch (const std::exception& e) {
            // Log error
            m_metrics.failed_queries.fetch_add(1, std::memory_order_relaxed);
            // In a real implementation we would also set the error on the connection/session
            std::cerr << "Worker " << m_id << " caught exception: " << e.what() << std::endl;
        } catch (...) {
            m_metrics.failed_queries.fetch_add(1, std::memory_order_relaxed);
            std::cerr << "Worker " << m_id << " caught unknown exception." << std::endl;
        }
        
        // Reset local temporary resources
        m_query_memory->reset_usage();
        
        m_metrics.total_queries.fetch_add(1, std::memory_order_relaxed);
        m_pool->notify_worker_idle();
    }

    m_running.store(false, std::memory_order_release);
    m_finished.store(true, std::memory_order_release);
}

} // namespace nemo::runtime
