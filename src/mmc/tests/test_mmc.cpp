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

// ── Independent JEDEC JESD84-B51 / Linux mmc.h Conformance Suite ─────────────

TEST(JedecConformanceTest, LinuxMmcHeaderAndJesd84B51ConstantParity)
{
    // Command indices (Linux include/linux/mmc/mmc.h)
    EXPECT_EQ(static_cast<uint8_t>(command_index::go_idle_state), 0U);
    EXPECT_EQ(static_cast<uint8_t>(command_index::send_op_cond), 1U);
    EXPECT_EQ(static_cast<uint8_t>(command_index::all_send_cid), 2U);
    EXPECT_EQ(static_cast<uint8_t>(command_index::set_relative_addr), 3U);
    EXPECT_EQ(static_cast<uint8_t>(command_index::switch_cmd), 6U);
    EXPECT_EQ(static_cast<uint8_t>(command_index::select_card), 7U);
    EXPECT_EQ(static_cast<uint8_t>(command_index::send_ext_csd), 8U);
    EXPECT_EQ(static_cast<uint8_t>(command_index::send_csd), 9U);
    EXPECT_EQ(static_cast<uint8_t>(command_index::send_cid), 10U);
    EXPECT_EQ(static_cast<uint8_t>(command_index::stop_transmission), 12U);
    EXPECT_EQ(static_cast<uint8_t>(command_index::send_status), 13U);
    EXPECT_EQ(static_cast<uint8_t>(command_index::set_blocklen), 16U);
    EXPECT_EQ(static_cast<uint8_t>(command_index::read_single_block), 17U);
    EXPECT_EQ(static_cast<uint8_t>(command_index::read_multiple_block), 18U);
    EXPECT_EQ(static_cast<uint8_t>(command_index::send_tuning_block), 21U);
    EXPECT_EQ(static_cast<uint8_t>(command_index::set_block_count), 23U);
    EXPECT_EQ(static_cast<uint8_t>(command_index::write_block), 24U);
    EXPECT_EQ(static_cast<uint8_t>(command_index::write_multiple_block), 25U);
    EXPECT_EQ(static_cast<uint8_t>(command_index::erase_group_start), 35U);
    EXPECT_EQ(static_cast<uint8_t>(command_index::erase_group_end), 36U);
    EXPECT_EQ(static_cast<uint8_t>(command_index::erase), 38U);

    // OCR register bits (JESD84-B51 §7.1)
    EXPECT_EQ(ocr_bits::busy_ready, 0x80000000U);
    EXPECT_EQ(ocr_bits::access_mode_mask, 0x60000000U);
    EXPECT_EQ(ocr_bits::access_mode_byte, 0x00000000U);
    EXPECT_EQ(ocr_bits::access_mode_sector, 0x40000000U);
    EXPECT_EQ(ocr_bits::voltage_2v7_3v6, 0x00FF8000U);
    EXPECT_EQ(ocr_bits::voltage_1v7_1v95, 0x00000080U);
    EXPECT_EQ(ocr_bits::default_host_ocr, 0x40FF8080U);

    // EXT_CSD byte offsets (JESD84-B51 §7.4 & Linux include/linux/mmc/mmc.h)
    EXPECT_EQ(ext_csd_offset::flush_cache, 32U);
    EXPECT_EQ(ext_csd_offset::cache_ctrl, 33U);
    EXPECT_EQ(ext_csd_offset::power_off_notification, 34U);
    EXPECT_EQ(ext_csd_offset::gp_size_mult_1, 143U);
    EXPECT_EQ(ext_csd_offset::gp_size_mult_2, 146U);
    EXPECT_EQ(ext_csd_offset::gp_size_mult_3, 149U);
    EXPECT_EQ(ext_csd_offset::gp_size_mult_4, 152U);
    EXPECT_EQ(ext_csd_offset::partitioning_support, 160U);
    EXPECT_EQ(ext_csd_offset::rpmb_size_mult, 168U);
    EXPECT_EQ(ext_csd_offset::user_wp, 171U);
    EXPECT_EQ(ext_csd_offset::boot_wp, 173U);
    EXPECT_EQ(ext_csd_offset::erase_group_def, 175U);
    EXPECT_EQ(ext_csd_offset::boot_bus_conditions, 177U);
    EXPECT_EQ(ext_csd_offset::partition_config, 179U);
    EXPECT_EQ(ext_csd_offset::erased_mem_cont, 181U);
    EXPECT_EQ(ext_csd_offset::bus_width, 183U);
    EXPECT_EQ(ext_csd_offset::strobe_support, 184U);
    EXPECT_EQ(ext_csd_offset::hs_timing, 185U);
    EXPECT_EQ(ext_csd_offset::ext_csd_rev, 192U);
    EXPECT_EQ(ext_csd_offset::csd_structure, 194U);
    EXPECT_EQ(ext_csd_offset::device_type, 196U);
    EXPECT_EQ(ext_csd_offset::sec_count, 212U);
    EXPECT_EQ(ext_csd_offset::hc_wp_grp_size, 221U);
    EXPECT_EQ(ext_csd_offset::rel_wr_sec_c, 222U);
    EXPECT_EQ(ext_csd_offset::hc_erase_grp_size, 224U);
    EXPECT_EQ(ext_csd_offset::boot_size_mult, 226U);
    EXPECT_EQ(ext_csd_offset::sec_feature_support, 231U);
    EXPECT_EQ(ext_csd_offset::generic_cmd6_time, 248U);
    EXPECT_EQ(ext_csd_offset::cache_size, 249U);
    EXPECT_EQ(ext_csd_offset::pre_eol_info, 267U);
    EXPECT_EQ(ext_csd_offset::device_life_time_est_typ_a, 268U);
    EXPECT_EQ(ext_csd_offset::device_life_time_est_typ_b, 269U);
    EXPECT_EQ(ext_csd_offset::s_cmd_set, 504U);

    // CMD6 SWITCH argument bit packing: [25:24]=Access, [23:16]=Index, [15:8]=Value, [2:0]=CmdSet
    EXPECT_EQ(make_switch_arg(switch_access::write_byte, ext_csd_offset::hs_timing, 3U, 0U),
              0x03B90300U);
    EXPECT_EQ(make_switch_arg(switch_access::write_byte, ext_csd_offset::bus_width, 6U, 0U),
              0x03B70600U);
    EXPECT_EQ(make_switch_arg(switch_access::set_bits, ext_csd_offset::cache_ctrl, 1U, 0U),
              0x01210100U);
    EXPECT_EQ(make_switch_arg(switch_access::clear_bits, ext_csd_offset::partition_config, 7U, 0U),
              0x02B30700U);
    EXPECT_EQ(make_switch_arg(switch_access::command_set, 0U, 0U, 1U), 0x00000001U);

    // R1 status bit positions (Linux R1_* defines)
    EXPECT_EQ(r1_status::address_out_of_range, 1U << 31U);
    EXPECT_EQ(r1_status::address_misalign, 1U << 30U);
    EXPECT_EQ(r1_status::block_len_error, 1U << 29U);
    EXPECT_EQ(r1_status::erase_seq_error, 1U << 28U);
    EXPECT_EQ(r1_status::erase_param, 1U << 27U);
    EXPECT_EQ(r1_status::wp_violation, 1U << 26U);
    EXPECT_EQ(r1_status::device_is_locked, 1U << 25U);
    EXPECT_EQ(r1_status::lock_unlock_failed, 1U << 24U);
    EXPECT_EQ(r1_status::com_crc_error, 1U << 23U);
    EXPECT_EQ(r1_status::illegal_command, 1U << 22U);
    EXPECT_EQ(r1_status::device_ecc_failed, 1U << 21U);
    EXPECT_EQ(r1_status::cc_error, 1U << 20U);
    EXPECT_EQ(r1_status::generic_error, 1U << 19U);
    EXPECT_EQ(r1_status::cid_csd_overwrite, 1U << 16U);
    EXPECT_EQ(r1_status::wp_erase_skip, 1U << 15U);
    EXPECT_EQ(r1_status::erase_reset, 1U << 13U);
    EXPECT_EQ(r1_status::current_state_mask, 0x00001E00U);
    EXPECT_EQ(r1_status::ready_for_data, 1U << 8U);
    EXPECT_EQ(r1_status::switch_error, 1U << 7U);
    EXPECT_EQ(r1_status::exception_event, 1U << 6U);
    EXPECT_EQ(r1_status::app_cmd, 1U << 5U);

    // Non-error status bits must NOT trigger has_error()
    EXPECT_FALSE(r1_status::has_error(r1_status::device_is_locked | r1_status::ready_for_data |
                                      r1_status::exception_event | r1_status::app_cmd |
                                      r1_status::encode_state(card_state::tran)));

    // CMD38 erase arguments (Linux MMC_*_ARG)
    EXPECT_EQ(static_cast<uint32_t>(erase_mode::erase), 0x00000000U);
    EXPECT_EQ(static_cast<uint32_t>(erase_mode::trim), 0x00000001U);
    EXPECT_EQ(static_cast<uint32_t>(erase_mode::discard), 0x00000003U);
    EXPECT_EQ(static_cast<uint32_t>(erase_mode::secure_erase), 0x80000000U);
    EXPECT_EQ(static_cast<uint32_t>(erase_mode::secure_trim_step1), 0x80000001U);
    EXPECT_EQ(static_cast<uint32_t>(erase_mode::secure_trim_step2), 0x80008000U);
}

