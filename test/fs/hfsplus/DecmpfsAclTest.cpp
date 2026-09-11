#include "MockBlockDevice.h"
#include "fs/hfsplus/Decmpfs.h"
#include "fs/hfsplus/HfsPlusVolume.h"

#include <gtest/gtest.h>

#include <array>
#include <cstring>

namespace
{
    void storeLe32(std::uint8_t *p, std::uint32_t v)
    {
        p[0] = static_cast<std::uint8_t>(v);
        p[1] = static_cast<std::uint8_t>(v >> 8);
        p[2] = static_cast<std::uint8_t>(v >> 16);
        p[3] = static_cast<std::uint8_t>(v >> 24);
    }

    void storeBe32(std::uint8_t *p, std::uint32_t v)
    {
        p[0] = static_cast<std::uint8_t>(v >> 24);
        p[1] = static_cast<std::uint8_t>(v >> 16);
        p[2] = static_cast<std::uint8_t>(v >> 8);
        p[3] = static_cast<std::uint8_t>(v);
    }

    // A minimal, hand-built (not really zlib-compressed) type-4 resource
    // buffer using the "stored" marker (0xFF + raw bytes) for its one block,
    // so decodeZlibResource's bounds checks can be exercised precisely
    // without needing a real zlib bitstream. Valid as constructed; each test
    // below corrupts exactly one field.
    std::array<std::uint8_t, 40> makeValidZlibResourceBuf()
    {
        std::array<std::uint8_t, 40> rsrc{};
        storeBe32(rsrc.data() + 0, 12);                // headerSize (big-endian)
        storeLe32(rsrc.data() + 16, 1);                // numBlocks (table = 16)
        storeLe32(rsrc.data() + 20, 12);               // entry0.off (relative to table)
        storeLe32(rsrc.data() + 24, 5);                // entry0.sz (1 marker + 4 payload)
        rsrc[28] = fs::hfsplus::kDecmpfsStoredMarker;  // block at table(16)+off(12) = 28
        rsrc[29] = 'A';
        rsrc[30] = 'B';
        rsrc[31] = 'C';
        rsrc[32] = 'D';
        return rsrc;
    }

    class DecmpfsAclTest : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            test::initMockDisk(2048);
            ASSERT_EQ(m_vol.bind(&test::g_mockBlockDev), fs::kFsOk);
            ASSERT_EQ(m_vol.format(), fs::kFsOk);
            ASSERT_EQ(m_vol.mount(), fs::kFsOk);
        }

        void TearDown() override
        {
            if (m_vol.isMounted())
            {
                (void)m_vol.unmount();
            }
        }

        fs::hfsplus::HfsPlusVolume m_vol;
    };
}  // namespace

