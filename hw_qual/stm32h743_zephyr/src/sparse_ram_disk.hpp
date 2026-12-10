// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

#include "atlas/block/block_device.hpp"
#include "atlas/core/error.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace atlas::hw_qual
{

/// Fixed-capacity sparse RAM block device (zero heap allocation, caller-owned pool).
/// Unwritten or zero-filled sectors consume zero slots, allowing 4 MiB FAT16,
/// 64 MiB FAT32, 2 MiB HFS+, and 2 MiB ext4+JBD2 volumes to be formatted, mounted,
/// written, and verified inside bounded STM32H743 AXI SRAM.
template <std::size_t MaxSlots = 256U>
class sparse_ram_block_device final : public block::block_device
{
public:
    static constexpr uint32_t k_sector_size = 512U;
    static constexpr std::size_t k_max_slots = MaxSlots;

    struct backing_pool
    {
        alignas(8) std::array<std::array<uint8_t, k_sector_size>, MaxSlots> data{};
        std::array<uint64_t, MaxSlots> lbas{};
        std::array<uint8_t, MaxSlots> used{};
    };

    sparse_ram_block_device(backing_pool& pool, uint64_t virtual_sector_count) noexcept
        : m_pool(pool)
        , m_sector_count(virtual_sector_count)
    {
        reset(virtual_sector_count);
    }

    void reset(uint64_t virtual_sector_count) noexcept
    {
        m_sector_count = virtual_sector_count;
        m_pool.used.fill(0U);
        m_active_slots = 0U;
        m_peak_slots = 0U;
        m_read_ops = 0U;
        m_write_ops = 0U;
    }

    [[nodiscard]] block::block_device_info info() const noexcept override
    {
        return block::block_device_info{
            .sector_count = m_sector_count,
            .sector_size = k_sector_size,
            .read_only = false,
            .supports_trim = true,
            .has_volatile_write_cache = false,
            .removable = false,
        };
    }

    [[nodiscard]] core::error read_sectors(uint64_t lba, uint32_t count,
                                           std::span<uint8_t> out) noexcept override
    {
        if (lba > m_sector_count || static_cast<uint64_t>(count) > (m_sector_count - lba))
        {
            return core::error::out_of_range;
        }
        const std::size_t total_bytes =
            static_cast<std::size_t>(count) * static_cast<std::size_t>(k_sector_size);
        if (out.size() < total_bytes)
        {
            return core::error::invalid_argument;
        }

        for (uint32_t i = 0U; i < count; ++i)
        {
            const uint64_t cur_lba = lba + i;
            uint8_t* dst = out.data() + (static_cast<std::size_t>(i) * k_sector_size);
            const int slot = find_slot(cur_lba);
            if (slot >= 0)
            {
                std::memcpy(dst, m_pool.data[static_cast<std::size_t>(slot)].data(), k_sector_size);
            }
            else
            {
                std::memset(dst, 0, k_sector_size);
            }
        }
        ++m_read_ops;
        return core::error::ok;
    }

    [[nodiscard]] core::error write_sectors(uint64_t lba, uint32_t count,
                                            std::span<const uint8_t> data) noexcept override
    {
        if (lba > m_sector_count || static_cast<uint64_t>(count) > (m_sector_count - lba))
        {
            return core::error::out_of_range;
        }
        const std::size_t total_bytes =
            static_cast<std::size_t>(count) * static_cast<std::size_t>(k_sector_size);
        if (data.size() < total_bytes)
        {
            return core::error::invalid_argument;
        }

        for (uint32_t i = 0U; i < count; ++i)
        {
            const uint64_t cur_lba = lba + i;
            const uint8_t* src = data.data() + (static_cast<std::size_t>(i) * k_sector_size);
            const bool zero = is_all_zero(src);
            const int slot = find_slot(cur_lba);

            if (zero)
            {
                if (slot >= 0)
                {
                    m_pool.used[static_cast<std::size_t>(slot)] = 0U;
                    --m_active_slots;
                }
                continue;
            }

            if (slot >= 0)
            {
                std::memcpy(m_pool.data[static_cast<std::size_t>(slot)].data(), src, k_sector_size);
                continue;
            }

            const int free_idx = find_free_slot();
            if (free_idx < 0)
            {
                return core::error::no_space;
            }
            const auto idx = static_cast<std::size_t>(free_idx);
            m_pool.used[idx] = 1U;
            m_pool.lbas[idx] = cur_lba;
            std::memcpy(m_pool.data[idx].data(), src, k_sector_size);
            ++m_active_slots;
            if (m_active_slots > m_peak_slots)
            {
                m_peak_slots = m_active_slots;
            }
        }
        ++m_write_ops;
        return core::error::ok;
    }

    [[nodiscard]] core::error sync() noexcept override
    {
        return core::error::ok;
    }

    [[nodiscard]] core::error trim(uint64_t lba, uint32_t count) noexcept override
    {
        if (lba > m_sector_count || static_cast<uint64_t>(count) > (m_sector_count - lba))
        {
            return core::error::out_of_range;
        }
        for (uint32_t i = 0U; i < count; ++i)
        {
            const int slot = find_slot(lba + i);
            if (slot >= 0)
            {
                m_pool.used[static_cast<std::size_t>(slot)] = 0U;
                --m_active_slots;
            }
        }
        return core::error::ok;
    }

    [[nodiscard]] std::size_t active_slots() const noexcept
    {
        return m_active_slots;
    }
    [[nodiscard]] std::size_t peak_slots() const noexcept
    {
        return m_peak_slots;
    }

private:
    [[nodiscard]] static bool is_all_zero(const uint8_t* ptr) noexcept
    {
        for (std::size_t i = 0U; i < k_sector_size; ++i)
        {
            if (ptr[i] != 0U)
            {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] int find_slot(uint64_t lba) const noexcept
    {
        for (std::size_t i = 0U; i < MaxSlots; ++i)
        {
            if (m_pool.used[i] != 0U && m_pool.lbas[i] == lba)
            {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    [[nodiscard]] int find_free_slot() const noexcept
    {
        for (std::size_t i = 0U; i < MaxSlots; ++i)
        {
            if (m_pool.used[i] == 0U)
            {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    backing_pool& m_pool;
    uint64_t m_sector_count{0U};
    std::size_t m_active_slots{0U};
    std::size_t m_peak_slots{0U};
    uint32_t m_read_ops{0U};
    uint32_t m_write_ops{0U};
};

} // namespace atlas::hw_qual
