// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file block_io.hpp
/// @brief Read and write HFS+ allocation blocks.

// Block I/O helper over ::elysium::fs::block_device. Maps allocation blocks <-> sectors.
// Static sector scratch; no heap.

#include "fs/hfsplus/on_disk.hpp"
#include "fs/types.hpp"

#include <array>
#include <cstdint>

namespace elysium
{
namespace fs
{
namespace hfsplus
{
/// @brief Allocation-block reads and writes.
class block_io
{
public:
    /// @brief volume_byte_offset shifts all I/O (HFS wrapper unwrap / embedded HFS+).
    /// @param dev Block device.
    /// @param block_size Allocation block size in bytes.
    /// @param volume_byte_offset Byte offset in the volume.
    // ── lifetime ─────────────────────────────────────────────
    void bind(block_device* dev, std::uint32_t block_size, std::uint64_t volume_byte_offset = 0);

    /// @brief Caps every read/write to [0, total_blocks*block_size) once the volume header's own
    /// block count is known (set after bind(), once decoded). 0 (the default, and bind()'s reset
    /// value) means "not yet known / unbounded" -- used only for the pre-mount header-bootstrap
    /// reads that happen before total_blocks itself has been read off disk.
    /// @param total_blocks Total allocation blocks.
    void set_total_blocks(std::uint32_t total_blocks)
    {
        m_total_blocks = total_blocks;
    }

    /// @brief Return the number of allocation blocks.
    /// @return The number of allocation blocks.
    std::uint32_t total_blocks() const
    {
        return m_total_blocks;
    }

    /// @brief Return the underlying block device.
    /// @return The block device, or nullptr when none is bound.
    block_device* device() const
    {
        return m_dev;
    }

    /// @brief Return the allocation block size in bytes.
    /// @return The allocation block size in bytes.
    std::uint32_t block_size() const
    {
        return m_block_size;
    }

    /// @brief Return how many sectors make one allocation block.
    /// @return How many sectors make one allocation block.
    std::uint32_t sectors_per_block() const
    {
        return m_sectors_per_block;
    }

    /// @brief Return the byte offset of an allocation block.
    /// @return The byte offset of the allocation block.
    std::uint64_t volume_byte_offset() const
    {
        return m_volume_byte_offset;
    }

    /// @brief Read one allocation block.
    /// @param abn Allocation block number.
    /// @param buf Byte buffer.
    /// @param bytes Number of bytes.
    /// @return k_ok on success, or a negative error code.
    // ── transfer ─────────────────────────────────────────────
    [[nodiscard]] std::int32_t read_block(std::uint32_t abn, std::uint8_t* buf,
                                          std::uint32_t bytes);
    /// @brief Write one allocation block.
    /// @param abn Allocation block number.
    /// @param buf Byte buffer.
    /// @param bytes Number of bytes.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t write_block(std::uint32_t abn, const std::uint8_t* buf,
                                           std::uint32_t bytes);
    /// @brief Read bytes at a volume offset.
    /// @param byte_offset Offset from the start of the object, in bytes.
    /// @param buf Byte buffer.
    /// @param len Number of bytes.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t read_bytes(std::uint64_t byte_offset, std::uint8_t* buf,
                                          std::uint32_t len);
    /// @brief Write bytes at a volume offset.
    /// @param byte_offset Offset from the start of the object, in bytes.
    /// @param buf Byte buffer.
    /// @param len Number of bytes.
    /// @return k_ok on success, or a negative error code.
    [[nodiscard]] std::int32_t write_bytes(std::uint64_t byte_offset, const std::uint8_t* buf,
                                           std::uint32_t len);

    /// @brief Return the scratch buffer used for partial sectors.
    /// @return The sector scratch buffer.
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
} // namespace elysium
