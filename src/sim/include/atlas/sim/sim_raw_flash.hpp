// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file sim_raw_flash.hpp
/// @brief NOR flash simulator enforcing 1->0 program physics, erase-to-0xFF, and wear counters.

#pragma once

#include "atlas/block/raw_flash_device.hpp"
#include "atlas/core/error.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace atlas::sim
{

/// Caller-owned NOR flash simulator enforcing real NOR bit-clearing physics and tracking erase wear.
template <std::size_t EraseBlockCount, uint32_t EraseBlockSize = 4096U>
class static_nor_flash final : public block::raw_flash_device
{
public:
    static_nor_flash() noexcept
    {
        erase_all();
    }

    [[nodiscard]] block::raw_flash_geometry geometry() const noexcept override
    {
        return block::raw_flash_geometry{
            .read_size = 16U,
            .prog_size = 16U,
            .erase_block_size = EraseBlockSize,
            .erase_block_count = EraseBlockCount,
            .erased_byte_value = 0xFFU,
        };
    }

    [[nodiscard]] core::error read(uint64_t block,
                                   uint32_t offset,
                                   std::span<uint8_t> out) noexcept override
    {
        if (block >= EraseBlockCount || offset > EraseBlockSize ||
            out.size() > static_cast<std::size_t>(EraseBlockSize - offset))
        {
            return core::error::out_of_range;
        }
        const std::size_t base =
            static_cast<std::size_t>(block) * static_cast<std::size_t>(EraseBlockSize) + offset;
        if (!out.empty())
        {
            std::memcpy(out.data(), m_data.data() + base, out.size());
        }
        return core::error::ok;
    }

    [[nodiscard]] core::error program(uint64_t block,
                                      uint32_t offset,
                                      std::span<const uint8_t> data) noexcept override
    {
        if (block >= EraseBlockCount || offset > EraseBlockSize ||
            data.size() > static_cast<std::size_t>(EraseBlockSize - offset))
        {
            return core::error::out_of_range;
        }
        const std::size_t base =
            static_cast<std::size_t>(block) * static_cast<std::size_t>(EraseBlockSize) + offset;
        for (std::size_t i = 0; i < data.size(); ++i)
        {
            // NOR flash can only clear bits (1 -> 0); attempting to set 0 -> 1 is an error.
            const uint8_t cur = m_data[base + i];
            const uint8_t desired = data[i];
            if ((desired & static_cast<uint8_t>(~cur)) != 0U)
            {
                return core::error::io_error;
            }
            m_data[base + i] = static_cast<uint8_t>(cur & desired);
        }
        return core::error::ok;
    }

    [[nodiscard]] core::error erase(uint64_t block) noexcept override
    {
        if (block >= EraseBlockCount)
        {
            return core::error::out_of_range;
        }
        const std::size_t base =
            static_cast<std::size_t>(block) * static_cast<std::size_t>(EraseBlockSize);
        std::memset(m_data.data() + base, 0xFF, EraseBlockSize);
        ++m_erase_counts[static_cast<std::size_t>(block)];
        return core::error::ok;
    }

    [[nodiscard]] core::error sync() noexcept override
    {
        return core::error::ok;
    }

    void erase_all() noexcept
    {
        m_data.fill(0xFFU);
        m_erase_counts.fill(0U);
    }

    [[nodiscard]] uint32_t erase_count(std::size_t block) const noexcept
    {
        return block < EraseBlockCount ? m_erase_counts[block] : 0U;
    }

private:
    std::array<uint8_t, EraseBlockCount * static_cast<std::size_t>(EraseBlockSize)> m_data{};
    std::array<uint32_t, EraseBlockCount> m_erase_counts{};
};

} // namespace atlas::sim
