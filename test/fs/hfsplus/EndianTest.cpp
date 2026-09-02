#include "fs/hfsplus/Endian.h"

#include <gtest/gtest.h>

#include <array>
#include <cstring>

namespace
{
    using fs::hfsplus::loadBe16;
    using fs::hfsplus::loadBe32;
    using fs::hfsplus::loadBe64;
    using fs::hfsplus::storeBe16;
    using fs::hfsplus::storeBe32;
    using fs::hfsplus::storeBe64;
}  // namespace

TEST(HfsPlusEndian, LoadBe16GoldenBytes)
{
    const std::uint8_t raw[] = {0x48, 0x2B};
    EXPECT_EQ(loadBe16(raw), 0x482Bu);
}

TEST(HfsPlusEndian, LoadBe32GoldenBytes)
{
    const std::uint8_t raw[] = {0x48, 0x46, 0x53, 0x4A};
    EXPECT_EQ(loadBe32(raw), 0x4846534Au);
}

TEST(HfsPlusEndian, LoadBe64GoldenBytes)
{
    const std::uint8_t raw[] = {0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02};
    EXPECT_EQ(loadBe64(raw), 0x0000000100000002ull);
}

TEST(HfsPlusEndian, StoreBe16RoundTrip)
{
    std::array<std::uint8_t, 2> buf{};
    storeBe16(buf.data(), 0xABCD);
    EXPECT_EQ(loadBe16(buf.data()), 0xABCDu);
    EXPECT_EQ(buf[0], 0xAB);
    EXPECT_EQ(buf[1], 0xCD);
}

TEST(HfsPlusEndian, StoreBe32RoundTrip)
{
    std::array<std::uint8_t, 4> buf{};
    storeBe32(buf.data(), 0xDEADBEEFu);
    EXPECT_EQ(loadBe32(buf.data()), 0xDEADBEEFu);
}

TEST(HfsPlusEndian, StoreBe64RoundTrip)
{
    std::array<std::uint8_t, 8> buf{};
    storeBe64(buf.data(), 0x0123456789ABCDEFull);
    EXPECT_EQ(loadBe64(buf.data()), 0x0123456789ABCDEFull);
}
