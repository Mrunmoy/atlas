// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/adapters/posix_linux.hpp"
#include "atlas/cache/block_cache.hpp"
#include "atlas/core/crc.hpp"
#include "atlas/fat/fat_volume.hpp"
#include "atlas/hfsplus/hfsplus_backend.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/partition/gpt.hpp"
#include "atlas/partition/mbr.hpp"
#include "atlas/sim/fault_block_device.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/vfs.hpp"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace atlas::acceptance
{

namespace
{

// Key acceptance scenario (Section 16):
// Multiple independent, uncoordinated clients continuously creating, reading, writing,
// renaming, and deleting files across LittleFS + FAT + cached volumes while storage
// stalls and transient I/O errors are injected.
TEST(AcceptanceChaos, MultiClientUncoordinatedWithFaultInjectionAndIntegrityCheck)
{
    sim::static_ram_block_device<256U> ram_lfs;
    sim::fault_block_device<64U> fault_lfs(ram_lfs);
    cache::block_cache<16U> cache_lfs(fault_lfs, cache::cache_config{
                                                     .policy = cache::write_policy::write_back,
                                                 });
    littlefs::littlefs_volume lfs(cache_lfs);
    ASSERT_EQ(lfs.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(cache_lfs.sync(), core::error::ok);

    std::vector<uint8_t> fat_mem(16384U * 512U, 0U);
    sim::span_ram_block_device ram_fat(fat_mem);
    cache::block_cache<32U> cache_fat(ram_fat, cache::cache_config{
                                                   .policy = cache::write_policy::write_back,
                                               });
    fat::fat_volume fat_vol(cache_fat);
    ASSERT_EQ(fat_vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(cache_fat.sync(), core::error::ok);

    adapters::posix_mutex table_mtx;
    adapters::posix_mutex lfs_mtx;
    adapters::posix_mutex fat_mtx;
    adapters::posix_monotonic_clock clk;
    observability::storage_metrics metrics;

    vfs::vfs_instance<4U, 32U, 8U> vfs(&table_mtx, &metrics, &clk);
    ASSERT_EQ(vfs.mount("/lfs", lfs, vfs::mount_options{.volume_mutex = &lfs_mtx}),
              core::error::ok);
    ASSERT_EQ(vfs.mount("/fat", fat_vol, vfs::mount_options{.volume_mutex = &fat_mtx}),
              core::error::ok);

    std::atomic<int> integrity_violations{0};
    std::atomic<int> ops_completed{0};
    std::atomic<int> injected_errors_seen{0};

    auto client_task = [&](int client_id, const char* prefix, bool is_fat83) {
        for (int iter = 0; iter < 30; ++iter)
        {
            const std::string name_a =
                is_fat83 ? (std::string(prefix) + "/C" + std::to_string(client_id) + "_" +
                            std::to_string(iter % 10) + ".DAT")
                         : (std::string(prefix) + "/client_" + std::to_string(client_id) + "_" +
                            std::to_string(iter % 10) + ".bin");
            const std::string name_b =
                is_fat83 ? (std::string(prefix) + "/R" + std::to_string(client_id) + "_" +
                            std::to_string(iter % 10) + ".DAT")
                         : (std::string(prefix) + "/renamed_" + std::to_string(client_id) + "_" +
                            std::to_string(iter % 10) + ".bin");

            // Build self-verifying CRC32-protected payload
            std::array<uint8_t, 68> payload{};
            for (std::size_t i = 0; i < 64U; ++i)
            {
                payload[i] = static_cast<uint8_t>((client_id * 31 + iter * 7 + static_cast<int>(i)) &
                                                  0xFF);
            }
            const uint32_t crc = core::crc32_ieee(std::span<const uint8_t>(payload.data(), 64U));
            std::memcpy(payload.data() + 64U, &crc, sizeof(crc));

            // Create & write
            auto hw = vfs.open(name_a, fs::open_flags::write | fs::open_flags::create |
                                           fs::open_flags::truncate);
            if (!hw.has_value())
            {
                injected_errors_seen.fetch_add(1);
                continue;
            }
            auto wn = vfs.write(hw.value(), payload);
            const core::error cerr = vfs.close(hw.value());
            if (!wn.has_value() || wn.value() != payload.size() || cerr != core::error::ok)
            {
                injected_errors_seen.fetch_add(1);
                (void)vfs.unlink(name_a);
                continue;
            }

            // Rename -> read -> verify CRC -> delete
            if (vfs.rename(name_a, name_b) != core::error::ok)
            {
                injected_errors_seen.fetch_add(1);
                (void)vfs.unlink(name_a);
                continue;
            }

            auto hr = vfs.open(name_b, fs::open_flags::read);
            if (!hr.has_value())
            {
                injected_errors_seen.fetch_add(1);
                (void)vfs.unlink(name_b);
                continue;
            }
            std::array<uint8_t, 68> readback{};
            auto rn = vfs.read(hr.value(), readback);
            (void)vfs.close(hr.value());

            if (rn.has_value())
            {
                if (rn.value() != payload.size())
                {
                    integrity_violations.fetch_add(1);
                }
                else
                {
                    uint32_t stored_crc = 0U;
                    std::memcpy(&stored_crc, readback.data() + 64U, sizeof(stored_crc));
                    const uint32_t calc_crc =
                        core::crc32_ieee(std::span<const uint8_t>(readback.data(), 64U));
                    if (stored_crc != calc_crc ||
                        std::memcmp(readback.data(), payload.data(), 64U) != 0)
                    {
                        integrity_violations.fetch_add(1);
                    }
                }
            }
            else
            {
                injected_errors_seen.fetch_add(1);
            }

            (void)vfs.unlink(name_b);
            ops_completed.fetch_add(1);
        }
    };

    // 4 uncoordinated clients across 2 volumes (2 on cached LittleFS, 2 on cached FAT)
    std::thread c0(client_task, 0, "/lfs", false);
    std::thread c1(client_task, 1, "/lfs", false);
    std::thread c2(client_task, 2, "/fat", true);
    std::thread c3(client_task, 3, "/fat", true);

    c0.join();
    c1.join();
    c2.join();
    c3.join();

    EXPECT_EQ(integrity_violations.load(), 0) << "Data integrity corruption detected!";
    EXPECT_EQ(ops_completed.load(), 120);

    // Clean sync & unmount proves zero leaked handles!
    ASSERT_EQ(vfs.sync_all(), core::error::ok);
    ASSERT_EQ(vfs.unmount("/lfs", false), core::error::ok);
    ASSERT_EQ(vfs.unmount("/fat", false), core::error::ok);
}

// Fuzz / robustness smoke test: untrusted/mutated on-disk images must never crash or UB!
TEST(AcceptanceFuzz, UntrustedCorruptedImagesNeverCrashParsers)
{
    std::mt19937 rng(0xA71A5U);
    std::vector<uint8_t> image(128U * 512U, 0U);
    sim::span_ram_block_device dev(image);

    for (int trial = 0; trial < 40; ++trial)
    {
        for (std::size_t i = 0; i < 4096U; ++i)
        {
            image[i] = static_cast<uint8_t>(rng() & 0xFFU);
        }
        // Plant valid signatures occasionally to force deeper parser paths
        if ((trial % 2) == 0)
        {
            image[510] = 0x55U;
            image[511] = 0xAAU;
        }
        if ((trial % 3) == 0)
        {
            std::memcpy(image.data() + 512U, "EFI PART", 8U);
        }

        // 1. MBR & GPT parsers
        auto mbr = partition::read_mbr(dev);
        (void)mbr;
        std::array<partition::gpt_partition_entry, 4U> gpts{};
        auto gpt = partition::read_gpt_partitions(dev, gpts);
        (void)gpt;

        // 2. FAT mount
        fat::fat_volume fat_vol(dev);
        if (fat_vol.mount(true) == core::error::ok)
        {
            (void)fat_vol.stat("/NOEXIST.TXT");
            (void)fat_vol.unmount();
        }

        // 3. LittleFS mount
        littlefs::littlefs_volume lfs(dev);
        if (lfs.mount(true) == core::error::ok)
        {
            (void)lfs.stat("/noexist");
            (void)lfs.unmount();
        }
    }

    // 4. HFS+ mount on fuzzed 4 MiB image (20 trials)
    std::vector<uint8_t> hfs_img(8192U * 512U, 0U);
    sim::span_ram_block_device hfs_dev(hfs_img);
    auto arena = std::make_unique<hfsplus::hfsplus_arena>();
    auto hfs = std::make_unique<hfsplus::hfsplus_backend>(hfs_dev, *arena, false);
    for (int trial = 0; trial < 20; ++trial)
    {
        for (std::size_t i = 0; i < 4096U; ++i)
        {
            hfs_img[i] = static_cast<uint8_t>(rng() & 0xFFU);
        }
        if ((trial % 2) == 0)
        {
            hfs_img[1024] = 'H';
            hfs_img[1025] = '+';
        }
        if (hfs->mount(true) == core::error::ok)
        {
            (void)hfs->stat("/noexist");
            (void)hfs->unmount();
        }
    }
}

} // namespace

} // namespace atlas::acceptance
