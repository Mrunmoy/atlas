// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/hfsplus/block_io.hpp"

#include <algorithm>
#include <cstring>
#include <span>

namespace atlas::hfsplus
{

void block_io::bind(block_device* dev, std::uint32_t block_size, std::uint64_t volume_byte_offset,
                    hfsplus_arena* arena)
{
    m_dev = dev;
    if (arena != nullptr)
    {
        m_arena = arena;
    }
    m_block_size = block_size == 0U ? k_default_block_size : block_size;
    m_sectors_per_block = m_block_size / k_sector_size;
    m_volume_byte_offset = volume_byte_offset;
    m_total_blocks = 0U;
    if (m_sectors_per_block == 0U)
    {
        m_sectors_per_block = 1U;
        m_block_size = k_sector_size;
    }
}

std::int32_t block_io::read_bytes(std::uint64_t byte_offset, std::uint8_t* buf, std::uint32_t len)
{
    if (m_dev == nullptr || buf == nullptr)
    {
        return k_fs_err_invalid;
    }

    if (len == 0U)
    {
        return k_fs_ok;
    }

    if (m_total_blocks != 0U)
    {
        const std::uint64_t volume_bytes =
            static_cast<std::uint64_t>(m_total_blocks) * m_block_size;
        if (byte_offset > volume_bytes || len > volume_bytes - byte_offset)
        {
            return k_fs_err_corrupt;
        }
    }

    std::uint32_t done = 0U;
    while (done < len)
    {
        const std::uint64_t abs = m_volume_byte_offset + byte_offset + done;
        const std::uint64_t sector = abs / k_sector_size;
        const std::uint32_t offset = static_cast<std::uint32_t>(abs % k_sector_size);
        const std::uint32_t chunk = std::min(k_sector_size - offset, len - done);

        const core::error err = m_dev->read_sectors(sector, 1U, m_sector);
        if (err != core::error::ok)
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
    if (m_dev == nullptr || buf == nullptr)
    {
        return k_fs_err_invalid;
    }

    if (len == 0U)
    {
        return k_fs_ok;
    }

    if (m_total_blocks != 0U)
    {
        const std::uint64_t volume_bytes =
            static_cast<std::uint64_t>(m_total_blocks) * m_block_size;
        if (byte_offset > volume_bytes || len > volume_bytes - byte_offset)
        {
            return k_fs_err_corrupt;
        }
    }

    std::uint32_t done = 0U;
    while (done < len)
    {
        const std::uint64_t abs = m_volume_byte_offset + byte_offset + done;
        const std::uint64_t sector = abs / k_sector_size;
        const std::uint32_t offset = static_cast<std::uint32_t>(abs % k_sector_size);
        const std::uint32_t chunk = std::min(k_sector_size - offset, len - done);

        if (offset != 0U || chunk != k_sector_size)
        {
            const core::error rerr = m_dev->read_sectors(sector, 1U, m_sector);
            if (rerr != core::error::ok)
            {
                return k_fs_err_io;
            }
        }
        std::memcpy(m_sector.data() + offset, buf + done, chunk);
        const core::error werr = m_dev->write_sectors(sector, 1U, m_sector);
        if (werr != core::error::ok)
        {
            return k_fs_err_io;
        }
        done += chunk;
    }
    return k_fs_ok;
}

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

std::int32_t block_io::sync()
{
    if (m_dev == nullptr)
    {
        return k_fs_err_invalid;
    }
    return (m_dev->sync() == core::error::ok) ? k_fs_ok : k_fs_err_io;
}

} // namespace atlas::hfsplus
