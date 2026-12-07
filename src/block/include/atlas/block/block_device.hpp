// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file block_device.hpp
/// @brief OS-independent 64-bit LBA block-device PAL and partition window adapter.

#pragma once

#include "atlas/core/error.hpp"

#include <cstdint>
#include <span>

namespace atlas::block
{

/// Static and dynamic capability descriptor for a block device.
struct block_device_info
{
    uint64_t sector_count{0U};
    uint32_t sector_size{512U};
    uint32_t physical_sector_size{512U};
    uint32_t dma_alignment_bytes{1U};
    /// Maximum sectors per single I/O request (0 = unspecified / device handles chunking).
    uint32_t max_transfer_sectors{0U};
    bool read_only{false};
    bool supports_trim{false};
    bool has_volatile_write_cache{false};
    bool removable{false};
    bool supports_scatter_gather{false};
    bool supports_fua{false};

    [[nodiscard]] constexpr uint64_t capacity_bytes() const noexcept
    {
        return sector_count * static_cast<uint64_t>(sector_size);
    }
};

/// Mutable scatter/gather I/O buffer descriptor (zero-allocation, caller-owned).
struct io_iovec
{
    uint8_t* data{nullptr};
    std::size_t size{0U};
};

/// Const scatter/gather I/O buffer descriptor (zero-allocation, caller-owned).
struct const_io_iovec
{
    const uint8_t* data{nullptr};
    std::size_t size{0U};
};

/// Abstract 64-bit LBA block-device interface (caller-owned, zero hidden globals).
class block_device
{
public:
    [[nodiscard]] virtual block_device_info info() const noexcept = 0;

    [[nodiscard]] virtual bool is_present() const noexcept
    {
        return true;
    }

    [[nodiscard]] virtual core::error read_sectors(uint64_t lba,
                                                   uint32_t count,
                                                   std::span<uint8_t> out) noexcept = 0;

    [[nodiscard]] virtual core::error write_sectors(uint64_t lba,
                                                    uint32_t count,
                                                    std::span<const uint8_t> data) noexcept = 0;

    /// Durability barrier: flush any device-internal volatile write caches to persistent media.
    [[nodiscard]] virtual core::error sync() noexcept = 0;

    /// Optional hint that sectors [lba, lba + count) are no longer in use.
    [[nodiscard]] virtual core::error trim(uint64_t lba, uint32_t count) noexcept
    {
        (void)lba;
        (void)count;
        return core::error::unsupported;
    }

    /// Optional scatter/gather read. Returns error::unsupported unless supports_scatter_gather is true.
    [[nodiscard]] virtual core::error read_sectors_sg(uint64_t lba,
                                                      uint32_t count,
                                                      std::span<const io_iovec> iov) noexcept
    {
        (void)lba;
        (void)count;
        (void)iov;
        return core::error::unsupported;
    }

    /// Optional scatter/gather write. Returns error::unsupported unless supports_scatter_gather is true.
    [[nodiscard]] virtual core::error write_sectors_sg(uint64_t lba,
                                                       uint32_t count,
                                                       std::span<const const_io_iovec> iov) noexcept
    {
        (void)lba;
        (void)count;
        (void)iov;
        return core::error::unsupported;
    }

protected:
    ~block_device() = default;
};

/// Bounds-checked partition window over an underlying block_device.
class partition_block_device final : public block_device
{
public:
    partition_block_device(block_device& parent,
                           uint64_t start_lba,
                           uint64_t sector_count,
                           bool read_only = false) noexcept
        : m_parent(parent)
        , m_start_lba(start_lba)
        , m_sector_count(sector_count)
        , m_read_only(read_only)
    {
    }

    [[nodiscard]] block_device_info info() const noexcept override
    {
        block_device_info parent_info = m_parent.info();
        uint64_t clamped_count = 0U;
        if (m_start_lba < parent_info.sector_count)
        {
            const uint64_t avail = parent_info.sector_count - m_start_lba;
            clamped_count = (m_sector_count < avail) ? m_sector_count : avail;
        }
        parent_info.sector_count = clamped_count;
        parent_info.read_only = parent_info.read_only || m_read_only;
        return parent_info;
    }

    [[nodiscard]] bool is_present() const noexcept override
    {
        return m_parent.is_present();
    }

    [[nodiscard]] core::error read_sectors(uint64_t lba,
                                           uint32_t count,
                                           std::span<uint8_t> out) noexcept override
    {
        if (!in_bounds(lba, count))
        {
            return core::error::out_of_range;
        }
        return m_parent.read_sectors(m_start_lba + lba, count, out);
    }

    [[nodiscard]] core::error write_sectors(uint64_t lba,
                                            uint32_t count,
                                            std::span<const uint8_t> data) noexcept override
    {
        if (m_read_only)
        {
            return core::error::read_only;
        }
        if (!in_bounds(lba, count))
        {
            return core::error::out_of_range;
        }
        return m_parent.write_sectors(m_start_lba + lba, count, data);
    }

    [[nodiscard]] core::error sync() noexcept override
    {
        return m_parent.sync();
    }

    [[nodiscard]] core::error trim(uint64_t lba, uint32_t count) noexcept override
    {
        if (m_read_only)
        {
            return core::error::read_only;
        }
        if (!in_bounds(lba, count))
        {
            return core::error::out_of_range;
        }
        return m_parent.trim(m_start_lba + lba, count);
    }

    [[nodiscard]] core::error read_sectors_sg(uint64_t lba,
                                              uint32_t count,
                                              std::span<const io_iovec> iov) noexcept override
    {
        if (!in_bounds(lba, count))
        {
            return core::error::out_of_range;
        }
        return m_parent.read_sectors_sg(m_start_lba + lba, count, iov);
    }

    [[nodiscard]] core::error write_sectors_sg(uint64_t lba,
                                               uint32_t count,
                                               std::span<const const_io_iovec> iov) noexcept override
    {
        if (m_read_only)
        {
            return core::error::read_only;
        }
        if (!in_bounds(lba, count))
        {
            return core::error::out_of_range;
        }
        return m_parent.write_sectors_sg(m_start_lba + lba, count, iov);
    }

    [[nodiscard]] uint64_t start_lba() const noexcept
    {
        return m_start_lba;
    }

private:
    [[nodiscard]] bool in_bounds(uint64_t lba, uint32_t count) const noexcept
    {
        const uint64_t effective = info().sector_count;
        return lba <= effective && static_cast<uint64_t>(count) <= (effective - lba);
    }

    block_device& m_parent;
    uint64_t m_start_lba;
    uint64_t m_sector_count;
    bool m_read_only;
};

} // namespace atlas::block
