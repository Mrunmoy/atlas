// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
//
// All native Atlas filesystems example:
// FAT16, FAT32, exFAT, LittleFS, HFS+, ext2, and ext4 (with JBD2 journaling).

#include "atlas/fat/fat_volume.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/sim/file_block_device.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/vfs.hpp"

#if defined(ATLAS_EXAMPLE_HAS_HFSPLUS)
#include "atlas/hfsplus/hfsplus_backend.hpp"
#endif

#if defined(ATLAS_EXAMPLE_HAS_EXFAT)
#include "atlas/exfat/exfat_volume.hpp"
#endif

#if defined(ATLAS_EXAMPLE_HAS_EXT)
#include "atlas/ext/ext_volume.hpp"
#endif

#include <array>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace
{

bool exercise_mounted_volume(const char* label,
                             atlas::fs::filesystem_backend& backend,
                             std::string_view mount_point,
                             std::string_view rel_file,
                             std::string_view payload)
{
    using atlas::core::error;
    using atlas::fs::open_flags;

    atlas::vfs::vfs_instance<2U, 4U, 2U> vfs;
    if (vfs.mount(mount_point, backend) != error::ok)
    {
        std::fprintf(stderr, "FAIL [%s]: mount failed\n", label);
        return false;
    }

    const std::string full_path = std::string(mount_point) + "/" + std::string(rel_file);
    auto hw = vfs.open(full_path,
                       open_flags::write | open_flags::create | open_flags::truncate);
    if (!hw.has_value())
    {
        std::fprintf(stderr, "FAIL [%s]: open for write failed\n", label);
        return false;
    }
    auto nw = vfs.write(hw.value(),
                        std::span<const uint8_t>(
                            reinterpret_cast<const uint8_t*>(payload.data()), payload.size()));
    if (!nw.has_value() || nw.value() != payload.size() ||
        vfs.sync(hw.value()) != error::ok || vfs.close(hw.value()) != error::ok)
    {
        std::fprintf(stderr, "FAIL [%s]: write/sync/close failed\n", label);
        return false;
    }

    auto hr = vfs.open(full_path, open_flags::read);
    if (!hr.has_value())
    {
        std::fprintf(stderr, "FAIL [%s]: open for read failed\n", label);
        return false;
    }
    std::array<uint8_t, 128U> buf{};
    auto nr = vfs.read(hr.value(), buf);
    (void)vfs.close(hr.value());
    if (!nr.has_value() || nr.value() != payload.size() ||
        std::string_view(reinterpret_cast<const char*>(buf.data()), nr.value()) != payload)
    {
        std::fprintf(stderr, "FAIL [%s]: read-back verification failed\n", label);
        return false;
    }

    const auto caps = backend.capabilities();
    const std::string_view fs_name = caps.fs_name.empty() ? "unknown" : caps.fs_name;
    std::printf("  [PASS] %-12s fs_name=%-8.*s stable_file_id=%s bytes=%zu\n",
                label,
                static_cast<int>(fs_name.size()),
                fs_name.data(),
                caps.supports_stable_file_id ? "yes" : "no",
                nr.value());

    return vfs.unmount(mount_point) == error::ok;
}

} // namespace

