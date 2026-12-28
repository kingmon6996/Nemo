// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#ifndef NEMO_STORAGE_BUFFER_POOL_HPP
#define NEMO_STORAGE_BUFFER_POOL_HPP

#include "nemo/core/config.hpp"
#include "nemo/core/result.hpp"
#include "nemo/core/status.hpp"
#include "nemo/storage/disk_manager.hpp"
#include "nemo/storage/buffer_frame.hpp"
#include "nemo/storage/replacer.hpp"
#include "nemo/wal/wal_manager.hpp"
#include <unordered_map>
#include <vector>
#include <array>
#include <memory>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <list>
#include <unordered_set>
#include <span>

namespace nemo::storage {

class PageHandle;

struct BufferPoolStats {
    std::atomic<std::uint64_t> cache_hits{0};
    std::atomic<std::uint64_t> cache_misses{0};
    std::atomic<std::uint64_t> evictions{0};
    std::atomic<std::uint64_t> flushes{0};
    
    // Derived metric for debugging/monitoring
    double cache_hit_ratio() const {
        std::uint64_t hits = cache_hits.load(std::memory_order_relaxed);
        std::uint64_t misses = cache_misses.load(std::memory_order_relaxed);
        if (hits + misses == 0) return 0.0;
        return static_cast<double>(hits) / static_cast<double>(hits + misses);
    }
};

class BufferPool {
public:
    BufferPool(std::size_t pool_size, DiskManager* disk_manager, wal::WALManager* wal_manager = nullptr);
    ~BufferPool();

    // Disable copy/move
    BufferPool(const BufferPool&) = delete;
    BufferPool& operator=(const BufferPool&) = delete;
    BufferPool(BufferPool&&) = delete;
    BufferPool& operator=(BufferPool&&) = delete;

    Result<PageHandle> fetch_page(PageID page_id);
    Result<PageHandle> allocate_page();
    Result<PageHandle> fetch_for_overwrite(PageID page_id);
    
    Result<void> flush_page(PageID page_id);
    Result<void> flush_all();
    // Flush unpinned dirty frames when dirty ratio exceeds high_water until <= low_water.
    Result<std::size_t> flush_dirty_if_above(double high_water = 0.75, double low_water = 0.50);
    // Drop unpinned cached frames with page_id >= min_page_id (used after file truncation).
    void evict_pages_from(PageID min_page_id) noexcept;
    void discard_dirty_pages() noexcept;
    Result<void> write_recovery_page(PageID page_id,
                                     std::span<const std::byte> page_bytes);

    const BufferPoolStats& stats() const noexcept { return m_stats; }
    std::size_t frame_count() const noexcept { return m_pool_size; }
    std::size_t dirty_frame_count() const noexcept { return m_dirty_count.load(std::memory_order_relaxed); }
    std::size_t memory_bytes() const noexcept { return m_pool_size * m_page_size; }
    
    // Re-expose DatabaseHeader from DiskManager
    const DatabaseHeader& get_database_header() const { return m_disk_manager->get_database_header(); }

    DiskManager* disk_manager() { return m_disk_manager; }

private:
    friend class PageHandle;

    void unpin_page(FrameID frame_id) noexcept;
    void mark_dirty(FrameID frame_id) noexcept;
    void set_frame_dirty(BufferFrame& frame, bool dirty) noexcept;

    static constexpr std::size_t NUM_PAGE_TABLE_SHARDS = 16;
    struct PageTableShard {
        std::mutex mutex;
        std::condition_variable cv;
        std::unordered_map<PageID, FrameID> page_table;
        std::unordered_set<PageID> loading_pages;
    };

    static std::size_t shard_index(PageID page_id) noexcept {
        std::uint64_t h = page_id.value() * 0x9E3779B97F4A7C15ULL;
        return static_cast<std::size_t>((h >> 32) & (NUM_PAGE_TABLE_SHARDS - 1));
    }

    Result<FrameID> claim_frame_for_miss(PageID target_page_id, PageID& evicted_page_id, bool& evicted_page);

    DiskManager* m_disk_manager;
    wal::WALManager* m_wal_manager{nullptr};
    std::size_t m_pool_size;
    std::size_t m_page_size;
    std::atomic<std::size_t> m_dirty_count{0};

    // Frame allocation and storage
    std::vector<std::unique_ptr<BufferFrame>> m_frames;
    std::unique_ptr<Replacer> m_replacer;

    // Sharded page-table lookup reduces contention under concurrent readers/writers.
    std::array<PageTableShard, NUM_PAGE_TABLE_SHARDS> m_shards;
    std::mutex m_free_list_mutex;
    std::list<FrameID> m_free_list; // Unused, completely empty frames

    BufferPoolStats m_stats;
};

} // namespace nemo::storage

#endif // NEMO_STORAGE_BUFFER_POOL_HPP
