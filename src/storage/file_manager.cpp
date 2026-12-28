// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#include "nemo/storage/file_manager.hpp"
#include "nemo/logging/logger.hpp"

namespace nemo::storage {

FileManager::FileManager() = default;

FileManager::~FileManager() {
    (void)close();
}

FileManager::FileManager(FileManager&& other) noexcept 
    : m_path(std::move(other.m_path)), m_file(std::move(other.m_file)), m_is_open(other.m_is_open) {
    other.m_is_open = false;
}

FileManager& FileManager::operator=(FileManager&& other) noexcept {
    if (this != &other) {
        (void)close();
        m_path = std::move(other.m_path);
        m_file = std::move(other.m_file);
        m_is_open = other.m_is_open;
        other.m_is_open = false;
    }
    return *this;
}

Result<void> FileManager::create_file(const std::filesystem::path& path) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_is_open) return Result<void>(Status::InvalidState);
        if (std::filesystem::exists(path)) {
            return Result<void>(Status::AlreadyExists);
        }

        m_file.open(path, std::ios::out | std::ios::binary);
        if (!m_file.is_open()) {
            return Result<void>(Status::IOError);
        }
        m_file.close();
    }

    return open_file(path);
}

Result<void> FileManager::open_file(const std::filesystem::path& path) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_is_open) return Result<void>(Status::InvalidState);

    m_file.open(path, std::ios::in | std::ios::out | std::ios::binary);
    if (!m_file.is_open()) {
        return Result<void>(Status::IOError);
    }
    
    // Clear any potential error flags from previous operations
    m_file.clear();
    m_path = path;
    m_is_open = true;
    return Result<void>::success();
}

Result<void> FileManager::close() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_is_open) {
        m_file.flush();
        const bool flush_failed = m_file.fail();
        if (flush_failed) m_file.clear();
        m_file.close();
        m_is_open = false;
        
        if (flush_failed || m_file.fail()) {
            return Result<void>(Status::IOError);
        }
    }
    return Result<void>::success();
}

bool FileManager::is_open() const noexcept {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_is_open;
}

Result<void> FileManager::read(std::uint64_t offset, std::span<std::byte> buffer) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_is_open) return Result<void>(Status::InvalidState);

    m_file.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (m_file.fail()) {
        m_file.clear();
        return Result<void>(Status::IOError);
    }

    m_file.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
    if (m_file.fail()) {
        m_file.clear();
        return Result<void>(Status::IOError);
    }
    
    return Result<void>::success();
}

Result<void> FileManager::write(std::uint64_t offset, std::span<const std::byte> buffer) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_is_open) return Result<void>(Status::InvalidState);

    m_file.seekp(static_cast<std::streamoff>(offset), std::ios::beg);
    if (m_file.fail()) {
        m_file.clear();
        return Result<void>(Status::IOError);
    }

    m_file.write(reinterpret_cast<const char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
    if (m_file.fail()) {
        m_file.clear();
        return Result<void>(Status::IOError);
    }

    return Result<void>::success();
}

Result<void> FileManager::flush() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_is_open) return Result<void>(Status::InvalidState);

    m_file.flush();
    if (m_file.fail()) {
        m_file.clear();
        return Result<void>(Status::IOError);
    }
    
    // Note: To be fully durable across crashes, we would need to call fsync() on POSIX
    // or FlushFileBuffers() on Windows on the underlying native file descriptor.
    // For Module 2, std::fstream::flush() pushes user-space buffers to the OS.
    return Result<void>::success();
}

Result<void> FileManager::truncate(std::uint64_t new_size) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_is_open || m_path.empty()) return Result<void>(Status::InvalidState);
    m_file.flush();
    m_file.close();
    std::error_code ec;
    std::filesystem::resize_file(m_path, new_size, ec);
    m_file.open(m_path, std::ios::in | std::ios::out | std::ios::binary);
    if (!m_file.is_open()) {
        m_is_open = false;
        return Result<void>(Status::IOError);
    }
    m_file.clear();
    if (ec) return Result<void>(Status::IOError);
    return Result<void>::success();
}

Result<std::uint64_t> FileManager::file_size() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_is_open) return Result<std::uint64_t>(Status::InvalidState);

    // Remember current position
    auto current_pos = m_file.tellg();
    
    m_file.seekg(0, std::ios::end);
    std::uint64_t size = static_cast<std::uint64_t>(m_file.tellg());
    
    // Restore
    m_file.seekg(current_pos, std::ios::beg);
    
    return size;
}

} // namespace nemo::storage