TEST(JedecConformanceTest, GoldenBinaryDescriptorsSamsungAndMicron32GiB)
{
    // 1. Golden binary image matching Samsung KLMBG2JETD-B041 (32 GiB eMMC 5.1, HS400)
    // CID: MID=0x15 (Samsung), CBX=0x01 (BGA), OID=0x00, PNM="BJTD4R", PRV=0x00,
    //      PSN=0x12345678, MDT=0x78 (July, year_code=8)
    const std::array<uint32_t, 4U> samsung_cid = {
        0x15010042U, // MID=0x15, CBX=1, OID=0x00, 'B'
        0x4A544434U, // "JTD4"
        0x52001234U, // 'R', PRV=0x00, PSN[31:16]=0x1234
        0x56787801U, // PSN[15:0]=0x5678, MDT=0x78, CRC+stop
    };
    // Production eMMC 5.1 CSD: CSD_STRUCTURE=3 (EXT_CSD), SPEC_VERS=4 (v4.x/5.x),
    // TAAC=0x27, NSAC=0x01, TRAN_SPEED=0x32 (26MHz), CCC=0x0F5, READ_BL_LEN=9 (512B),
    // C_SIZE=0xFFF (>2GiB), C_SIZE_MULT=7, ERASE_GRP_SIZE=31, ERASE_GRP_MULT=31, WP_GRP_SIZE=31
    const std::array<uint32_t, 4U> samsung_csd = {
        0xD0270132U,
        0x0F5903FFU,
        0xFFFFFFFFU,
        0x8A404001U,
    };
    std::array<uint8_t, kExtCsdSize> samsung_ext_csd{};
    samsung_ext_csd[160] = 0x07U; // PARTITIONING_SUPPORT (EN | ENH_ATTR | EXT_ATTR)
    samsung_ext_csd[168] = 0x20U; // RPMB_SIZE_MULT = 32 -> 4 MiB
    samsung_ext_csd[179] = 0x00U; // PARTITION_CONFIG (User Area active)
    samsung_ext_csd[181] = 0x00U; // ERASED_MEM_CONT = 0x00
    samsung_ext_csd[184] = 0x01U; // STROBE_SUPPORT = 1 (HS400ES capable)
    samsung_ext_csd[192] = 0x08U; // EXT_CSD_REV = 8 (eMMC 5.1)
    samsung_ext_csd[194] = 0x02U; // CSD_STRUCTURE = 2 (v1.2)
    samsung_ext_csd[196] = 0x57U; // DEVICE_TYPE = HS26|HS52|DDR52_1.8V|HS200_1.8V|HS400_1.8V
    // SEC_COUNT = 0x03A3E000 (61,071,360 sectors = 31,268,536,320 bytes)
    samsung_ext_csd[212] = 0x00U;
    samsung_ext_csd[213] = 0xE0U;
    samsung_ext_csd[214] = 0xA3U;
    samsung_ext_csd[215] = 0x03U;
    samsung_ext_csd[221] = 0x08U; // HC_WP_GRP_SIZE = 8 (4 MiB)
    samsung_ext_csd[222] = 0x01U; // REL_WR_SEC_C = 1
    samsung_ext_csd[224] = 0x01U; // HC_ERASE_GRP_SIZE = 1 (512 KiB)
    samsung_ext_csd[226] = 0x20U; // BOOT_SIZE_MULT = 32 -> 4 MiB
    samsung_ext_csd[231] = 0x55U; // SEC_FEATURE_SUPPORT (SEC_ER|SEC_BD_BLK|SEC_GB_CL|SEC_SAN)
    samsung_ext_csd[248] = 0x19U; // GENERIC_CMD6_TIME = 250 ms
    // CACHE_SIZE = 65536 KiB (64 MiB) = 0x00010000 LE
    samsung_ext_csd[249] = 0x00U;
    samsung_ext_csd[250] = 0x00U;
    samsung_ext_csd[251] = 0x01U;
    samsung_ext_csd[252] = 0x00U;
    samsung_ext_csd[267] = 0x01U; // PRE_EOL_INFO = Normal
    samsung_ext_csd[268] = 0x01U; // DEVICE_LIFE_TIME_EST_TYP_A = 0-10%
    samsung_ext_csd[269] = 0x01U; // DEVICE_LIFE_TIME_EST_TYP_B = 0-10%

    {
        sim_emmc_profile prof{};
        sim_emmc_device dev(prof);
        dev.load_golden_descriptors(samsung_cid, samsung_csd, samsung_ext_csd);

        emmc_config cfg{};
        cfg.preferred_bus_width = bus_width::bits_8_ddr;
        cfg.preferred_timing = timing_mode::hs400;
        emmc_protocol proto(dev, cfg);

        ASSERT_EQ(proto.init(), core::error::ok);
        EXPECT_EQ(proto.cid().manufacturer_id, 0x15U);
        EXPECT_EQ(proto.cid().cbx, 1U);
        EXPECT_EQ(std::string_view(proto.cid().product_name.data()), "BJTD4R");
        EXPECT_EQ(proto.cid().serial_number, 0x12345678U);
        EXPECT_EQ(proto.cid().mfg_month, 7U);

        EXPECT_EQ(proto.csd().csd_structure, 3U);
        EXPECT_EQ(proto.csd().spec_vers, 4U);
        EXPECT_EQ(proto.csd().read_bl_len, 9U);
        EXPECT_EQ(proto.csd().c_size, 0x0FFFU);
        EXPECT_FALSE(proto.csd().perm_write_protect);
        EXPECT_FALSE(proto.csd().tmp_write_protect);

        EXPECT_EQ(proto.ext_csd().ext_csd_rev, 8U);
        EXPECT_EQ(proto.ext_csd().sec_count, 61071360U);
        EXPECT_EQ(proto.active_sector_count(), 61071360ULL);
        EXPECT_EQ(proto.active_capacity_bytes(), 61071360ULL * 512ULL);
        EXPECT_EQ(proto.ext_csd().boot_size_bytes, 4ULL * 1024ULL * 1024ULL);
        EXPECT_EQ(proto.ext_csd().rpmb_size_bytes, 4ULL * 1024ULL * 1024ULL);
        EXPECT_EQ(proto.ext_csd().hc_erase_grp_size_bytes, 512ULL * 1024ULL);
        EXPECT_EQ(proto.ext_csd().hc_wp_grp_size_bytes, 4ULL * 1024ULL * 1024ULL);
        EXPECT_EQ(proto.ext_csd().cache_size_kib, 65536U);
        EXPECT_EQ(proto.ext_csd().generic_cmd6_time_ms, 250U);
        EXPECT_TRUE(proto.ext_csd().supports_trim());
        EXPECT_TRUE(proto.ext_csd().supports_discard());
        EXPECT_TRUE(proto.ext_csd().supports_hs400());
        EXPECT_EQ(proto.active_timing_mode(), timing_mode::hs400);
        EXPECT_EQ(proto.active_bus_width(), bus_width::bits_8_ddr);
    }

    // 2. Golden binary image matching Micron MTFC32GAZAQHD-IT (32 GiB eMMC 5.0, EXT_CSD_REV=7)
    // CID: MID=0x13 (Micron), CBX=0x01 (BGA), OID=0x4E, PNM="Q2J55L", PRV=0x10,
    //      PSN=0xCAFEBABE, MDT=0xA5 (Oct, year_code=5)
    const std::array<uint32_t, 4U> micron_cid = {
        0x13014E51U, // MID=0x13, CBX=1, OID=0x4E, 'Q'
        0x324A3535U, // "2J55"
        0x4C10CAFEU, // 'L', PRV=0x10, PSN[31:16]=0xCAFE
        0xBABEA501U, // PSN[15:0]=0xBABE, MDT=0xA5, CRC+stop
    };
    std::array<uint8_t, kExtCsdSize> micron_ext_csd = samsung_ext_csd;
    micron_ext_csd[192] = 0x07U; // EXT_CSD_REV = 7 (eMMC 5.0)
    // SEC_COUNT = 0x039F8000 (60,784,640 sectors)
    micron_ext_csd[212] = 0x00U;
    micron_ext_csd[213] = 0x80U;
    micron_ext_csd[214] = 0x9FU;
    micron_ext_csd[215] = 0x03U;
    // GP1_SIZE_MULT = 4 (4 * 4 MiB HC_WP_GRP_SIZE = 16 MiB)
    micron_ext_csd[143] = 0x04U;
    micron_ext_csd[144] = 0x00U;
    micron_ext_csd[145] = 0x00U;
    // CACHE_SIZE = 1024 KiB = 0x00000400 LE
    micron_ext_csd[249] = 0x00U;
    micron_ext_csd[250] = 0x04U;
    micron_ext_csd[251] = 0x00U;
    micron_ext_csd[252] = 0x00U;

    {
        sim_emmc_profile prof{};
        sim_emmc_device dev(prof);
        dev.load_golden_descriptors(micron_cid, samsung_csd, micron_ext_csd);

        emmc_protocol proto(dev);
        ASSERT_EQ(proto.init(), core::error::ok);
        EXPECT_EQ(proto.cid().manufacturer_id, 0x13U);
        EXPECT_EQ(proto.cid().oem_id, 0x4EU);
        EXPECT_EQ(std::string_view(proto.cid().product_name.data()), "Q2J55L");
        EXPECT_EQ(proto.cid().product_revision, 0x10U);
        EXPECT_EQ(proto.cid().serial_number, 0xCAFEBABEU);
        EXPECT_EQ(proto.ext_csd().ext_csd_rev, 7U);
        EXPECT_EQ(proto.active_sector_count(), 60784640ULL);
        EXPECT_EQ(proto.ext_csd().cache_size_kib, 1024U);
        EXPECT_EQ(proto.partition_info(partition_access::gp1).size_bytes,
                  16ULL * 1024ULL * 1024ULL);
        EXPECT_TRUE(proto.ext_csd().supports_discard()); // rev 7 >= 6
    }
}