int main()
{
    using atlas::core::error;
    const auto auth = atlas::partition::destructive_authorization::authorize();
    std::printf("[all_filesystems] Formatting, mounting, and verifying all Atlas filesystems:\n");

    // 1. LittleFS (32 KiB)
    {
        atlas::sim::static_ram_block_device<64U> dev;
        atlas::littlefs::littlefs_volume vol(dev);
        if (vol.format(auth) != error::ok ||
            !exercise_mounted_volume("LittleFS", vol, "/lfs", "sensor.cfg", "rate=100Hz\n"))
        {
            return 1;
        }
    }

    // 2. FAT16 (8 MiB -> auto-selected FAT16)
    {
        std::vector<uint8_t> mem(16384U * 512U, 0U);
        atlas::sim::span_ram_block_device dev(mem);
        atlas::fat::fat_volume vol(dev);
        if (vol.format(auth) != error::ok ||
            !exercise_mounted_volume("FAT16", vol, "/fat16", "LOG.TXT", "fat16-record\n"))
        {
            return 1;
        }
    }

    // 3. FAT32 (260 MiB sparse image -> >= 65525 clusters at 8 sectors/cluster per FATGEN103)
    {
        const char* fat32_path = "/tmp/atlas_example_fat32.img";
        (void)std::remove(fat32_path);
        atlas::sim::file_block_device dev;
        if (dev.open_or_create(fat32_path, 532480U, 512U) != error::ok)
        {
            std::fprintf(stderr, "FAIL [FAT32]: sparse image creation failed\n");
            return 1;
        }
        atlas::fat::fat_volume vol(dev);
        const bool ok =
            (vol.format(auth) == error::ok) &&
            exercise_mounted_volume("FAT32", vol, "/fat32", "TELEM.TXT", "fat32-record\n");
        dev.close();
        (void)std::remove(fat32_path);
        if (!ok)
        {
            return 1;
        }
    }

    // 4. exFAT (4 MiB)
#if defined(ATLAS_EXAMPLE_HAS_EXFAT)
    {
        std::vector<uint8_t> mem(8192U * 512U, 0U);
        atlas::sim::span_ram_block_device dev(mem);
        auto arena = std::make_unique<atlas::exfat::exfat_arena>();
        atlas::exfat::exfat_volume vol(dev, *arena);
        if (vol.format(auth) != error::ok ||
            !exercise_mounted_volume("exFAT", vol, "/exfat", "capture_01.bin", "exfat-payload\n"))
        {
            return 1;
        }
    }
#endif

    // 5. HFS+ (4 MiB)
#if defined(ATLAS_EXAMPLE_HAS_HFSPLUS)
    {
        std::vector<uint8_t> mem(8192U * 512U, 0U);
        atlas::sim::span_ram_block_device dev(mem);
        auto arena = std::make_unique<atlas::hfsplus::hfsplus_arena>();
        atlas::hfsplus::hfsplus_backend vol(dev, *arena);
        if (vol.format(auth) != error::ok ||
            !exercise_mounted_volume("HFS+", vol, "/hfs", "notes.txt", "hfsplus-payload\n"))
        {
            return 1;
        }
    }
#endif

    // 6. ext2 (4 MiB) & 7. ext4 with JBD2 journaled writes (8 MiB)
#if defined(ATLAS_EXAMPLE_HAS_EXT)
    {
        std::vector<uint8_t> mem(8192U * 512U, 0U);
        atlas::sim::span_ram_block_device dev(mem);
        auto arena = std::make_unique<atlas::ext::ext_arena>();
        atlas::ext::ext_volume vol(dev, *arena);
        if (vol.format(auth) != error::ok ||
            !exercise_mounted_volume("ext2", vol, "/ext2", "boot.log", "ext2-payload\n"))
        {
            return 1;
        }
    }
    {
        std::vector<uint8_t> mem(16384U * 512U, 0U);
        atlas::sim::span_ram_block_device dev(mem);
        auto arena = std::make_unique<atlas::ext::ext_arena>();
        atlas::ext::ext_volume vol(dev, *arena);
        if (vol.format_ext4(auth, true) != error::ok)
        {
            std::fprintf(stderr, "FAIL [ext4+JBD2]: format_ext4(auth, true) failed\n");
            return 1;
        }
        if (!exercise_mounted_volume("ext4+JBD2", vol, "/ext4", "journaled.dat",
                                     "ext4-jbd2-durable-payload\n"))
        {
            return 1;
        }
        if (vol.mount(true) != error::ok || !vol.get_superblock().has_journal() ||
            !vol.journal_status().present || !vol.journal_status().valid)
        {
            std::fprintf(stderr, "FAIL [ext4+JBD2]: journal verification failed\n");
            return 1;
        }
        std::printf("         ext4 JBD2 verified: journal_inum=%u 64bit=%s csum_v3=%s\n",
                    vol.get_superblock().journal_inum,
                    vol.journal_status().is_64bit() ? "yes" : "no",
                    vol.journal_status().has_csum_v3() ? "yes" : "no");
        (void)vol.unmount();
    }
#endif

    std::printf("[all_filesystems] All configured filesystems passed.\n");
    return 0;
}
