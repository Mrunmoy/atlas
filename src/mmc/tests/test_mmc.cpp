// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file test_mmc.cpp
/// @brief Unit and protocol-simulation tests for Atlas portable MMC/eMMC layer.

#include "atlas/block/block_device.hpp"
#include "atlas/mmc/emmc_block_device.hpp"
#include "atlas/mmc/emmc_protocol.hpp"
#include "sim_emmc_device.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <vector>

namespace atlas::mmc::test
{
namespace
{

void fill_pattern(std::span<uint8_t> buf, uint8_t seed)
{
    for (std::size_t i = 0U; i < buf.size(); ++i)
    {
        buf[i] = static_cast<uint8_t>((i * 31U + seed) & 0xFFU);
    }
}

TEST(MmcTypesTest, R1StatusDecodingAndErrorMapping)
{
    const uint32_t tran_ready =
        r1_status::encode_state(card_state::tran) | r1_status::ready_for_data;
    EXPECT_EQ(r1_status::extract_state(tran_ready), card_state::tran);
    EXPECT_TRUE(r1_status::is_ready_for_data(tran_ready));
    EXPECT_FALSE(r1_status::has_error(tran_ready));
    EXPECT_EQ(r1_status::to_atlas_error(tran_ready), core::error::ok);

    EXPECT_EQ(r1_status::to_atlas_error(r1_status::address_out_of_range),
              core::error::out_of_range);
    EXPECT_EQ(r1_status::to_atlas_error(r1_status::address_misalign),
              core::error::alignment_error);
    EXPECT_EQ(r1_status::to_atlas_error(r1_status::wp_violation), core::error::read_only);
    EXPECT_EQ(r1_status::to_atlas_error(r1_status::com_crc_error), core::error::corrupt_data);
    EXPECT_EQ(r1_status::to_atlas_error(r1_status::device_ecc_failed), core::error::corrupt_data);
    EXPECT_EQ(r1_status::to_atlas_error(r1_status::switch_error), core::error::unsupported);
    EXPECT_EQ(r1_status::to_atlas_error(r1_status::illegal_command), core::error::unsupported);
    EXPECT_EQ(r1_status::to_atlas_error(r1_status::erase_seq_error),
              core::error::invalid_argument);
    EXPECT_EQ(r1_status::to_atlas_error(r1_status::cc_error), core::error::io_error);
}

TEST(MmcProtocolTest, FullInitSequenceAndDescriptorParsing)
{
    sim_emmc_profile prof{};
    prof.ocr_busy_polls = 3U;
    prof.reported_sec_count = 125829120U; // Simulated 60 GiB (64-bit capacity check)
    sim_emmc_device dev(prof);

    emmc_config cfg{};
    cfg.preferred_bus_width = bus_width::bits_8_sdr;
    cfg.preferred_timing = timing_mode::high_speed;
    emmc_protocol proto(dev, cfg);

    ASSERT_EQ(proto.init(), core::error::ok);
    EXPECT_TRUE(proto.is_initialized());
    EXPECT_TRUE(proto.is_sector_addressed());
    EXPECT_EQ(dev.current_state(), card_state::tran);

    // Verify CID parsing
    EXPECT_EQ(proto.cid().manufacturer_id, 0x15U);
    EXPECT_EQ(proto.cid().cbx, 1U);
    EXPECT_EQ(std::string_view(proto.cid().product_name.data()), "ATLAS5");
    EXPECT_EQ(proto.cid().serial_number, 0xA1B2C3D4U);

    // Verify 64-bit sector capacity (> 4 GiB)
    EXPECT_EQ(proto.active_sector_count(), 125829120ULL);
    EXPECT_EQ(proto.active_capacity_bytes(), 125829120ULL * 512ULL);

    // Verify JEDEC init command sequence prefix: CMD0, CMD1(x3), CMD2, CMD3, CMD9, CMD7, CMD8
    ASSERT_GE(dev.cmd_history.size(), 9U);
    EXPECT_EQ(dev.cmd_history[0], command_index::go_idle_state);
    EXPECT_EQ(dev.cmd_history[1], command_index::send_op_cond);
    EXPECT_EQ(dev.cmd_history[2], command_index::send_op_cond);
    EXPECT_EQ(dev.cmd_history[3], command_index::send_op_cond);
    EXPECT_EQ(dev.cmd_history[4], command_index::all_send_cid);
    EXPECT_EQ(dev.cmd_history[5], command_index::set_relative_addr);
    EXPECT_EQ(dev.cmd_history[6], command_index::send_csd);
    EXPECT_EQ(dev.cmd_history[7], command_index::select_card);
    EXPECT_EQ(dev.cmd_history[8], command_index::send_ext_csd);

    EXPECT_EQ(proto.active_timing_mode(), timing_mode::high_speed);
    EXPECT_EQ(proto.active_bus_width(), bus_width::bits_8_sdr);
    EXPECT_EQ(dev.current_clock_hz, kHighSpeedClockMaxHz);
}

TEST(MmcProtocolTest, LegacyByteAddressedDeviceInitAndIo)
{
    sim_emmc_profile prof{};
    prof.sector_addressed = false;
    prof.user_backing_sectors = 256U; // 128 KiB byte-addressed device
    sim_emmc_device dev(prof);

    emmc_config cfg{};
    cfg.preferred_timing = timing_mode::legacy;
    cfg.preferred_bus_width = bus_width::bits_4_sdr;
    emmc_protocol proto(dev, cfg);

    ASSERT_EQ(proto.init(), core::error::ok);
    EXPECT_FALSE(proto.is_sector_addressed());
    EXPECT_EQ(proto.active_sector_count(), 256ULL);
    EXPECT_EQ(proto.active_bus_width(), bus_width::bits_4_sdr);
    EXPECT_EQ(proto.active_timing_mode(), timing_mode::legacy);
    EXPECT_EQ(dev.current_clock_hz, kLegacyClockMaxHz);

    // Verify CMD16 SET_BLOCKLEN was issued for byte-addressed device
    EXPECT_NE(std::find(dev.cmd_history.begin(), dev.cmd_history.end(),
                        command_index::set_blocklen),
              dev.cmd_history.end());

    alignas(16) std::array<uint8_t, kSectorSize> wr{};
    alignas(16) std::array<uint8_t, kSectorSize> rd{};
    fill_pattern(wr, 0x33U);
    ASSERT_EQ(proto.write_blocks(10U, 1U, wr), core::error::ok);
    ASSERT_EQ(proto.read_blocks(10U, 1U, rd), core::error::ok);
    EXPECT_EQ(wr, rd);
}

TEST(MmcProtocolTest, OcrPollingTimeout)
{
    sim_emmc_profile prof{};
    prof.ocr_busy_polls = 50U;
    sim_emmc_device dev(prof);

    emmc_config cfg{};
    cfg.ocr_poll_max_attempts = 5U;
    emmc_protocol proto(dev, cfg);

    EXPECT_EQ(proto.init(), core::error::timeout);
    EXPECT_FALSE(proto.is_initialized());
}

TEST(MmcProtocolTest, BusWidthAndTimingNegotiationModes)
{
    // HS400 negotiation (8-bit DDR + 1.8V + tuning)
    {
        sim_emmc_profile prof{};
        sim_emmc_device dev(prof);
        emmc_config cfg{};
        cfg.preferred_bus_width = bus_width::bits_8_ddr;
        cfg.preferred_timing = timing_mode::hs400;
        emmc_protocol proto(dev, cfg);

        ASSERT_EQ(proto.init(), core::error::ok);
        EXPECT_EQ(proto.active_timing_mode(), timing_mode::hs400);
        EXPECT_EQ(proto.active_bus_width(), bus_width::bits_8_ddr);
        EXPECT_EQ(proto.active_voltage(), signal_voltage::v1_8);
        EXPECT_EQ(dev.current_clock_hz, kHs400ClockMaxHz);
        EXPECT_EQ(dev.tuning_count, 1U);
    }

    // HS200 negotiation (4-bit SDR + 1.8V + tuning)
    {
        sim_emmc_profile prof{};
        prof.host_caps.supports_8bit = false;
        prof.host_caps.supports_hs400 = false;
        sim_emmc_device dev(prof);
        emmc_config cfg{};
        cfg.preferred_bus_width = bus_width::bits_8_ddr;
        cfg.preferred_timing = timing_mode::hs400; // Falls back to HS200 4-bit
        emmc_protocol proto(dev, cfg);

        ASSERT_EQ(proto.init(), core::error::ok);
        EXPECT_EQ(proto.active_timing_mode(), timing_mode::hs200);
        EXPECT_EQ(proto.active_bus_width(), bus_width::bits_4_sdr);
        EXPECT_EQ(proto.active_voltage(), signal_voltage::v1_8);
        EXPECT_EQ(dev.tuning_count, 1U);
    }

    // HS 52 MHz DDR fallback when host lacks 1.8V/HS200
    {
        sim_emmc_profile prof{};
        prof.host_caps.supports_hs200 = false;
        prof.host_caps.supports_hs400 = false;
        prof.host_caps.supports_1v8 = false;
        sim_emmc_device dev(prof);
        emmc_config cfg{};
        cfg.preferred_bus_width = bus_width::bits_8_ddr;
        cfg.preferred_timing = timing_mode::hs400;
        emmc_protocol proto(dev, cfg);

        ASSERT_EQ(proto.init(), core::error::ok);
        EXPECT_EQ(proto.active_timing_mode(), timing_mode::high_speed);
        EXPECT_EQ(proto.active_bus_width(), bus_width::bits_8_ddr);
        EXPECT_EQ(dev.current_clock_hz, kHighSpeedClockMaxHz);
    }
}

TEST(MmcProtocolTest, SingleAndMultiBlockReadWriteWithChunking)
{
    sim_emmc_profile prof{};
    prof.user_backing_sectors = 256U;
    sim_emmc_device dev(prof);

    emmc_config cfg{};
    cfg.max_transfer_blocks = 4U; // Force chunking across 10-sector transfer
    emmc_protocol proto(dev, cfg);
    ASSERT_EQ(proto.init(), core::error::ok);

    // Single block write/read (CMD24 / CMD17)
    alignas(16) std::array<uint8_t, kSectorSize> single_wr{};
    alignas(16) std::array<uint8_t, kSectorSize> single_rd{};
    fill_pattern(single_wr, 0x11U);
    ASSERT_EQ(proto.write_blocks(3U, 1U, single_wr), core::error::ok);
    ASSERT_EQ(proto.read_blocks(3U, 1U, single_rd), core::error::ok);
    EXPECT_EQ(single_wr, single_rd);

    // Multi-block write/read (10 sectors -> chunks 4 + 4 + 2 via CMD23 + CMD25 / CMD18)
    alignas(16) std::array<uint8_t, 10U * kSectorSize> multi_wr{};
    alignas(16) std::array<uint8_t, 10U * kSectorSize> multi_rd{};
    fill_pattern(multi_wr, 0x7AU);

    ASSERT_EQ(proto.write_blocks(20U, 10U, multi_wr), core::error::ok);
    ASSERT_EQ(proto.read_blocks(20U, 10U, multi_rd), core::error::ok);
    EXPECT_EQ(multi_wr, multi_rd);
}

TEST(MmcProtocolTest, VolatileWriteCacheFlushAndPowerLossSemantics)
{
    sim_emmc_profile prof{};
    prof.user_backing_sectors = 128U;
    sim_emmc_device dev(prof);

    emmc_config cfg{};
    cfg.enable_write_cache = true;
    emmc_protocol proto(dev, cfg);
    ASSERT_EQ(proto.init(), core::error::ok);
    EXPECT_TRUE(proto.is_cache_enabled());

    alignas(16) std::array<uint8_t, kSectorSize> flushed_data{};
    alignas(16) std::array<uint8_t, kSectorSize> unflushed_data{};
    alignas(16) std::array<uint8_t, kSectorSize> read_back{};
    fill_pattern(flushed_data, 0xAAU);
    fill_pattern(unflushed_data, 0x55U);

    // Write sector 5 and flush -> must survive power loss
    ASSERT_EQ(proto.write_blocks(5U, 1U, flushed_data), core::error::ok);
    ASSERT_EQ(proto.flush_cache(), core::error::ok);
    EXPECT_EQ(dev.flush_count, 1U);

    // Write sector 6 WITHOUT flush -> readable before power loss, lost after power loss
    ASSERT_EQ(proto.write_blocks(6U, 1U, unflushed_data), core::error::ok);
    ASSERT_EQ(proto.read_blocks(6U, 1U, read_back), core::error::ok);
    EXPECT_EQ(read_back, unflushed_data);

    // Simulate power cut & re-init
    dev.simulate_power_loss();
    ASSERT_EQ(proto.init(), core::error::ok);

    ASSERT_EQ(proto.read_blocks(5U, 1U, read_back), core::error::ok);
    EXPECT_EQ(read_back, flushed_data);

    // Sector 6 should be reverted to erased_mem_cont (0x00)
    ASSERT_EQ(proto.read_blocks(6U, 1U, read_back), core::error::ok);
    EXPECT_TRUE(std::all_of(read_back.begin(), read_back.end(),
                            [](uint8_t b) { return b == 0x00U; }));
}

TEST(MmcProtocolTest, ReliableWriteBypassesVolatileCacheAndChunksToRelWrSecC)
{
    sim_emmc_profile prof{};
    prof.user_backing_sectors = 128U;
    prof.rel_wr_sec_c = 2U; // Force chunking for 5-sector reliable write
    sim_emmc_device dev(prof);

    emmc_config cfg{};
    cfg.enable_write_cache = true;
    emmc_protocol proto(dev, cfg);
    ASSERT_EQ(proto.init(), core::error::ok);
    EXPECT_TRUE(proto.is_cache_enabled());

    alignas(16) std::array<uint8_t, 5U * kSectorSize> rel_data{};
    alignas(16) std::array<uint8_t, 5U * kSectorSize> rd_data{};
    fill_pattern(rel_data, 0xC3U);

    // Reliable write must chunk into 2 + 2 + 1 = 3 CMD23(bit31)+CMD25 sequences
    ASSERT_EQ(proto.write_blocks(10U, 5U, rel_data, /*reliable_write=*/true), core::error::ok);
    EXPECT_EQ(dev.reliable_write_count, 3U);

    // Even WITHOUT flush_cache(), reliable write must survive sudden power loss!
    dev.simulate_power_loss();
    ASSERT_EQ(proto.init(), core::error::ok);
    ASSERT_EQ(proto.read_blocks(10U, 5U, rd_data), core::error::ok);
    EXPECT_EQ(rd_data, rel_data);
}

TEST(MmcProtocolTest, PartitionDiscoverySelectionAndProtectedWriteGuard)
{
    sim_emmc_profile prof{};
    prof.user_backing_sectors = 256U;
    prof.boot_size_mult = 1U; // 128 KiB = 256 sectors
    prof.rpmb_size_mult = 1U; // 128 KiB = 256 sectors
    prof.gp1_mult = 1U;       // 512 KiB = 1024 sectors
    sim_emmc_device dev(prof);

    emmc_protocol proto(dev);
    ASSERT_EQ(proto.init(), core::error::ok);

    EXPECT_TRUE(proto.partition_info(partition_access::user_area).present);
    EXPECT_EQ(proto.partition_info(partition_access::boot1).sector_count, 256ULL);
    EXPECT_EQ(proto.partition_info(partition_access::boot2).sector_count, 256ULL);
    EXPECT_EQ(proto.partition_info(partition_access::rpmb).sector_count, 256ULL);
    EXPECT_EQ(proto.partition_info(partition_access::gp1).sector_count, 1024ULL);
    EXPECT_FALSE(proto.partition_info(partition_access::gp4).present);

    // Selecting absent partition fails
    EXPECT_EQ(proto.select_partition(partition_access::gp4), core::error::not_found);

    alignas(16) std::array<uint8_t, kSectorSize> user_buf{};
    alignas(16) std::array<uint8_t, kSectorSize> boot_buf{};
    alignas(16) std::array<uint8_t, kSectorSize> rd_buf{};
    fill_pattern(user_buf, 0x01U);
    fill_pattern(boot_buf, 0x99U);

    ASSERT_EQ(proto.write_blocks(0U, 1U, user_buf), core::error::ok);

    // Switch to Boot1: writes & erases must be blocked by safety guard by default!
    ASSERT_EQ(proto.select_partition(partition_access::boot1), core::error::ok);
    EXPECT_EQ(proto.active_partition(), partition_access::boot1);
    EXPECT_TRUE(proto.is_read_only());
    EXPECT_EQ(proto.write_blocks(0U, 1U, boot_buf), core::error::permission_denied);
    EXPECT_EQ(proto.erase(0U, 1U, erase_mode::trim), core::error::permission_denied);

    // Explicitly unlock protected partition writes -> write succeeds & is isolated from User area
    proto.set_protected_partition_writes_allowed(true);
    EXPECT_FALSE(proto.is_read_only());
    ASSERT_EQ(proto.write_blocks(0U, 1U, boot_buf), core::error::ok);
    ASSERT_EQ(proto.read_blocks(0U, 1U, rd_buf), core::error::ok);
    EXPECT_EQ(rd_buf, boot_buf);

    // Switch back to User area -> User sector 0 is untouched
    ASSERT_EQ(proto.select_partition(partition_access::user_area), core::error::ok);
    ASSERT_EQ(proto.read_blocks(0U, 1U, rd_buf), core::error::ok);
    EXPECT_EQ(rd_buf, user_buf);

    // Switch to GP1 (unprotected general purpose partition) -> writes allowed even with guard locked
    proto.set_protected_partition_writes_allowed(false);
    ASSERT_EQ(proto.select_partition(partition_access::gp1), core::error::ok);
    ASSERT_EQ(proto.write_blocks(0U, 1U, boot_buf), core::error::ok);
    ASSERT_EQ(proto.read_blocks(0U, 1U, rd_buf), core::error::ok);
    EXPECT_EQ(rd_buf, boot_buf);
}

TEST(MmcProtocolTest, EraseTrimAndDiscardOperations)
{
    sim_emmc_profile prof{};
    prof.user_backing_sectors = 128U;
    prof.erased_mem_cont = 0xFFU;
    sim_emmc_device dev(prof);

    emmc_protocol proto(dev);
    ASSERT_EQ(proto.init(), core::error::ok);

    alignas(16) std::array<uint8_t, 4U * kSectorSize> wr{};
    alignas(16) std::array<uint8_t, 4U * kSectorSize> rd{};
    fill_pattern(wr, 0x42U);

    ASSERT_EQ(proto.write_blocks(16U, 4U, wr), core::error::ok);
    ASSERT_EQ(proto.erase(17U, 2U, erase_mode::trim), core::error::ok);
    EXPECT_EQ(dev.trim_count, 1U);

    ASSERT_EQ(proto.read_blocks(16U, 4U, rd), core::error::ok);
    // Sector 16 and 19 intact; sectors 17 and 18 erased to 0xFF
    EXPECT_EQ(std::memcmp(rd.data(), wr.data(), kSectorSize), 0);
    EXPECT_TRUE(std::all_of(rd.begin() + kSectorSize, rd.begin() + 3 * kSectorSize,
                            [](uint8_t b) { return b == 0xFFU; }));
    EXPECT_EQ(std::memcmp(rd.data() + 3U * kSectorSize, wr.data() + 3U * kSectorSize, kSectorSize),
              0);

    ASSERT_EQ(proto.erase(16U, 1U, erase_mode::discard), core::error::ok);
    EXPECT_EQ(dev.discard_count, 1U);

    ASSERT_EQ(proto.erase(19U, 1U, erase_mode::erase), core::error::ok);
    EXPECT_EQ(dev.erase_count, 1U);
}

TEST(MmcProtocolTest, ErrorInjectionAndCmd12Recovery)
{
    sim_emmc_profile prof{};
    prof.user_backing_sectors = 128U;
    sim_emmc_device dev(prof);

    emmc_protocol proto(dev);
    ASSERT_EQ(proto.init(), core::error::ok);

    alignas(16) std::array<uint8_t, 2U * kSectorSize> wr{};
    alignas(16) std::array<uint8_t, 2U * kSectorSize> rd{};
    fill_pattern(wr, 0x77U);

    // 1. CRC error injection on read
    dev.inject_next_r1_error(r1_status::com_crc_error);
    EXPECT_EQ(proto.read_blocks(0U, 1U, rd), core::error::corrupt_data);

    // 2. ECC failure injection on read
    dev.inject_next_r1_error(r1_status::device_ecc_failed);
    EXPECT_EQ(proto.read_blocks(0U, 1U, rd), core::error::corrupt_data);

    // 3. Timeout injection on command
    dev.inject_next_cmd_error(core::error::timeout);
    EXPECT_EQ(proto.write_blocks(0U, 1U, wr), core::error::timeout);

    // 4. Mid-transfer stuck in RCV state -> protocol must recover via CMD12 to TRAN!
    dev.inject_mid_transfer_stuck(card_state::rcv, core::error::io_error);
    EXPECT_EQ(proto.write_blocks(0U, 1U, wr), core::error::io_error);
    EXPECT_GE(dev.cmd12_count, 1U);
    EXPECT_EQ(dev.current_state(), card_state::tran);

    // Subsequent I/O succeeds cleanly after recovery
    ASSERT_EQ(proto.write_blocks(0U, 2U, wr), core::error::ok);
    ASSERT_EQ(proto.read_blocks(0U, 2U, rd), core::error::ok);
    EXPECT_EQ(wr, rd);

    // 5. Out-of-range & alignment checks
    EXPECT_EQ(proto.read_blocks(128U, 1U, rd), core::error::out_of_range);
    EXPECT_EQ(proto.read_blocks(0U, 1U, std::span<uint8_t>(rd).subspan(1U, kSectorSize)),
              core::error::alignment_error);

    // 6. Device removal
    dev.set_present(false);
    EXPECT_EQ(proto.read_blocks(0U, 1U, rd), core::error::device_removed);
    EXPECT_EQ(proto.write_blocks(0U, 1U, wr), core::error::device_removed);
}

TEST(MmcBlockDeviceTest, BlockDeviceAdapterRoundTripAndCapabilities)
{
    sim_emmc_profile prof{};
    prof.user_backing_sectors = 256U;
    prof.host_caps.dma_alignment_bytes = 8U;
    sim_emmc_device dev(prof);

    emmc_config cfg{};
    cfg.enable_write_cache = true;
    emmc_protocol proto(dev, cfg);
    ASSERT_EQ(proto.init(), core::error::ok);

    emmc_block_device bdev(proto);
    block::block_device& iface = bdev;

    const block::block_device_info info = iface.info();
    EXPECT_EQ(info.sector_count, 256ULL);
    EXPECT_EQ(info.sector_size, 512U);
    EXPECT_EQ(info.dma_alignment_bytes, 8U);
    EXPECT_TRUE(info.has_volatile_write_cache);
    EXPECT_TRUE(info.supports_trim);
    EXPECT_TRUE(info.supports_fua);
    EXPECT_FALSE(info.removable);
    EXPECT_FALSE(info.read_only);
    EXPECT_TRUE(iface.is_present());

    alignas(16) std::array<uint8_t, 4U * kSectorSize> wr{};
    alignas(16) std::array<uint8_t, 4U * kSectorSize> rd{};
    fill_pattern(wr, 0xE1U);

    // Standard block_device round-trip + sync + trim
    ASSERT_EQ(iface.write_sectors(8U, 4U, wr), core::error::ok);
    ASSERT_EQ(iface.sync(), core::error::ok);
    ASSERT_EQ(iface.read_sectors(8U, 4U, rd), core::error::ok);
    EXPECT_EQ(wr, rd);

    ASSERT_EQ(iface.trim(9U, 2U), core::error::ok);
    ASSERT_EQ(iface.read_sectors(8U, 4U, rd), core::error::ok);
    EXPECT_TRUE(std::all_of(rd.begin() + kSectorSize, rd.begin() + 3 * kSectorSize,
                            [](uint8_t b) { return b == 0x00U; }));

    // FUA write via emmc_block_device
    ASSERT_EQ(bdev.write_sectors_fua(32U, 2U, std::span<const uint8_t>(wr).subspan(0U, 2U * kSectorSize)),
              core::error::ok);
    EXPECT_GE(dev.reliable_write_count, 1U);

    // Layer Atlas partition_block_device over emmc_block_device
    block::partition_block_device part_win(iface, 64U, 32U);
    EXPECT_EQ(part_win.info().sector_count, 32ULL);
    ASSERT_EQ(part_win.write_sectors(0U, 2U, std::span<const uint8_t>(wr).subspan(0U, 2U * kSectorSize)),
              core::error::ok);
    ASSERT_EQ(part_win.sync(), core::error::ok);
    ASSERT_EQ(part_win.read_sectors(0U, 2U, std::span<uint8_t>(rd).subspan(0U, 2U * kSectorSize)),
              core::error::ok);
    EXPECT_EQ(std::memcmp(rd.data(), wr.data(), 2U * kSectorSize), 0);
    EXPECT_EQ(part_win.read_sectors(32U, 1U, std::span<uint8_t>(rd).subspan(0U, kSectorSize)),
              core::error::out_of_range);
}

TEST(MmcBlockDeviceTest, ReadOnlyCsdWriteProtectEnforced)
{
    sim_emmc_profile prof{};
    prof.perm_write_protect = true;
    sim_emmc_device dev(prof);

    emmc_protocol proto(dev);
    ASSERT_EQ(proto.init(), core::error::ok);

    emmc_block_device bdev(proto);
    EXPECT_TRUE(bdev.info().read_only);

    alignas(16) std::array<uint8_t, kSectorSize> buf{};
    EXPECT_EQ(bdev.write_sectors(0U, 1U, buf), core::error::read_only);
    EXPECT_EQ(bdev.trim(0U, 1U), core::error::read_only);
}

} // namespace
} // namespace atlas::mmc::test
