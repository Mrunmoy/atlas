// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file hfsplus_test_disk.hpp
/// @brief Test-only RAM block device with fault-injection hook and caller-owned HFS+ arena.

#pragma once

#include "atlas/block/block_device.hpp"
#include "atlas/hfsplus/fs_ccm_scratch.hpp"

#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

namespace atlas::hfsplus::test_support
{

class test_ram_disk final : public block::block_device
{
public:
    std::vector<std::uint8_t> storage;
    std::int64_t write_error_at{-1};
    std::int64_t write_count{0};

    void reset(std::uint32_t sector_count)
    {
        storage.assign(static_cast<std::size_t>(sector_count) * 512U, 0U);
        write_error_at = -1;
        write_count = 0;
    }

    [[nodiscard]] block::block_device_info info() const noexcept override
    {
        return block::block_device_info{
            .sector_count = storage.size() / 512U,
            .sector_size = 512U,
            .read_only = false,
            .removable = false,
        };
    }

    [[nodiscard]] bool is_present() const noexcept override
    {
        return true;
    }

    [[nodiscard]] core::error read_sectors(std::uint64_t lba,
                                           std::uint32_t count,
                                           std::span<std::uint8_t> out) noexcept override
    {
        const std::size_t bytes = static_cast<std::size_t>(count) * 512U;
        const std::size_t offset = static_cast<std::size_t>(lba) * 512U;
        if (out.size() < bytes || offset + bytes > storage.size())
        {
            return core::error::out_of_range;
        }
        std::memcpy(out.data(), storage.data() + offset, bytes);
        return core::error::ok;
    }

    [[nodiscard]] core::error write_sectors(std::uint64_t lba,
                                            std::uint32_t count,
                                            std::span<const std::uint8_t> data) noexcept override
    {
        if (write_error_at >= 0)
        {
            const std::uint64_t target = static_cast<std::uint64_t>(write_error_at);
            if (target >= lba && target < lba + count)
            {
                return core::error::io_error;
            }
        }
        const std::size_t bytes = static_cast<std::size_t>(count) * 512U;
        const std::size_t offset = static_cast<std::size_t>(lba) * 512U;
        if (data.size() < bytes || offset + bytes > storage.size())
        {
            return core::error::out_of_range;
        }
        std::memcpy(storage.data() + offset, data.data(), bytes);
        return core::error::ok;
    }

    [[nodiscard]] core::error sync() noexcept override
    {
        return core::error::ok;
    }
};

inline test_ram_disk g_test_disk;
inline std::unique_ptr<hfsplus_arena> g_test_arena_ptr = std::make_unique<hfsplus_arena>();
inline hfsplus_arena& g_test_arena = *g_test_arena_ptr;

inline void init_test_disk(std::uint32_t sector_count)
{
    g_test_disk.reset(sector_count);
    g_test_arena = hfsplus_arena{};
}

} // namespace atlas::hfsplus::test_support
