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

// Thread-safe deterministic fault-injecting block device for concurrent chaos testing.
class chaos_fault_device final : public block::block_device
{
public:
    explicit chaos_fault_device(block::block_device& inner) noexcept
        : m_inner(inner)
    {
    }

    void enable_faults(bool on, uint32_t fail_every_n = 17U) noexcept
    {
        m_fail_every.store(fail_every_n, std::memory_order_relaxed);
        m_enabled.store(on, std::memory_order_release);
    }

    [[nodiscard]] uint64_t injected_fault_count() const noexcept
    {
        return m_faults.load(std::memory_order_acquire);
    }

    [[nodiscard]] block::block_device_info info() const noexcept override
    {
        return m_inner.info();
    }

    [[nodiscard]] bool is_present() const noexcept override
    {
        return m_inner.is_present();
    }

    [[nodiscard]] core::error read_sectors(uint64_t lba,
                                           uint32_t count,
                                           std::span<uint8_t> out) noexcept override
    {
        if (m_enabled.load(std::memory_order_acquire))
        {
            const uint64_t seq = m_ops.fetch_add(1U, std::memory_order_relaxed) + 1U;
            const uint32_t mod = m_fail_every.load(std::memory_order_relaxed);
            if (mod > 0U && (seq % mod) == 0U)
            {
                m_faults.fetch_add(1U, std::memory_order_release);
                return core::error::io_error;
            }
        }
        return m_inner.read_sectors(lba, count, out);
    }

    [[nodiscard]] core::error write_sectors(uint64_t lba,
                                            uint32_t count,
                                            std::span<const uint8_t> data) noexcept override
    {
        if (m_enabled.load(std::memory_order_acquire))
        {
            const uint64_t seq = m_ops.fetch_add(1U, std::memory_order_relaxed) + 1U;
            const uint32_t mod = m_fail_every.load(std::memory_order_relaxed);
            if (mod > 0U && (seq % mod) == 0U)
            {
                m_faults.fetch_add(1U, std::memory_order_release);
                return core::error::io_error;
            }
        }
        return m_inner.write_sectors(lba, count, data);
    }

    [[nodiscard]] core::error sync() noexcept override
    {
        return m_inner.sync();
    }

private:
    block::block_device& m_inner;
    std::atomic<bool> m_enabled{false};
    std::atomic<uint32_t> m_fail_every{17U};
    std::atomic<uint64_t> m_ops{0U};
    std::atomic<uint64_t> m_faults{0U};
};

