// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/hfsplus/block_io.hpp"

#include <algorithm>
#include <cstring>

namespace elysium
{
namespace fs
{
namespace hfsplus
{
// ── lifetime ─────────────────────────────────────────────────
void block_io::bind(block_device* dev, std::uint32_t block_size, std::uint64_t volume_byte_offset)
{
    m_dev = dev;
    m_block_size = block_size == 0 ? k_default_block_size : block_size;
    m_sectors_per_block = m_block_size / k_sector_size;
    m_volume_byte_offset = volume_byte_offset;
    m_total_blocks = 0;
    if (m_sectors_per_block == 0)
    {
        m_sectors_per_block = 1;
        m_block_size = k_sector_size;
    }
}

std::int32_t block_io::read_bytes(std::uint64_t byte_offset, std::uint8_t* buf, std::uint32_t len)
{
    if (m_dev == nullptr || m_dev->read == nullptr || buf == nullptr)
    {
        return k_fs_err_invalid;
    }

    if (len == 0)
    {
        return k_fs_ok;
    }

    if (m_total_blocks != 0)
    {
        const std::uint64_t volume_bytes =
            static_cast<std::uint64_t>(m_total_blocks) * m_block_size;
        if (byte_offset > volume_bytes || len > volume_bytes - byte_offset)
        {
            return k_fs_err_corrupt;
        }
    }

    std::uint32_t done = 0;
    while (done < len)
    {
        const std::uint64_t abs = m_volume_byte_offset + byte_offset + done;
        const std::uint32_t sector = static_cast<std::uint32_t>(abs / k_sector_size);
        const std::uint32_t offset = static_cast<std::uint32_t>(abs % k_sector_size);
        const std::uint32_t chunk = std::min(k_sector_size - offset, len - done);

        const std::int32_t rc = m_dev->read(sector, m_sector.data(), 1);
        if (rc != 0)
        {
            return k_fs_err_io;
        }
        std::memcpy(buf + done, m_sector.data() + offset, chunk);
        done += chunk;
    }
    return k_fs_ok;
}

std::int32_t block_io::write_bytes(std::uint64_t byte_offset, const std::uint8_t* buf,
                                   std::uint32_t len)
{
    if (m_dev == nullptr || m_dev->write == nullptr || m_dev->read == nullptr || buf == nullptr)
    {
        return k_fs_err_invalid;
    }

    if (len == 0)
    {
        return k_fs_ok;
    }

    if (m_total_blocks != 0)
    {
        const std::uint64_t volume_bytes =
            static_cast<std::uint64_t>(m_total_blocks) * m_block_size;
        if (byte_offset > volume_bytes || len > volume_bytes - byte_offset)
        {
            return k_fs_err_corrupt;
        }
    }

    std::uint32_t done = 0;
    while (done < len)
    {
        const std::uint64_t abs = m_volume_byte_offset + byte_offset + done;
        const std::uint32_t sector = static_cast<std::uint32_t>(abs / k_sector_size);
        const std::uint32_t offset = static_cast<std::uint32_t>(abs % k_sector_size);
        const std::uint32_t chunk = std::min(k_sector_size - offset, len - done);

        if (offset != 0 || chunk != k_sector_size)
        {
            const std::int32_t rc = m_dev->read(sector, m_sector.data(), 1);
            if (rc != 0)
            {
                return k_fs_err_io;
            }
        }
        std::memcpy(m_sector.data() + offset, buf + done, chunk);
        const std::int32_t wc = m_dev->write(sector, m_sector.data(), 1);
        if (wc != 0)
        {
            return k_fs_err_io;
        }
        done += chunk;
    }
    return k_fs_ok;
}

// ── transfer ─────────────────────────────────────────────────
std::int32_t block_io::read_block(std::uint32_t abn, std::uint8_t* buf, std::uint32_t bytes)
{
    const std::uint64_t off = static_cast<std::uint64_t>(abn) * m_block_size;
    return read_bytes(off, buf, bytes);
}

std::int32_t block_io::write_block(std::uint32_t abn, const std::uint8_t* buf, std::uint32_t bytes)
{
    const std::uint64_t off = static_cast<std::uint64_t>(abn) * m_block_size;
    return write_bytes(off, buf, bytes);
}

} // namespace hfsplus
} // namespace fs
} // namespace elysium
