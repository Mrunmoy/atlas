// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

#include "atlas/core/crc.hpp"
#include "atlas/exfat/exfat_volume.hpp"
#include "atlas/ext/ext_volume.hpp"
#include "atlas/fat/fat_volume.hpp"
#include "atlas/fs/backend.hpp"
#include "atlas/hfsplus/hfsplus_backend.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/partition/mbr.hpp"
#include "shared_axi_pool.hpp"

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <new>
#include <span>

namespace atlas::hw_qual
{

struct phase2_result
{
    uint32_t passed_count{0U};
    uint32_t total_count{7U};
};

namespace detail
{

inline bool exercise_backend(const char* label, atlas::fs::filesystem_backend& fs,
                             sparse_ram_block_device<256U>& dev, bool already_formatted) noexcept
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

    // Deterministic 4 KiB payload with CRC32 verification
    static constexpr std::size_t k_payload_bytes = k_phase2_payload_bytes;
    auto& tx_buf = g_axi_pool.p2.tx_buf;
    auto& rx_buf = g_axi_pool.p2.rx_buf;
    for (std::size_t i = 0U; i < k_payload_bytes; ++i)
    {
        tx_buf[i] = static_cast<uint8_t>((i * 37U + 0x5AU) & 0xFFU);
    }
    const uint32_t expected_crc = atlas::core::crc32c(tx_buf);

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
    if (!wr.has_value() || wr.value() != k_payload_bytes)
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

    // Unmount and re-mount to prove genuine on-disk persistence (not RAM cache)
    if (fs.unmount() != atlas::core::error::ok || fs.mount(false) != atlas::core::error::ok)
    {
        printk("[PHASE2] %-10s FAIL: remount\n", label);
        return false;
    }

    const auto st = fs.stat("/qual/data.bin");
    if (!st.has_value() || st.value().size != k_payload_bytes)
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

    if (!rd.has_value() || rd.value() != k_payload_bytes)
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

    const uint32_t peak_kib = static_cast<uint32_t>((dev.peak_slots() * 512U) / 1024U);
    printk("[PHASE2] %-10s PASS | fs=%.*s | crc=0x%08X | sparse=%3u/%u KiB | free=%llu B | %u us\n",
           label, static_cast<int>(caps.fs_name.size()), caps.fs_name.data(),
           static_cast<unsigned>(actual_crc), static_cast<unsigned>(peak_kib),
           static_cast<unsigned>((sparse_ram_block_device<256U>::k_max_slots * 512U) / 1024U),
           static_cast<unsigned long long>(vfs_info.has_value() ? vfs_info.value().free_bytes : 0ULL),
           static_cast<unsigned>(elapsed_us));
    return true;
}

} // namespace detail

inline phase2_result run_phase2_all_filesystems() noexcept
{
    phase2_result res{};
    printk("\n================================================================\n");
    printk("[PHASE2] All 7 Native Atlas Filesystems on Bounded AXI SRAM Pool\n");
    printk("[PHASE2] Pool: %u KiB sparse disk + %u KiB shared FS arena + %u KiB vol union\n",
           static_cast<unsigned>(sizeof(g_axi_pool.p2.ram_disk) / 1024U),
           static_cast<unsigned>(sizeof(g_axi_pool.p2.arena) / 1024U),
           static_cast<unsigned>(sizeof(g_axi_pool.p2.vol) / 1024U));

    // 1. LittleFS v2.11.2 (64 KiB = 128 sectors)
    {
        sparse_ram_block_device<256U> dev{g_axi_pool.p2.ram_disk, 128U};
        auto* vol = new (&g_axi_pool.p2.vol.lfs) atlas::littlefs::littlefs_volume(dev);
        if (detail::exercise_backend("LittleFS", *vol, dev, false))
        {
            ++res.passed_count;
        }
        vol->~littlefs_volume();
    }

    // 2. FAT16 (4 MiB = 8192 sectors -> fat_volume::format selects FAT16)
    {
        sparse_ram_block_device<256U> dev{g_axi_pool.p2.ram_disk, 8192U};
        auto* vol = new (&g_axi_pool.p2.vol.fat) atlas::fat::fat_volume(dev);
        if (detail::exercise_backend("FAT16", *vol, dev, false))
        {
            ++res.passed_count;
        }
        vol->~fat_volume();
    }

    // 3. FAT32 (260 MiB = 532480 sectors -> >=65525 clusters per FATGEN103)
    {
        sparse_ram_block_device<256U> dev{g_axi_pool.p2.ram_disk, 532480U};
        auto* vol = new (&g_axi_pool.p2.vol.fat) atlas::fat::fat_volume(dev);
        if (detail::exercise_backend("FAT32", *vol, dev, false))
        {
            ++res.passed_count;
        }
        vol->~fat_volume();
    }

    // 4. exFAT (1 MiB = 2048 sectors)
    {
        sparse_ram_block_device<256U> dev{g_axi_pool.p2.ram_disk, 2048U};
        auto* arena = new (&g_axi_pool.p2.arena.exfat) atlas::exfat::exfat_arena();
        auto* vol = new (&g_axi_pool.p2.vol.exfat) atlas::exfat::exfat_volume(dev, *arena);
        if (detail::exercise_backend("exFAT", *vol, dev, false))
        {
            ++res.passed_count;
        }
        vol->~exfat_volume();
        arena->~exfat_arena();
    }

    // 5. HFS+ (2 MiB = 4096 sectors)
    {
        sparse_ram_block_device<256U> dev{g_axi_pool.p2.ram_disk, 4096U};
        auto* arena = new (&g_axi_pool.p2.arena.hfsplus) atlas::hfsplus::hfsplus_arena();
        auto* vol =
            new (&g_axi_pool.p2.vol.hfsplus) atlas::hfsplus::hfsplus_backend(dev, *arena, false);
        if (detail::exercise_backend("HFS+", *vol, dev, false))
        {
            ++res.passed_count;
        }
        vol->~hfsplus_backend();
        arena->~hfsplus_arena();
    }

    // 6. ext2 (256 KiB = 512 sectors)
    {
        sparse_ram_block_device<256U> dev{g_axi_pool.p2.ram_disk, 512U};
        auto* arena = new (&g_axi_pool.p2.arena.ext) atlas::ext::ext_arena();
        auto* vol = new (&g_axi_pool.p2.vol.ext) atlas::ext::ext_volume(dev, *arena);
        if (detail::exercise_backend("ext2", *vol, dev, false))
        {
            ++res.passed_count;
        }
        vol->~ext_volume();
        std::destroy_at(arena);
    }

    // 7. ext4 + JBD2 (2 MiB = 4096 sectors -> format_ext4(auth, true))
    {
        sparse_ram_block_device<256U> dev{g_axi_pool.p2.ram_disk, 4096U};
        auto* arena = new (&g_axi_pool.p2.arena.ext) atlas::ext::ext_arena();
        auto* vol = new (&g_axi_pool.p2.vol.ext) atlas::ext::ext_volume(dev, *arena);
        const auto ferr =
            vol->format_ext4(atlas::partition::destructive_authorization::authorize(), true);
        if (ferr != atlas::core::error::ok)
        {
            printk("[PHASE2] %-10s FAIL: format_ext4(jbd2=1) err=%d\n", "ext4+JBD2",
                   static_cast<int>(ferr));
        }
        else if (detail::exercise_backend("ext4+JBD2", *vol, dev, true))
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

} // namespace atlas::hw_qual
