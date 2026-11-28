// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

// Block I/O helper over fs::BlockDevice. Maps allocation blocks <-> sectors.
// Static sector scratch; no heap.

#include "fs/hfsplus/on_disk.hpp"
#include "fs/types.hpp"

#include <array>
#include <cstdint>

namespace fs
{
namespace hfsplus
{
class block_io
{
public:
    // volumeByteOffset shifts all I/O (HFS wrapper unwrap / embedded HFS+).
    void bind(block_device* dev, std::uint32_t block_size, std::uint64_t volume_byte_offset = 0);

    // Caps every read/write to [0, totalBlocks*blockSize) once the volume
    // header's own block count is known (set after bind(), once decoded).
    // 0 (the default, and bind()'s reset value) means "not yet known /
    // unbounded" -- used only for the pre-mount header-bootstrap reads
    // that happen before totalBlocks itself has been read off disk.
    void set_total_blocks(std::uint32_t total_blocks)
    {
        m_total_blocks = total_blocks;
    }

    std::uint32_t total_blocks() const
    {
        return m_total_blocks;
    }

    block_device* device() const
    {
        return m_dev;
    }

    std::uint32_t block_size() const
    {
        return m_block_size;
    }

    std::uint32_t sectors_per_block() const
    {
        return m_sectors_per_block;
    }

    std::uint64_t volume_byte_offset() const
    {
        return m_volume_byte_offset;
    }

    [[nodiscard]] std::int32_t read_block(std::uint32_t abn, std::uint8_t* buf, std::uint32_t bytes);
    [[nodiscard]] std::int32_t write_block(std::uint32_t abn, const std::uint8_t* buf,
                                          std::uint32_t bytes);
    [[nodiscard]] std::int32_t read_bytes(std::uint64_t byte_offset, std::uint8_t* buf,
                                         std::uint32_t len);
    [[nodiscard]] std::int32_t write_bytes(std::uint64_t byte_offset, const std::uint8_t* buf,
                                          std::uint32_t len);

    std::uint8_t* sector_scratch()
    {
        return m_sector.data();
    }

private:
    block_device* m_dev = nullptr;
    std::uint32_t m_block_size = k_default_block_size;
    std::uint32_t m_sectors_per_block = k_default_block_size / k_sector_size;
    std::uint64_t m_volume_byte_offset = 0;
    std::uint32_t m_total_blocks = 0;
    std::array<std::uint8_t, k_sector_size> m_sector{};
};

} // namespace hfsplus
} // namespace fs
