// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file block_io.hpp
/// @brief Read and write HFS+ allocation blocks over atlas::block::block_device.

#include "atlas/hfsplus/compat_types.hpp"
#include "atlas/hfsplus/fs_ccm_scratch.hpp"
#include "atlas/hfsplus/on_disk.hpp"

#include <array>
#include <cstdint>

namespace atlas::hfsplus
{

/// @brief Allocation-block reads and writes.
class block_io
{
public:
    void bind(block_device* dev,
              std::uint32_t block_size,
              std::uint64_t volume_byte_offset = 0U,
              hfsplus_arena* arena = nullptr);

    void set_arena(hfsplus_arena* arena) noexcept
    {
        m_arena = arena;
    }

    [[nodiscard]] hfsplus_arena* arena() const noexcept
    {
        return m_arena;
    }

    void set_total_blocks(std::uint32_t total_blocks) noexcept
    {
        m_total_blocks = total_blocks;
    }

    [[nodiscard]] std::uint32_t total_blocks() const noexcept
    {
        return m_total_blocks;
    }

    [[nodiscard]] block_device* device() const noexcept
    {
        return m_dev;
    }

    [[nodiscard]] std::uint32_t block_size() const noexcept
    {
        return m_block_size;
    }

    [[nodiscard]] std::uint32_t sectors_per_block() const noexcept
    {
        return m_sectors_per_block;
    }

    [[nodiscard]] std::uint64_t volume_byte_offset() const noexcept
    {
        return m_volume_byte_offset;
    }

    [[nodiscard]] std::int32_t read_block(std::uint32_t abn,
                                          std::uint8_t* buf,
                                          std::uint32_t bytes);
    [[nodiscard]] std::int32_t write_block(std::uint32_t abn,
                                           const std::uint8_t* buf,
                                           std::uint32_t bytes);
    [[nodiscard]] std::int32_t read_bytes(std::uint64_t byte_offset,
                                          std::uint8_t* buf,
                                          std::uint32_t len);
    [[nodiscard]] std::int32_t write_bytes(std::uint64_t byte_offset,
                                           const std::uint8_t* buf,
                                           std::uint32_t len);

    [[nodiscard]] std::uint8_t* sector_scratch() noexcept
    {
        return m_sector.data();
    }

private:
    block_device* m_dev = nullptr;
    hfsplus_arena* m_arena = nullptr;
    std::uint32_t m_block_size = k_default_block_size;
    std::uint32_t m_sectors_per_block = k_default_block_size / k_sector_size;
    std::uint64_t m_volume_byte_offset = 0U;
    std::uint32_t m_total_blocks = 0U;
    std::array<std::uint8_t, k_sector_size> m_sector{};
};

} // namespace atlas::hfsplus
