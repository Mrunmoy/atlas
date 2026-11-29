// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/hfsplus/block_io.hpp"
#include "fs/hfsplus/on_disk.hpp"
#include "mock_block_device.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstring>

// ── file-local ───────────────────────────────────────────────
namespace
{
// ── fixture ──────────────────────────────────────────────────
class block_io_test : public ::testing::Test
{
protected:
    void SetUp() override
    {
        elysium::test::init_mock_disk(1024);
        m_io.bind(&elysium::test::g_mock_block_dev, elysium::fs::hfsplus::k_default_block_size);
    }

    elysium::fs::hfsplus::block_io m_io;
};
} // namespace

// ── cases ────────────────────────────────────────────────────
TEST_F(block_io_test, bind_requires_device)
{
    elysium::fs::hfsplus::block_io io;
    io.bind(&elysium::test::g_mock_block_dev, elysium::fs::hfsplus::k_default_block_size);
    EXPECT_EQ(io.block_size(), elysium::fs::hfsplus::k_default_block_size);
    EXPECT_EQ(io.sectors_per_block(),
              elysium::fs::hfsplus::k_default_block_size / elysium::fs::k_sector_size);
}

TEST_F(block_io_test, read_write_bytes_across_sector_boundary)
{
    std::array<std::uint8_t, 64> payload{};
    for (std::uint32_t i = 0; i < payload.size(); ++i)
    {
        payload[i] = static_cast<std::uint8_t>(i + 1);
    }

    const std::uint64_t offset = 500;
    ASSERT_EQ(m_io.write_bytes(offset, payload.data(), static_cast<std::uint32_t>(payload.size())),
              elysium::fs::k_fs_ok);

    std::array<std::uint8_t, 64> out{};
    ASSERT_EQ(m_io.read_bytes(offset, out.data(), static_cast<std::uint32_t>(out.size())),
              elysium::fs::k_fs_ok);
    EXPECT_EQ(std::memcmp(out.data(), payload.data(), payload.size()), 0);
}

TEST_F(block_io_test, read_block_write_block_round_trip)
{
    std::array<std::uint8_t, elysium::fs::hfsplus::k_default_block_size> block{};
    for (std::uint32_t i = 0; i < block.size(); ++i)
    {
        block[i] = static_cast<std::uint8_t>(i & 0xFF);
    }

    ASSERT_EQ(m_io.write_block(7, block.data(), static_cast<std::uint32_t>(block.size())),
              elysium::fs::k_fs_ok);

    std::array<std::uint8_t, elysium::fs::hfsplus::k_default_block_size> read_back{};
    ASSERT_EQ(m_io.read_block(7, read_back.data(), static_cast<std::uint32_t>(read_back.size())),
              elysium::fs::k_fs_ok);
    EXPECT_EQ(std::memcmp(read_back.data(), block.data(), block.size()), 0);
}

TEST_F(block_io_test, partial_sector_write_preserves_adjacent_bytes)
{
    const std::uint64_t sector0_off = 0;
    const std::uint64_t sector1_off = elysium::fs::k_sector_size;

    std::array<std::uint8_t, elysium::fs::k_sector_size> sector0{};
    std::array<std::uint8_t, elysium::fs::k_sector_size> sector1{};
    sector0.fill(0x11);
    sector1.fill(0x22);
    ASSERT_EQ(m_io.write_bytes(sector0_off, sector0.data(), elysium::fs::k_sector_size),
              elysium::fs::k_fs_ok);
    ASSERT_EQ(m_io.write_bytes(sector1_off, sector1.data(), elysium::fs::k_sector_size),
              elysium::fs::k_fs_ok);

    const std::array<std::uint8_t, 8> patch = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x00, 0x11};
    ASSERT_EQ(m_io.write_bytes(508, patch.data(), static_cast<std::uint32_t>(patch.size())),
              elysium::fs::k_fs_ok);

    std::array<std::uint8_t, 16> span{};
    ASSERT_EQ(m_io.read_bytes(504, span.data(), static_cast<std::uint32_t>(span.size())),
              elysium::fs::k_fs_ok);
    EXPECT_EQ(span[0], 0x11);
    EXPECT_EQ(span[1], 0x11);
    EXPECT_EQ(span[2], 0x11);
    EXPECT_EQ(span[3], 0x11);
    EXPECT_EQ(span[4], patch[0]);
    EXPECT_EQ(span[12], 0x22);
}