TEST(JedecConformanceTest, OcrByteModeVsSectorModeWireAddressNegotiation)
{
    // A. Legacy byte-addressed device (<= 2 GiB, OCR bit 30 = 0)
    {
        sim_emmc_profile prof{};
        prof.sector_addressed = false;
        prof.user_backing_sectors = 256U;
        sim_emmc_device dev(prof);

        emmc_config cfg{};
        cfg.preferred_timing = timing_mode::legacy;
        cfg.preferred_bus_width = bus_width::bits_4_sdr;
        emmc_protocol proto(dev, cfg);

        ASSERT_EQ(proto.init(), core::error::ok);
        EXPECT_FALSE(proto.is_sector_addressed());
        EXPECT_EQ(proto.ocr() & ocr_bits::access_mode_mask, ocr_bits::access_mode_byte);

        // Host must have advertised default_host_ocr (with bit 30 set) in CMD1
        bool saw_cmd1_host_ocr = false;
        bool saw_cmd16_512 = false;
        for (const auto& rec : dev.cmd_records)
        {
            if (rec.index == command_index::send_op_cond)
            {
                EXPECT_EQ(rec.argument, ocr_bits::default_host_ocr);
                saw_cmd1_host_ocr = true;
            }
            if (rec.index == command_index::set_blocklen)
            {
                EXPECT_EQ(rec.argument, kSectorSize);
                saw_cmd16_512 = true;
            }
        }
        EXPECT_TRUE(saw_cmd1_host_ocr);
        EXPECT_TRUE(saw_cmd16_512);

        // Verify wire arguments for read, write, and erase are BYTE addresses (lba * 512)
        dev.cmd_records.clear();
        alignas(16) std::array<uint8_t, 2U * kSectorSize> buf{};
        fill_pattern(buf, 0x5AU);
        ASSERT_EQ(proto.write_blocks(7U, 1U, std::span<const uint8_t>(buf).subspan(0U, kSectorSize)),
                  core::error::ok);
        ASSERT_EQ(proto.read_blocks(7U, 1U, std::span<uint8_t>(buf).subspan(0U, kSectorSize)),
                  core::error::ok);
        ASSERT_EQ(proto.erase(12U, 3U, erase_mode::trim), core::error::ok);

        bool checked_wr = false;
        bool checked_rd = false;
        bool checked_er_start = false;
        bool checked_er_end = false;
        for (const auto& rec : dev.cmd_records)
        {
            if (rec.index == command_index::write_block)
            {
                EXPECT_EQ(rec.argument, 7U * kSectorSize);
                checked_wr = true;
            }
            else if (rec.index == command_index::read_single_block)
            {
                EXPECT_EQ(rec.argument, 7U * kSectorSize);
                checked_rd = true;
            }
            else if (rec.index == command_index::erase_group_start)
            {
                EXPECT_EQ(rec.argument, 12U * kSectorSize);
                checked_er_start = true;
            }
            else if (rec.index == command_index::erase_group_end)
            {
                EXPECT_EQ(rec.argument, 14U * kSectorSize);
                checked_er_end = true;
            }
        }
        EXPECT_TRUE(checked_wr);
        EXPECT_TRUE(checked_rd);
        EXPECT_TRUE(checked_er_start);
        EXPECT_TRUE(checked_er_end);
    }

    // B. High-capacity sector-addressed device (> 2 GiB, OCR bit 30 = 1)
    {
        sim_emmc_profile prof{};
        prof.sector_addressed = true;
        prof.user_backing_sectors = 256U;
        sim_emmc_device dev(prof);

        emmc_protocol proto(dev);
        ASSERT_EQ(proto.init(), core::error::ok);
        EXPECT_TRUE(proto.is_sector_addressed());
        EXPECT_EQ(proto.ocr() & ocr_bits::access_mode_mask, ocr_bits::access_mode_sector);

        // CMD16 must NOT be issued for sector-addressed devices
        for (const auto& rec : dev.cmd_records)
        {
            EXPECT_NE(rec.index, command_index::set_blocklen);
        }

        // Verify wire arguments for read, write, and erase are SECTOR addresses (lba)
        dev.cmd_records.clear();
        alignas(16) std::array<uint8_t, kSectorSize> buf{};
        fill_pattern(buf, 0xA5U);
        ASSERT_EQ(proto.write_blocks(19U, 1U, buf), core::error::ok);
        ASSERT_EQ(proto.read_blocks(19U, 1U, buf), core::error::ok);
        ASSERT_EQ(proto.erase(20U, 4U, erase_mode::trim), core::error::ok);

        bool checked_wr = false;
        bool checked_rd = false;
        bool checked_er_start = false;
        bool checked_er_end = false;
        for (const auto& rec : dev.cmd_records)
        {
            if (rec.index == command_index::write_block)
            {
                EXPECT_EQ(rec.argument, 19U);
                checked_wr = true;
            }
            else if (rec.index == command_index::read_single_block)
            {
                EXPECT_EQ(rec.argument, 19U);
                checked_rd = true;
            }
            else if (rec.index == command_index::erase_group_start)
            {
                EXPECT_EQ(rec.argument, 20U);
                checked_er_start = true;
            }
            else if (rec.index == command_index::erase_group_end)
            {
                EXPECT_EQ(rec.argument, 23U);
                checked_er_end = true;
            }
        }
        EXPECT_TRUE(checked_wr);
        EXPECT_TRUE(checked_rd);
        EXPECT_TRUE(checked_er_start);
        EXPECT_TRUE(checked_er_end);
    }
}

