// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file fs_ccm_scratch.hpp
/// @brief Caller-owned HFS+ scratch arena (replaces legacy Elysium .fatfs_buf globals).

#pragma once

#include "atlas/hfsplus/on_disk.hpp"

#include <array>
#include <cstdint>

namespace atlas::hfsplus
{

#ifndef ATLAS_HFSPLUS_SCRATCH_SIZE
#define ATLAS_HFSPLUS_SCRATCH_SIZE 48000U
#endif

#ifndef ATLAS_HFSPLUS_DECMPFS_CACHE_SIZE
#define ATLAS_HFSPLUS_DECMPFS_CACHE_SIZE 65536U
#endif

static constexpr std::uint32_t k_fs_ccm_scratch_size =
    static_cast<std::uint32_t>(ATLAS_HFSPLUS_SCRATCH_SIZE);

static constexpr std::uint32_t k_hfsplus_decmpfs_cache_size =
    static_cast<std::uint32_t>(ATLAS_HFSPLUS_DECMPFS_CACHE_SIZE);

/// Caller-owned scratch & cache arena for one HFS+ volume instance (zero hidden globals).
/// Embedded targets may place an instance in CCM/DTCM; host callers may instantiate one per volume.
struct hfsplus_arena
{
    alignas(8) std::array<std::uint8_t, k_fs_ccm_scratch_size> scratch{};
    alignas(4) std::array<std::uint8_t, k_hfsplus_decmpfs_cache_size> decmpfs_cache{};
    alignas(4) std::array<std::uint8_t, k_catalog_node_size> hot_files_node_buf{};

    [[nodiscard]] std::array<std::uint8_t, k_max_allocation_block_size>& io_scratch() noexcept
    {
        static_assert(k_max_allocation_block_size <= k_fs_ccm_scratch_size,
                      "HFS+ scratch arena too small for one allocation block");
        return *reinterpret_cast<std::array<std::uint8_t, k_max_allocation_block_size>*>(
            scratch.data());
    }

    [[nodiscard]] std::array<std::uint8_t, k_max_node_size>& split_source() noexcept
    {
        static_assert(k_max_node_size <= k_fs_ccm_scratch_size,
                      "HFS+ scratch arena too small for B-tree split source");
        return *reinterpret_cast<std::array<std::uint8_t, k_max_node_size>*>(scratch.data());
    }
};

} // namespace atlas::hfsplus
