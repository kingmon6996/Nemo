// Copyright 2026 Pravanjan Roy (kingmon6996)
// SPDX-License-Identifier: Apache-2.0

#include "nemo/wal/wal_segment.hpp"
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>

// For persistent native OS handles & fsync
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifdef ERROR
#undef ERROR
#endif
#else
#include <cerrno>
#include <unistd.h>
#include <fcntl.h>
#endif

namespace nemo::wal {
namespace {

bool read_exact_native(
#ifdef _WIN32
    HANDLE handle,
#else
    int fd,
#endif
    std::uint64_t offset, void* dst, std::size_t size) {
    std::uint8_t* out = static_cast<std::uint8_t*>(dst);
    std::size_t total = 0;
#ifdef _WIN32
    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(handle, pos, nullptr, FILE_BEGIN)) {
        return false;
    }
    while (total < size) {
        const DWORD chunk = static_cast<DWORD>(
            std::min<std::size_t>(size - total, 64U * 1024U * 1024U));
        DWORD read_bytes = 0;
        if (!ReadFile(handle, out + total, chunk, &read_bytes, nullptr) ||
            read_bytes == 0) {
            return false;
        }
        total += read_bytes;
    }
    return true;
#else
    while (total < size) {
        const ssize_t n = ::pread(
            fd, out + total, size - total, static_cast<off_t>(offset + total));
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        total += static_cast<std::size_t>(n);
    }
    return true;
#endif
}

bool write_exact_native(
#ifdef _WIN32
    HANDLE handle,
#else
    int fd,
#endif
    const void* src, std::size_t size) {
    const std::uint8_t* in = static_cast<const std::uint8_t*>(src);
    std::size_t total = 0;
#ifdef _WIN32
    while (total < size) {
        const DWORD chunk = static_cast<DWORD>(
            std::min<std::size_t>(size - total, 64U * 1024U * 1024U));
        DWORD written = 0;
        if (!WriteFile(handle, in + total, chunk, &written, nullptr) ||
            written == 0) {
            return false;
        }
        total += written;
    }
    return true;
#else
    while (total < size) {
        const ssize_t n = ::write(fd, in + total, size - total);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        total += static_cast<std::size_t>(n);
    }
    return true;
#endif
}

void serialize_header(const SegmentHeader& h, std::uint8_t* buf) {
    std::memcpy(buf + 0, &h.magic, sizeof(h.magic));
    std::memcpy(buf + 4, &h.format_version, sizeof(h.format_version));
    std::memcpy(buf + 8, &h.segment_id, sizeof(h.segment_id));
    std::memcpy(buf + 16, &h.start_lsn, sizeof(h.start_lsn));
}

void deserialize_header(const std::uint8_t* buf, SegmentHeader& h) {
    std::memcpy(&h.magic, buf + 0, sizeof(h.magic));
    std::memcpy(&h.format_version, buf + 4, sizeof(h.format_version));
    std::memcpy(&h.segment_id, buf + 8, sizeof(h.segment_id));
    std::memcpy(&h.start_lsn, buf + 16, sizeof(h.start_lsn));
}

} // namespace

WALSegment::WALSegment(const std::string& directory, std::uint64_t segment_id)
    : m_segment_id(segment_id) {
    m_path = build_path(directory, segment_id);
}

WALSegment::~WALSegment() {
    try {
        close();
    } catch (...) {
    }
}

std::string WALSegment::build_path(const std::string& directory, std::uint64_t segment_id) {
    std::ostringstream oss;
    oss << directory << "/";
    oss << std::setw(16) << std::setfill('0') << segment_id << ".wal";
    return oss.str();
}

