// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#include "nemo/runtime/worker_pool.hpp"
#include <algorithm>

namespace nemo::runtime {

WorkerPool::WorkerPool(std::size_t min_workers,
                       std::size_t max_workers,
                       std::size_t max_queue_size,
                       RuntimeMetrics& metrics,
                       std::chrono::milliseconds idle_timeout)
    : m_min_workers(std::max<std::size_t>(1, min_workers)),
      m_max_workers(std::max(m_min_workers, max_workers)),
      m_max_queue_size(max_queue_size),
      m_metrics(metrics),
      m_idle_timeout(idle_timeout.count() > 0 ? idle_timeout : DEFAULT_IDLE_TIMEOUT) {
    m_workers.reserve(m_max_workers);
}

WorkerPool::WorkerPool(std::size_t num_workers, std::size_t max_queue_size, RuntimeMetrics& metrics)
    : WorkerPool(1, std::max<std::size_t>(1, num_workers), max_queue_size, metrics, DEFAULT_IDLE_TIMEOUT) {}

WorkerPool::~WorkerPool() {
    shutdown();
}

void WorkerPool::collect_retired_locked(std::vector<std::unique_ptr<Worker>>& out_to_join) {
    if (m_retired_ids.empty()) return;
    auto it = m_workers.begin();
    while (it != m_workers.end()) {
        auto id_it = std::find(m_retired_ids.begin(), m_retired_ids.end(), (*it)->id());
        if (id_it != m_retired_ids.end() && (*it)->is_finished()) {
            out_to_join.push_back(std::move(*it));
            it = m_workers.erase(it);
            m_retired_ids.erase(id_it);
        } else {
            ++it;
        }
    }
}

void WorkerPool::spawn_worker_locked(std::vector<std::unique_ptr<Worker>>& to_reap) {
    if (m_shutdown || m_live_workers >= m_max_workers) return;
    collect_retired_locked(to_reap);
    auto worker = std::make_unique<Worker>(m_next_worker_id++, this, m_metrics);
    worker->start();
    m_workers.push_back(std::move(worker));
    ++m_live_workers;
}

void WorkerPool::start() {
    std::vector<std::unique_ptr<Worker>> to_reap;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown || m_started) return;
        m_started = true;
        while (m_live_workers < m_min_workers) {
            spawn_worker_locked(to_reap);
        }
    }
    for (auto& w : to_reap) {
        w->stop();
    }
}

void WorkerPool::shutdown() {
    std::vector<std::unique_ptr<Worker>> workers_to_stop;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown) return;
        m_shutdown = true;
        workers_to_stop.swap(m_workers);
        m_retired_ids.clear();
        m_live_workers = 0;
    }
    m_cv_tasks.notify_all();
    m_cv_capacity.notify_all();
    
    for (auto& worker : workers_to_stop) {
        worker->stop();
    }
}

void WorkerPool::set_idle_timeout(std::chrono::milliseconds timeout) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (timeout.count() > 0) {
        m_idle_timeout = timeout;
        m_cv_tasks.notify_all();
    }
}

void WorkerPool::set_max_workers(std::size_t max_workers) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_max_workers = std::max(m_min_workers, max_workers);
    m_cv_tasks.notify_all();
}

std::size_t WorkerPool::max_workers() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_max_workers;
}

bool WorkerPool::submit(QueryTask task, bool block_if_full) {
    std::vector<std::unique_ptr<Worker>> to_reap;
    bool notify = false;
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        
        if (m_shutdown) return false;

        collect_retired_locked(to_reap);
        
        if (m_tasks.size() >= m_max_queue_size) {
            if (!block_if_full) {
                lock.unlock();
                for (auto& w : to_reap) w->stop();
                return false;
            }
            m_cv_capacity.wait(lock, [this] { return m_shutdown || m_tasks.size() < m_max_queue_size; });
            if (m_shutdown) {
                lock.unlock();
                for (auto& w : to_reap) w->stop();
                return false;
            }
        }
        
        m_tasks.push_back(std::move(task));
        const std::size_t pending = m_tasks.size();
        m_metrics.task_queue_size.store(pending, std::memory_order_relaxed);

        // Exact demand check: scale up 1 -> 2 -> ... -> max_workers only when
        // in-flight + queued work exceeds the currently live workers.
        if (m_started && m_live_workers < m_max_workers) {
            const std::size_t active = m_active_workers_count.load(std::memory_order_relaxed);
            if (active + pending > m_live_workers) {
                spawn_worker_locked(to_reap);
            }
        }
        notify = true;
    }

    if (notify) {
        m_cv_tasks.notify_one();
    }
    for (auto& w : to_reap) {
        w->stop();
    }
    return true;
}

bool WorkerPool::try_submit(QueryTask task) {
    return submit(std::move(task), false);
}

std::size_t WorkerPool::size() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_live_workers;
}

std::size_t WorkerPool::active_workers() const {
    return m_active_workers_count.load(std::memory_order_relaxed);
}

std::size_t WorkerPool::queued_tasks() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_tasks.size();
}

bool WorkerPool::wait_for_task(QueryTask& out_task, std::uint32_t worker_id) {
    std::unique_lock<std::mutex> lock(m_mutex);
    while (!m_shutdown && m_tasks.empty()) {
        if (m_live_workers > m_min_workers) {
            const auto timeout = m_idle_timeout;
            const bool woke = m_cv_tasks.wait_for(lock, timeout, [this] {
                return m_shutdown || !m_tasks.empty();
            });
            if (!woke && !m_shutdown && m_tasks.empty() && m_live_workers > m_min_workers) {
                --m_live_workers;
                m_retired_ids.push_back(worker_id);
                return false;
            }
        } else {
            m_cv_tasks.wait(lock, [this] { return m_shutdown || !m_tasks.empty(); });
        }
    }
    
    if (m_shutdown && m_tasks.empty()) {
        return false;
    }
    
    out_task = std::move(m_tasks.front());
    m_tasks.pop_front();
    // Mark worker active under m_mutex so (active + pending) stays monotonic.
    m_active_workers_count.fetch_add(1, std::memory_order_relaxed);
    m_metrics.task_queue_size.store(m_tasks.size(), std::memory_order_relaxed);
    
    lock.unlock();
    m_cv_capacity.notify_one();
    return true;
}

} // namespace nemo::runtime
