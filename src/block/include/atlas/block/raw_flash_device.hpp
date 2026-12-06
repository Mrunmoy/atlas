// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file raw_flash_device.hpp
/// @brief OS-independent raw NOR/NAND flash PAL interface (for LittleFS and flash managers).

#pragma once

#include "atlas/core/error.hpp"

#include <cstdint>
#include <span>

namespace atlas::block
{

/// Physical geometry of a raw flash device.
struct raw_flash_geometry
{
    uint32_t read_size{16U};
    uint32_t prog_size{16U};
    uint32_t erase_block_size{4096U};
    uint64_t erase_block_count{0U};
    uint8_t erased_byte_value{0xFFU};

    [[nodiscard]] constexpr uint64_t capacity_bytes() const noexcept
    {
        return erase_block_count * static_cast<uint64_t>(erase_block_size);
    }
};

/// Abstract raw-flash interface supporting explicit erase-before-program semantics.
class raw_flash_device
{
public:
    [[nodiscard]] virtual raw_flash_geometry geometry() const noexcept = 0;

    [[nodiscard]] virtual core::error read(uint64_t block,
                                           uint32_t offset,
                                           std::span<uint8_t> out) noexcept = 0;

    [[nodiscard]] virtual core::error program(uint64_t block,
                                              uint32_t offset,
                                              std::span<const uint8_t> data) noexcept = 0;

    [[nodiscard]] virtual core::error erase(uint64_t block) noexcept = 0;

    [[nodiscard]] virtual core::error sync() noexcept = 0;

protected:
    ~raw_flash_device() = default;
};

} // namespace atlas::block
