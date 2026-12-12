// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

#include "atlas/core/crc.hpp"
#include "atlas/exfat/exfat_volume.hpp"
#include "atlas/ext/ext_volume.hpp"
#include "atlas/fat/fat_volume.hpp"
#include "atlas/fs/backend.hpp"
#include "atlas/hfsplus/fsck.hpp"
#include "atlas/hfsplus/hfsplus_backend.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/partition/mbr.hpp"
#include "phase1_sdmmc.hpp"
#include "shared_axi_pool.hpp"

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <span>

namespace atlas::hw_qual
{

struct phase2_result
{
    uint32_t passed_count{0U};
    uint32_t total_count{7U};
    bool physical_sd_backed{false};
};

struct sd_fs_slice_spec
{
    const char* name;
    uint64_t base_lba;
    uint64_t sectors;
};

// Non-overlapping physical SD slices on the 32 GB FK743M2 SD card (62,333,952 sectors total).
inline constexpr std::array<sd_fs_slice_spec, 7U> k_sd_fs_slices = {{
    {"LittleFS", 4096ULL, 1024ULL},     // 512 KiB
    {"FAT16", 8192ULL, 16384ULL},       // 8 MiB
    {"FAT32", 32768ULL, 532480ULL},     // 260 MiB (>= 65525 clusters @ 8 spc per FATGEN103)
    {"exFAT", 580000ULL, 16384ULL},     // 8 MiB
    {"HFS+", 600000ULL, 16384ULL},      // 8 MiB
    {"ext2", 620000ULL, 8192ULL},       // 4 MiB
    {"ext4+JBD2", 640000ULL, 16384ULL}, // 8 MiB
}};

namespace detail
{

inline uint32_t phase2_expected_crc() noexcept
{
    auto& tx_buf = g_axi_pool.p2.tx_buf;
    for (std::size_t i = 0U; i < k_phase2_payload_bytes; ++i)
    {
        tx_buf[i] = static_cast<uint8_t>((i * 37U + 0x5AU) & 0xFFU);
    }
    return atlas::core::crc32c(tx_buf);
}

inline bool exercise_backend_common(const char* label, atlas::fs::filesystem_backend& fs,
                                    bool already_formatted, const char* medium_tag) noexcept
{
    const uint32_t t0 = k_cycle_get_32();
    const auto auth = atlas::partition::destructive_authorization::authorize();

    if (!already_formatted)
    {
        const auto ferr = fs.format(auth);
        if (ferr != atlas::core::error::ok)
        {
            printk("[PHASE2] %-10s FAIL: format err=%d\n", label, static_cast<int>(ferr));
            return false;
        }
    }

    auto err = fs.mount(false);
    if (err != atlas::core::error::ok)
    {
        printk("[PHASE2] %-10s FAIL: mount err=%d\n", label, static_cast<int>(err));
        return false;
    }

    const auto caps = fs.capabilities();
    err = fs.mkdir("/qual");
    if (err != atlas::core::error::ok && err != atlas::core::error::already_exists)
    {
        printk("[PHASE2] %-10s FAIL: mkdir err=%d\n", label, static_cast<int>(err));
        (void)fs.unmount();
        return false;
    }

    const uint32_t expected_crc = phase2_expected_crc();
    auto& tx_buf = g_axi_pool.p2.tx_buf;
    auto& rx_buf = g_axi_pool.p2.rx_buf;

    const auto open_w =
        fs.open("/qual/data.bin", atlas::fs::open_flags::write | atlas::fs::open_flags::create |
                                      atlas::fs::open_flags::truncate);
    if (!open_w.has_value())
    {
        printk("[PHASE2] %-10s FAIL: open(w) err=%d\n", label, static_cast<int>(open_w.err()));
        (void)fs.unmount();
        return false;
    }

    const auto wr = fs.write(open_w.value(), tx_buf);
    if (!wr.has_value() || wr.value() != k_phase2_payload_bytes)
    {
        printk("[PHASE2] %-10s FAIL: write err=%d\n", label,
               wr.has_value() ? -1 : static_cast<int>(wr.err()));
        (void)fs.close(open_w.value());
        (void)fs.unmount();
        return false;
    }

    if (fs.sync_file(open_w.value()) != atlas::core::error::ok ||
        fs.close(open_w.value()) != atlas::core::error::ok ||
        fs.sync_volume() != atlas::core::error::ok)
    {
        printk("[PHASE2] %-10s FAIL: sync/close\n", label);
        (void)fs.unmount();
        return false;
    }

    // Unmount and cold re-mount to prove genuine persistence on physical media
    if (fs.unmount() != atlas::core::error::ok || fs.mount(false) != atlas::core::error::ok)
    {
        printk("[PHASE2] %-10s FAIL: remount\n", label);
        return false;
    }

    const auto st = fs.stat("/qual/data.bin");
    if (!st.has_value() || st.value().size != k_phase2_payload_bytes)
    {
        printk("[PHASE2] %-10s FAIL: stat mismatch\n", label);
        (void)fs.unmount();
        return false;
    }

    const auto open_r = fs.open("/qual/data.bin", atlas::fs::open_flags::read);
    if (!open_r.has_value())
    {
        printk("[PHASE2] %-10s FAIL: open(r) err=%d\n", label, static_cast<int>(open_r.err()));
        (void)fs.unmount();
        return false;
    }

    rx_buf.fill(0U);
    const auto rd = fs.read(open_r.value(), rx_buf);
    (void)fs.close(open_r.value());

    const auto vfs_info = fs.statvfs();
    (void)fs.unmount();

    if (!rd.has_value() || rd.value() != k_phase2_payload_bytes)
    {
        printk("[PHASE2] %-10s FAIL: read err=%d\n", label,
               rd.has_value() ? -1 : static_cast<int>(rd.err()));
        return false;
    }

    const uint32_t actual_crc = atlas::core::crc32c(rx_buf);
    const uint32_t elapsed_us =
        static_cast<uint32_t>(k_cyc_to_us_floor64(static_cast<uint64_t>(k_cycle_get_32() - t0)));

    if (actual_crc != expected_crc)
    {
        printk("[PHASE2] %-10s FAIL: CRC mismatch exp=0x%08X got=0x%08X\n", label,
               static_cast<unsigned>(expected_crc), static_cast<unsigned>(actual_crc));
        return false;
    }

    printk(
        "[PHASE2] %-10s PASS | %s | fs=%.*s | crc=0x%08X | free=%llu B | %u us\n", label,
        medium_tag, static_cast<int>(caps.fs_name.size()), caps.fs_name.data(),
        static_cast<unsigned>(actual_crc),
        static_cast<unsigned long long>(vfs_info.has_value() ? vfs_info.value().free_bytes : 0ULL),
        static_cast<unsigned>(elapsed_us));
    return true;
}

inline bool verify_persisted_backend(const char* label, atlas::fs::filesystem_backend& fs) noexcept
{
    const uint32_t expected_crc = phase2_expected_crc();
    auto& rx_buf = g_axi_pool.p2.rx_buf;

    if (fs.mount(true) != atlas::core::error::ok)
    {
        printk("[POST-SOAK] %-10s FAIL: RO remount\n", label);
        return false;
    }
    const auto st = fs.stat("/qual/data.bin");
    if (!st.has_value() || st.value().size != k_phase2_payload_bytes)
    {
        printk("[POST-SOAK] %-10s FAIL: stat mismatch\n", label);
        (void)fs.unmount();
        return false;
    }
    const auto open_r = fs.open("/qual/data.bin", atlas::fs::open_flags::read);
    if (!open_r.has_value())
    {
        printk("[POST-SOAK] %-10s FAIL: open(r)\n", label);
        (void)fs.unmount();
        return false;
    }
    rx_buf.fill(0U);
    const auto rd = fs.read(open_r.value(), rx_buf);
    (void)fs.close(open_r.value());
    (void)fs.unmount();

    if (!rd.has_value() || rd.value() != k_phase2_payload_bytes)
    {
        printk("[POST-SOAK] %-10s FAIL: read\n", label);
        return false;
    }
    const uint32_t actual_crc = atlas::core::crc32c(rx_buf);
    if (actual_crc != expected_crc)
    {
        printk("[POST-SOAK] %-10s FAIL: CRC exp=0x%08X got=0x%08X\n", label,
               static_cast<unsigned>(expected_crc), static_cast<unsigned>(actual_crc));
        return false;
    }
    printk("[POST-SOAK] %-10s PASS | cold RO remount + CRC32c=0x%08X OK\n", label,
           static_cast<unsigned>(actual_crc));
    return true;
}

} // namespace detail

inline phase2_result run_phase2_all_filesystems() noexcept
{
    phase2_result res{};
    printk("\n================================================================\n");

#if !defined(CONFIG_ARCH_POSIX) && IS_ENABLED(CONFIG_ATLAS_HW_ALLOW_SD_WRITE)
    if (detail::g_sd_session.ready)
    {
        res.physical_sd_backed = true;
        printk("[PHASE2] All 7 Native Atlas Filesystems on PHYSICAL 32 GB SD CARD\n");
        printk(
            "[PHASE2] Driver: Hephaestus stm32_sdmmc_h7 (4-bit multi-block IDMA + M7 D-cache)\n");

        // 1. LittleFS on Physical SD
        {
            detail::physical_sd_slice_block_device dev{k_sd_fs_slices[0].base_lba,
                                                       k_sd_fs_slices[0].sectors};
            auto* vol = new (&g_axi_pool.p2.vol.lfs) atlas::littlefs::littlefs_volume(dev);
            if (detail::exercise_backend_common("LittleFS", *vol, false, "PHYS_SD"))
            {
                ++res.passed_count;
            }
            vol->~littlefs_volume();
        }

        // 2. FAT16 on Physical SD
        {
            detail::physical_sd_slice_block_device dev{k_sd_fs_slices[1].base_lba,
                                                       k_sd_fs_slices[1].sectors};
            auto* vol = new (&g_axi_pool.p2.vol.fat) atlas::fat::fat_volume(dev);
            if (detail::exercise_backend_common("FAT16", *vol, false, "PHYS_SD"))
            {
                ++res.passed_count;
            }
            vol->~fat_volume();
        }

        // 3. FAT32 on Physical SD
        {
            detail::physical_sd_slice_block_device dev{k_sd_fs_slices[2].base_lba,
                                                       k_sd_fs_slices[2].sectors};
            auto* vol = new (&g_axi_pool.p2.vol.fat) atlas::fat::fat_volume(dev);
            if (detail::exercise_backend_common("FAT32", *vol, false, "PHYS_SD"))
            {
                ++res.passed_count;
            }
            vol->~fat_volume();
        }

        // 4. exFAT on Physical SD
        {
            detail::physical_sd_slice_block_device dev{k_sd_fs_slices[3].base_lba,
                                                       k_sd_fs_slices[3].sectors};
            auto* arena = new (&g_axi_pool.p2.arena.exfat) atlas::exfat::exfat_arena();
            auto* vol = new (&g_axi_pool.p2.vol.exfat) atlas::exfat::exfat_volume(dev, *arena);
            if (detail::exercise_backend_common("exFAT", *vol, false, "PHYS_SD"))
            {
                ++res.passed_count;
            }
            vol->~exfat_volume();
            arena->~exfat_arena();
        }

        // 5. HFS+ on Physical SD + fsck verification
        {
            detail::physical_sd_slice_block_device dev{k_sd_fs_slices[4].base_lba,
                                                       k_sd_fs_slices[4].sectors};
            auto* arena = new (&g_axi_pool.p2.arena.hfsplus) atlas::hfsplus::hfsplus_arena();
            auto* vol = new (&g_axi_pool.p2.vol.hfsplus)
                atlas::hfsplus::hfsplus_backend(dev, *arena, false);
            bool ok = detail::exercise_backend_common("HFS+", *vol, false, "PHYS_SD");
            if (ok)
            {
                uint32_t fsck_errs = 1U;
                const bool chk_ok = (vol->mount(true) == atlas::core::error::ok) &&
                                    (vol->raw_volume().check(fsck_errs) == 0) && (fsck_errs == 0U);
                (void)vol->unmount();
                if (!chk_ok)
                {
                    printk("[PHASE2] HFS+       FAIL: fsck errors=%u\n",
                           static_cast<unsigned>(fsck_errs));
                    ok = false;
                }
                else
                {
                    printk("[PHASE2] HFS+       fsck OK (errors=0)\n");
                }
            }
            if (ok)
            {
                ++res.passed_count;
            }
            vol->~hfsplus_backend();
            arena->~hfsplus_arena();
        }

        // 6. ext2 on Physical SD
        {
            detail::physical_sd_slice_block_device dev{k_sd_fs_slices[5].base_lba,
                                                       k_sd_fs_slices[5].sectors};
            auto* arena = new (&g_axi_pool.p2.arena.ext) atlas::ext::ext_arena();
            auto* vol = new (&g_axi_pool.p2.vol.ext) atlas::ext::ext_volume(dev, *arena);
            if (detail::exercise_backend_common("ext2", *vol, false, "PHYS_SD"))
            {
                ++res.passed_count;
            }
            vol->~ext_volume();
            std::destroy_at(arena);
        }

        // 7. ext4 + JBD2 on Physical SD
        {
            detail::physical_sd_slice_block_device dev{k_sd_fs_slices[6].base_lba,
                                                       k_sd_fs_slices[6].sectors};
            auto* arena = new (&g_axi_pool.p2.arena.ext) atlas::ext::ext_arena();
            auto* vol = new (&g_axi_pool.p2.vol.ext) atlas::ext::ext_volume(dev, *arena);
            const auto ferr =
                vol->format_ext4(atlas::partition::destructive_authorization::authorize(), true);
            if (ferr != atlas::core::error::ok)
            {
                printk("[PHASE2] %-10s FAIL: format_ext4(jbd2=1) err=%d\n", "ext4+JBD2",
                       static_cast<int>(ferr));
            }
            else if (detail::exercise_backend_common("ext4+JBD2", *vol, true, "PHYS_SD"))
            {
                ++res.passed_count;
            }
            vol->~ext_volume();
            std::destroy_at(arena);
        }

        printk("[PHASE2] Summary: %u/%u native Atlas filesystems PASSED on PHYSICAL SD\n",
               static_cast<unsigned>(res.passed_count), static_cast<unsigned>(res.total_count));
        return res;
    }
#endif

    // Fallback when CONFIG_ATLAS_HW_ALLOW_SD_WRITE=n or native_sim
    printk("[PHASE2] All 7 Native Atlas Filesystems on Bounded AXI SRAM Pool (RO-safe fallback)\n");
    {
        sparse_ram_block_device<256U> dev{g_axi_pool.p2.ram_disk, 128U};
        auto* vol = new (&g_axi_pool.p2.vol.lfs) atlas::littlefs::littlefs_volume(dev);
        if (detail::exercise_backend_common("LittleFS", *vol, false, "AXI_RAM"))
        {
            ++res.passed_count;
        }
        vol->~littlefs_volume();
    }
    {
        sparse_ram_block_device<256U> dev{g_axi_pool.p2.ram_disk, 8192U};
        auto* vol = new (&g_axi_pool.p2.vol.fat) atlas::fat::fat_volume(dev);
        if (detail::exercise_backend_common("FAT16", *vol, false, "AXI_RAM"))
        {
            ++res.passed_count;
        }
        vol->~fat_volume();
    }
    {
        sparse_ram_block_device<256U> dev{g_axi_pool.p2.ram_disk, 532480U};
        auto* vol = new (&g_axi_pool.p2.vol.fat) atlas::fat::fat_volume(dev);
        if (detail::exercise_backend_common("FAT32", *vol, false, "AXI_RAM"))
        {
            ++res.passed_count;
        }
        vol->~fat_volume();
    }
    {
        sparse_ram_block_device<256U> dev{g_axi_pool.p2.ram_disk, 2048U};
        auto* arena = new (&g_axi_pool.p2.arena.exfat) atlas::exfat::exfat_arena();
        auto* vol = new (&g_axi_pool.p2.vol.exfat) atlas::exfat::exfat_volume(dev, *arena);
        if (detail::exercise_backend_common("exFAT", *vol, false, "AXI_RAM"))
        {
            ++res.passed_count;
        }
        vol->~exfat_volume();
        arena->~exfat_arena();
    }
    {
        sparse_ram_block_device<256U> dev{g_axi_pool.p2.ram_disk, 4096U};
        auto* arena = new (&g_axi_pool.p2.arena.hfsplus) atlas::hfsplus::hfsplus_arena();
        auto* vol =
            new (&g_axi_pool.p2.vol.hfsplus) atlas::hfsplus::hfsplus_backend(dev, *arena, false);
        if (detail::exercise_backend_common("HFS+", *vol, false, "AXI_RAM"))
        {
            ++res.passed_count;
        }
        vol->~hfsplus_backend();
        arena->~hfsplus_arena();
    }
    {
        sparse_ram_block_device<256U> dev{g_axi_pool.p2.ram_disk, 512U};
        auto* arena = new (&g_axi_pool.p2.arena.ext) atlas::ext::ext_arena();
        auto* vol = new (&g_axi_pool.p2.vol.ext) atlas::ext::ext_volume(dev, *arena);
        if (detail::exercise_backend_common("ext2", *vol, false, "AXI_RAM"))
        {
            ++res.passed_count;
        }
        vol->~ext_volume();
        std::destroy_at(arena);
    }
    {
        sparse_ram_block_device<256U> dev{g_axi_pool.p2.ram_disk, 4096U};
        auto* arena = new (&g_axi_pool.p2.arena.ext) atlas::ext::ext_arena();
        auto* vol = new (&g_axi_pool.p2.vol.ext) atlas::ext::ext_volume(dev, *arena);
        const auto ferr =
            vol->format_ext4(atlas::partition::destructive_authorization::authorize(), true);
        if (ferr == atlas::core::error::ok &&
            detail::exercise_backend_common("ext4+JBD2", *vol, true, "AXI_RAM"))
        {
            ++res.passed_count;
        }
        vol->~ext_volume();
        std::destroy_at(arena);
    }

    printk("[PHASE2] Summary: %u/%u native Atlas filesystems PASSED\n",
           static_cast<unsigned>(res.passed_count), static_cast<unsigned>(res.total_count));
    return res;
}

/// Post-soak independent physical SD filesystem check across all 7 Phase-2 slices.
inline bool run_post_soak_sd_fs_checks() noexcept
{
#if !defined(CONFIG_ARCH_POSIX) && IS_ENABLED(CONFIG_ATLAS_HW_ALLOW_SD_WRITE)
    if (!detail::g_sd_session.ready)
    {
        return false;
    }
    printk("\n================================================================\n");
    printk("[POST-SOAK] Cold Remount + Integrity Check of All 7 Physical SD Slices\n");
    uint32_t ok_count = 0U;

    {
        detail::physical_sd_slice_block_device dev{k_sd_fs_slices[0].base_lba,
                                                   k_sd_fs_slices[0].sectors};
        auto* vol = new (&g_axi_pool.p2.vol.lfs) atlas::littlefs::littlefs_volume(dev);
        if (detail::verify_persisted_backend("LittleFS", *vol))
        {
            ++ok_count;
        }
        vol->~littlefs_volume();
    }
    {
        detail::physical_sd_slice_block_device dev{k_sd_fs_slices[1].base_lba,
                                                   k_sd_fs_slices[1].sectors};
        auto* vol = new (&g_axi_pool.p2.vol.fat) atlas::fat::fat_volume(dev);
        if (detail::verify_persisted_backend("FAT16", *vol))
        {
            ++ok_count;
        }
        vol->~fat_volume();
    }
    {
        detail::physical_sd_slice_block_device dev{k_sd_fs_slices[2].base_lba,
                                                   k_sd_fs_slices[2].sectors};
        auto* vol = new (&g_axi_pool.p2.vol.fat) atlas::fat::fat_volume(dev);
        if (detail::verify_persisted_backend("FAT32", *vol))
        {
            ++ok_count;
        }
        vol->~fat_volume();
    }
    {
        detail::physical_sd_slice_block_device dev{k_sd_fs_slices[3].base_lba,
                                                   k_sd_fs_slices[3].sectors};
        auto* arena = new (&g_axi_pool.p2.arena.exfat) atlas::exfat::exfat_arena();
        auto* vol = new (&g_axi_pool.p2.vol.exfat) atlas::exfat::exfat_volume(dev, *arena);
        if (detail::verify_persisted_backend("exFAT", *vol))
        {
            ++ok_count;
        }
        vol->~exfat_volume();
        arena->~exfat_arena();
    }
    {
        detail::physical_sd_slice_block_device dev{k_sd_fs_slices[4].base_lba,
                                                   k_sd_fs_slices[4].sectors};
        auto* arena = new (&g_axi_pool.p2.arena.hfsplus) atlas::hfsplus::hfsplus_arena();
        auto* vol =
            new (&g_axi_pool.p2.vol.hfsplus) atlas::hfsplus::hfsplus_backend(dev, *arena, false);
        const bool rw_ok = detail::verify_persisted_backend("HFS+", *vol);
        uint32_t fsck_errs = 1U;
        const bool fsck_ok = rw_ok && (vol->mount(true) == atlas::core::error::ok) &&
                             (vol->raw_volume().check(fsck_errs) == 0) && (fsck_errs == 0U);
        (void)vol->unmount();
        if (fsck_ok)
        {
            printk("[POST-SOAK] HFS+       fsck PASS (errors=0)\n");
            ++ok_count;
        }
        vol->~hfsplus_backend();
        arena->~hfsplus_arena();
    }
    {
        detail::physical_sd_slice_block_device dev{k_sd_fs_slices[5].base_lba,
                                                   k_sd_fs_slices[5].sectors};
        auto* arena = new (&g_axi_pool.p2.arena.ext) atlas::ext::ext_arena();
        auto* vol = new (&g_axi_pool.p2.vol.ext) atlas::ext::ext_volume(dev, *arena);
        if (detail::verify_persisted_backend("ext2", *vol))
        {
            ++ok_count;
        }
        vol->~ext_volume();
        std::destroy_at(arena);
    }
    {
        detail::physical_sd_slice_block_device dev{k_sd_fs_slices[6].base_lba,
                                                   k_sd_fs_slices[6].sectors};
        auto* arena = new (&g_axi_pool.p2.arena.ext) atlas::ext::ext_arena();
        auto* vol = new (&g_axi_pool.p2.vol.ext) atlas::ext::ext_volume(dev, *arena);
        const bool rw_ok = detail::verify_persisted_backend("ext4+JBD2", *vol);
        bool jbd2_ok = false;
        if (rw_ok && vol->mount(true) == atlas::core::error::ok)
        {
            const auto js = vol->journal_status();
            jbd2_ok = js.present && js.valid && !js.dirty;
            (void)vol->unmount();
        }
        if (rw_ok && jbd2_ok)
        {
            printk("[POST-SOAK] ext4+JBD2  journal clean & valid PASS\n");
            ++ok_count;
        }
        vol->~ext_volume();
        std::destroy_at(arena);
    }

    printk("[POST-SOAK] Summary: %u/7 physical SD filesystems verified intact\n",
           static_cast<unsigned>(ok_count));
    return ok_count == 7U;
#else
    return true;
#endif
}

} // namespace atlas::hw_qual