TEST(JedecConformanceTest, Hs400SwitchSequenceOrderingAndCapabilityFallbacks)
{
    // 1. Verify exact JESD84-B51 §6.6.2.3 HS400 switch sequence ordering:
    //    Voltage(1.8V) -> CMD6(BUS_WIDTH=8b SDR) -> host width -> CMD6(HS_TIMING=HS200) ->
    //    host timing -> clock(200MHz) -> tuning(HS200) -> CMD6(HS_TIMING=HS) -> clock(52MHz) ->
    //    host timing(HS) -> CMD6(BUS_WIDTH=8b DDR) -> host width(8b DDR) ->
    //    CMD6(HS_TIMING=HS400) -> host timing(HS400) -> clock(200MHz).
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

        // Locate the start of HS400 negotiation (first set_voltage to v1_8)
        auto it = std::find_if(dev.bus_events.begin(), dev.bus_events.end(),
                               [](const bus_event& ev) {
                                   return ev.kind == bus_event_kind::set_voltage &&
                                          ev.param1 == static_cast<uint32_t>(signal_voltage::v1_8);
                               });
        ASSERT_NE(it, dev.bus_events.end());
        const std::size_t base = static_cast<std::size_t>(it - dev.bus_events.begin());
        ASSERT_GE(dev.bus_events.size() - base, 15U);

        const auto expect_ev = [&](std::size_t offset, bus_event_kind kind, uint32_t p1,
                                   uint32_t p2 = 0U) {
            EXPECT_EQ(dev.bus_events[base + offset].kind, kind) << "offset=" << offset;
            EXPECT_EQ(dev.bus_events[base + offset].param1, p1) << "offset=" << offset;
            EXPECT_EQ(dev.bus_events[base + offset].param2, p2) << "offset=" << offset;
        };

        expect_ev(0U, bus_event_kind::set_voltage, static_cast<uint32_t>(signal_voltage::v1_8));
        expect_ev(1U, bus_event_kind::cmd6_switch, ext_csd_offset::bus_width,
                  static_cast<uint32_t>(bus_width::bits_8_sdr));
        expect_ev(2U, bus_event_kind::set_width, static_cast<uint32_t>(bus_width::bits_8_sdr));
        expect_ev(3U, bus_event_kind::cmd6_switch, ext_csd_offset::hs_timing,
                  static_cast<uint32_t>(timing_mode::hs200));
        expect_ev(4U, bus_event_kind::set_timing, static_cast<uint32_t>(timing_mode::hs200));
        expect_ev(5U, bus_event_kind::set_clock, kHs200ClockMaxHz);
        expect_ev(6U, bus_event_kind::execute_tuning, static_cast<uint32_t>(timing_mode::hs200));
        expect_ev(7U, bus_event_kind::cmd6_switch, ext_csd_offset::hs_timing,
                  static_cast<uint32_t>(timing_mode::high_speed));
        expect_ev(8U, bus_event_kind::set_clock, kHighSpeedClockMaxHz);
        expect_ev(9U, bus_event_kind::set_timing, static_cast<uint32_t>(timing_mode::high_speed));
        expect_ev(10U, bus_event_kind::cmd6_switch, ext_csd_offset::bus_width,
                  static_cast<uint32_t>(bus_width::bits_8_ddr));
        expect_ev(11U, bus_event_kind::set_width, static_cast<uint32_t>(bus_width::bits_8_ddr));
        expect_ev(12U, bus_event_kind::cmd6_switch, ext_csd_offset::hs_timing,
                  static_cast<uint32_t>(timing_mode::hs400));
        expect_ev(13U, bus_event_kind::set_timing, static_cast<uint32_t>(timing_mode::hs400));
        expect_ev(14U, bus_event_kind::set_clock, kHs400ClockMaxHz);
    }

    // 2. 1.2V HS400 negotiation when host & device use 1.2V I/O signaling
    {
        sim_emmc_profile prof{};
        prof.device_type = device_type_bits::hs_26mhz | device_type_bits::hs_52mhz |
                           device_type_bits::hs_ddr_52mhz_1v2 | device_type_bits::hs200_200mhz_1v2 |
                           device_type_bits::hs400_200mhz_1v2;
        prof.host_caps.supports_1v8 = false;
        prof.host_caps.supports_1v2 = true;
        sim_emmc_device dev(prof);

        emmc_config cfg{};
        cfg.preferred_bus_width = bus_width::bits_8_ddr;
        cfg.preferred_timing = timing_mode::hs400;
        emmc_protocol proto(dev, cfg);

        ASSERT_EQ(proto.init(), core::error::ok);
        EXPECT_EQ(proto.active_timing_mode(), timing_mode::hs400);
        EXPECT_EQ(proto.active_voltage(), signal_voltage::v1_2);
    }

    // 3. Fallback: host lacks HS400 -> HS200 8-bit SDR
    {
        sim_emmc_profile prof{};
        prof.host_caps.supports_hs400 = false;
        sim_emmc_device dev(prof);

        emmc_config cfg{};
        cfg.preferred_bus_width = bus_width::bits_8_ddr;
        cfg.preferred_timing = timing_mode::hs400;
        emmc_protocol proto(dev, cfg);

        ASSERT_EQ(proto.init(), core::error::ok);
        EXPECT_EQ(proto.active_timing_mode(), timing_mode::hs200);
        EXPECT_EQ(proto.active_bus_width(), bus_width::bits_8_sdr);
    }

    // 4. Fallback: host lacks HS400, HS200, and DDR -> HS 52 MHz 8-bit SDR
    {
        sim_emmc_profile prof{};
        prof.host_caps.supports_hs400 = false;
        prof.host_caps.supports_hs200 = false;
        prof.host_caps.supports_ddr = false;
        sim_emmc_device dev(prof);

        emmc_config cfg{};
        cfg.preferred_bus_width = bus_width::bits_8_ddr;
        cfg.preferred_timing = timing_mode::hs400;
        emmc_protocol proto(dev, cfg);

        ASSERT_EQ(proto.init(), core::error::ok);
        EXPECT_EQ(proto.active_timing_mode(), timing_mode::high_speed);
        EXPECT_EQ(proto.active_bus_width(), bus_width::bits_8_sdr);
        EXPECT_EQ(dev.current_clock_hz, kHighSpeedClockMaxHz);
    }

    // 5. Fallback: host lacks 8-bit, DDR, HS200, HS400 -> HS 52 MHz 4-bit SDR
    {
        sim_emmc_profile prof{};
        prof.host_caps.supports_hs400 = false;
        prof.host_caps.supports_hs200 = false;
        prof.host_caps.supports_ddr = false;
        prof.host_caps.supports_8bit = false;
        sim_emmc_device dev(prof);

        emmc_config cfg{};
        cfg.preferred_bus_width = bus_width::bits_8_ddr;
        cfg.preferred_timing = timing_mode::hs400;
        emmc_protocol proto(dev, cfg);

        ASSERT_EQ(proto.init(), core::error::ok);
        EXPECT_EQ(proto.active_timing_mode(), timing_mode::high_speed);
        EXPECT_EQ(proto.active_bus_width(), bus_width::bits_4_sdr);
    }

    // 6. Fallback: device only advertises 26 MHz -> Legacy 26 MHz
    {
        sim_emmc_profile prof{};
        prof.device_type = device_type_bits::hs_26mhz;
        sim_emmc_device dev(prof);

        emmc_config cfg{};
        cfg.preferred_bus_width = bus_width::bits_8_ddr;
        cfg.preferred_timing = timing_mode::hs400;
        emmc_protocol proto(dev, cfg);

        ASSERT_EQ(proto.init(), core::error::ok);
        EXPECT_EQ(proto.active_timing_mode(), timing_mode::legacy);
        EXPECT_EQ(proto.active_bus_width(), bus_width::bits_8_sdr);
        EXPECT_EQ(dev.current_clock_hz, kLegacyClockMaxHz);
    }
}

