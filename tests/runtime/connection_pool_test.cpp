// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>
#include "nemo/runtime/connection_pool.hpp"
#include "nemo/runtime/connection_lease.hpp"
#include "nemo/runtime/connection_manager.hpp"

#include <chrono>
#include <thread>

using namespace std::chrono_literals;

TEST(ConnectionPoolTest, LazyGrowthRespectsMaxAndEvictsIdleAboveMin) {
    auto mgr = std::make_shared<nemo::runtime::ConnectionManager>();
    auto pool = std::make_shared<nemo::runtime::ConnectionPool>(mgr, 3, 1, 50ms);

    EXPECT_EQ(pool->max_connections(), 3u);
    EXPECT_EQ(pool->min_connections(), 1u);
    EXPECT_EQ(pool->active_connections(), 0u);
    EXPECT_EQ(pool->idle_connections(), 0u);

    auto c1 = pool->acquire();
    auto c2 = pool->acquire();
    auto c3 = pool->acquire();
    ASSERT_NE(c1, nullptr);
    ASSERT_NE(c2, nullptr);
    ASSERT_NE(c3, nullptr);
    EXPECT_EQ(pool->active_connections(), 3u);

    // Pool is at max_connections; acquire with short timeout returns nullptr.
    auto c4 = pool->acquire(20ms);
    EXPECT_EQ(c4, nullptr);

    // Release c2 and c3, wait past idle timeout, release c1 -> extras evicted to min_connections (1).
    c2.reset();
    c3.reset();
    std::this_thread::sleep_for(80ms);
    c1.reset();

    EXPECT_EQ(pool->active_connections(), 0u);
    EXPECT_LE(pool->idle_connections(), 1u);

    pool->shutdown();
}
