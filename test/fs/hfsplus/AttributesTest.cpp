#include "MockBlockDevice.h"
#include "fs/hfsplus/Attributes.h"
#include "fs/hfsplus/HfsPlusVolume.h"
#include "fs/hfsplus/OnDisk.h"

#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <string>
#include <vector>

namespace
{
    class AttributesTest : public ::testing::Test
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

TEST(HfsPlusAttributes, EncodeAttrKeyLayout)
{
    std::array<std::uint16_t, 4> name = {u'u', u's', u'e', u'r'};
    std::array<std::uint8_t, fs::hfsplus::kAttrKeyMaxLength> key{};
    std::uint16_t keyLen = 0;
    ASSERT_EQ(fs::hfsplus::Attributes::encodeAttrKey(42, 0, name.data(), 4, key.data(),
                                                     static_cast<std::uint16_t>(key.size()), keyLen),
              fs::kFsOk);
    EXPECT_EQ(keyLen, 20u);
    EXPECT_EQ(key[0], 0);
    EXPECT_EQ(key[1], 0);
    EXPECT_EQ(fs::hfsplus::loadBe32(key.data() + 2), 42u);
    EXPECT_EQ(fs::hfsplus::loadBe32(key.data() + 6), 0u);
    EXPECT_EQ(fs::hfsplus::loadBe16(key.data() + 10), 4u);
}

TEST(HfsPlusAttributes, EncodeDecodeInlineRecord)
{
    const std::uint8_t payload[] = {1, 2, 3, 4, 5};
    std::array<std::uint8_t, fs::hfsplus::kAttrInlineRecordMax> rec{};
    std::uint16_t recLen = 0;
    ASSERT_EQ(fs::hfsplus::Attributes::encodeInlineRecord(
                  payload, 5, rec.data(), static_cast<std::uint16_t>(rec.size()), recLen),
              fs::kFsOk);
    EXPECT_EQ(recLen, 21u);
    EXPECT_EQ(fs::hfsplus::loadBe32(rec.data()), fs::hfsplus::kAttrRecInlineData);

    const std::uint8_t *out = nullptr;
    std::uint32_t outSize = 0;
    ASSERT_EQ(fs::hfsplus::Attributes::decodeInlineRecord(rec.data(), recLen, out, outSize),
              fs::kFsOk);
    ASSERT_EQ(outSize, 5u);
    EXPECT_EQ(std::memcmp(out, payload, 5), 0);
}

TEST(HfsPlusAttributes, DecodeInlineRecordRejectsOverflowingSizeField)
{
    // P2-1: a corrupted on-disk size field near UINT32_MAX must not slip
    // through decodeInlineRecord's bounds check via `header + outSize`
    // wrapping past UINT32_MAX in 32-bit arithmetic.
    std::array<std::uint8_t, fs::hfsplus::kAttrInlineHeaderSize + 8> rec{};
    fs::hfsplus::storeBe32(rec.data(), fs::hfsplus::kAttrRecInlineData);
    fs::hfsplus::storeBe32(rec.data() + 12, 0xFFFFFFF0u);

    const std::uint8_t *out = nullptr;
    std::uint32_t outSize = 0;
    EXPECT_EQ(fs::hfsplus::Attributes::decodeInlineRecord(
                  rec.data(), static_cast<std::uint16_t>(rec.size()), out, outSize),
              fs::kFsErrCorrupt);
}

TEST(HfsPlusAttributes, EncodeDecodeForkDataRecord)
{
    fs::hfsplus::ForkData fork{};
    fork.logicalSize = 4096;
    fork.totalBlocks = 1;
    fork.extents[0].startBlock = 100;
    fork.extents[0].blockCount = 1;

    std::array<std::uint8_t, fs::hfsplus::kAttrForkDataRecordSize> rec{};
    std::uint16_t recLen = 0;
    ASSERT_EQ(fs::hfsplus::Attributes::encodeForkDataRecord(
                  fork, rec.data(), static_cast<std::uint16_t>(rec.size()), recLen),
              fs::kFsOk);
    EXPECT_EQ(recLen, fs::hfsplus::kAttrForkDataRecordSize);
    EXPECT_EQ(fs::hfsplus::loadBe32(rec.data()), fs::hfsplus::kAttrRecForkData);

    fs::hfsplus::ForkData decoded{};
    ASSERT_EQ(fs::hfsplus::Attributes::decodeForkDataRecord(rec.data(), recLen, decoded),
              fs::kFsOk);
    EXPECT_EQ(decoded.logicalSize, 4096u);
    EXPECT_EQ(decoded.totalBlocks, 1u);
    EXPECT_EQ(decoded.extents[0].startBlock, 100u);
}

TEST_F(AttributesTest, FormatCreatesEmptyAttributesTree)
{
    EXPECT_GT(m_vol.volumeHeader().attributesFile.totalBlocks, 0u);
    EXPECT_TRUE(m_vol.attributes().isBound());

    fs::hfsplus::BtHeader ah{};
    ASSERT_EQ(m_vol.attributesTree().readHeader(ah), fs::kFsOk);
    EXPECT_EQ(ah.root, 0u);
    EXPECT_EQ(ah.leafRecords, 0u);
    EXPECT_EQ(ah.maxKeyLength, fs::hfsplus::kAttrKeyMaxLength);
}

TEST_F(AttributesTest, ListSkipsOneOverlongNameInsteadOfFailingWholeEnumeration)
{
    // P2-2: a legitimate multi-byte name (e.g. long CJK) whose UTF-8 form
    // exceeds list()'s fixed nameUtf8 scratch buffer, even though it fits
    // comfortably within the on-disk kMaxAttrNameLen (127 UTF-16 units)
    // limit, must not abort the entire listxattr() enumeration -- every
    // other attribute must still be listed.
    ASSERT_EQ(m_vol.open("/wide-name.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead), 0);
    ASSERT_EQ(m_vol.close(0), fs::kFsOk);

    // 30 CJK code points (U+6587, 3 bytes each in UTF-8) = 30 UTF-16 units
    // on disk (well under 127) but 90 UTF-8 bytes -- longer than
    // kMaxPathLen(64), the size of list()'s nameUtf8 scratch buffer.
    std::string longName;
    for (int i = 0; i < 30; ++i)
    {
        longName += "\xE6\x96\x87";
    }
    const char payload[] = "long-name-value";
    ASSERT_EQ(m_vol.setxattr("/wide-name.txt", longName.c_str(),
                             reinterpret_cast<const std::uint8_t *>(payload),
                             static_cast<std::uint32_t>(sizeof(payload) - 1)),
              fs::kFsOk);

    const char *shortName = "user.short";
    ASSERT_EQ(m_vol.setxattr("/wide-name.txt", shortName,
                             reinterpret_cast<const std::uint8_t *>(payload),
                             static_cast<std::uint32_t>(sizeof(payload) - 1)),
              fs::kFsOk);

    std::array<char, 256> listBuf{};
    const std::int32_t listLen = m_vol.listxattr("/wide-name.txt", listBuf.data(),
                                                 static_cast<std::uint32_t>(listBuf.size()));
    ASSERT_GT(listLen, 0);

    bool sawShort = false;
    for (const char *p = listBuf.data(); p < listBuf.data() + listLen;)
    {
        if (std::strcmp(p, shortName) == 0)
        {
            sawShort = true;
        }
        p += std::strlen(p) + 1;
    }
    EXPECT_TRUE(sawShort) << "the short-named attribute must still be listed even though the "
                             "long-named one was skipped";

    // The short attribute is still independently gettable regardless of the
    // long one's listing status.
    ASSERT_EQ(m_vol.getxattr("/wide-name.txt", shortName, nullptr, 0),
              static_cast<std::int32_t>(sizeof(payload) - 1));
}

TEST_F(AttributesTest, SetGetListRemoveRoundTrip)
{
    ASSERT_EQ(m_vol.open("/note.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead), 0);
    ASSERT_EQ(m_vol.close(0), fs::kFsOk);

    const char *name = "user.comment";
    const char payload[] = "hello-xattr";
    ASSERT_EQ(m_vol.setxattr("/note.txt", name,
                             reinterpret_cast<const std::uint8_t *>(payload),
                             static_cast<std::uint32_t>(sizeof(payload) - 1)),
              fs::kFsOk);

    const std::int32_t need = m_vol.getxattr("/note.txt", name, nullptr, 0);
    ASSERT_EQ(need, static_cast<std::int32_t>(sizeof(payload) - 1));

    std::array<std::uint8_t, 32> buf{};
    ASSERT_EQ(m_vol.getxattr("/note.txt", name, buf.data(), static_cast<std::uint32_t>(buf.size())),
              need);
    EXPECT_EQ(std::memcmp(buf.data(), payload, static_cast<std::size_t>(need)), 0);

    const std::int32_t listNeed = m_vol.listxattr("/note.txt", nullptr, 0);
    ASSERT_GT(listNeed, 0);
    std::array<char, 64> listBuf{};
    ASSERT_EQ(m_vol.listxattr("/note.txt", listBuf.data(),
                              static_cast<std::uint32_t>(listBuf.size())),
              listNeed);
    EXPECT_STREQ(listBuf.data(), name);

    ASSERT_EQ(m_vol.removexattr("/note.txt", name), fs::kFsOk);
    EXPECT_EQ(m_vol.getxattr("/note.txt", name, nullptr, 0), fs::kFsErrNotFound);
    EXPECT_EQ(m_vol.listxattr("/note.txt", nullptr, 0), 0);
}

TEST_F(AttributesTest, XattrPersistsAcrossRemount)
{
    ASSERT_EQ(m_vol.open("/persist.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead), 0);
    ASSERT_EQ(m_vol.close(0), fs::kFsOk);

    const char *name = "user.tag";
    const char payload[] = "sticky";
    ASSERT_EQ(m_vol.setxattr("/persist.txt", name,
                             reinterpret_cast<const std::uint8_t *>(payload),
                             static_cast<std::uint32_t>(sizeof(payload) - 1)),
              fs::kFsOk);
    ASSERT_EQ(m_vol.unmount(), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);

    std::array<std::uint8_t, 16> buf{};
    ASSERT_EQ(m_vol.getxattr("/persist.txt", name, buf.data(),
                             static_cast<std::uint32_t>(buf.size())),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(std::memcmp(buf.data(), payload, sizeof(payload) - 1), 0);
}

TEST_F(AttributesTest, MultipleAttributesListAndReplace)
{
    ASSERT_EQ(m_vol.open("/multi.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead), 0);
    ASSERT_EQ(m_vol.close(0), fs::kFsOk);

    ASSERT_EQ(m_vol.setxattr("/multi.txt", "user.a",
                             reinterpret_cast<const std::uint8_t *>("one"), 3),
              fs::kFsOk);
    ASSERT_EQ(m_vol.setxattr("/multi.txt", "user.b",
                             reinterpret_cast<const std::uint8_t *>("two"), 3),
              fs::kFsOk);
    ASSERT_EQ(m_vol.setxattr("/multi.txt", "user.a",
                             reinterpret_cast<const std::uint8_t *>("ONE!"), 4),
              fs::kFsOk);

    std::array<std::uint8_t, 8> buf{};
    ASSERT_EQ(m_vol.getxattr("/multi.txt", "user.a", buf.data(), 8), 4);
    EXPECT_EQ(std::memcmp(buf.data(), "ONE!", 4), 0);

    std::array<char, 64> listBuf{};
    const std::int32_t n =
        m_vol.listxattr("/multi.txt", listBuf.data(), static_cast<std::uint32_t>(listBuf.size()));
    ASSERT_GT(n, 0);
    // Names are NUL-separated; both should appear.
    bool sawA = false;
    bool sawB = false;
    for (std::int32_t i = 0; i < n;)
    {
        const char *entry = listBuf.data() + i;
        if (std::strcmp(entry, "user.a") == 0)
        {
            sawA = true;
        }
        if (std::strcmp(entry, "user.b") == 0)
        {
            sawB = true;
        }
        i += static_cast<std::int32_t>(std::strlen(entry)) + 1;
    }
    EXPECT_TRUE(sawA);
    EXPECT_TRUE(sawB);
}

TEST_F(AttributesTest, LargeInlineValueRoundTrip)
{
    ASSERT_EQ(m_vol.open("/wide.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead), 0);
    ASSERT_EQ(m_vol.close(0), fs::kFsOk);

    std::array<std::uint8_t, 1500> payload{};
    for (std::size_t i = 0; i < payload.size(); ++i)
    {
        payload[i] = static_cast<std::uint8_t>(i & 0xffu);
    }
    ASSERT_EQ(m_vol.setxattr("/wide.txt", "user.wide", payload.data(),
                             static_cast<std::uint32_t>(payload.size())),
              fs::kFsOk);

    std::array<std::uint8_t, 1500> got{};
    const std::int32_t n = m_vol.getxattr("/wide.txt", "user.wide", got.data(),
                                          static_cast<std::uint32_t>(got.size()));
    ASSERT_EQ(n, static_cast<std::int32_t>(payload.size()));
    EXPECT_EQ(std::memcmp(got.data(), payload.data(), payload.size()), 0);
}

TEST(HfsPlusAttributes, EncodeDecodeAttrExtentsRecord)
{
    std::array<fs::hfsplus::Extent, 8> extents{};
    extents[0] = {100, 2};
    extents[1] = {200, 1};

    std::array<std::uint8_t, fs::hfsplus::kAttrExtentsRecordSize> rec{};
    std::uint16_t recLen = 0;
    ASSERT_EQ(fs::hfsplus::Attributes::encodeAttrExtentsRecord(
                  extents, rec.data(), static_cast<std::uint16_t>(rec.size()), recLen),
              fs::kFsOk);
    EXPECT_EQ(recLen, fs::hfsplus::kAttrExtentsRecordSize);
    EXPECT_EQ(fs::hfsplus::loadBe32(rec.data()), fs::hfsplus::kAttrRecExtents);

    std::array<fs::hfsplus::Extent, 8> got{};
    ASSERT_EQ(fs::hfsplus::Attributes::decodeAttrExtentsRecord(rec.data(), recLen, got),
              fs::kFsOk);
    EXPECT_EQ(got[0].startBlock, 100u);
    EXPECT_EQ(got[0].blockCount, 2u);
    EXPECT_EQ(got[1].startBlock, 200u);
    EXPECT_EQ(got[1].blockCount, 1u);
    EXPECT_EQ(got[2].blockCount, 0u);
}

TEST_F(AttributesTest, AttrExtentsRoundTripRemountAndFree)
{
    // Fragment all user free space into 1-block holes so a 9-block attr fork
    // needs AttrExtents (ninth descriptor) rather than one coalesced extent.
    const std::uint32_t userStart = m_vol.firstUserAbn();
    const std::uint32_t total = m_vol.volumeHeader().totalBlocks;
    for (std::uint32_t abn = userStart; abn < total; abn += 2)
    {
        if (!m_vol.allocation().isUsed(abn))
        {
            ASSERT_EQ(m_vol.allocation().setRange(abn, 1), fs::kFsOk);
            ASSERT_GT(m_vol.volumeHeader().freeBlocks, 0u);
            --m_vol.volumeHeader().freeBlocks;
        }
    }

    ASSERT_EQ(m_vol.open("/ext.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead), 0);
    ASSERT_EQ(m_vol.close(0), fs::kFsOk);

    const std::uint32_t bs = m_vol.volumeHeader().blockSize;
    constexpr std::uint32_t kNeedBlocks = 9;
    const std::uint32_t kSize = kNeedBlocks * bs;
    std::vector<std::uint8_t> payload(kSize);
    for (std::uint32_t i = 0; i < kSize; ++i)
    {
        payload[i] = static_cast<std::uint8_t>((i * 17u) & 0xffu);
    }

    const std::uint32_t freeBefore = m_vol.volumeHeader().freeBlocks;
    ASSERT_EQ(m_vol.setxattr("/ext.txt", "user.ext", payload.data(), kSize), fs::kFsOk);
    EXPECT_EQ(m_vol.volumeHeader().freeBlocks, freeBefore - kNeedBlocks);

    std::uint32_t cnid = 0;
    ASSERT_EQ(m_vol.catalog().resolvePath("/ext.txt", cnid), fs::kFsOk);
    std::uint32_t recType = 0;
    fs::hfsplus::ForkData fork{};
    ASSERT_EQ(m_vol.attributes().inspect(cnid, "user.ext", recType, fork), fs::kFsOk);
    ASSERT_EQ(recType, fs::hfsplus::kAttrRecForkData);
    EXPECT_EQ(fork.totalBlocks, kNeedBlocks);
    EXPECT_EQ(fork.logicalSize, kSize);

    std::uint32_t covered = 0;
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        covered += fork.extents[i].blockCount;
    }
    ASSERT_EQ(covered, 8u);

    std::array<fs::hfsplus::Extent, 8> overflow{};
    bool found = false;
    ASSERT_EQ(m_vol.attributes().lookupAttrExtents(cnid, "user.ext", covered, overflow, found),
              fs::kFsOk);
    ASSERT_TRUE(found);
    EXPECT_EQ(overflow[0].blockCount, 1u);
    EXPECT_EQ(overflow[1].blockCount, 0u);

    std::vector<std::uint8_t> got(kSize);
    ASSERT_EQ(m_vol.getxattr("/ext.txt", "user.ext", got.data(), kSize),
              static_cast<std::int32_t>(kSize));
    EXPECT_EQ(std::memcmp(got.data(), payload.data(), kSize), 0);

    ASSERT_EQ(m_vol.unmount(), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    std::vector<std::uint8_t> again(kSize);
    ASSERT_EQ(m_vol.getxattr("/ext.txt", "user.ext", again.data(), kSize),
              static_cast<std::int32_t>(kSize));
    EXPECT_EQ(std::memcmp(again.data(), payload.data(), kSize), 0);

    const std::uint32_t freeMid = m_vol.volumeHeader().freeBlocks;
    ASSERT_EQ(m_vol.removexattr("/ext.txt", "user.ext"), fs::kFsOk);
    EXPECT_EQ(m_vol.volumeHeader().freeBlocks, freeMid + kNeedBlocks);
    EXPECT_EQ(m_vol.getxattr("/ext.txt", "user.ext", nullptr, 0), fs::kFsErrNotFound);

    found = false;
    ASSERT_EQ(m_vol.attributes().lookupAttrExtents(cnid, "user.ext", covered, overflow, found),
              fs::kFsOk);
    EXPECT_FALSE(found);
}

TEST_F(AttributesTest, ForkDataRoundTripAndRemount)
{
    ASSERT_EQ(m_vol.open("/big.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead), 0);
    ASSERT_EQ(m_vol.close(0), fs::kFsOk);

    constexpr std::uint32_t kSize = fs::hfsplus::kAttrInlineMaxSize + 1;
    std::array<std::uint8_t, kSize> big{};
    for (std::uint32_t i = 0; i < kSize; ++i)
    {
        big[i] = static_cast<std::uint8_t>(i & 0xffu);
    }

    const std::uint32_t freeBefore = m_vol.volumeHeader().freeBlocks;
    ASSERT_EQ(m_vol.setxattr("/big.txt", "user.big", big.data(), kSize), fs::kFsOk);
    EXPECT_LT(m_vol.volumeHeader().freeBlocks, freeBefore);

    const std::int32_t need = m_vol.getxattr("/big.txt", "user.big", nullptr, 0);
    ASSERT_EQ(need, static_cast<std::int32_t>(kSize));

    std::array<std::uint8_t, kSize> got{};
    ASSERT_EQ(m_vol.getxattr("/big.txt", "user.big", got.data(), kSize),
              static_cast<std::int32_t>(kSize));
    EXPECT_EQ(std::memcmp(got.data(), big.data(), kSize), 0);

    ASSERT_EQ(m_vol.unmount(), fs::kFsOk);
    ASSERT_EQ(m_vol.mount(), fs::kFsOk);
    std::array<std::uint8_t, kSize> again{};
    ASSERT_EQ(m_vol.getxattr("/big.txt", "user.big", again.data(), kSize),
              static_cast<std::int32_t>(kSize));
    EXPECT_EQ(std::memcmp(again.data(), big.data(), kSize), 0);

    const std::uint32_t freeMid = m_vol.volumeHeader().freeBlocks;
    ASSERT_EQ(m_vol.removexattr("/big.txt", "user.big"), fs::kFsOk);
    EXPECT_GT(m_vol.volumeHeader().freeBlocks, freeMid);
    EXPECT_EQ(m_vol.getxattr("/big.txt", "user.big", nullptr, 0), fs::kFsErrNotFound);
}

TEST_F(AttributesTest, ForkDataReplaceWithInlineFreesBlocks)
{
    ASSERT_EQ(m_vol.open("/swap.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead), 0);
    ASSERT_EQ(m_vol.close(0), fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kAttrInlineMaxSize + 16> big{};
    big.fill(0x5A);
    ASSERT_EQ(m_vol.setxattr("/swap.txt", "user.v", big.data(),
                             static_cast<std::uint32_t>(big.size())),
              fs::kFsOk);
    const std::uint32_t freeAfterFork = m_vol.volumeHeader().freeBlocks;

    const std::uint8_t small[] = {'o', 'k'};
    ASSERT_EQ(m_vol.setxattr("/swap.txt", "user.v", small, 2), fs::kFsOk);
    EXPECT_GT(m_vol.volumeHeader().freeBlocks, freeAfterFork);

    std::uint8_t got[4]{};
    ASSERT_EQ(m_vol.getxattr("/swap.txt", "user.v", got, 4), 2);
    EXPECT_EQ(got[0], 'o');
    EXPECT_EQ(got[1], 'k');
}

TEST_F(AttributesTest, RejectsOversizedForkDataValue)
{
    ASSERT_EQ(m_vol.open("/huge.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead), 0);
    ASSERT_EQ(m_vol.close(0), fs::kFsOk);

    // Size query path: allocate on stack only the max+1 would be huge; use set with
    // a reported size via a small buffer is invalid — call allocate path by size
    // through setxattr which checks kAttrForkDataMaxSize before reading all bytes.
    // Use a heap-free pattern: pass nullptr with size > max is rejected as Invalid;
    // pass a 1-byte buffer with oversized length is also Invalid. Cap check uses
    // bufSize alone when buf non-null — fill max+1 would need 64KiB+1 stack.
    std::vector<std::uint8_t> huge(fs::hfsplus::kAttrForkDataMaxSize + 1u, 0xCD);
    EXPECT_EQ(m_vol.setxattr("/huge.txt", "user.huge", huge.data(),
                             static_cast<std::uint32_t>(huge.size())),
              fs::kFsErrNoSpace);
}

TEST_F(AttributesTest, SetxattrStampsHasAttributesFlag)
{
    ASSERT_EQ(m_vol.open("/flag.txt", fs::kFsCreate | fs::kFsWrite | fs::kFsRead), 0);
    ASSERT_EQ(m_vol.close(0), fs::kFsOk);
    const std::uint8_t v[] = {'x'};
    ASSERT_EQ(m_vol.setxattr("/flag.txt", "user.x", v, 1), fs::kFsOk);

    fs::hfsplus::CatalogLookupResult lr{};
    ASSERT_EQ(m_vol.catalog().lookup(fs::hfsplus::kCnRootFolder, "flag.txt", lr), fs::kFsOk);
    fs::hfsplus::CatalogFileRecord fr{};
    ASSERT_EQ(fs::hfsplus::Catalog::decodeFileRecord(lr.recordBuf, lr.recordLen, fr), fs::kFsOk);
    EXPECT_NE(fr.flags & fs::hfsplus::kCatalogHasAttributesMask, 0u);
}
