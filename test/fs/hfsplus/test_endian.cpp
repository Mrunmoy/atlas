// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/hfsplus/endian.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstring>

// ── file-local ───────────────────────────────────────────────
namespace
{
using elysium::fs::hfsplus::load_be16;
using elysium::fs::hfsplus::load_be32;
using elysium::fs::hfsplus::load_be64;
using elysium::fs::hfsplus::load_le32;
using elysium::fs::hfsplus::load_le64;
using elysium::fs::hfsplus::store_be16;
using elysium::fs::hfsplus::store_be32;
using elysium::fs::hfsplus::store_be64;
} // namespace

// ── cases ────────────────────────────────────────────────────
TEST(hfs_plus_endian, load_be16_golden_bytes)
{
    const std::uint8_t raw[] = {0x48, 0x2B};
    EXPECT_EQ(load_be16(raw), 0x482Bu);
}

TEST(hfs_plus_endian, load_be32_golden_bytes)
{
    const std::uint8_t raw[] = {0x48, 0x46, 0x53, 0x4A};
    EXPECT_EQ(load_be32(raw), 0x4846534Au);
}

TEST(hfs_plus_endian, load_be64_golden_bytes)
{
    const std::uint8_t raw[] = {0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02};
    EXPECT_EQ(load_be64(raw), 0x0000000100000002ull);
}

TEST(hfs_plus_endian, store_be16_round_trip)
{
    std::array<std::uint8_t, 2> buf{};
    store_be16(buf.data(), 0xABCD);
    EXPECT_EQ(load_be16(buf.data()), 0xABCDu);
    EXPECT_EQ(buf[0], 0xAB);
    EXPECT_EQ(buf[1], 0xCD);
}

TEST(hfs_plus_endian, store_be32_round_trip)
{
    std::array<std::uint8_t, 4> buf{};
    store_be32(buf.data(), 0xDEADBEEFu);
    EXPECT_EQ(load_be32(buf.data()), 0xDEADBEEFu);
}

TEST(hfs_plus_endian, store_be64_round_trip)
{
    std::array<std::uint8_t, 8> buf{};
    store_be64(buf.data(), 0x0123456789ABCDEFull);
    EXPECT_EQ(load_be64(buf.data()), 0x0123456789ABCDEFull);
}

TEST(hfs_plus_endian, load_le32_golden_bytes)
{
    // P3-8: load_le32/load_le64 exist specifically to parse Apple's journal
    // header, which is written in the byte order of the machine that
    // created it -- previously had zero coverage in this file.
    const std::uint8_t raw[] = {0x2B, 0x48, 0x00, 0x00};
    EXPECT_EQ(load_le32(raw), 0x0000482Bu);
}

TEST(hfs_plus_endian, load_le64_golden_bytes)
{
    const std::uint8_t raw[] = {0x02, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00};
    EXPECT_EQ(load_le64(raw), 0x0000000100000002ull);
}

TEST(hfs_plus_endian, load_le_vs_load_be_disagree_on_non_palindromic_bytes)
{
    // Confirms load_le32/64 actually read little-endian rather than aliasing
    // the big-endian loaders -- a regression that swapped the shift/OR
    // chain direction, or accidentally called the BE loader, would still
    // pass a same-value round-trip test but fail this cross-check.
    const std::uint8_t raw32[] = {0x01, 0x02, 0x03, 0x04};
    EXPECT_NE(load_le32(raw32), elysium::fs::hfsplus::load_be32(raw32));
    EXPECT_EQ(load_le32(raw32), 0x04030201u);

    const std::uint8_t raw64[] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
    EXPECT_NE(load_le64(raw64), elysium::fs::hfsplus::load_be64(raw64));
    EXPECT_EQ(load_le64(raw64), 0x0807060504030201ull);
}
