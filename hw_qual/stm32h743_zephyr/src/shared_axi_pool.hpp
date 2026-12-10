// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

#include "atlas/exfat/exfat_volume.hpp"
#include "atlas/ext/ext_volume.hpp"
#include "atlas/fat/fat_volume.hpp"
#include "atlas/hfsplus/fs_ccm_scratch.hpp"
#include "atlas/hfsplus/hfsplus_backend.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "sparse_ram_disk.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace atlas::hw_qual
{

static constexpr std::size_t k_daq_ring_bytes =
    static_cast<std::size_t>(CONFIG_ATLAS_DAQ_RING_KIB) * 1024U;
static constexpr std::size_t k_phase3_sink_bytes = 24U * 1024U;
static constexpr std::size_t k_phase2_payload_bytes = 4096U;
static constexpr std::size_t k_phase1_probe_blocks = 16U;

/// Sequential phase-shared AXI SRAM pool (zero heap allocation).
/// Phase 1 (SDMMC1 probe), Phase 2 (all 7 native Atlas filesystems), and Phase 3
/// (multi-task DAQ + 2.5 s stall) execute sequentially and share one static AXI SRAM pool.
union shared_axi_pool
{
    struct phase1_mem
    {
        alignas(32) std::array<uint8_t, k_phase1_probe_blocks * 512U> single_buf{};
        alignas(32) std::array<uint8_t, k_phase1_probe_blocks * 512U> multi_buf{};

        phase1_mem() noexcept {}
        ~phase1_mem() noexcept {}
    } p1;

    struct phase2_mem
    {
        sparse_ram_block_device<256U>::backing_pool ram_disk{};
        alignas(8) std::array<uint8_t, k_phase2_payload_bytes> tx_buf{};
        alignas(8) std::array<uint8_t, k_phase2_payload_bytes> rx_buf{};
        union arena_mem
        {
            atlas::ext::ext_arena ext;
            atlas::hfsplus::hfsplus_arena hfsplus;
            atlas::exfat::exfat_arena exfat;

            arena_mem() noexcept {}
            ~arena_mem() noexcept {}
        } arena;
        union volume_mem
        {
            atlas::littlefs::littlefs_volume lfs;
            atlas::fat::fat_volume fat;
            atlas::exfat::exfat_volume exfat;
            atlas::hfsplus::hfsplus_backend hfsplus;
            atlas::ext::ext_volume ext;

            volume_mem() noexcept {}
            ~volume_mem() noexcept {}
        } vol;

        phase2_mem() noexcept {}
        ~phase2_mem() noexcept {}
    } p2;

    struct phase3_mem
    {
        alignas(32) std::array<uint8_t, k_daq_ring_bytes> daq_ring{};
        alignas(32) std::array<uint8_t, 16U * 1024U> sd_stage_buf{};
        union sink_vol_mem
        {
            alignas(alignof(
                atlas::fat::fat_volume)) std::array<uint8_t, sizeof(atlas::fat::fat_volume)> fat;
            alignas(alignof(atlas::littlefs::littlefs_volume))
                std::array<uint8_t, sizeof(atlas::littlefs::littlefs_volume)> lfs;

            sink_vol_mem() noexcept {}
            ~sink_vol_mem() noexcept {}
        } vol;

        phase3_mem() noexcept {}
        ~phase3_mem() noexcept {}
    } p3;

    shared_axi_pool() noexcept {}
    ~shared_axi_pool() noexcept {}
};

inline shared_axi_pool g_axi_pool{};

} // namespace atlas::hw_qual