TEST(DecmpfsUnit, EncodeDecodeType1)
{
    const char payload[] = "hello-decmpfs";
    std::array<std::uint8_t, 64> attr{};
    std::uint32_t attrLen = 0;
    ASSERT_EQ(fs::hfsplus::encodeDecmpfsType1(
                  reinterpret_cast<const std::uint8_t *>(payload),
                  static_cast<std::uint32_t>(sizeof(payload) - 1), attr.data(),
                  static_cast<std::uint32_t>(attr.size()), attrLen),
              fs::kFsOk);

    std::array<std::uint8_t, 64> out{};
    const std::int32_t n = fs::hfsplus::decompressDecmpfsInline(
        attr.data(), attrLen, out.data(), static_cast<std::uint32_t>(out.size()));
    ASSERT_EQ(n, static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(std::memcmp(out.data(), payload, sizeof(payload) - 1), 0);
}

TEST(DecmpfsUnit, Type1NearEightKiBCacheCap)
{
    constexpr std::uint32_t kLen = 6000;
    std::array<std::uint8_t, kLen> payload{};
    for (std::uint32_t i = 0; i < kLen; ++i)
    {
        payload[i] = static_cast<std::uint8_t>((i * 17u) & 0xffu);
    }
    std::array<std::uint8_t, kLen + 32> attr{};
    std::uint32_t attrLen = 0;
    ASSERT_EQ(fs::hfsplus::encodeDecmpfsType1(payload.data(), kLen, attr.data(),
                                              static_cast<std::uint32_t>(attr.size()), attrLen),
              fs::kFsOk);
    std::array<std::uint8_t, fs::hfsplus::kDecmpfsMaxUncompressed> out{};
    const std::int32_t n = fs::hfsplus::decompressDecmpfsInline(
        attr.data(), attrLen, out.data(), static_cast<std::uint32_t>(out.size()));
    ASSERT_EQ(n, static_cast<std::int32_t>(kLen));
    EXPECT_EQ(std::memcmp(out.data(), payload.data(), kLen), 0);
}

TEST(DecmpfsUnit, EncodeDecodeType3StoredMarker)
{
    const char payload[] = "stored-not-zlib";
    std::array<std::uint8_t, 64> attr{};
    std::uint32_t attrLen = 0;
    ASSERT_EQ(fs::hfsplus::encodeDecmpfsType3Stored(
                  reinterpret_cast<const std::uint8_t *>(payload),
                  static_cast<std::uint32_t>(sizeof(payload) - 1), attr.data(),
                  static_cast<std::uint32_t>(attr.size()), attrLen),
              fs::kFsOk);

    std::array<std::uint8_t, 64> out{};
    const std::int32_t n = fs::hfsplus::decompressDecmpfsInline(
        attr.data(), attrLen, out.data(), static_cast<std::uint32_t>(out.size()));
    ASSERT_EQ(n, static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(std::memcmp(out.data(), payload, sizeof(payload) - 1), 0);
}

TEST(DecmpfsUnit, EncodeDecodeType3Zlib)
{
    const char payload[] = "hello-zlib-decmpfs";
    const std::uint8_t zbytes[] = {120, 218, 203, 72,  205, 201, 201, 215, 173, 202, 201,
                                   76,  210, 77,  73,  77,  206, 45,  72,  43,  6,   0,
                                   66,  34,  7,   2};
    std::array<std::uint8_t, 64> attr{};
    attr[0] = 'f';
    attr[1] = 'p';
    attr[2] = 'm';
    attr[3] = 'c';
    attr[4] = 3;
    attr[8] = static_cast<std::uint8_t>(sizeof(payload) - 1);
    std::memcpy(attr.data() + 16, zbytes, sizeof(zbytes));
    const std::uint32_t attrLen = 16u + static_cast<std::uint32_t>(sizeof(zbytes));

    std::array<std::uint8_t, 64> out{};
    const std::int32_t n = fs::hfsplus::decompressDecmpfsInline(
        attr.data(), attrLen, out.data(), static_cast<std::uint32_t>(out.size()));
    ASSERT_EQ(n, static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(std::memcmp(out.data(), payload, sizeof(payload) - 1), 0);
}

TEST(DecmpfsUnit, CorruptZlibType3Rejected)
{
    std::uint8_t attr[24] = {};
    attr[0] = 'f';
    attr[1] = 'p';
    attr[2] = 'm';
    attr[3] = 'c';
    attr[4] = 3;
    attr[8] = 4;
    attr[16] = 0x78;
    attr[17] = 0x9c;
    std::array<std::uint8_t, 16> out{};
    EXPECT_EQ(fs::hfsplus::decompressDecmpfsInline(attr, 24, out.data(),
                                                   static_cast<std::uint32_t>(out.size())),
              fs::kFsErrCorrupt);
}

TEST(DecmpfsUnit, EncodeDecodeType7Lzvn)
{
    const char payload[] = "hello-lzvn-decmpfs";
    const std::uint8_t lzvn[] = {224, 2,   104, 101, 108, 108, 111, 45, 108, 122, 118, 110,
                                 45,  100, 101, 99,  109, 112, 102, 115, 6,   0,   0,   0,
                                 0,   0,   0,   0};
    std::array<std::uint8_t, 64> attr{};
    attr[0] = 'f';
    attr[1] = 'p';
    attr[2] = 'm';
    attr[3] = 'c';
    attr[4] = 7;
    attr[8] = static_cast<std::uint8_t>(sizeof(payload) - 1);
    std::memcpy(attr.data() + 16, lzvn, sizeof(lzvn));
    const std::uint32_t attrLen = 16u + static_cast<std::uint32_t>(sizeof(lzvn));

    std::array<std::uint8_t, 64> out{};
    const std::int32_t n = fs::hfsplus::decompressDecmpfsInline(
        attr.data(), attrLen, out.data(), static_cast<std::uint32_t>(out.size()));
    ASSERT_EQ(n, static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(std::memcmp(out.data(), payload, sizeof(payload) - 1), 0);
}

TEST(DecmpfsUnit, EncodeDecodeType7LzvnStoredMarker)
{
    const char payload[] = "lzvn-stored";
    std::array<std::uint8_t, 64> attr{};
    attr[0] = 'f';
    attr[1] = 'p';
    attr[2] = 'm';
    attr[3] = 'c';
    attr[4] = 7;
    attr[8] = static_cast<std::uint8_t>(sizeof(payload) - 1);
    attr[16] = fs::hfsplus::kDecmpfsLzvnStoredMarker;
    std::memcpy(attr.data() + 17, payload, sizeof(payload) - 1);
    const std::uint32_t attrLen = 17u + static_cast<std::uint32_t>(sizeof(payload) - 1);

    std::array<std::uint8_t, 64> out{};
    const std::int32_t n = fs::hfsplus::decompressDecmpfsInline(
        attr.data(), attrLen, out.data(), static_cast<std::uint32_t>(out.size()));
    ASSERT_EQ(n, static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(std::memcmp(out.data(), payload, sizeof(payload) - 1), 0);
}

TEST(DecmpfsUnit, EncodeDecodeType11Lzfse)
{
    const char payload[] = "hello-lzvn-decmpfs";
    const std::uint8_t lzfse[] = {98,  118, 120, 45,  18,  0,   0,   0,   104, 101,
                                  108, 108, 111, 45,  108, 122, 118, 110, 45,  100,
                                  101, 99,  109, 112, 102, 115, 98,  118, 120, 36};
    std::array<std::uint8_t, 64> attr{};
    attr[0] = 'f';
    attr[1] = 'p';
    attr[2] = 'm';
    attr[3] = 'c';
    attr[4] = 11;
    attr[8] = static_cast<std::uint8_t>(sizeof(payload) - 1);
    std::memcpy(attr.data() + 16, lzfse, sizeof(lzfse));
    const std::uint32_t attrLen = 16u + static_cast<std::uint32_t>(sizeof(lzfse));

    std::array<std::uint8_t, 64> out{};
    const std::int32_t n = fs::hfsplus::decompressDecmpfsInline(
        attr.data(), attrLen, out.data(), static_cast<std::uint32_t>(out.size()));
    ASSERT_EQ(n, static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(std::memcmp(out.data(), payload, sizeof(payload) - 1), 0);
}

TEST(DecmpfsUnit, DecodeType4ZlibResource)
{
    const char payload[] = "hello-zlib-rsrc-type4";
    const std::uint8_t rsrc[] = {
        0,   0,   1,   0,   0,   0,   1,   45,  0,   0,   0,   45,  0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   41,  1,   0,   0,   0,   12,  0,   0,   0,   29,  0,
        0,   0,   120, 218, 203, 72,  205, 201, 201, 215, 173, 202, 201, 76,  210, 45,  42,  46,
        74,  214, 45,  169, 44,  72,  53,  1,   0,   89,  126, 7,   253};

    std::array<std::uint8_t, 64> out{};
    const std::int32_t n = fs::hfsplus::decompressDecmpfsResource(
        fs::hfsplus::kDecmpfsTypeZlibResource, sizeof(payload) - 1, rsrc,
        static_cast<std::uint32_t>(sizeof(rsrc)), out.data(),
        static_cast<std::uint32_t>(out.size()));
    ASSERT_EQ(n, static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(std::memcmp(out.data(), payload, sizeof(payload) - 1), 0);
}

TEST(DecmpfsUnit, DecodeType8LzvnResource)
{
    const char payload[] = "hello-lzvn-decmpfs";
    const std::uint8_t rsrc[] = {8,   0,   0,   0,   36,  0,   0,   0,   224, 2,   104, 101,
                                 108, 108, 111, 45,  108, 122, 118, 110, 45,  100, 101, 99,
                                 109, 112, 102, 115, 6,   0,   0,   0,   0,   0,   0,   0};
    std::array<std::uint8_t, 64> out{};
    const std::int32_t n = fs::hfsplus::decompressDecmpfsResource(
        fs::hfsplus::kDecmpfsTypeLzvnResource, sizeof(payload) - 1, rsrc,
        static_cast<std::uint32_t>(sizeof(rsrc)), out.data(),
        static_cast<std::uint32_t>(out.size()));
    ASSERT_EQ(n, static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(std::memcmp(out.data(), payload, sizeof(payload) - 1), 0);
}

TEST(DecmpfsUnit, DecodeType12LzfseResource)
{
    const char payload[] = "hello-lzvn-decmpfs";
    const std::uint8_t rsrc[] = {8,   0,  0,   0,   38,  0,   0,   0,   98,  118, 120, 45,  18,
                                 0,   0,  0,   104, 101, 108, 108, 111, 45,  108, 122, 118, 110,
                                 45,  100, 101, 99,  109, 112, 102, 115, 98,  118, 120, 36};
    std::array<std::uint8_t, 64> out{};
    const std::int32_t n = fs::hfsplus::decompressDecmpfsResource(
        fs::hfsplus::kDecmpfsTypeLzfseResource, sizeof(payload) - 1, rsrc,
        static_cast<std::uint32_t>(sizeof(rsrc)), out.data(),
        static_cast<std::uint32_t>(out.size()));
    ASSERT_EQ(n, static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(std::memcmp(out.data(), payload, sizeof(payload) - 1), 0);
}

TEST(DecmpfsUnit, DecodeZlibResourceRoundTripsHandBuiltStoredBuffer)
{
    // Sanity check for makeValidZlibResourceBuf() itself before the
    // corrupted variants below trust it as a known-good baseline.
    auto rsrc = makeValidZlibResourceBuf();
    std::array<std::uint8_t, 8> out{};
    const std::int32_t n =
        fs::hfsplus::decompressDecmpfsResource(fs::hfsplus::kDecmpfsTypeZlibResource, 4,
                                               rsrc.data(), static_cast<std::uint32_t>(rsrc.size()),
                                               out.data(), static_cast<std::uint32_t>(out.size()));
    ASSERT_EQ(n, 4);
    EXPECT_EQ(std::memcmp(out.data(), "ABCD", 4), 0);
}

TEST(DecmpfsUnit, DecodeZlibResourceRejectsOversizedHeaderSize)
{
    // P3-2: headerSize declared larger than the buffer itself.
    auto rsrc = makeValidZlibResourceBuf();
    storeBe32(rsrc.data() + 0, 999);
    std::array<std::uint8_t, 8> out{};
    EXPECT_LT(
        fs::hfsplus::decompressDecmpfsResource(fs::hfsplus::kDecmpfsTypeZlibResource, 4,
                                               rsrc.data(), static_cast<std::uint32_t>(rsrc.size()),
                                               out.data(), static_cast<std::uint32_t>(out.size())),
        0);
}

TEST(DecmpfsUnit, DecodeZlibResourceRejectsNumBlocksAboveMaximum)
{
    // P3-2: numBlocks > 256 (the codec's own cap).
    auto rsrc = makeValidZlibResourceBuf();
    storeLe32(rsrc.data() + 16, 300);
    std::array<std::uint8_t, 8> out{};
    EXPECT_LT(
        fs::hfsplus::decompressDecmpfsResource(fs::hfsplus::kDecmpfsTypeZlibResource, 4,
                                               rsrc.data(), static_cast<std::uint32_t>(rsrc.size()),
                                               out.data(), static_cast<std::uint32_t>(out.size())),
        0);
}

TEST(DecmpfsUnit, DecodeZlibResourceRejectsBlockTableEntryOffsetPastEnd)
{
    // P3-2: a block table entry whose off walks past rsrcLen.
    auto rsrc = makeValidZlibResourceBuf();
    storeLe32(rsrc.data() + 20, 999);
    std::array<std::uint8_t, 8> out{};
    EXPECT_LT(
        fs::hfsplus::decompressDecmpfsResource(fs::hfsplus::kDecmpfsTypeZlibResource, 4,
                                               rsrc.data(), static_cast<std::uint32_t>(rsrc.size()),
                                               out.data(), static_cast<std::uint32_t>(out.size())),
        0);
}

TEST(DecmpfsUnit, DecodeZlibResourceRejectsBlockTableEntrySizePastEnd)
{
    // P3-2: a block table entry whose sz walks past rsrcLen.
    auto rsrc = makeValidZlibResourceBuf();
    storeLe32(rsrc.data() + 24, 999);
    std::array<std::uint8_t, 8> out{};
    EXPECT_LT(
        fs::hfsplus::decompressDecmpfsResource(fs::hfsplus::kDecmpfsTypeZlibResource, 4,
                                               rsrc.data(), static_cast<std::uint32_t>(rsrc.size()),
                                               out.data(), static_cast<std::uint32_t>(out.size())),
        0);
}

TEST(DecmpfsUnit, DecodeChunkedResourceRejectsHeaderSizeBelowMinimum)
{
    // P3-2 (type 8/12 slot table): headerSize < 8.
    std::array<std::uint8_t, 16> rsrc{};
    storeLe32(rsrc.data(), 4);
    std::array<std::uint8_t, 8> out{};
    EXPECT_LT(
        fs::hfsplus::decompressDecmpfsResource(fs::hfsplus::kDecmpfsTypeLzvnResource, 4,
                                               rsrc.data(), static_cast<std::uint32_t>(rsrc.size()),
                                               out.data(), static_cast<std::uint32_t>(out.size())),
        0);
}

TEST(DecmpfsUnit, DecodeChunkedResourceRejectsHeaderSizeNotMultipleOfFour)
{
    std::array<std::uint8_t, 16> rsrc{};
    storeLe32(rsrc.data(), 9);
    std::array<std::uint8_t, 8> out{};
    EXPECT_LT(
        fs::hfsplus::decompressDecmpfsResource(fs::hfsplus::kDecmpfsTypeLzvnResource, 4,
                                               rsrc.data(), static_cast<std::uint32_t>(rsrc.size()),
                                               out.data(), static_cast<std::uint32_t>(out.size())),
        0);
}

TEST(DecmpfsUnit, DecodeChunkedResourceRejectsDecreasingSlotEndOffset)
{
    // P3-2: a slot table entry whose 'end' offset is less than the current
    // read cursor (src) -- a decreasing offset -- must be rejected, not
    // treated as a zero/negative-length chunk.
    std::array<std::uint8_t, 16> rsrc{};
    storeLe32(rsrc.data(), 8);      // headerSize = 8, 1 slot, src starts at 8
    storeLe32(rsrc.data() + 4, 3);  // slot0.end = 3, less than src (8)
    std::array<std::uint8_t, 8> out{};
    EXPECT_LT(
        fs::hfsplus::decompressDecmpfsResource(fs::hfsplus::kDecmpfsTypeLzvnResource, 4,
                                               rsrc.data(), static_cast<std::uint32_t>(rsrc.size()),
                                               out.data(), static_cast<std::uint32_t>(out.size())),
        0);
}

TEST(DecmpfsUnit, DecodeChunkedResourceRejectsSlotEndPastBufferEnd)
{
    std::array<std::uint8_t, 16> rsrc{};
    storeLe32(rsrc.data(), 8);
    storeLe32(rsrc.data() + 4, 999);  // slot0.end far past rsrcLen
    std::array<std::uint8_t, 8> out{};
    EXPECT_LT(
        fs::hfsplus::decompressDecmpfsResource(fs::hfsplus::kDecmpfsTypeLzfseResource, 4,
                                               rsrc.data(), static_cast<std::uint32_t>(rsrc.size()),
                                               out.data(), static_cast<std::uint32_t>(out.size())),
        0);
}

TEST(DecmpfsUnit, ParseDecmpfsHeaderRejectsBadMagic)
{
    std::array<std::uint8_t, fs::hfsplus::kDecmpfsHeaderSize> attr{};
    storeLe32(attr.data(), 0xDEADBEEFu);  // not kDecmpfsMagic
    fs::hfsplus::DecmpfsHeader out{};
    EXPECT_EQ(
        fs::hfsplus::parseDecmpfsHeader(attr.data(), static_cast<std::uint32_t>(attr.size()), out),
        fs::kFsErrCorrupt);
}

TEST(DecmpfsUnit, ParseDecmpfsHeaderRejectsAttrLenBelowMinimum)
{
    std::array<std::uint8_t, fs::hfsplus::kDecmpfsHeaderSize - 1> attr{};
    fs::hfsplus::DecmpfsHeader out{};
    EXPECT_EQ(
        fs::hfsplus::parseDecmpfsHeader(attr.data(), static_cast<std::uint32_t>(attr.size()), out),
        fs::kFsErrCorrupt);
}

TEST(DecmpfsUnit, ParseDecmpfsHeaderRejectsUncompressedSizeAboveMaximum)
{
    std::array<std::uint8_t, fs::hfsplus::kDecmpfsHeaderSize> attr{};
    storeLe32(attr.data(), fs::hfsplus::kDecmpfsMagic);
    storeLe32(attr.data() + 4, fs::hfsplus::kDecmpfsTypeUncompressedInline);
    const std::uint64_t tooLarge =
        static_cast<std::uint64_t>(fs::hfsplus::kDecmpfsMaxUncompressed) + 1u;
    for (int i = 0; i < 8; ++i)
    {
        attr[8 + i] = static_cast<std::uint8_t>(tooLarge >> (8 * i));
    }
    fs::hfsplus::DecmpfsHeader out{};
    EXPECT_EQ(
        fs::hfsplus::parseDecmpfsHeader(attr.data(), static_cast<std::uint32_t>(attr.size()), out),
        fs::kFsErrInvalid);
}

TEST_F(DecmpfsAclTest, ReadType1DecmpfsFile)
{
    ASSERT_GE(m_vol.open("/c.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead), 0);
    ASSERT_EQ(m_vol.close(0), fs::kFsOk);

    const char payload[] = "transparent";
    std::array<std::uint8_t, 64> attr{};
    std::uint32_t attrLen = 0;
    ASSERT_EQ(fs::hfsplus::encodeDecmpfsType1(
                  reinterpret_cast<const std::uint8_t *>(payload),
                  static_cast<std::uint32_t>(sizeof(payload) - 1), attr.data(),
                  static_cast<std::uint32_t>(attr.size()), attrLen),
              fs::kFsOk);
    ASSERT_EQ(m_vol.setxattr("/c.txt", fs::hfsplus::kDecmpfsXattrName, attr.data(), attrLen),
              fs::kFsOk);

    fs::FileStat st{};
    ASSERT_EQ(m_vol.stat("/c.txt", st), fs::kFsOk);
    EXPECT_EQ(st.size, static_cast<std::uint32_t>(sizeof(payload) - 1));

    const std::int32_t h = m_vol.open("/c.txt", fs::kFsRead);
    ASSERT_GE(h, 0);
    char buf[32] = {};
    EXPECT_EQ(m_vol.read(h, reinterpret_cast<std::uint8_t *>(buf), sizeof(buf)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_STREQ(buf, payload);
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);
}

TEST_F(DecmpfsAclTest, WritePathStaysUncompressed)
{
    const char msg[] = "plain-write";
    const std::int32_t h =
        m_vol.open("/plain.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead);
    ASSERT_GE(h, 0);
    ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t *>(msg),
                          static_cast<std::uint32_t>(sizeof(msg) - 1)),
              static_cast<std::int32_t>(sizeof(msg) - 1));
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);

    EXPECT_EQ(m_vol.getxattr("/plain.txt", fs::hfsplus::kDecmpfsXattrName, nullptr, 0),
              fs::kFsErrNotFound);
}

TEST_F(DecmpfsAclTest, AclBlobRoundTrip)
{
    ASSERT_GE(m_vol.open("/acl.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead), 0);
    ASSERT_EQ(m_vol.close(0), fs::kFsOk);

    const std::uint8_t blob[] = {0x01, 0x02, 0xaa, 0xbb, 0xcc};
    ASSERT_EQ(m_vol.setAclBlob("/acl.txt", blob, sizeof(blob)), fs::kFsOk);

    std::array<std::uint8_t, 16> out{};
    const std::int32_t n =
        m_vol.getAclBlob("/acl.txt", out.data(), static_cast<std::uint32_t>(out.size()));
    ASSERT_EQ(n, static_cast<std::int32_t>(sizeof(blob)));
    EXPECT_EQ(std::memcmp(out.data(), blob, sizeof(blob)), 0);

    EXPECT_EQ(m_vol.getxattr("/acl.txt", fs::hfsplus::kAclSecurityXattrName, nullptr, 0),
              static_cast<std::int32_t>(sizeof(blob)));
}

TEST_F(DecmpfsAclTest, ReadType4ZlibResourceFile)
{
    ASSERT_GE(m_vol.open("/z4.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead), 0);
    ASSERT_EQ(m_vol.close(0), fs::kFsOk);

    const char payload[] = "hello-zlib-rsrc-type4";
    const std::uint8_t rsrc[] = {
        0,   0,   1,   0,   0,   0,   1,   45,  0,   0,   0,   45,  0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
        0,   0,   0,   0,   0,   0,   0,   41,  1,   0,   0,   0,   12,  0,   0,   0,   29,  0,
        0,   0,   120, 218, 203, 72,  205, 201, 201, 215, 173, 202, 201, 76,  210, 45,  42,  46,
        74,  214, 45,  169, 44,  72,  53,  1,   0,   89,  126, 7,   253};

    const std::int32_t rh =
        m_vol.open("/z4.txt", fs::kFsWrite | fs::kFsRead | fs::kFsRsrcFork);
    ASSERT_GE(rh, 0);
    ASSERT_EQ(m_vol.write(rh, rsrc, static_cast<std::uint32_t>(sizeof(rsrc))),
              static_cast<std::int32_t>(sizeof(rsrc)));
    ASSERT_EQ(m_vol.close(rh), fs::kFsOk);

    std::array<std::uint8_t, 32> attr{};
    std::uint32_t attrLen = 0;
    ASSERT_EQ(fs::hfsplus::encodeDecmpfsResourceHeader(
                  fs::hfsplus::kDecmpfsTypeZlibResource, sizeof(payload) - 1, attr.data(),
                  static_cast<std::uint32_t>(attr.size()), attrLen),
              fs::kFsOk);
    ASSERT_EQ(m_vol.setxattr("/z4.txt", fs::hfsplus::kDecmpfsXattrName, attr.data(), attrLen),
              fs::kFsOk);

    const std::int32_t h = m_vol.open("/z4.txt", fs::kFsRead);
    ASSERT_GE(h, 0);
    char buf[40] = {};
    EXPECT_EQ(m_vol.read(h, reinterpret_cast<std::uint8_t *>(buf), sizeof(buf)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_STREQ(buf, payload);
    ASSERT_EQ(m_vol.close(h), fs::kFsOk);
}