bool WALSegment::open_read() {
    close();
#ifdef _WIN32
    HANDLE handle = CreateFileW(
        std::filesystem::path(m_path).c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER file_sz{};
    if (!GetFileSizeEx(handle, &file_sz) ||
        file_sz.QuadPart < static_cast<LONGLONG>(HEADER_SIZE)) {
        CloseHandle(handle);
        return false;
    }

    std::uint8_t hdr_buf[HEADER_SIZE]{};
    if (!read_exact_native(handle, 0, hdr_buf, HEADER_SIZE)) {
        CloseHandle(handle);
        return false;
    }
    SegmentHeader header{};
    deserialize_header(hdr_buf, header);
    if (header.magic != MAGIC || header.format_version != FORMAT_VERSION ||
        header.segment_id != m_segment_id) {
        CloseHandle(handle);
        return false;
    }

    m_handle = handle;
    m_size = static_cast<std::uint64_t>(file_sz.QuadPart);
#else
    const int fd = ::open(m_path.c_str(), O_RDONLY);
    if (fd < 0) return false;

    const off_t file_sz = ::lseek(fd, 0, SEEK_END);
    if (file_sz < static_cast<off_t>(HEADER_SIZE)) {
        ::close(fd);
        return false;
    }

    std::uint8_t hdr_buf[HEADER_SIZE]{};
    if (!read_exact_native(fd, 0, hdr_buf, HEADER_SIZE)) {
        ::close(fd);
        return false;
    }
    SegmentHeader header{};
    deserialize_header(hdr_buf, header);
    if (header.magic != MAGIC || header.format_version != FORMAT_VERSION ||
        header.segment_id != m_segment_id) {
        ::close(fd);
        return false;
    }

    m_fd = fd;
    m_size = static_cast<std::uint64_t>(file_sz);
#endif
    m_start_lsn = LSN(header.start_lsn);
    m_is_open = true;
    m_write_mode = false;
    return true;
}

bool WALSegment::open_append(LSN start_lsn) {
    close();
    const bool exists = std::filesystem::exists(m_path);
#ifdef _WIN32
    HANDLE handle = CreateFileW(
        std::filesystem::path(m_path).c_str(),
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        exists ? OPEN_EXISTING : CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;

    if (exists) {
        LARGE_INTEGER file_sz{};
        if (!GetFileSizeEx(handle, &file_sz) ||
            file_sz.QuadPart < static_cast<LONGLONG>(HEADER_SIZE)) {
            CloseHandle(handle);
            return false;
        }
        std::uint8_t hdr_buf[HEADER_SIZE]{};
        if (!read_exact_native(handle, 0, hdr_buf, HEADER_SIZE)) {
            CloseHandle(handle);
            return false;
        }
        SegmentHeader header{};
        deserialize_header(hdr_buf, header);
        if (header.magic != MAGIC || header.format_version != FORMAT_VERSION ||
            header.segment_id != m_segment_id) {
            CloseHandle(handle);
            return false;
        }
        LARGE_INTEGER zero{};
        if (!SetFilePointerEx(handle, zero, nullptr, FILE_END)) {
            CloseHandle(handle);
            return false;
        }
        m_size = static_cast<std::uint64_t>(file_sz.QuadPart);
        m_start_lsn = LSN(header.start_lsn);
    } else {
        SegmentHeader header{};
        header.magic = MAGIC;
        header.format_version = FORMAT_VERSION;
        header.segment_id = m_segment_id;
        header.start_lsn = start_lsn.value();
        std::uint8_t hdr_buf[HEADER_SIZE]{};
        serialize_header(header, hdr_buf);
        if (!write_exact_native(handle, hdr_buf, HEADER_SIZE)) {
            CloseHandle(handle);
            return false;
        }
        m_size = HEADER_SIZE;
        m_start_lsn = start_lsn;
    }
    m_handle = handle;
#else
    const int flags = exists ? (O_RDWR) : (O_RDWR | O_CREAT | O_TRUNC);
    const int fd = ::open(m_path.c_str(), flags, 0644);
    if (fd < 0) return false;

    if (exists) {
        const off_t file_sz = ::lseek(fd, 0, SEEK_END);
        if (file_sz < static_cast<off_t>(HEADER_SIZE)) {
            ::close(fd);
            return false;
        }
        std::uint8_t hdr_buf[HEADER_SIZE]{};
        if (!read_exact_native(fd, 0, hdr_buf, HEADER_SIZE)) {
            ::close(fd);
            return false;
        }
        SegmentHeader header{};
        deserialize_header(hdr_buf, header);
        if (header.magic != MAGIC || header.format_version != FORMAT_VERSION ||
            header.segment_id != m_segment_id) {
            ::close(fd);
            return false;
        }
        if (::lseek(fd, 0, SEEK_END) < 0) {
            ::close(fd);
            return false;
        }
        m_size = static_cast<std::uint64_t>(file_sz);
        m_start_lsn = LSN(header.start_lsn);
    } else {
        SegmentHeader header{};
        header.magic = MAGIC;
        header.format_version = FORMAT_VERSION;
        header.segment_id = m_segment_id;
        header.start_lsn = start_lsn.value();
        std::uint8_t hdr_buf[HEADER_SIZE]{};
        serialize_header(header, hdr_buf);
        if (!write_exact_native(fd, hdr_buf, HEADER_SIZE)) {
            ::close(fd);
            return false;
        }
        m_size = HEADER_SIZE;
        m_start_lsn = start_lsn;
    }
    m_fd = fd;
#endif
    m_is_open = true;
    m_write_mode = true;
    return true;
}

void WALSegment::close() {
    if (!m_is_open) return;

    bool flush_ok = true;
    std::string err_msg;
    if (m_write_mode) {
        try {
            flush();
        } catch (const std::exception& e) {
            flush_ok = false;
            err_msg = e.what();
        }
    }

#ifdef _WIN32
    if (m_handle != nullptr) {
        CloseHandle(static_cast<HANDLE>(m_handle));
        m_handle = nullptr;
    }
#else
    if (m_fd >= 0) {
        ::close(m_fd);
        m_fd = -1;
    }
#endif
    m_is_open = false;
    m_write_mode = false;
    if (!flush_ok) {
        throw std::runtime_error(err_msg.empty() ? "Failed to close WAL segment." : err_msg);
    }
}

bool WALSegment::append(const std::uint8_t* data, std::size_t size) {
    if (!m_is_open || !m_write_mode) return false;
    if (size == 0) return true;
#ifdef _WIN32
    if (!write_exact_native(static_cast<HANDLE>(m_handle), data, size)) {
        return false;
    }
#else
    if (!write_exact_native(m_fd, data, size)) {
        return false;
    }
#endif
    m_size += size;
    return true;
}

void WALSegment::flush() {
    if (!m_is_open || !m_write_mode) return;
#ifdef _WIN32
    if (!FlushFileBuffers(static_cast<HANDLE>(m_handle))) {
        const DWORD flush_error = GetLastError();
        throw std::runtime_error(
            "Failed to durably flush WAL segment (Windows error " +
            std::to_string(flush_error) + ").");
    }
#else
    if (::fsync(m_fd) != 0) {
        const int flush_error = errno;
        throw std::runtime_error(
            "Failed to durably flush WAL segment (errno " +
            std::to_string(flush_error) + ").");
    }
#endif
}

bool WALSegment::read(std::uint64_t offset, std::uint8_t* buffer, std::size_t size) {
    if (!m_is_open) return false;
    if (size == 0) return true;
#ifdef _WIN32
    return read_exact_native(static_cast<HANDLE>(m_handle), offset, buffer, size);
#else
    return read_exact_native(m_fd, offset, buffer, size);
#endif
}

} // namespace nemo::wal