TEST_F(block_io_test, null_buffer_returns_invalid)
{
    EXPECT_EQ(m_io.read_bytes(0, nullptr, 16), elysium::fs::k_fs_err_invalid);
    EXPECT_EQ(m_io.write_bytes(0, nullptr, 16), elysium::fs::k_fs_err_invalid);
}

TEST_F(block_io_test, unbounded_by_default_allows_any_in_range_access)
{
    // set_total_blocks() is never called here (matches the pre-mount bootstrap
    // window, before the volume header's own total_blocks is known) -- I/O
    // within the physical device stays unrestricted.
    std::array<std::uint8_t, 16> buf{};
    EXPECT_EQ(m_io.read_block(127, buf.data(), static_cast<std::uint32_t>(buf.size())),
              elysium::fs::k_fs_ok);
}

TEST_F(block_io_test, rejects_block_at_or_past_total_blocks)
{
    // 128 blocks of k_default_block_size fit in the 1024-sector mock disk.
    m_io.set_total_blocks(10);

    std::array<std::uint8_t, 16> buf{};
    EXPECT_EQ(m_io.read_block(9, buf.data(), static_cast<std::uint32_t>(buf.size())),
              elysium::fs::k_fs_ok);
    EXPECT_EQ(m_io.write_block(9, buf.data(), static_cast<std::uint32_t>(buf.size())),
              elysium::fs::k_fs_ok);

    // Block 10 is the first block past the volume's declared 10-block extent
    // -- exactly what a corrupted extent/journal entry could point at.
    EXPECT_EQ(m_io.read_block(10, buf.data(), static_cast<std::uint32_t>(buf.size())),
              elysium::fs::k_fs_err_corrupt);
    EXPECT_EQ(m_io.write_block(10, buf.data(), static_cast<std::uint32_t>(buf.size())),
              elysium::fs::k_fs_err_corrupt);

    // A wildly out-of-range ABN (the shape a corrupted 32-bit on-disk field
    // actually takes) must not overflow into an in-range check either.
    EXPECT_EQ(m_io.read_block(0xFFFFFFF0u, buf.data(), static_cast<std::uint32_t>(buf.size())),
              elysium::fs::k_fs_err_corrupt);
    EXPECT_EQ(m_io.write_block(0xFFFFFFF0u, buf.data(), static_cast<std::uint32_t>(buf.size())),
              elysium::fs::k_fs_err_corrupt);
}

TEST_F(block_io_test, rejects_byte_range_straddling_total_blocks_boundary)
{
    m_io.set_total_blocks(10);
    const std::uint64_t volume_bytes =
        static_cast<std::uint64_t>(10) * elysium::fs::hfsplus::k_default_block_size;

    std::array<std::uint8_t, 32> buf{};
    // Starts just inside the volume but the requested length runs past its end
    // -- the shape Journal's block_list_header replay produces for a
    // corrupted/oversized entry.
    EXPECT_EQ(
        m_io.read_bytes(volume_bytes - 16, buf.data(), static_cast<std::uint32_t>(buf.size())),
        elysium::fs::k_fs_err_corrupt);
    EXPECT_EQ(
        m_io.write_bytes(volume_bytes - 16, buf.data(), static_cast<std::uint32_t>(buf.size())),
        elysium::fs::k_fs_err_corrupt);

    // Fully in range must still succeed.
    EXPECT_EQ(
        m_io.read_bytes(volume_bytes - 32, buf.data(), static_cast<std::uint32_t>(buf.size())),
        elysium::fs::k_fs_ok);
}

TEST_F(block_io_test, rebind_resets_total_blocks_bound)
{
    m_io.set_total_blocks(1);
    std::array<std::uint8_t, 16> buf{};
    ASSERT_EQ(m_io.read_block(5, buf.data(), static_cast<std::uint32_t>(buf.size())),
              elysium::fs::k_fs_err_corrupt);

    // A fresh bind() (the pre-mount bootstrap pattern) must not leave a stale
    // bound from a previous mount/format in place.
    m_io.bind(&elysium::test::g_mock_block_dev, elysium::fs::hfsplus::k_default_block_size);
    EXPECT_EQ(m_io.read_block(5, buf.data(), static_cast<std::uint32_t>(buf.size())),
              elysium::fs::k_fs_ok);
}
