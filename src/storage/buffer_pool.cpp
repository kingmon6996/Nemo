// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#include "nemo/storage/buffer_pool.hpp"
#include "nemo/storage/clock_replacer.hpp"
#include "nemo/storage/page_handle.hpp"
#include "nemo/storage/page_header.hpp"
#include "nemo/logging/logger.hpp"
#include <algorithm>
#include <exception>

namespace nemo::storage {
namespace {

Result<void> flush_page_wal(wal::WALManager* manager, const Page& page) {
    if (manager == nullptr || page.id().value() == 0) return {};
    const wal::LSN page_lsn(page.read_header().lsn);
    if (!page_lsn.is_valid()) return {};

    try {
        manager->flush_up_to_immediate(page_lsn);
        return {};
    } catch (const std::exception& error) {
        NEMO_LOG_ERROR("BufferPool", std::string(error.what()) +
            " (page_id=" + std::to_string(page.id().value()) +
            ", page_lsn=" + std::to_string(page_lsn.value()) + ")");
        return Status::IOError;
    }
}

} // namespace

BufferPool::BufferPool(std::size_t pool_size, DiskManager* disk_manager, wal::WALManager* wal_manager)
    : m_disk_manager(disk_manager), m_wal_manager(wal_manager), m_pool_size(pool_size),
      m_page_size(disk_manager ? disk_manager->page_size() : 8192) {
    
    m_frames.resize(pool_size);
    m_replacer = std::make_unique<ClockReplacer>(m_pool_size);
    
    for (std::size_t i = 0; i < m_pool_size; ++i) {
        m_frames[i] = std::make_unique<BufferFrame>();
        m_frames[i]->set_id(FrameID(static_cast<std::uint32_t>(i)));
        m_free_list.push_back(FrameID(static_cast<std::uint32_t>(i)));
    }
}

BufferPool::~BufferPool() {
    auto res = flush_all();
    if (!res) {
        NEMO_LOG_ERROR("BufferPool", "Failed to flush all pages during destruction.");
    }
}

void BufferPool::set_frame_dirty(BufferFrame& frame, bool dirty) noexcept {
    const bool was_dirty = frame.exchange_dirty(dirty);
    if (dirty && !was_dirty) {
        m_dirty_count.fetch_add(1, std::memory_order_relaxed);
    } else if (!dirty && was_dirty) {
        m_dirty_count.fetch_sub(1, std::memory_order_relaxed);
    }
}

void BufferPool::mark_dirty(FrameID frame_id) noexcept {
    if (frame_id.value() < m_pool_size) {
        set_frame_dirty(*m_frames[frame_id.value()], true);
    }
}

void BufferPool::unpin_page(FrameID frame_id) noexcept {
    if (frame_id.value() < m_pool_size) {
        if (m_frames[frame_id.value()]->pin_count() == 0) {
            m_replacer->unpin(frame_id);
        }
    }
}

Result<FrameID> BufferPool::claim_frame_for_miss(PageID target_page_id, PageID& evicted_page_id, bool& evicted_page) {
    (void)target_page_id;
    evicted_page = false;
    evicted_page_id = PageID{};

    {
        std::lock_guard<std::mutex> fl(m_free_list_mutex);
        if (!m_free_list.empty()) {
            const FrameID fid = m_free_list.front();
            m_free_list.pop_front();
            m_frames[fid.value()]->pin();
            m_replacer->pin(fid);
            return fid;
        }
    }

    for (;;) {
        auto victim_opt = m_replacer->victim();
        if (!victim_opt) {
            return Result<FrameID>(Status::InternalError);
        }
        const FrameID fid = victim_opt.value();
        auto& frame = m_frames[fid.value()];

        if (!frame->is_valid()) {
            frame->pin();
            m_replacer->pin(fid);
            m_stats.evictions.fetch_add(1, std::memory_order_relaxed);
            return fid;
        }

        const PageID old_pid = frame->page_id();
        auto& old_shard = m_shards[shard_index(old_pid)];
        std::unique_lock<std::mutex> old_lock(old_shard.mutex);
        // Re-check validity and pin count under the owning shard lock.
        if (!frame->is_valid() || frame->page_id() != old_pid) {
            old_lock.unlock();
            m_replacer->unpin(fid);
            continue;
        }
        if (frame->pin_count() > 0) {
            old_lock.unlock();
            continue;
        }
        if (old_shard.loading_pages.contains(old_pid)) {
            old_lock.unlock();
            m_replacer->unpin(fid);
            continue;
        }
        old_shard.page_table.erase(old_pid);
        old_shard.loading_pages.insert(old_pid);
        frame->pin();
        m_replacer->pin(fid);
        m_stats.evictions.fetch_add(1, std::memory_order_relaxed);
        evicted_page_id = old_pid;
        evicted_page = true;
        return fid;
    }
}

Result<PageHandle> BufferPool::fetch_page(PageID page_id) {
    auto& shard = m_shards[shard_index(page_id)];
    {
        std::unique_lock<std::mutex> lock(shard.mutex);
        for (;;) {
            const auto it = shard.page_table.find(page_id);
            if (it != shard.page_table.end()) {
                const FrameID frame_id = it->second;
                m_stats.cache_hits.fetch_add(1, std::memory_order_relaxed);
                m_frames[frame_id.value()]->pin();
                m_replacer->pin(frame_id);
                m_replacer->record_access(frame_id);
                return PageHandle(this, m_frames[frame_id.value()].get());
            }

            if (shard.loading_pages.find(page_id) == shard.loading_pages.end()) break;
            shard.cv.wait(lock, [&] {
                return shard.loading_pages.find(page_id) == shard.loading_pages.end();
            });
        }

        m_stats.cache_misses.fetch_add(1, std::memory_order_relaxed);
        shard.loading_pages.insert(page_id);
    }

    PageID evicted_page_id{};
    bool evicted_page = false;
    auto claim_res = claim_frame_for_miss(page_id, evicted_page_id, evicted_page);
    if (!claim_res) {
        std::lock_guard<std::mutex> lock(shard.mutex);
        shard.loading_pages.erase(page_id);
        shard.cv.notify_all();
        return Result<PageHandle>(claim_res.error());
    }
    const FrameID frame_id = claim_res.value();
    auto& frame = m_frames[frame_id.value()];
    std::unique_lock<std::mutex> io_lock(frame->io_mutex());

    if (frame->is_valid() && frame->is_dirty()) {
        auto write_res = flush_page_wal(m_wal_manager, frame->page());
        if (write_res) write_res = m_disk_manager->write_page(frame->page());
        if (!write_res) {
            frame->unpin();
            unpin_page(frame_id);
            io_lock.unlock();
            if (evicted_page) {
                auto& old_shard = m_shards[shard_index(evicted_page_id)];
                std::lock_guard<std::mutex> lock(old_shard.mutex);
                old_shard.page_table[evicted_page_id] = frame_id;
                old_shard.loading_pages.erase(evicted_page_id);
                old_shard.cv.notify_all();
            } else {
                std::lock_guard<std::mutex> fl(m_free_list_mutex);
                m_free_list.push_back(frame_id);
            }
            {
                std::lock_guard<std::mutex> lock(shard.mutex);
                shard.loading_pages.erase(page_id);
            }
            shard.cv.notify_all();
            return Result<PageHandle>(write_res.error());
        }
        set_frame_dirty(*frame, false);
        m_stats.flushes.fetch_add(1, std::memory_order_relaxed);
    }

    auto read_res = m_disk_manager->read_page(page_id);
    if (!read_res) {
        frame->set_valid(false);
        frame->unpin();
        unpin_page(frame_id);
        io_lock.unlock();
        if (evicted_page) {
            auto& old_shard = m_shards[shard_index(evicted_page_id)];
            std::lock_guard<std::mutex> lock(old_shard.mutex);
            old_shard.loading_pages.erase(evicted_page_id);
            old_shard.cv.notify_all();
        }
        {
            std::lock_guard<std::mutex> fl(m_free_list_mutex);
            m_free_list.push_back(frame_id);
        }
        {
            std::lock_guard<std::mutex> lock(shard.mutex);
            shard.loading_pages.erase(page_id);
        }
        shard.cv.notify_all();
        return Result<PageHandle>(read_res.error());
    }

    frame->page() = std::move(read_res.value());
    frame->set_page_id(page_id);
    frame->set_valid(true);
    set_frame_dirty(*frame, false);
    m_replacer->record_access(frame_id);
    io_lock.unlock();

    if (evicted_page) {
        auto& old_shard = m_shards[shard_index(evicted_page_id)];
        std::lock_guard<std::mutex> lock(old_shard.mutex);
        old_shard.loading_pages.erase(evicted_page_id);
        old_shard.cv.notify_all();
    }
    {
        std::lock_guard<std::mutex> lock(shard.mutex);
        shard.page_table[page_id] = frame_id;
        shard.loading_pages.erase(page_id);
    }
    shard.cv.notify_all();
    return PageHandle(this, frame.get());
}

Result<PageHandle> BufferPool::allocate_page() {
    auto id_res = m_disk_manager->reserve_page_id();
    if (!id_res) return Result<PageHandle>(id_res.error());
    const PageID new_page_id = id_res.value();

    auto& shard = m_shards[shard_index(new_page_id)];
    {
        std::unique_lock<std::mutex> lock(shard.mutex);
        auto existing = shard.page_table.find(new_page_id);
        if (existing != shard.page_table.end()) {
            lock.unlock();
            auto handle = fetch_page(new_page_id);
            if (!handle) return handle.error();
            auto& page = handle.value().get_mut();
            std::fill(page.data().begin(), page.data().end(), std::byte{0});
            PageHeader header{};
            header.page_id = new_page_id;
            header.page_type = PageType::Invalid;
            header.payload_size = static_cast<std::uint32_t>(page.payload_span().size());
            page.write_header(header);
            handle.value().mark_dirty();
            return std::move(handle.value());
        }
        shard.loading_pages.insert(new_page_id);
    }

    PageID evicted_page_id{};
    bool evicted_page = false;
    auto claim_res = claim_frame_for_miss(new_page_id, evicted_page_id, evicted_page);
    if (!claim_res) {
        std::lock_guard<std::mutex> lock(shard.mutex);
        shard.loading_pages.erase(new_page_id);
        shard.cv.notify_all();
        return Result<PageHandle>(claim_res.error());
    }
    const FrameID frame_id = claim_res.value();
    auto& frame = m_frames[frame_id.value()];
    std::unique_lock<std::mutex> io_lock(frame->io_mutex());

    if (frame->is_valid() && frame->is_dirty()) {
        auto write_res = flush_page_wal(m_wal_manager, frame->page());
        if (write_res) write_res = m_disk_manager->write_page(frame->page());
        if (!write_res) {
            frame->unpin();
            unpin_page(frame_id);
            io_lock.unlock();
            if (evicted_page) {
                auto& old_shard = m_shards[shard_index(evicted_page_id)];
                std::lock_guard<std::mutex> lock(old_shard.mutex);
                old_shard.page_table[evicted_page_id] = frame_id;
                old_shard.loading_pages.erase(evicted_page_id);
                old_shard.cv.notify_all();
            } else {
                std::lock_guard<std::mutex> fl(m_free_list_mutex);
                m_free_list.push_back(frame_id);
            }
            {
                std::lock_guard<std::mutex> lock(shard.mutex);
                shard.loading_pages.erase(new_page_id);
            }
            shard.cv.notify_all();
            return Result<PageHandle>(write_res.error());
        }
        set_frame_dirty(*frame, false);
        m_stats.flushes.fetch_add(1, std::memory_order_relaxed);
    }

    frame->page() = Page(new_page_id, m_page_size);
    auto& page = frame->page();
    std::fill(page.data().begin(), page.data().end(), std::byte{0});
    PageHeader header{};
    header.page_id = new_page_id;
    header.page_type = PageType::Invalid;
    header.payload_size = static_cast<std::uint32_t>(page.payload_span().size());
    page.write_header(header);
    frame->set_page_id(new_page_id);
    frame->set_valid(true);
    set_frame_dirty(*frame, true);
    m_replacer->record_access(frame_id);
    io_lock.unlock();

    if (evicted_page) {
        auto& old_shard = m_shards[shard_index(evicted_page_id)];
        std::lock_guard<std::mutex> lock(old_shard.mutex);
        old_shard.loading_pages.erase(evicted_page_id);
        old_shard.cv.notify_all();
    }
    {
        std::lock_guard<std::mutex> lock(shard.mutex);
        shard.page_table[new_page_id] = frame_id;
        shard.loading_pages.erase(new_page_id);
    }
    shard.cv.notify_all();
    return PageHandle(this, frame.get());
}

Result<PageHandle> BufferPool::fetch_for_overwrite(PageID page_id) {
    auto& shard = m_shards[shard_index(page_id)];
    {
        std::unique_lock<std::mutex> lock(shard.mutex);
        for (;;) {
            auto existing = shard.page_table.find(page_id);
            if (existing != shard.page_table.end()) {
                const FrameID frame_id = existing->second;
                m_frames[frame_id.value()]->pin();
                m_replacer->pin(frame_id);
                m_replacer->record_access(frame_id);
                return PageHandle(this, m_frames[frame_id.value()].get());
            }
            if (shard.loading_pages.find(page_id) == shard.loading_pages.end()) break;
            shard.cv.wait(lock, [&] {
                return shard.loading_pages.find(page_id) == shard.loading_pages.end();
            });
        }
        shard.loading_pages.insert(page_id);
    }

    PageID evicted_page_id{};
    bool evicted_page = false;
    auto claim_res = claim_frame_for_miss(page_id, evicted_page_id, evicted_page);
    if (!claim_res) {
        std::lock_guard<std::mutex> lock(shard.mutex);
        shard.loading_pages.erase(page_id);
        shard.cv.notify_all();
        return Result<PageHandle>(claim_res.error());
    }
    const FrameID frame_id = claim_res.value();
    auto& frame = m_frames[frame_id.value()];
    std::unique_lock<std::mutex> io_lock(frame->io_mutex());
    if (frame->is_valid() && frame->is_dirty()) {
        auto write_res = flush_page_wal(m_wal_manager, frame->page());
        if (write_res) write_res = m_disk_manager->write_page(frame->page());
        if (!write_res) {
            frame->unpin();
            unpin_page(frame_id);
            io_lock.unlock();
            if (evicted_page) {
                auto& old_shard = m_shards[shard_index(evicted_page_id)];
                std::lock_guard<std::mutex> lock(old_shard.mutex);
                old_shard.page_table[evicted_page_id] = frame_id;
                old_shard.loading_pages.erase(evicted_page_id);
                old_shard.cv.notify_all();
            } else {
                std::lock_guard<std::mutex> fl(m_free_list_mutex);
                m_free_list.push_back(frame_id);
            }
            {
                std::lock_guard<std::mutex> lock(shard.mutex);
                shard.loading_pages.erase(page_id);
            }
            shard.cv.notify_all();
            return Result<PageHandle>(write_res.error());
        }
        set_frame_dirty(*frame, false);
        m_stats.flushes.fetch_add(1, std::memory_order_relaxed);
    }

    frame->page() = Page(page_id, m_page_size);
    frame->set_page_id(page_id);
    frame->set_valid(true);
    set_frame_dirty(*frame, true);
    m_replacer->record_access(frame_id);
    io_lock.unlock();

    if (evicted_page) {
        auto& old_shard = m_shards[shard_index(evicted_page_id)];
        std::lock_guard<std::mutex> lock(old_shard.mutex);
        old_shard.loading_pages.erase(evicted_page_id);
        old_shard.cv.notify_all();
    }
    {
        std::lock_guard<std::mutex> lock(shard.mutex);
        shard.page_table[page_id] = frame_id;
        shard.loading_pages.erase(page_id);
    }
    shard.cv.notify_all();
    return PageHandle(this, frame.get());
}

Result<void> BufferPool::flush_page(PageID page_id) {
    FrameID frame_id;
    auto& shard = m_shards[shard_index(page_id)];
    {
        std::lock_guard<std::mutex> lock(shard.mutex);
        auto it = shard.page_table.find(page_id);
        if (it == shard.page_table.end()) {
            return Result<void>::success();
        }
        frame_id = it->second;
    }
    
    auto& frame = m_frames[frame_id.value()];
    std::lock_guard<std::mutex> io_lock(frame->io_mutex());
    
    if (frame->is_valid() && frame->page_id() == page_id && frame->is_dirty()) {
        auto write_res = flush_page_wal(m_wal_manager, frame->page());
        if (write_res) write_res = m_disk_manager->write_page(frame->page());
        if (!write_res) return write_res;
        
        set_frame_dirty(*frame, false);
        m_stats.flushes.fetch_add(1, std::memory_order_relaxed);
    }
    
    return Result<void>::success();
}

Result<std::size_t> BufferPool::flush_dirty_if_above(double high_water, double low_water) {
    if (m_pool_size == 0) return std::size_t{0};
    const std::size_t high_frames = static_cast<std::size_t>(
        static_cast<double>(m_pool_size) * (std::max)(0.1, (std::min)(1.0, high_water)));
    const std::size_t low_frames = static_cast<std::size_t>(
        static_cast<double>(m_pool_size) * (std::max)(0.0, (std::min)(high_water, low_water)));
    const std::size_t current_dirty = m_dirty_count.load(std::memory_order_relaxed);
    if (current_dirty <= high_frames) {
        return std::size_t{0};
    }

    const std::size_t need_flush = current_dirty - low_frames;
    std::vector<std::pair<PageID, FrameID>> candidates;
    candidates.reserve(need_flush);
    for (auto& shard : m_shards) {
        std::lock_guard<std::mutex> page_lock(shard.mutex);
        for (const auto& [page_id, frame_id] : shard.page_table) {
            auto& frame = m_frames[frame_id.value()];
            if (frame->is_dirty() && frame->pin_count() == 0) {
                candidates.emplace_back(page_id, frame_id);
                if (candidates.size() >= need_flush) break;
            }
        }
        if (candidates.size() >= need_flush) break;
    }

    std::size_t flushed = 0;
    for (const auto& [page_id, frame_id] : candidates) {
        auto& frame = m_frames[frame_id.value()];
        std::unique_lock<std::mutex> io_lock(frame->io_mutex(), std::try_to_lock);
        if (!io_lock.owns_lock()) continue;
        if (frame->is_valid() && frame->page_id() == page_id && frame->is_dirty() && frame->pin_count() == 0) {
            auto write_res = flush_page_wal(m_wal_manager, frame->page());
            if (write_res) write_res = m_disk_manager->write_page(frame->page());
            if (!write_res) return Result<std::size_t>(write_res.error());
            set_frame_dirty(*frame, false);
            m_stats.flushes.fetch_add(1, std::memory_order_relaxed);
            ++flushed;
        }
    }
    return flushed;
}

Result<void> BufferPool::flush_all() {
    std::vector<std::pair<PageID, FrameID>> dirty_candidates;
    dirty_candidates.reserve(m_dirty_count.load(std::memory_order_relaxed));
    for (auto& shard : m_shards) {
        std::lock_guard<std::mutex> page_lock(shard.mutex);
        for (const auto& [page_id, frame_id] : shard.page_table) {
            if (m_frames[frame_id.value()]->is_dirty()) {
                dirty_candidates.emplace_back(page_id, frame_id);
            }
        }
    }

    if (dirty_candidates.empty()) return Result<void>::success();

    // Sort by FrameID to guarantee deadlock-free lock acquisition across batches.
    std::sort(dirty_candidates.begin(), dirty_candidates.end(),
              [](const auto& a, const auto& b) { return a.second.value() < b.second.value(); });

    // Two-phase batched flush preserves strict WAL-before-data durability while
    // collapsing per-page WAL fsyncs into one fsync per batch (128 pages).
    constexpr std::size_t BATCH_SIZE = 128;
    struct StagedFrame {
        BufferFrame* frame;
        PageID page_id;
        std::uint64_t wal_lsn;
    };
    std::vector<std::unique_lock<std::mutex>> locks;
    std::vector<StagedFrame> staged;
    locks.reserve(BATCH_SIZE);
    staged.reserve(BATCH_SIZE);

    for (std::size_t base = 0; base < dirty_candidates.size(); base += BATCH_SIZE) {
        const std::size_t end = (std::min)(dirty_candidates.size(), base + BATCH_SIZE);
        locks.clear();
        staged.clear();
        std::uint64_t max_lsn = 0;

        for (std::size_t i = base; i < end; ++i) {
            const PageID page_id = dirty_candidates[i].first;
            auto& frame = m_frames[dirty_candidates[i].second.value()];
            std::unique_lock<std::mutex> io_lock(frame->io_mutex());
            if (!frame->is_valid() || frame->page_id() != page_id || !frame->is_dirty()) {
                continue;
            }
            std::uint64_t page_lsn = frame->page().read_header().lsn;
            if (m_wal_manager != nullptr) {
                auto log_res = m_disk_manager->log_page_image_buffered(frame->page());
                if (!log_res) {
                    NEMO_LOG_ERROR("BufferPool", "Failed to buffer page WAL image during flush_all");
                    return Result<void>(log_res.error());
                }
                if (log_res.value() > page_lsn) page_lsn = log_res.value();
            }
            if (page_lsn > max_lsn) max_lsn = page_lsn;
            staged.push_back(StagedFrame{frame.get(), page_id, page_lsn});
            locks.push_back(std::move(io_lock));
        }

        if (staged.empty()) continue;

        if (m_wal_manager != nullptr && max_lsn != 0) {
            try {
                m_wal_manager->flush_up_to_immediate(wal::LSN(max_lsn));
            } catch (const std::exception& error) {
                NEMO_LOG_ERROR("BufferPool", std::string("Failed to flush WAL batch: ") + error.what());
                return Status::IOError;
            }
        }

        for (const auto& entry : staged) {
            auto write_res = m_disk_manager->write_page_data_only(entry.frame->page());
            if (!write_res) {
                NEMO_LOG_ERROR("BufferPool", "Failed to write page during batched flush_all");
                return write_res;
            }
            set_frame_dirty(*entry.frame, false);
            m_stats.flushes.fetch_add(1, std::memory_order_relaxed);
        }
    }

    return Result<void>::success();
}

Result<void> BufferPool::write_recovery_page(
    PageID page_id, std::span<const std::byte> page_bytes) {
    if (page_bytes.size() != m_page_size) {
        return Result<void>(Status::InvalidArgument);
    }

    auto handle_result = fetch_page(page_id);
    if (!handle_result) return Result<void>(handle_result.error());

    auto& page = handle_result.value().get_mut();
    std::copy(page_bytes.begin(), page_bytes.end(), page.data().begin());
    auto write_result = m_disk_manager->write_page_from_recovery(page);
    if (!write_result) return write_result;
    page.clear_dirty();
    {
        auto& shard = m_shards[shard_index(page_id)];
        std::lock_guard<std::mutex> page_lock(shard.mutex);
        auto it = shard.page_table.find(page_id);
        if (it != shard.page_table.end()) {
            set_frame_dirty(*m_frames[it->second.value()], false);
        }
    }
    return Result<void>::success();
}

void BufferPool::evict_pages_from(PageID min_page_id) noexcept {
    std::vector<FrameID> freed;
    for (auto& shard : m_shards) {
        std::lock_guard<std::mutex> page_lock(shard.mutex);
        for (auto it = shard.page_table.begin(); it != shard.page_table.end(); ) {
            if (it->first.value() < min_page_id.value()) {
                ++it;
                continue;
            }
            const FrameID fid = it->second;
            auto& frame = m_frames[fid.value()];
            if (frame->pin_count() > 0) {
                ++it;
                continue;
            }
            std::lock_guard<std::mutex> io_lock(frame->io_mutex());
            set_frame_dirty(*frame, false);
            frame->set_valid(false);
            frame->set_page_id(PageID{});
            m_replacer->pin(fid);
            freed.push_back(fid);
            it = shard.page_table.erase(it);
        }
    }
    if (!freed.empty()) {
        std::lock_guard<std::mutex> fl(m_free_list_mutex);
        for (FrameID fid : freed) m_free_list.push_back(fid);
    }
}

void BufferPool::discard_dirty_pages() noexcept {
    for (auto& shard : m_shards) {
        std::lock_guard<std::mutex> page_lock(shard.mutex);
        for (const auto& [_, frame_id] : shard.page_table) {
            auto& frame = m_frames[frame_id.value()];
            std::lock_guard<std::mutex> io_lock(frame->io_mutex());
            set_frame_dirty(*frame, false);
        }
    }
}

} // namespace nemo::storage