// Key acceptance scenario:
// Multiple independent, uncoordinated clients continuously creating, reading, writing,
// renaming, and deleting files across LittleFS + VFAT LFN + cached volumes while real
// transient storage I/O errors are actively injected and verified.
TEST(AcceptanceChaos, MultiClientUncoordinatedWithFaultInjectionAndIntegrityCheck)
{
    sim::static_ram_block_device<256U> ram_lfs;
    chaos_fault_device fault_lfs(ram_lfs);
    cache::block_cache<16U> cache_lfs(fault_lfs, cache::cache_config{
                                                     .policy = cache::write_policy::write_through,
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

    // Activate real transient I/O fault injection on the LittleFS block device!
    fault_lfs.enable_faults(true, 19U);

    std::atomic<int> integrity_violations{0};
    std::atomic<int> ops_completed{0};
    std::atomic<int> injected_errors_seen{0};

    auto client_task = [&](int client_id, const char* prefix, bool use_vfat_lfn) {
        for (int iter = 0; iter < 40; ++iter)
        {
            const std::string name_a =
                use_vfat_lfn ? (std::string(prefix) + "/long_client_" + std::to_string(client_id) +
                                "_file_" + std::to_string(iter % 8) + ".dat")
                             : (std::string(prefix) + "/client_" + std::to_string(client_id) + "_" +
                                std::to_string(iter % 8) + ".bin");
            const std::string name_b =
                use_vfat_lfn ? (std::string(prefix) + "/long_renamed_" + std::to_string(client_id) +
                                "_file_" + std::to_string(iter % 8) + ".dat")
                             : (std::string(prefix) + "/renamed_" + std::to_string(client_id) + "_" +
                                std::to_string(iter % 8) + ".bin");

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

    // 4 uncoordinated clients across 2 volumes (2 on fault-injected LittleFS, 2 on VFAT LFN)
    std::thread c0(client_task, 0, "/lfs", false);
    std::thread c1(client_task, 1, "/lfs", false);
    std::thread c2(client_task, 2, "/fat", true);
    std::thread c3(client_task, 3, "/fat", true);

    c0.join();
    c1.join();
    c2.join();
    c3.join();

    // Verify configured faults ACTUALLY OCCURRED and caused zero data corruption!
    EXPECT_GT(fault_lfs.injected_fault_count(), 0U) << "No storage faults were triggered!";
    EXPECT_GT(injected_errors_seen.load(), 0) << "VFS clients never observed injected faults!";
    EXPECT_GT(ops_completed.load(), 80) << "Too few operations succeeded under transient faults!";
    EXPECT_EQ(integrity_violations.load(), 0) << "Data integrity corruption detected!";

    // Disable faults, sync & cleanly unmount proving zero leaked handles!
    fault_lfs.enable_faults(false);
    ASSERT_EQ(vfs.sync_all(), core::error::ok);
    EXPECT_EQ(vfs.active_open_files(), 0U);
    ASSERT_EQ(vfs.unmount("/lfs", false), core::error::ok);
    ASSERT_EQ(vfs.unmount("/fat", false), core::error::ok);
}

TEST(AcceptanceChaos, PowerCutCacheExhaustionAndSurpriseRemovalRecovery)
{
    // 1. Volatile write-cache power cut: committed file survives, uncommitted volatile data lost cleanly
    sim::static_ram_block_device<128U> disk;
    sim::fault_block_device<64U> fault(disk);
    fault.config().volatile_write_cache = true;

    {
        littlefs::littlefs_volume lfs(fault);
        ASSERT_EQ(lfs.format(partition::destructive_authorization::authorize()), core::error::ok);
        ASSERT_EQ(lfs.mount(), core::error::ok);

        auto h1 = lfs.open("/committed.txt", fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h1.has_value());
        const std::string_view stable = "DURABLE_PAYLOAD_CRC_OK";
        ASSERT_TRUE(lfs.write(h1.value(),
                              std::span<const uint8_t>(
                                  reinterpret_cast<const uint8_t*>(stable.data()), stable.size()))
                        .has_value());
        ASSERT_EQ(lfs.close(h1.value()), core::error::ok);
        ASSERT_EQ(lfs.sync_volume(), core::error::ok); // Flushes volatile cache to persistent media

        // Write >1 block WITHOUT calling sync()/close() so sectors remain in volatile device cache
        auto h2 = lfs.open("/uncommitted.txt", fs::open_flags::write | fs::open_flags::create);
        ASSERT_TRUE(h2.has_value());
        std::array<uint8_t, 1024> lost{};
        lost.fill(0xEEU);
        ASSERT_TRUE(lfs.write(h2.value(), lost).has_value());
        // Drop staged volatile sectors (simulated power loss before sync)
        EXPECT_GT(fault.staged_write_count(), 0U);
        fault.trigger_power_cut();
        (void)lfs.close(h2.value());
        (void)lfs.unmount();
    }

    // Remount after power cut: committed file MUST be intact!
    fault.config().volatile_write_cache = false;
    {
        littlefs::littlefs_volume lfs(fault);
        ASSERT_EQ(lfs.mount(), core::error::ok);
        auto h = lfs.open("/committed.txt", fs::open_flags::read);
        ASSERT_TRUE(h.has_value());
        std::array<uint8_t, 64> buf{};
        auto n = lfs.read(h.value(), buf);
        ASSERT_TRUE(n.has_value());
        EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(buf.data()), n.value()),
                  "DURABLE_PAYLOAD_CRC_OK");
        ASSERT_EQ(lfs.close(h.value()), core::error::ok);
        ASSERT_EQ(lfs.unmount(), core::error::ok);
    }

    // 2. Cache exhaustion with reject_backpressure and full recovery after sync
    cache::block_cache<4U> tiny_cache(
        disk, cache::cache_config{
                  .policy = cache::write_policy::write_back,
                  .on_full = cache::full_cache_policy::reject_backpressure,
              });
    std::array<uint8_t, 512> sec{};
    sec.fill(0x5AU);
    for (uint64_t lba = 0U; lba < 4U; ++lba)
    {
        ASSERT_EQ(tiny_cache.write_sectors(lba, 1U, sec), core::error::ok);
    }
    EXPECT_EQ(tiny_cache.write_sectors(4U, 1U, sec), core::error::cache_full);
    ASSERT_EQ(tiny_cache.sync(), core::error::ok);
    EXPECT_EQ(tiny_cache.write_sectors(4U, 1U, sec), core::error::ok);

    // 3. Surprise device removal and forced-unmount recovery
    sim::static_ram_block_device<64U> rem_disk;
    sim::fault_block_device<16U> rem_fault(rem_disk);
    littlefs::littlefs_volume rem_lfs(rem_fault);
    ASSERT_EQ(rem_lfs.format(partition::destructive_authorization::authorize()), core::error::ok);
    vfs::vfs_instance<2U, 8U, 4U> vfs;
    ASSERT_EQ(vfs.mount("/rem", rem_lfs), core::error::ok);
    auto rh = vfs.open("/rem/live.txt", fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(rh.has_value());

    rem_fault.set_removed(true);
    vfs.notify_device_removed("/rem");
    EXPECT_FALSE(vfs.write(rh.value(), std::span<const uint8_t>(sec.data(), 16U)).has_value());
    EXPECT_EQ(vfs.open("/rem/other.txt", fs::open_flags::read).err(), core::error::device_removed);
    ASSERT_EQ(vfs.unmount("/rem", true), core::error::ok);
    EXPECT_EQ(vfs.active_open_files(), 0U);

    // Device reinserted -> remount succeeds cleanly
    rem_fault.set_removed(false);
    ASSERT_EQ(vfs.mount("/rem", rem_lfs), core::error::ok);
    ASSERT_EQ(vfs.unmount("/rem", false), core::error::ok);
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
