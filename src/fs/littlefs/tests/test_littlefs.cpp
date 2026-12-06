// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/sim/fault_block_device.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/sim/sim_raw_flash.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <string_view>

namespace atlas::littlefs
{

namespace
{

TEST(LittleFsVolume, MultipleIndependentVolumesOnBlockAndNorFlash)
{
    sim::static_ram_block_device<64U> disk_a;
    sim::static_nor_flash<16U, 4096U> flash_b;

    littlefs_volume vol_a(disk_a);
    littlefs_volume vol_b(flash_b);

    // Format requires explicit destructive authorization
    EXPECT_EQ(vol_a.format(partition::destructive_authorization{}),
              core::error::authorization_required);
    ASSERT_EQ(vol_a.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(vol_b.format(partition::destructive_authorization::authorize()), core::error::ok);

    ASSERT_EQ(vol_a.mount(), core::error::ok);
    ASSERT_EQ(vol_b.mount(), core::error::ok);

    // Write different data to each independent volume concurrently
    auto ha = vol_a.open("/alpha.txt", fs::open_flags::write | fs::open_flags::create);
    auto hb = vol_b.open("/beta.txt", fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(ha.has_value());
    ASSERT_TRUE(hb.has_value());

    const std::string_view msg_a = "from-block-volume";
    const std::string_view msg_b = "from-nor-flash-volume";
    ASSERT_TRUE(vol_a
                    .write(ha.value(),
                           std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(msg_a.data()),
                                                    msg_a.size()))
                    .has_value());
    ASSERT_TRUE(vol_b
                    .write(hb.value(),
                           std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(msg_b.data()),
                                                    msg_b.size()))
                    .has_value());

    ASSERT_EQ(vol_a.close(ha.value()), core::error::ok);
    ASSERT_EQ(vol_b.close(hb.value()), core::error::ok);

    // Verify NOR flash actually exercised erases
    EXPECT_GT(flash_b.erase_count(0U), 0U);

    // Remount and verify both volumes independently
    ASSERT_EQ(vol_a.unmount(), core::error::ok);
    ASSERT_EQ(vol_b.unmount(), core::error::ok);
    ASSERT_EQ(vol_a.mount(true), core::error::ok);
    ASSERT_EQ(vol_b.mount(true), core::error::ok);

    // Read-only mount rejects writes
    EXPECT_EQ(vol_a.mkdir("/ro_fail"), core::error::read_only);

    auto ra = vol_a.open("/alpha.txt", fs::open_flags::read);
    ASSERT_TRUE(ra.has_value());
    std::array<uint8_t, 64> buf{};
    auto n = vol_a.read(ra.value(), buf);
    ASSERT_TRUE(n.has_value());
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(buf.data()), n.value()), msg_a);
    ASSERT_EQ(vol_a.close(ra.value()), core::error::ok);
}

TEST(LittleFsVolume, PowerCutRecoveryPreservesLastSyncedState)
{
    sim::static_ram_block_device<64U> backing;
    sim::fault_block_device<64U> fault(backing);
    fault.config().volatile_write_cache = true;

    littlefs_volume vol(fault);
    ASSERT_EQ(vol.format(partition::destructive_authorization::authorize()), core::error::ok);
    ASSERT_EQ(fault.sync(), core::error::ok);
    ASSERT_EQ(vol.mount(), core::error::ok);

    // Commit v1 durably
    auto h1 = vol.open("/state.bin", fs::open_flags::write | fs::open_flags::create);
    ASSERT_TRUE(h1.has_value());
    const std::array<uint8_t, 4> v1{1U, 2U, 3U, 4U};
    ASSERT_TRUE(vol.write(h1.value(), v1).has_value());
    ASSERT_EQ(vol.close(h1.value()), core::error::ok);
    ASSERT_EQ(vol.sync_volume(), core::error::ok);

    // Write v2 without syncing, then cut power mid-flight
    auto h2 = vol.open("/state.bin", fs::open_flags::write | fs::open_flags::truncate);
    ASSERT_TRUE(h2.has_value());
    const std::array<uint8_t, 4> v2{9U, 8U, 7U, 6U};
    ASSERT_TRUE(vol.write(h2.value(), v2).has_value());
    // Simulate sudden power cut losing un-synced volatile writes
    fault.trigger_power_cut(0U, false);

    // Fresh volume instance mounts cleanly after power loss with v1 intact
    littlefs_volume recovered(fault);
    ASSERT_EQ(recovered.mount(), core::error::ok);
    auto hr = recovered.open("/state.bin", fs::open_flags::read);
    ASSERT_TRUE(hr.has_value());
    std::array<uint8_t, 8> out{};
    auto n = recovered.read(hr.value(), out);
    ASSERT_TRUE(n.has_value());
    ASSERT_EQ(n.value(), 4U);
    EXPECT_EQ(std::memcmp(out.data(), v1.data(), 4U), 0);
    ASSERT_EQ(recovered.close(hr.value()), core::error::ok);
}

} // namespace

} // namespace atlas::littlefs
