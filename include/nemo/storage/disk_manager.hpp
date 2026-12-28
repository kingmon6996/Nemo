// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#ifndef NEMO_STORAGE_DISK_MANAGER_HPP
#define NEMO_STORAGE_DISK_MANAGER_HPP

#include "nemo/core/result.hpp"
#include "nemo/core/config.hpp"
#include "nemo/storage/page.hpp"
#include "nemo/storage/database_header.hpp"
#include "nemo/storage/file_manager.hpp"
#include "nemo/storage/free_page_manager.hpp"
#include <filesystem>
#include <memory>
#include <mutex>

namespace nemo::wal { class WALManager; }
namespace nemo::storage {

class DiskManager {
public:
    // Factory method for creating a new database
    static Result<std::unique_ptr<DiskManager>> create(
        const std::filesystem::path& path,
        const Config& config
    );

    // Factory method for opening an existing database
    static Result<std::unique_ptr<DiskManager>> open(
        const std::filesystem::path& path,
        const Config& config
    );

    ~DiskManager();

    // Disable copy, allow move
    DiskManager(const DiskManager&) = delete;
    DiskManager& operator=(const DiskManager&) = delete;
    DiskManager(DiskManager&&) noexcept;
    DiskManager& operator=(DiskManager&&) noexcept;

    Result<void> close();
    Result<void> close_without_flush();

    Result<Page> read_page(PageID page_id);
    Result<void> write_page(const Page& page);
    // Two-phase crash-safe batched write helpers (caller MUST flush WAL between steps):
    //   1. log_page_image_buffered(page) appends PageWrite image to WAL without fsync
    //   2. WALManager::flush() (or flush_up_to_immediate) persists all logged images
    //   3. write_page_data_only(page) writes checksummed page bytes to data.nm
    Result<std::uint64_t> log_page_image_buffered(Page& page);
    Result<void> write_page_data_only(const Page& page);
    Result<void> write_page_from_recovery(const Page& page);

    Result<PageID> allocate_page();
    Result<PageID> reserve_page_id();
    Result<void> deallocate_page(PageID page_id);
    // Mark a page already validated in the BufferPool (non-0, non-FreeSpace) as free
    // without performing a raw disk read that fails on unflushed newly allocated pages.
    Result<void> release_validated_page(PageID page_id);

    Result<void> flush();
    std::vector<PageID> free_page_snapshot() const;
    Result<void> restore_free_pages(std::vector<PageID> free_pages);
    Result<void> relocate_free_page_bitmap_low();
    Result<std::uint64_t> truncate_unused_tail_pages();
    Result<void> reload_after_recovery();
    std::unique_lock<std::recursive_mutex> checkpoint_guard() {
        return std::unique_lock<std::recursive_mutex>(m_write_mutex);
    }
    std::uint64_t file_size() const;
    std::size_t page_size() const noexcept { return m_config.page_size(); }
    void set_wal_manager(wal::WALManager* manager) noexcept { m_wal_manager = manager; }

    const DatabaseHeader& get_database_header() const { return m_db_header; }
    void set_catalog_root_page(PageID page_id) noexcept {
        m_db_header.catalog_root_page = page_id;
    }
    void set_metadata_root_page(PageID page_id) noexcept {
        m_db_header.metadata_root_page = page_id;
    }

private:
    DiskManager(const Config& config);

    Result<void> init_new_database(const std::filesystem::path& path);
    Result<void> load_existing_database(const std::filesystem::path& path);
    Result<void> load_free_page_bitmap();
    Result<void> persist_free_page_bitmap();
    Result<std::uint64_t> calculate_offset(PageID page_id) const;
    Result<void> write_page_impl(const Page& page, bool log_page_image);
    Result<std::uint64_t> append_page_image_raw(Page& mutable_page, std::uint64_t offset, PageHeader& header);

    Config m_config;
    DatabaseHeader m_db_header;
    FileManager m_file_manager;
    FreePageManager m_free_page_manager;
    wal::WALManager* m_wal_manager{nullptr};
    std::recursive_mutex m_write_mutex;
    std::mutex m_alloc_mutex;
    std::uint64_t m_extended_pages{0};
    bool m_is_open{false};
};

} // namespace nemo::storage

#endif // NEMO_STORAGE_DISK_MANAGER_HPP
