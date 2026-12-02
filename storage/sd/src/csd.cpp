// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

/// @file csd.cpp
/// @brief CSD v1.0 / v2.0 capacity decode (SD Physical Layer Simplified Spec v2.0).

#include "elysium/sd/csd.hpp"

namespace elysium::sd
{

bool parse_csd_capacity(const std::uint32_t csd[4], const bool high_capacity,
                        std::uint32_t* block_count) noexcept
{
    if (block_count == nullptr)
    {
        return false;
    }

    // CSD_STRUCTURE is bits [127:126] of the 128-bit CSD; in RESP1 that is [31:30].
    const std::uint8_t csd_version = static_cast<std::uint8_t>((csd[0] >> 30) & 0x3u);

    if (high_capacity)
    {
        // CSD Version 2.0 (SDHC/SDXC): C_SIZE is a 22-bit field.
        if (csd_version != 1)
        {
            return false;
        }

        const std::uint32_t c_size =
            ((csd[1] & 0x0000003Fu) << 16) | ((csd[2] & 0xFFFF0000u) >> 16);
        if (c_size == 0x3FFFFFu)
        {
            return false;
        }

        *block_count = (c_size + 1u) * 1024u;
        return *block_count != 0;
    }

    // CSD Version 1.0 (SDSC): capacity from C_SIZE, C_SIZE_MULT, READ_BL_LEN.
    if (csd_version != 0)
    {
        return false;
    }

    const std::uint8_t read_block_len = static_cast<std::uint8_t>((csd[1] >> 16) & 0xFu);
    if (read_block_len < 9)
    {
        return false;
    }

    const std::uint32_t c_size = ((csd[1] & 0x000003FFu) << 2) | ((csd[2] & 0xC0000000u) >> 30);
    const std::uint32_t c_size_mult = (csd[2] & 0x00038000u) >> 15;
    const std::uint64_t physical_blocks =
        static_cast<std::uint64_t>(c_size + 1u) * (1ull << (c_size_mult + 2u));
    const std::uint64_t logical_blocks = physical_blocks * (1ull << (read_block_len - 9u));

    if (logical_blocks == 0 || logical_blocks > 0xFFFFFFFFull)
    {
        return false;
    }

    *block_count = static_cast<std::uint32_t>(logical_blocks);
    return true;
}

} // namespace elysium::sd
