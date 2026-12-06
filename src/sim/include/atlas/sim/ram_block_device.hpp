// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file ram_block_device.hpp
/// @brief Zero-allocation RAM-backed block devices (caller-owned span or static array).

#pragma once

#include "atlas/block/block_device.hpp"
#include "atlas/core/error.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace atlas::sim
{

/// RAM-backed block device operating over a caller-owned byte buffer.
class span_ram_block_device final : public block::block_device
{
public:
    span_ram_block_device(std::span<uint8_t> storage,
                          uint32_t sector_size = 512U,
                          bool read_only = false) noexcept
        : m_storage(storage)
        , m_sector_size(sector_size == 0U ? 512U : sector_size)
        , m_read_only(read_only)
    {
    }

    [[nodiscard]] block::block_device_info info() const noexcept override
    {
        return block::block_device_info{
            .sector_count = m_storage.size() / static_cast<std::size_t>(m_sector_size),
            .sector_size = m_sector_size,
            .read_only = m_read_only,
            .supports_trim = true,
            .has_volatile_write_cache = false,
            .removable = false,
        };
    }

    [[nodiscard]] core::error read_sectors(uint64_t lba,
                                           uint32_t count,
                                           std::span<uint8_t> out) noexcept override
    {
        const uint64_t total_sectors = info().sector_count;
        if (lba > total_sectors || static_cast<uint64_t>(count) > total_sectors - lba)
        {
            return core::error::out_of_range;
        }
        const uint64_t bytes = static_cast<uint64_t>(count) * static_cast<uint64_t>(m_sector_size);
        if (out.size() < bytes)
        {
            return core::error::invalid_argument;
        }
        if (bytes > 0U)
        {
            const std::size_t offset =
                static_cast<std::size_t>(lba * static_cast<uint64_t>(m_sector_size));
            std::memcpy(out.data(), m_storage.data() + offset, static_cast<std::size_t>(bytes));
        }
        ++m_read_ops;
        m_sectors_read += count;
        return core::error::ok;
    }

    [[nodiscard]] core::error write_sectors(uint64_t lba,
                                            uint32_t count,
                                            std::span<const uint8_t> data) noexcept override
    {
        if (m_read_only)
        {
            return core::error::read_only;
        }
        const uint64_t total_sectors = info().sector_count;
        if (lba > total_sectors || static_cast<uint64_t>(count) > total_sectors - lba)
        {
            return core::error::out_of_range;
        }
        const uint64_t bytes = static_cast<uint64_t>(count) * static_cast<uint64_t>(m_sector_size);
        if (data.size() < bytes)
        {
            return core::error::invalid_argument;
        }
        if (bytes > 0U)
        {
            const std::size_t offset =
                static_cast<std::size_t>(lba * static_cast<uint64_t>(m_sector_size));
            std::memcpy(m_storage.data() + offset, data.data(), static_cast<std::size_t>(bytes));
        }
        ++m_write_ops;
        m_sectors_written += count;
        return core::error::ok;
    }

    [[nodiscard]] core::error sync() noexcept override
    {
        ++m_sync_ops;
        return core::error::ok;
    }

    [[nodiscard]] core::error trim(uint64_t lba, uint32_t count) noexcept override
    {
        if (m_read_only)
        {
            return core::error::read_only;
        }
        const uint64_t total_sectors = info().sector_count;
        if (lba > total_sectors || static_cast<uint64_t>(count) > total_sectors - lba)
        {
            return core::error::out_of_range;
        }
        const uint64_t bytes = static_cast<uint64_t>(count) * static_cast<uint64_t>(m_sector_size);
        if (bytes > 0U)
        {
            const std::size_t offset =
                static_cast<std::size_t>(lba * static_cast<uint64_t>(m_sector_size));
            std::memset(m_storage.data() + offset, 0, static_cast<std::size_t>(bytes));
        }
        return core::error::ok;
    }

    void zero_all() noexcept
    {
        if (!m_storage.empty())
        {
            std::memset(m_storage.data(), 0, m_storage.size());
        }
    }

    [[nodiscard]] std::span<uint8_t> raw_bytes() noexcept
    {
        return m_storage;
    }

    [[nodiscard]] std::span<const uint8_t> raw_bytes() const noexcept
    {
        return m_storage;
    }

    [[nodiscard]] uint64_t read_ops() const noexcept { return m_read_ops; }
    [[nodiscard]] uint64_t write_ops() const noexcept { return m_write_ops; }
    [[nodiscard]] uint64_t sync_ops() const noexcept { return m_sync_ops; }
    [[nodiscard]] uint64_t sectors_read() const noexcept { return m_sectors_read; }
    [[nodiscard]] uint64_t sectors_written() const noexcept { return m_sectors_written; }

private:
    std::span<uint8_t> m_storage;
    uint32_t m_sector_size;
    bool m_read_only;
    uint64_t m_read_ops{0U};
    uint64_t m_write_ops{0U};
    uint64_t m_sync_ops{0U};
    uint64_t m_sectors_read{0U};
    uint64_t m_sectors_written{0U};
};

/// Inline-storage RAM block device for zero-allocation freestanding tests.
template <std::size_t SectorCount, uint32_t SectorSize = 512U>
class static_ram_block_device final : public block::block_device
{
public:
    static_ram_block_device() noexcept
        : m_inner(m_buf, SectorSize, false)
    {
    }

    [[nodiscard]] block::block_device_info info() const noexcept override
    {
        return m_inner.info();
    }

    [[nodiscard]] core::error read_sectors(uint64_t lba,
                                           uint32_t count,
                                           std::span<uint8_t> out) noexcept override
    {
        return m_inner.read_sectors(lba, count, out);
    }

    [[nodiscard]] core::error write_sectors(uint64_t lba,
                                            uint32_t count,
                                            std::span<const uint8_t> data) noexcept override
    {
        return m_inner.write_sectors(lba, count, data);
    }

    [[nodiscard]] core::error sync() noexcept override
    {
        return m_inner.sync();
    }

    [[nodiscard]] core::error trim(uint64_t lba, uint32_t count) noexcept override
    {
        return m_inner.trim(lba, count);
    }

    void zero_all() noexcept
    {
        m_inner.zero_all();
    }

    [[nodiscard]] span_ram_block_device& inner() noexcept
    {
        return m_inner;
    }

private:
    std::array<uint8_t, SectorCount * static_cast<std::size_t>(SectorSize)> m_buf{};
    span_ram_block_device m_inner;
};

} // namespace atlas::sim
