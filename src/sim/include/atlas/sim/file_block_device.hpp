// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file file_block_device.hpp
/// @brief Host POSIX file-backed and sparse large-capacity block_device simulator.

#pragma once

#if defined(__unix__) || defined(__APPLE__)

#include "atlas/block/block_device.hpp"
#include "atlas/core/error.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <span>

namespace atlas::sim
{

/// POSIX file-backed block device supporting sparse multi-GiB images and real fsync().
class file_block_device final : public block::block_device
{
public:
    file_block_device() noexcept = default;
    file_block_device(const file_block_device&) = delete;
    file_block_device& operator=(const file_block_device&) = delete;

    ~file_block_device() noexcept override
    {
        close();
    }

    /// Open or create a file-backed (optionally sparse) disk image of `sector_count` sectors.
    [[nodiscard]] core::error open_or_create(const char* path,
                                             uint64_t sector_count,
                                             uint32_t sector_size = 512U,
                                             bool read_only = false) noexcept
    {
        close();
        if (path == nullptr || sector_size == 0U)
        {
            return core::error::invalid_argument;
        }
        const int flags = read_only ? O_RDONLY : (O_RDWR | O_CREAT);
        const int fd = ::open(path, flags, 0644);
        if (fd < 0)
        {
            return core::error::io_error;
        }
        const uint64_t target_bytes = sector_count * static_cast<uint64_t>(sector_size);
        if (!read_only && sector_count > 0U)
        {
            if (::ftruncate(fd, static_cast<off_t>(target_bytes)) != 0)
            {
                ::close(fd);
                return core::error::io_error;
            }
        }
        else if (sector_count == 0U)
        {
            struct stat st{};
            if (::fstat(fd, &st) != 0)
            {
                ::close(fd);
                return core::error::io_error;
            }
            sector_count = static_cast<uint64_t>(st.st_size) / static_cast<uint64_t>(sector_size);
        }
        m_fd = fd;
        m_sector_count = sector_count;
        m_sector_size = sector_size;
        m_read_only = read_only;
        return core::error::ok;
    }

    void close() noexcept
    {
        if (m_fd >= 0)
        {
            ::close(m_fd);
            m_fd = -1;
        }
    }

    [[nodiscard]] block::block_device_info info() const noexcept override
    {
        return block::block_device_info{
            .sector_count = m_sector_count,
            .sector_size = m_sector_size,
            .read_only = m_read_only,
            .supports_trim = false,
            .has_volatile_write_cache = true,
            .removable = false,
        };
    }

    [[nodiscard]] bool is_present() const noexcept override
    {
        return m_fd >= 0;
    }

    [[nodiscard]] core::error read_sectors(uint64_t lba,
                                           uint32_t count,
                                           std::span<uint8_t> out) noexcept override
    {
        if (m_fd < 0)
        {
            return core::error::device_not_ready;
        }
        if (lba > m_sector_count || static_cast<uint64_t>(count) > m_sector_count - lba)
        {
            return core::error::out_of_range;
        }
        const uint64_t total_bytes =
            static_cast<uint64_t>(count) * static_cast<uint64_t>(m_sector_size);
        if (out.size() < total_bytes)
        {
            return core::error::invalid_argument;
        }
        const off_t offset = static_cast<off_t>(lba * static_cast<uint64_t>(m_sector_size));
        std::size_t done = 0U;
        while (done < total_bytes)
        {
            const ssize_t n =
                ::pread(m_fd, out.data() + done, static_cast<std::size_t>(total_bytes - done),
                        offset + static_cast<off_t>(done));
            if (n < 0)
            {
                return core::error::io_error;
            }
            if (n == 0)
            {
                std::memset(out.data() + done, 0, static_cast<std::size_t>(total_bytes - done));
                break;
            }
            done += static_cast<std::size_t>(n);
        }
        return core::error::ok;
    }

    [[nodiscard]] core::error write_sectors(uint64_t lba,
                                            uint32_t count,
                                            std::span<const uint8_t> data) noexcept override
    {
        if (m_fd < 0)
        {
            return core::error::device_not_ready;
        }
        if (m_read_only)
        {
            return core::error::read_only;
        }
        if (lba > m_sector_count || static_cast<uint64_t>(count) > m_sector_count - lba)
        {
            return core::error::out_of_range;
        }
        const uint64_t total_bytes =
            static_cast<uint64_t>(count) * static_cast<uint64_t>(m_sector_size);
        if (data.size() < total_bytes)
        {
            return core::error::invalid_argument;
        }
        const off_t offset = static_cast<off_t>(lba * static_cast<uint64_t>(m_sector_size));
        std::size_t done = 0U;
        while (done < total_bytes)
        {
            const ssize_t n =
                ::pwrite(m_fd, data.data() + done, static_cast<std::size_t>(total_bytes - done),
                         offset + static_cast<off_t>(done));
            if (n <= 0)
            {
                return core::error::io_error;
            }
            done += static_cast<std::size_t>(n);
        }
        return core::error::ok;
    }

    [[nodiscard]] core::error sync() noexcept override
    {
        if (m_fd < 0)
        {
            return core::error::device_not_ready;
        }
        return (::fsync(m_fd) == 0) ? core::error::ok : core::error::io_error;
    }

private:
    int m_fd{-1};
    uint64_t m_sector_count{0U};
    uint32_t m_sector_size{512U};
    bool m_read_only{false};
};

} // namespace atlas::sim

#endif
