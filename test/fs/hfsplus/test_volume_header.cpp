// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/hfsplus/on_disk.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstring>

// ── file-local ───────────────────────────────────────────────
namespace
{
using elysium::fs::hfsplus::decode_volume_header;
using elysium::fs::hfsplus::encode_volume_header;
using elysium::fs::hfsplus::fork_data;
using elysium::fs::hfsplus::k_default_block_size;
using elysium::fs::hfsplus::k_sig_hfs_plus;
using elysium::fs::hfsplus::k_version_hfs_plus;
using elysium::fs::hfsplus::k_volume_header_size;
using elysium::fs::hfsplus::volume_header;
} // namespace

// ── cases ────────────────────────────────────────────────────
TEST(hfs_plus_volume_header, encode_decode_round_trip)
{
    volume_header in{};
    in.signature = k_sig_hfs_plus;
    in.version = k_version_hfs_plus;
    in.block_size = k_default_block_size;
    in.total_blocks = 128;
    in.free_blocks = 100;
    in.next_catalog_id = 16;
    in.file_count = 3;
    in.folder_count = 2;
    in.allocation_file.extents[0].start_block = 1;
    in.allocation_file.extents[0].block_count = 1;
    in.allocation_file.logical_size = 128;
    in.catalog_file.extents[0].start_block = 5;
    in.catalog_file.extents[0].block_count = 6;
    in.catalog_file.total_blocks = 6;

    std::array<std::uint8_t, k_volume_header_size> raw{};
    encode_volume_header(raw.data(), in);

    EXPECT_EQ(raw[0], 0x48);
    EXPECT_EQ(raw[1], 0x2B);
    EXPECT_EQ(raw[2], 0x00);
    EXPECT_EQ(raw[3], static_cast<std::uint8_t>(k_version_hfs_plus));

    volume_header out{};
    ASSERT_TRUE(decode_volume_header(raw.data(), out));
    EXPECT_EQ(out.signature, in.signature);
    EXPECT_EQ(out.version, in.version);
    EXPECT_EQ(out.block_size, in.block_size);
    EXPECT_EQ(out.total_blocks, in.total_blocks);
    EXPECT_EQ(out.free_blocks, in.free_blocks);
    EXPECT_EQ(out.next_catalog_id, in.next_catalog_id);
    EXPECT_EQ(out.file_count, in.file_count);
    EXPECT_EQ(out.folder_count, in.folder_count);
    EXPECT_EQ(out.allocation_file.extents[0].start_block, 1u);
    EXPECT_EQ(out.catalog_file.extents[0].block_count, 6u);
}

TEST(hfs_plus_volume_header, decode_rejects_bad_signature)
{
    std::array<std::uint8_t, k_volume_header_size> raw{};
    raw[0] = 0x00;
    raw[1] = 0x00;
    raw[40] = 0x00;
    raw[41] = 0x00;
    raw[42] = 0x10;
    raw[43] = 0x00;
    raw[44] = 0x00;
    raw[45] = 0x00;
    raw[46] = 0x00;
    raw[47] = 0x80;

    volume_header vh{};
    EXPECT_FALSE(decode_volume_header(raw.data(), vh));
}

TEST(hfs_plus_volume_header, decode_rejects_non_power_of_two_or_too_small_block_size)
{
    // P3-9: only the signature-rejection branch was previously tested; the
    // block_size half of decode_volume_header's return-value contract
    // (power-of-two AND >= 512) had no negative test at all.
    std::array<std::uint8_t, k_volume_header_size> raw{};

    volume_header too_small{};
    too_small.signature = k_sig_hfs_plus;
    too_small.version = k_version_hfs_plus;
    too_small.block_size = 256; // < 512
    encode_volume_header(raw.data(), too_small);
    volume_header out{};
    EXPECT_FALSE(decode_volume_header(raw.data(), out));

    volume_header not_pow2{};
    not_pow2.signature = k_sig_hfs_plus;
    not_pow2.version = k_version_hfs_plus;
    not_pow2.block_size = 4097; // not a power of two
    encode_volume_header(raw.data(), not_pow2);
    EXPECT_FALSE(decode_volume_header(raw.data(), out));
}

TEST(hfs_plus_volume_header, decode_rejects_block_size_above_maximum)
{
    // P2-7: decode_volume_header only checked the power-of-two/>=512 half of
    // the contract, not the upper bound (k_max_allocation_block_size) the same
    // header format declares -- a corrupted/crafted block_size of e.g.
    // 0x80000000 (still a valid power of two, still >= 512) previously
    // passed this foundational decode routine as "structurally valid".
    std::array<std::uint8_t, k_volume_header_size> raw{};
    volume_header huge{};
    huge.signature = k_sig_hfs_plus;
    huge.version = k_version_hfs_plus;
    huge.block_size = 0x80000000u;
    encode_volume_header(raw.data(), huge);

    volume_header out{};
    EXPECT_FALSE(decode_volume_header(raw.data(), out));
}

TEST(hfs_plus_volume_header, fork_data_layout_golden_bytes)
{
    fork_data fork{};
    fork.logical_size = 0x1000;
    fork.clump_size = k_default_block_size;
    fork.total_blocks = 1;
    fork.extents[0].start_block = 42;
    fork.extents[0].block_count = 1;

    std::array<std::uint8_t, k_volume_header_size> raw{};
    volume_header vh{};
    vh.signature = k_sig_hfs_plus;
    vh.version = k_version_hfs_plus;
    vh.block_size = k_default_block_size;
    vh.total_blocks = 128;
    vh.allocation_file = fork;
    encode_volume_header(raw.data(), vh);

    // fork_data starts at offset 112 in volume header.
    EXPECT_EQ(raw[112], 0x00);
    EXPECT_EQ(raw[113], 0x00);
    EXPECT_EQ(raw[114], 0x00);
    EXPECT_EQ(raw[115], 0x00);
    EXPECT_EQ(raw[116], 0x00);
    EXPECT_EQ(raw[117], 0x00);
    EXPECT_EQ(raw[118], 0x10);
    EXPECT_EQ(raw[119], 0x00);
    EXPECT_EQ(raw[128], 0x00);
    EXPECT_EQ(raw[129], 0x00);
    EXPECT_EQ(raw[130], 0x00);
    EXPECT_EQ(raw[131], 0x2A);
    EXPECT_EQ(raw[132], 0x00);
    EXPECT_EQ(raw[133], 0x00);
    EXPECT_EQ(raw[134], 0x00);
    EXPECT_EQ(raw[135], 0x01);
}
