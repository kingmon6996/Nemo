// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>
#include "nemo/runtime/worker_pool.hpp"
#include "nemo/runtime/runtime_metrics.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

using namespace std::chrono_literals;

namespace {

void wait_until(auto pred, std::chrono::milliseconds timeout = 2000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return;
        std::this_thread::sleep_for(5ms);
    }
}

} // namespace

TEST(WorkerPoolTest, StartsAtMinScalesOnDemandAndScalesBackDown) {
    nemo::runtime::RuntimeMetrics metrics;
    nemo::runtime::WorkerPool pool(1, 4, 64, metrics, 80ms);
    pool.start();

    EXPECT_EQ(pool.size(), 1u);
    EXPECT_EQ(pool.min_workers(), 1u);
    EXPECT_EQ(pool.max_workers(), 4u);

    // Block all tasks on a gate so concurrent demand saturates the pool.
    std::mutex gate_mu;
    std::condition_variable gate_cv;
    bool release = false;
    std::atomic<int> started{0};
    std::atomic<int> completed{0};
    std::atomic<std::size_t> peak_workers{0};

    constexpr int kBurst = 8;
    for (int i = 0; i < kBurst; ++i) {
        ASSERT_TRUE(pool.submit(nemo::runtime::QueryTask(
            nemo::runtime::QueryID{static_cast<std::uint64_t>(i + 1)},
            nullptr,
            [&](nemo::runtime::QueryTask&) {
                started.fetch_add(1, std::memory_order_relaxed);
                {
                    std::unique_lock<std::mutex> lk(gate_mu);
                    gate_cv.wait(lk, [&] { return release; });
                }
                completed.fetch_add(1, std::memory_order_relaxed);
            })));
        const std::size_t sz = pool.size();
        std::size_t prev = peak_workers.load(std::memory_order_relaxed);
        while (sz > prev && !peak_workers.compare_exchange_weak(prev, sz)) {}
    }

    // Should have scaled up strictly to max_workers (4), never beyond.
    EXPECT_EQ(pool.size(), 4u);
    EXPECT_EQ(peak_workers.load(), 4u);

    wait_until([&] { return started.load() >= 4; });
    EXPECT_EQ(started.load(), 4);

    {
        std::lock_guard<std::mutex> lk(gate_mu);
        release = true;
    }
    gate_cv.notify_all();

    wait_until([&] { return completed.load() == kBurst; });
    EXPECT_EQ(completed.load(), kBurst);

    // After idle timeout, extra workers exit back down to min_workers (1).
    wait_until([&] { return pool.size() == 1u; }, 1500ms);
    EXPECT_EQ(pool.size(), 1u);

    pool.shutdown();
    EXPECT_EQ(pool.size(), 0u);
}

TEST(WorkerPoolTest, SequentialWorkStaysAtSingleWorker) {
    nemo::runtime::RuntimeMetrics metrics;
    nemo::runtime::WorkerPool pool(1, 4, 32, metrics, 500ms);
    pool.start();

    EXPECT_EQ(pool.size(), 1u);

    for (int i = 0; i < 5; ++i) {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        ASSERT_TRUE(pool.submit(nemo::runtime::QueryTask(
            nemo::runtime::QueryID{static_cast<std::uint64_t>(i + 1)},
            nullptr,
            [&](nemo::runtime::QueryTask&) {
                std::lock_guard<std::mutex> lk(mu);
                done = true;
                cv.notify_one();
            })));
        std::unique_lock<std::mutex> lk(mu);
        cv.wait(lk, [&] { return done; });
        wait_until([&] { return pool.active_workers() == 0; }, 500ms);
        EXPECT_EQ(pool.size(), 1u);
    }

    pool.shutdown();
}
