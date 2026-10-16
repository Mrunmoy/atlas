#include "fs/hfsplus/OnDisk.h"

#include <gtest/gtest.h>

#include <array>
#include <cstring>

namespace
{
    using fs::hfsplus::decodeVolumeHeader;
    using fs::hfsplus::encodeVolumeHeader;
    using fs::hfsplus::ForkData;
    using fs::hfsplus::kDefaultBlockSize;
    using fs::hfsplus::kSigHfsPlus;
    using fs::hfsplus::kVersionHfsPlus;
    using fs::hfsplus::kVolumeHeaderSize;
    using fs::hfsplus::VolumeHeader;
}  // namespace

TEST(HfsPlusVolumeHeader, EncodeDecodeRoundTrip)
{
    VolumeHeader in{};
    in.signature = kSigHfsPlus;
    in.version = kVersionHfsPlus;
    in.blockSize = kDefaultBlockSize;
    in.totalBlocks = 128;
    in.freeBlocks = 100;
    in.nextCatalogId = 16;
    in.fileCount = 3;
    in.folderCount = 2;
    in.allocationFile.extents[0].startBlock = 1;
    in.allocationFile.extents[0].blockCount = 1;
    in.allocationFile.logicalSize = 128;
    in.catalogFile.extents[0].startBlock = 5;
    in.catalogFile.extents[0].blockCount = 6;
    in.catalogFile.totalBlocks = 6;

    std::array<std::uint8_t, kVolumeHeaderSize> raw{};
    encodeVolumeHeader(raw.data(), in);

    EXPECT_EQ(raw[0], 0x48);
    EXPECT_EQ(raw[1], 0x2B);
    EXPECT_EQ(raw[2], 0x00);
    EXPECT_EQ(raw[3], static_cast<std::uint8_t>(kVersionHfsPlus));

    VolumeHeader out{};
    ASSERT_TRUE(decodeVolumeHeader(raw.data(), out));
    EXPECT_EQ(out.signature, in.signature);
    EXPECT_EQ(out.version, in.version);
    EXPECT_EQ(out.blockSize, in.blockSize);
    EXPECT_EQ(out.totalBlocks, in.totalBlocks);
    EXPECT_EQ(out.freeBlocks, in.freeBlocks);
    EXPECT_EQ(out.nextCatalogId, in.nextCatalogId);
    EXPECT_EQ(out.fileCount, in.fileCount);
    EXPECT_EQ(out.folderCount, in.folderCount);
    EXPECT_EQ(out.allocationFile.extents[0].startBlock, 1u);
    EXPECT_EQ(out.catalogFile.extents[0].blockCount, 6u);
}

TEST(HfsPlusVolumeHeader, DecodeRejectsBadSignature)
{
    std::array<std::uint8_t, kVolumeHeaderSize> raw{};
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

    VolumeHeader vh{};
    EXPECT_FALSE(decodeVolumeHeader(raw.data(), vh));
}

TEST(HfsPlusVolumeHeader, DecodeRejectsNonPowerOfTwoOrTooSmallBlockSize)
{
    // P3-9: only the signature-rejection branch was previously tested; the
    // blockSize half of decodeVolumeHeader's return-value contract
    // (power-of-two AND >= 512) had no negative test at all.
    std::array<std::uint8_t, kVolumeHeaderSize> raw{};

    VolumeHeader tooSmall{};
    tooSmall.signature = kSigHfsPlus;
    tooSmall.version = kVersionHfsPlus;
    tooSmall.blockSize = 256;  // < 512
    encodeVolumeHeader(raw.data(), tooSmall);
    VolumeHeader out{};
    EXPECT_FALSE(decodeVolumeHeader(raw.data(), out));

    VolumeHeader notPow2{};
    notPow2.signature = kSigHfsPlus;
    notPow2.version = kVersionHfsPlus;
    notPow2.blockSize = 4097;  // not a power of two
    encodeVolumeHeader(raw.data(), notPow2);
    EXPECT_FALSE(decodeVolumeHeader(raw.data(), out));
}

TEST(HfsPlusVolumeHeader, DecodeRejectsBlockSizeAboveMaximum)
{
    // P2-7: decodeVolumeHeader only checked the power-of-two/>=512 half of
    // the contract, not the upper bound (kMaxAllocationBlockSize) the same
    // header format declares -- a corrupted/crafted blockSize of e.g.
    // 0x80000000 (still a valid power of two, still >= 512) previously
    // passed this foundational decode routine as "structurally valid".
    std::array<std::uint8_t, kVolumeHeaderSize> raw{};
    VolumeHeader huge{};
    huge.signature = kSigHfsPlus;
    huge.version = kVersionHfsPlus;
    huge.blockSize = 0x80000000u;
    encodeVolumeHeader(raw.data(), huge);

    VolumeHeader out{};
    EXPECT_FALSE(decodeVolumeHeader(raw.data(), out));
}

TEST(HfsPlusVolumeHeader, ForkDataLayoutGoldenBytes)
{
    ForkData fork{};
    fork.logicalSize = 0x1000;
    fork.clumpSize = kDefaultBlockSize;
    fork.totalBlocks = 1;
    fork.extents[0].startBlock = 42;
    fork.extents[0].blockCount = 1;

    std::array<std::uint8_t, kVolumeHeaderSize> raw{};
    VolumeHeader vh{};
    vh.signature = kSigHfsPlus;
    vh.version = kVersionHfsPlus;
    vh.blockSize = kDefaultBlockSize;
    vh.totalBlocks = 128;
    vh.allocationFile = fork;
    encodeVolumeHeader(raw.data(), vh);

    // ForkData starts at offset 112 in volume header.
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