TEST(JedecConformanceTest, MalformedExtCsdAndCrcInitFailure)
{
    // 1. CRC error on CMD8 SEND_EXT_CSD aborts init cleanly
    {
        sim_emmc_profile prof{};
        sim_emmc_device dev(prof);
        dev.inject_targeted_r1_error(command_index::send_ext_csd, r1_status::com_crc_error);

        emmc_protocol proto(dev);
        EXPECT_EQ(proto.init(), core::error::corrupt_data);
        EXPECT_FALSE(proto.is_initialized());
    }

    // 2. All-zero malformed EXT_CSD + zero-capacity CSD -> 0 sectors, safe rejection of I/O & features
    {
        sim_emmc_profile prof{};
        sim_emmc_device dev(prof);
        const std::array<uint32_t, 4U> zero_cid = {0U, 0U, 0U, 0U};
        // READ_BL_LEN = 12 (invalid > 11) forces legacy_capacity_bytes = 0
        const std::array<uint32_t, 4U> bad_csd = {0xD0000000U, 0x000C0000U, 0U, 0x00000001U};
        const std::array<uint8_t, kExtCsdSize> zero_ext_csd{};
        dev.load_golden_descriptors(zero_cid, bad_csd, zero_ext_csd);

        emmc_config cfg{};
        cfg.preferred_timing = timing_mode::legacy;
        cfg.preferred_bus_width = bus_width::bits_1;
        emmc_protocol proto(dev, cfg);

        ASSERT_EQ(proto.init(), core::error::ok);
        EXPECT_EQ(proto.active_sector_count(), 0ULL);
        EXPECT_EQ(proto.active_capacity_bytes(), 0ULL);
        EXPECT_FALSE(proto.ext_csd().supports_cache());
        EXPECT_FALSE(proto.ext_csd().supports_trim());
        EXPECT_FALSE(proto.ext_csd().supports_discard());

        alignas(16) std::array<uint8_t, kSectorSize> buf{};
        EXPECT_EQ(proto.read_blocks(0U, 1U, buf), core::error::out_of_range);
        EXPECT_EQ(proto.write_blocks(0U, 1U, buf), core::error::out_of_range);
        EXPECT_EQ(proto.set_cache_enabled(true), core::error::unsupported);
        EXPECT_EQ(proto.erase(0U, 1U, erase_mode::trim), core::error::unsupported);
    }
}

TEST(JedecConformanceTest, Cmd13SwitchErrorAndR1FaultRecovery)
{
    sim_emmc_profile prof{};
    prof.user_backing_sectors = 128U;
    sim_emmc_device dev(prof);

    emmc_protocol proto(dev);
    ASSERT_EQ(proto.init(), core::error::ok);

    alignas(16) std::array<uint8_t, kSectorSize> wr{};
    alignas(16) std::array<uint8_t, kSectorSize> rd{};
    fill_pattern(wr, 0xB4U);

    // 1. CMD13 SWITCH_ERROR from invalid EXT_CSD register switch -> recover_from_error() returns to TRAN
    EXPECT_EQ(proto.switch_ext_csd(0xFFU, 0x01U), core::error::unsupported);
    ASSERT_EQ(proto.recover_from_error(), core::error::ok);
    EXPECT_EQ(dev.current_state(), card_state::tran);

    // 2. Injected CMD13 SWITCH_ERROR during valid CMD6 switch -> recover_from_error() returns to TRAN
    dev.inject_targeted_r1_error(command_index::send_status, r1_status::switch_error);
    EXPECT_EQ(proto.switch_ext_csd(ext_csd_offset::cache_ctrl, 0x01U), core::error::unsupported);
    ASSERT_EQ(proto.recover_from_error(), core::error::ok);
    EXPECT_EQ(dev.current_state(), card_state::tran);

    // 3. R1 OUT_OF_RANGE on read -> maps to out_of_range & recovers cleanly
    dev.inject_next_r1_error(r1_status::address_out_of_range);
    EXPECT_EQ(proto.read_blocks(4U, 1U, rd), core::error::out_of_range);
    EXPECT_EQ(dev.current_state(), card_state::tran);

    // 4. R1 ADDRESS_MISALIGN on write -> maps to alignment_error & recovers cleanly
    dev.inject_next_r1_error(r1_status::address_misalign);
    EXPECT_EQ(proto.write_blocks(4U, 1U, wr), core::error::alignment_error);
    EXPECT_EQ(dev.current_state(), card_state::tran);

    // 5. R1 WP_VIOLATION on write (e.g. hardware WP group) -> maps to read_only & recovers cleanly
    dev.inject_next_r1_error(r1_status::wp_violation);
    EXPECT_EQ(proto.write_blocks(4U, 1U, wr), core::error::read_only);
    EXPECT_EQ(dev.current_state(), card_state::tran);

    // 6. R1 COM_CRC_ERROR on write -> maps to corrupt_data & recovers cleanly
    dev.inject_next_r1_error(r1_status::com_crc_error);
    EXPECT_EQ(proto.write_blocks(4U, 1U, wr), core::error::corrupt_data);
    EXPECT_EQ(dev.current_state(), card_state::tran);

    // 7. Mid-transfer stuck in DATA state on read -> CMD12 recovery to TRAN
    const uint32_t cmd12_before = dev.cmd12_count;
    dev.inject_mid_transfer_stuck(card_state::data, core::error::io_error);
    EXPECT_EQ(proto.read_blocks(4U, 1U, rd), core::error::io_error);
    EXPECT_EQ(dev.cmd12_count, cmd12_before + 1U);
    EXPECT_EQ(dev.current_state(), card_state::tran);

    // 8. Verify full read/write round-trip still succeeds after all fault recoveries
    ASSERT_EQ(proto.write_blocks(4U, 1U, wr), core::error::ok);
    ASSERT_EQ(proto.read_blocks(4U, 1U, rd), core::error::ok);
    EXPECT_EQ(wr, rd);
}

} // namespace
} // namespace atlas::mmc::test
