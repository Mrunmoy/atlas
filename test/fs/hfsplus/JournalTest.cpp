#include "fs/hfsplus/Journal.h"
#include "MockBlockDevice.h"
#include "fs/hfsplus/BlockIo.h"
#include "fs/hfsplus/HfsPlusVolume.h"
#include "fs/hfsplus/OnDisk.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstring>

namespace
{
    static constexpr std::uint32_t kInfoAbn = 100;
    static constexpr std::uint32_t kJournalStartAbn = 101;
    static constexpr std::uint32_t kJournalBlockCount = 16;
    static constexpr std::uint32_t kTargetAbn = 50;

    class JournalTest : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            test::initMockDisk(2048);
            m_io.bind(&test::g_mockBlockDev, fs::hfsplus::kDefaultBlockSize);
            m_journal.bind(&m_io, kInfoAbn, m_staging.data(), kJournalStartAbn, kJournalBlockCount);
        }

        fs::hfsplus::BlockIo m_io;
        fs::hfsplus::Journal m_journal;
        std::array<std::uint8_t, fs::hfsplus::kJournalStagingSize> m_staging{};
    };
}  // namespace

TEST_F(JournalTest, BeginLogBlockCommitRoundTrip)
{
    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> original{};
    original.fill(0x11);
    ASSERT_EQ(
        m_io.writeBlock(kTargetAbn, original.data(), static_cast<std::uint32_t>(original.size())),
        fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> updated{};
    updated.fill(0x22);

    ASSERT_EQ(m_journal.begin(), fs::kFsOk);
    ASSERT_EQ(
        m_journal.logBlock(kTargetAbn, updated.data(), static_cast<std::uint32_t>(updated.size())),
        fs::kFsOk);

    // Home block must stay unchanged until commit publishes + applies.
    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> stillOriginal{};
    ASSERT_EQ(m_io.readBlock(kTargetAbn, stillOriginal.data(),
                             static_cast<std::uint32_t>(stillOriginal.size())),
              fs::kFsOk);
    EXPECT_EQ(std::memcmp(stillOriginal.data(), original.data(), original.size()), 0);

    bool found = false;
    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> logged{};
    ASSERT_EQ(m_journal.readLoggedBlock(kTargetAbn, logged.data(), found), fs::kFsOk);
    EXPECT_TRUE(found);
    EXPECT_EQ(std::memcmp(logged.data(), updated.data(), updated.size()), 0);

    ASSERT_EQ(m_journal.commit(), fs::kFsOk);
    EXPECT_FALSE(m_journal.dirty());

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> readBack{};
    ASSERT_EQ(
        m_io.readBlock(kTargetAbn, readBack.data(), static_cast<std::uint32_t>(readBack.size())),
        fs::kFsOk);
    EXPECT_EQ(std::memcmp(readBack.data(), updated.data(), updated.size()), 0);
}

TEST_F(JournalTest, InjectFailLeavesDirtyAndReplayRestores)
{
    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> original{};
    original.fill(0xAA);
    ASSERT_EQ(
        m_io.writeBlock(kTargetAbn, original.data(), static_cast<std::uint32_t>(original.size())),
        fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> updated{};
    updated.fill(0xBB);

    ASSERT_EQ(m_journal.begin(), fs::kFsOk);
    ASSERT_EQ(
        m_journal.logBlock(kTargetAbn, updated.data(), static_cast<std::uint32_t>(updated.size())),
        fs::kFsOk);
    m_journal.setInjectFailAfterJournalWrite(true);
    EXPECT_EQ(m_journal.commit(), fs::kFsErrIo);
    EXPECT_TRUE(m_journal.dirty());

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> stillOriginal{};
    ASSERT_EQ(m_io.readBlock(kTargetAbn, stillOriginal.data(),
                             static_cast<std::uint32_t>(stillOriginal.size())),
              fs::kFsOk);
    EXPECT_EQ(std::memcmp(stillOriginal.data(), original.data(), original.size()), 0);

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> cleared{};
    cleared.fill(0);
    ASSERT_EQ(
        m_io.writeBlock(kTargetAbn, cleared.data(), static_cast<std::uint32_t>(cleared.size())),
        fs::kFsOk);

    m_journal.setInjectFailAfterJournalWrite(false);
    ASSERT_EQ(m_journal.replay(), fs::kFsOk);
    EXPECT_FALSE(m_journal.dirty());

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> restored{};
    ASSERT_EQ(
        m_io.readBlock(kTargetAbn, restored.data(), static_cast<std::uint32_t>(restored.size())),
        fs::kFsOk);
    EXPECT_EQ(std::memcmp(restored.data(), updated.data(), updated.size()), 0);
}

TEST_F(JournalTest, ReplayNoopWhenClean)
{
    EXPECT_EQ(m_journal.replay(), fs::kFsOk);
    EXPECT_FALSE(m_journal.dirty());
}

TEST_F(JournalTest, ReplayDropsDirtyWithoutValidHeader)
{
    // Simulate dirty=1 with no JNL2 transaction header in the journal area
    // (legacy crash window; commit now writes the journal header before dirty).
    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> info{};
    fs::hfsplus::storeBe32(info.data() + fs::hfsplus::kJournalInfoMagicOffset,
                           fs::hfsplus::kJournalMagic);
    fs::hfsplus::storeBe32(info.data() + fs::hfsplus::kJournalInfoFlagsOffset,
                           fs::hfsplus::kJournalInfoDirty);
    ASSERT_EQ(m_io.writeBlock(kInfoAbn, info.data(), static_cast<std::uint32_t>(info.size())),
              fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> empty{};
    ASSERT_EQ(
        m_io.writeBlock(kJournalStartAbn, empty.data(), static_cast<std::uint32_t>(empty.size())),
        fs::kFsOk);

    ASSERT_EQ(m_journal.replay(), fs::kFsOk);
    EXPECT_FALSE(m_journal.dirty());
    EXPECT_TRUE(m_journal.enabled());
}

TEST_F(JournalTest, ReplayDisablesJournalWithoutMsosInfoMagic)
{
    // A foreign volume's startup file must never be replayed as an ms-os journal,
    // however its bytes happen to line up with the dirty flag.
    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> info{};
    info.fill(0xFF);
    ASSERT_EQ(m_io.writeBlock(kInfoAbn, info.data(), static_cast<std::uint32_t>(info.size())),
              fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> target{};
    target.fill(0x77);
    ASSERT_EQ(m_io.writeBlock(kTargetAbn, target.data(), static_cast<std::uint32_t>(target.size())),
              fs::kFsOk);

    ASSERT_EQ(m_journal.replay(), fs::kFsOk);
    EXPECT_FALSE(m_journal.dirty());
    EXPECT_FALSE(m_journal.enabled());

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> after{};
    ASSERT_EQ(m_io.readBlock(kTargetAbn, after.data(), static_cast<std::uint32_t>(after.size())),
              fs::kFsOk);
    EXPECT_EQ(after[0], 0x77);
}

TEST_F(JournalTest, DisabledJournalTransactionsAreNoOps)
{
    fs::hfsplus::Journal unbound;
    unbound.bind(&m_io, 0, nullptr, 0, 0);
    EXPECT_FALSE(unbound.enabled());
    EXPECT_EQ(unbound.createEmpty(), fs::kFsOk);
    EXPECT_EQ(unbound.replay(), fs::kFsOk);
    EXPECT_EQ(unbound.begin(), fs::kFsOk);
    std::array<std::uint8_t, 4> data{};
    EXPECT_EQ(unbound.logBlock(kTargetAbn, data.data(), 4), fs::kFsErrInvalid);
    EXPECT_EQ(unbound.commit(), fs::kFsOk);
}

TEST_F(JournalTest, ProbeAppleJournalDetectsCleanAndDirty)
{
    static constexpr std::uint32_t kJibAbn = 200;
    static constexpr std::uint32_t kAppleJnlAbn = 201;

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> jib{};
    fs::hfsplus::storeBe32(jib.data() + fs::hfsplus::kJibFlagsOffset,
                           fs::hfsplus::kJiJournalInFsMask);
    fs::hfsplus::storeBe64(jib.data() + fs::hfsplus::kJibOffsetOffset,
                           static_cast<std::uint64_t>(kAppleJnlAbn) *
                               fs::hfsplus::kDefaultBlockSize);
    fs::hfsplus::storeBe64(jib.data() + fs::hfsplus::kJibSizeOffset,
                           fs::hfsplus::kDefaultBlockSize);
    ASSERT_EQ(m_io.writeBlock(kJibAbn, jib.data(), static_cast<std::uint32_t>(jib.size())),
              fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> hdr{};
    fs::hfsplus::storeBe32(hdr.data(), fs::hfsplus::kAppleJournalMagic);
    fs::hfsplus::storeBe64(hdr.data() + fs::hfsplus::kAppleJnlStartOffset, 0x800);
    fs::hfsplus::storeBe64(hdr.data() + fs::hfsplus::kAppleJnlEndOffset, 0x800);
    ASSERT_EQ(m_io.writeBlock(kAppleJnlAbn, hdr.data(), static_cast<std::uint32_t>(hdr.size())),
              fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> scratch{};
    bool clean = false;
    ASSERT_EQ(fs::hfsplus::Journal::probeAppleJournal(m_io, kJibAbn, scratch.data(), clean),
              fs::kFsOk);
    EXPECT_TRUE(clean);

    // start != end means Apple left transactions to replay.
    fs::hfsplus::storeBe64(hdr.data() + fs::hfsplus::kAppleJnlEndOffset, 0x1000);
    ASSERT_EQ(m_io.writeBlock(kAppleJnlAbn, hdr.data(), static_cast<std::uint32_t>(hdr.size())),
              fs::kFsOk);
    ASSERT_EQ(fs::hfsplus::Journal::probeAppleJournal(m_io, kJibAbn, scratch.data(), clean),
              fs::kFsOk);
    EXPECT_FALSE(clean);
}

TEST_F(JournalTest, ProbeAppleJournalAcceptsLittleEndianHeader)
{
    static constexpr std::uint32_t kJibAbn = 210;
    static constexpr std::uint32_t kAppleJnlAbn = 211;

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> jib{};
    fs::hfsplus::storeBe32(jib.data() + fs::hfsplus::kJibFlagsOffset,
                           fs::hfsplus::kJiJournalInFsMask);
    fs::hfsplus::storeBe64(jib.data() + fs::hfsplus::kJibOffsetOffset,
                           static_cast<std::uint64_t>(kAppleJnlAbn) *
                               fs::hfsplus::kDefaultBlockSize);
    fs::hfsplus::storeBe64(jib.data() + fs::hfsplus::kJibSizeOffset,
                           fs::hfsplus::kDefaultBlockSize);
    ASSERT_EQ(m_io.writeBlock(kJibAbn, jib.data(), static_cast<std::uint32_t>(jib.size())),
              fs::kFsOk);

    // Intel Macs write the journal header little-endian.
    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> hdr{};
    const std::uint32_t magic = fs::hfsplus::kAppleJournalMagic;
    hdr[0] = static_cast<std::uint8_t>(magic & 0xFF);
    hdr[1] = static_cast<std::uint8_t>((magic >> 8) & 0xFF);
    hdr[2] = static_cast<std::uint8_t>((magic >> 16) & 0xFF);
    hdr[3] = static_cast<std::uint8_t>((magic >> 24) & 0xFF);
    hdr[fs::hfsplus::kAppleJnlStartOffset] = 0x40;
    hdr[fs::hfsplus::kAppleJnlEndOffset] = 0x40;
    ASSERT_EQ(m_io.writeBlock(kAppleJnlAbn, hdr.data(), static_cast<std::uint32_t>(hdr.size())),
              fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> scratch{};
    bool clean = false;
    ASSERT_EQ(fs::hfsplus::Journal::probeAppleJournal(m_io, kJibAbn, scratch.data(), clean),
              fs::kFsOk);
    EXPECT_TRUE(clean);
}

TEST_F(JournalTest, FormattedVolumeJournalReplaysOnMount)
{
    fs::hfsplus::HfsPlusVolume vol;
    ASSERT_EQ(vol.bind(&test::g_mockBlockDev), fs::kFsOk);
    ASSERT_EQ(vol.format(), fs::kFsOk);
    EXPECT_EQ(vol.mount(), fs::kFsOk);
    EXPECT_EQ(vol.journal().mode(), fs::hfsplus::JournalMode::Apple);
    EXPECT_FALSE(vol.journal().dirty());
    EXPECT_EQ(vol.unmount(), fs::kFsOk);
}

TEST_F(JournalTest, AppleJournalInjectFailLeavesDirtyAndReplayRestores)
{
    static constexpr std::uint32_t kJibAbn = 100;
    static constexpr std::uint32_t kJournalAbn = 101;
    static constexpr std::uint32_t kJournalBlocks = 32;
    static constexpr std::uint32_t kTargetAbn = 50;

    const std::uint64_t jOff =
        static_cast<std::uint64_t>(kJournalAbn) * fs::hfsplus::kDefaultBlockSize;
    const std::uint64_t jSize =
        static_cast<std::uint64_t>(kJournalBlocks) * fs::hfsplus::kDefaultBlockSize;

    fs::hfsplus::Journal apple;
    apple.bindApple(&m_io, kJibAbn, m_staging.data(), jOff, jSize);
    ASSERT_EQ(apple.createEmpty(), fs::kFsOk);
    EXPECT_EQ(apple.mode(), fs::hfsplus::JournalMode::Apple);
    EXPECT_FALSE(apple.dirty());

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> original{};
    original.fill(0xAA);
    ASSERT_EQ(
        m_io.writeBlock(kTargetAbn, original.data(), static_cast<std::uint32_t>(original.size())),
        fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> updated{};
    updated.fill(0xBB);

    ASSERT_EQ(apple.begin(), fs::kFsOk);
    ASSERT_EQ(
        apple.logBlock(kTargetAbn, updated.data(), static_cast<std::uint32_t>(updated.size())),
        fs::kFsOk);
    apple.setInjectFailAfterJournalWrite(true);
    EXPECT_EQ(apple.commit(), fs::kFsErrIo);
    EXPECT_TRUE(apple.dirty());

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> cleared{};
    cleared.fill(0);
    ASSERT_EQ(
        m_io.writeBlock(kTargetAbn, cleared.data(), static_cast<std::uint32_t>(cleared.size())),
        fs::kFsOk);

    apple.setInjectFailAfterJournalWrite(false);
    ASSERT_EQ(apple.replay(), fs::kFsOk);
    EXPECT_FALSE(apple.dirty());

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> restored{};
    ASSERT_EQ(
        m_io.readBlock(kTargetAbn, restored.data(), static_cast<std::uint32_t>(restored.size())),
        fs::kFsOk);
    EXPECT_EQ(std::memcmp(restored.data(), updated.data(), updated.size()), 0);
}

TEST_F(JournalTest, AppleJournalRejectsZeroChecksumHeader)
{
    static constexpr std::uint32_t kJibAbn = 100;
    static constexpr std::uint32_t kJournalAbn = 101;
    static constexpr std::uint32_t kJournalBlocks = 32;
    static constexpr std::uint32_t kTargetAbn = 50;

    const std::uint64_t jOff =
        static_cast<std::uint64_t>(kJournalAbn) * fs::hfsplus::kDefaultBlockSize;
    const std::uint64_t jSize =
        static_cast<std::uint64_t>(kJournalBlocks) * fs::hfsplus::kDefaultBlockSize;

    fs::hfsplus::Journal apple;
    apple.bindApple(&m_io, kJibAbn, m_staging.data(), jOff, jSize);
    ASSERT_EQ(apple.createEmpty(), fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> updated{};
    updated.fill(0xBB);
    ASSERT_EQ(apple.begin(), fs::kFsOk);
    ASSERT_EQ(
        apple.logBlock(kTargetAbn, updated.data(), static_cast<std::uint32_t>(updated.size())),
        fs::kFsOk);
    apple.setInjectFailAfterJournalWrite(true);
    EXPECT_EQ(apple.commit(), fs::kFsErrIo);
    EXPECT_TRUE(apple.dirty());
    apple.setInjectFailAfterJournalWrite(false);

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> cleared{};
    cleared.fill(0);
    ASSERT_EQ(
        m_io.writeBlock(kTargetAbn, cleared.data(), static_cast<std::uint32_t>(cleared.size())),
        fs::kFsOk);

    // Corrupt the on-disk journal_header checksum to exactly 0, leaving every
    // other field (including start/end/size/blhdrSize/jhdrSize) untouched and
    // internally consistent -- this is exactly the shape a bit-flip or a
    // crafted header could produce, and must no longer be treated as
    // "checksum not present".
    std::array<std::uint8_t, 4> zero{0, 0, 0, 0};
    ASSERT_EQ(m_io.writeBytes(jOff + fs::hfsplus::kAppleJnlChecksumOffset, zero.data(),
                              static_cast<std::uint32_t>(zero.size())),
              fs::kFsOk);

    EXPECT_EQ(apple.replay(), fs::kFsErrCorrupt);

    // The transaction must not have been applied: replay was refused before
    // ever touching the target block.
    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> afterReplay{};
    ASSERT_EQ(m_io.readBlock(kTargetAbn, afterReplay.data(),
                             static_cast<std::uint32_t>(afterReplay.size())),
              fs::kFsOk);
    EXPECT_EQ(std::memcmp(afterReplay.data(), cleared.data(), cleared.size()), 0);
}

TEST_F(JournalTest, AppleJournalWrappedTransactionReplays)
{
    static constexpr std::uint32_t kJibAbn = 100;
    static constexpr std::uint32_t kJournalAbn = 101;
    static constexpr std::uint32_t kJournalBlocks = 8;
    static constexpr std::uint32_t kTargetAbn = 50;

    const std::uint64_t jOff =
        static_cast<std::uint64_t>(kJournalAbn) * fs::hfsplus::kDefaultBlockSize;
    const std::uint64_t jSize =
        static_cast<std::uint64_t>(kJournalBlocks) * fs::hfsplus::kDefaultBlockSize;
    const std::uint32_t jhdr = fs::hfsplus::kAppleJnlHdrSize;
    const std::uint32_t blhdr = fs::hfsplus::kAppleBlhdrSize;
    const std::uint32_t bsize = fs::hfsplus::kDefaultBlockSize;

    fs::hfsplus::Journal apple;
    apple.bindApple(&m_io, kJibAbn, m_staging.data(), jOff, jSize);
    ASSERT_EQ(apple.createEmpty(), fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> updated{};
    updated.fill(0x5A);

    const std::uint64_t start = jSize - 2048;
    const std::uint64_t txnLen = blhdr + bsize;
    const std::uint64_t end = jhdr + ((start - jhdr + txnLen) % (jSize - jhdr));

    std::array<std::uint8_t, fs::hfsplus::kAppleBlhdrSize> hdr{};
    fs::hfsplus::storeBe16(hdr.data() + 0, 32);
    fs::hfsplus::storeBe16(hdr.data() + 2, 2);
    fs::hfsplus::storeBe32(hdr.data() + 4, static_cast<std::uint32_t>(txnLen));
    fs::hfsplus::storeBe64(hdr.data() + 16 + 16,
                           static_cast<std::uint64_t>(kTargetAbn) *
                               (fs::hfsplus::kDefaultBlockSize / fs::kSectorSize));
    fs::hfsplus::storeBe32(hdr.data() + 16 + 16 + 8, bsize);
    // block_list_header.checksum lives at offset 8; it must be a real,
    // non-zero checksum -- Journal::applyAppleTransaction() no longer treats
    // a stored 0 as "not present" (see PR #19 review finding #18).
    const std::uint32_t blhdrCk = fs::hfsplus::Journal::appleChecksum(hdr.data(), blhdr);
    fs::hfsplus::storeBe32(hdr.data() + 8, blhdrCk);

    const std::uint32_t first =
        static_cast<std::uint32_t>(std::min(static_cast<std::uint64_t>(blhdr), jSize - start));
    ASSERT_EQ(m_io.writeBytes(jOff + start, hdr.data(), first), fs::kFsOk);
    if (first < blhdr)
    {
        ASSERT_EQ(m_io.writeBytes(jOff + jhdr, hdr.data() + first, blhdr - first), fs::kFsOk);
    }

    std::uint64_t dataOff = 0;
    if (start + blhdr <= jSize)
    {
        dataOff = start + blhdr;
    }
    else
    {
        dataOff = jhdr + (blhdr - (jSize - start));
    }
    const std::uint32_t dfirst =
        static_cast<std::uint32_t>(std::min(static_cast<std::uint64_t>(bsize), jSize - dataOff));
    ASSERT_EQ(m_io.writeBytes(jOff + dataOff, updated.data(), dfirst), fs::kFsOk);
    if (dfirst < bsize)
    {
        ASSERT_EQ(m_io.writeBytes(jOff + jhdr, updated.data() + dfirst, bsize - dfirst), fs::kFsOk);
    }

    std::array<std::uint8_t, fs::hfsplus::kAppleJnlHdrSize> jh{};
    fs::hfsplus::storeBe32(jh.data(), fs::hfsplus::kAppleJournalMagic);
    fs::hfsplus::storeBe32(jh.data() + 4, fs::hfsplus::kAppleJournalEndian);
    fs::hfsplus::storeBe64(jh.data() + fs::hfsplus::kAppleJnlStartOffset, start);
    fs::hfsplus::storeBe64(jh.data() + fs::hfsplus::kAppleJnlEndOffset, end);
    fs::hfsplus::storeBe64(jh.data() + fs::hfsplus::kAppleJnlSizeOffset, jSize);
    fs::hfsplus::storeBe32(jh.data() + fs::hfsplus::kAppleJnlBlhdrSizeOffset, blhdr);
    fs::hfsplus::storeBe32(jh.data() + fs::hfsplus::kAppleJnlJhdrSizeOffset, jhdr);
    const std::uint32_t ck =
        fs::hfsplus::Journal::appleChecksum(jh.data(), fs::hfsplus::kAppleJnlJhdrSizeOffset + 4);
    fs::hfsplus::storeBe32(jh.data() + fs::hfsplus::kAppleJnlChecksumOffset, ck);
    ASSERT_EQ(m_io.writeBytes(jOff, jh.data(), static_cast<std::uint32_t>(jh.size())), fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> cleared{};
    cleared.fill(0);
    ASSERT_EQ(
        m_io.writeBlock(kTargetAbn, cleared.data(), static_cast<std::uint32_t>(cleared.size())),
        fs::kFsOk);

    ASSERT_EQ(apple.replay(), fs::kFsOk);
    EXPECT_FALSE(apple.dirty());

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> restored{};
    ASSERT_EQ(
        m_io.readBlock(kTargetAbn, restored.data(), static_cast<std::uint32_t>(restored.size())),
        fs::kFsOk);
    EXPECT_EQ(std::memcmp(restored.data(), updated.data(), updated.size()), 0);
}

TEST_F(JournalTest, ReplayPreservesForeignVolumeBlhdrSizeInsteadOfOverwriting)
{
    // P2-6: writeAppleHeader() used to unconditionally stamp ms-os's own
    // kAppleBlhdrSize/kAppleJnlHdrSize into the journal_header regardless of
    // what was actually on disk. Mount a "foreign" journal whose declared
    // blhdr_size (2048) differs from ms-os's own (1024), with one real
    // pending transaction shaped to that declared size, and confirm that
    // replaying and marking it clean preserves the volume's own declared
    // blhdr_size rather than silently rewriting it to ms-os's constant.
    static constexpr std::uint32_t kJibAbn = 100;
    static constexpr std::uint32_t kJournalAbn = 101;
    static constexpr std::uint32_t kJournalBlocks = 8;
    static constexpr std::uint32_t kTargetAbn = 50;
    static constexpr std::uint32_t kForeignBlhdrSize = 2048;

    const std::uint64_t jOff =
        static_cast<std::uint64_t>(kJournalAbn) * fs::hfsplus::kDefaultBlockSize;
    const std::uint64_t jSize =
        static_cast<std::uint64_t>(kJournalBlocks) * fs::hfsplus::kDefaultBlockSize;
    const std::uint32_t jhdr = fs::hfsplus::kAppleJnlHdrSize;
    const std::uint32_t bsize = fs::hfsplus::kDefaultBlockSize;

    fs::hfsplus::Journal apple;
    apple.bindApple(&m_io, kJibAbn, m_staging.data(), jOff, jSize);
    ASSERT_EQ(apple.createEmpty(), fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> updated{};
    updated.fill(0x5A);

    // Simple non-wrapping layout: transaction starts right after the jhdr.
    const std::uint64_t start = jhdr;
    const std::uint64_t txnLen = kForeignBlhdrSize + bsize;
    const std::uint64_t end = start + txnLen;
    ASSERT_LE(end, jSize) << "test layout must not wrap for this simplified case";

    std::array<std::uint8_t, kForeignBlhdrSize> hdr{};
    fs::hfsplus::storeBe16(hdr.data() + 2, 2);  // numBlocks: binfo[0] sentinel + 1 data block
    fs::hfsplus::storeBe32(hdr.data() + 4, static_cast<std::uint32_t>(txnLen));
    fs::hfsplus::storeBe64(hdr.data() + 16 + 16,
                           static_cast<std::uint64_t>(kTargetAbn) *
                               (fs::hfsplus::kDefaultBlockSize / fs::kSectorSize));
    fs::hfsplus::storeBe32(hdr.data() + 16 + 16 + 8, bsize);
    const std::uint32_t blhdrCk =
        fs::hfsplus::Journal::appleChecksum(hdr.data(), kForeignBlhdrSize);
    fs::hfsplus::storeBe32(hdr.data() + 8, blhdrCk);
    ASSERT_EQ(m_io.writeBytes(jOff + start, hdr.data(), static_cast<std::uint32_t>(hdr.size())),
              fs::kFsOk);
    ASSERT_EQ(m_io.writeBytes(jOff + start + kForeignBlhdrSize, updated.data(),
                              static_cast<std::uint32_t>(updated.size())),
              fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kAppleJnlHdrSize> jh{};
    fs::hfsplus::storeBe32(jh.data(), fs::hfsplus::kAppleJournalMagic);
    fs::hfsplus::storeBe32(jh.data() + 4, fs::hfsplus::kAppleJournalEndian);
    fs::hfsplus::storeBe64(jh.data() + fs::hfsplus::kAppleJnlStartOffset, start);
    fs::hfsplus::storeBe64(jh.data() + fs::hfsplus::kAppleJnlEndOffset, end);
    fs::hfsplus::storeBe64(jh.data() + fs::hfsplus::kAppleJnlSizeOffset, jSize);
    fs::hfsplus::storeBe32(jh.data() + fs::hfsplus::kAppleJnlBlhdrSizeOffset, kForeignBlhdrSize);
    fs::hfsplus::storeBe32(jh.data() + fs::hfsplus::kAppleJnlJhdrSizeOffset, jhdr);
    const std::uint32_t ck =
        fs::hfsplus::Journal::appleChecksum(jh.data(), fs::hfsplus::kAppleJnlJhdrSizeOffset + 4);
    fs::hfsplus::storeBe32(jh.data() + fs::hfsplus::kAppleJnlChecksumOffset, ck);
    ASSERT_EQ(m_io.writeBytes(jOff, jh.data(), static_cast<std::uint32_t>(jh.size())), fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> cleared{};
    ASSERT_EQ(
        m_io.writeBlock(kTargetAbn, cleared.data(), static_cast<std::uint32_t>(cleared.size())),
        fs::kFsOk);

    ASSERT_EQ(apple.replay(), fs::kFsOk);
    EXPECT_FALSE(apple.dirty());

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> restored{};
    ASSERT_EQ(
        m_io.readBlock(kTargetAbn, restored.data(), static_cast<std::uint32_t>(restored.size())),
        fs::kFsOk);
    EXPECT_EQ(std::memcmp(restored.data(), updated.data(), updated.size()), 0);

    // The volume's own declared blhdr_size must survive the "mark clean"
    // write that follows a successful replay.
    std::array<std::uint8_t, fs::hfsplus::kAppleJnlHdrSize> jhAfter{};
    ASSERT_EQ(m_io.readBytes(jOff, jhAfter.data(), static_cast<std::uint32_t>(jhAfter.size())),
              fs::kFsOk);
    EXPECT_EQ(fs::hfsplus::loadBe32(jhAfter.data() + fs::hfsplus::kAppleJnlBlhdrSizeOffset),
              kForeignBlhdrSize);
}

TEST_F(JournalTest, SecondCrashDuringReplayLeavesPartialApplyRecoverable)
{
    // Finding #24 test-gap: every existing crash-injection test interrupts
    // the ORIGINAL commit (before any home-location write happens) and then
    // lets a single, uninterrupted replay() restore everything. None cover a
    // second power loss occurring DURING replay itself -- e.g. after block 1
    // of 3 has been written back to its home location but before blocks 2-3.
    // Recovery must still make progress on a subsequent replay attempt.
    static constexpr std::uint32_t kJibAbn = 100;
    static constexpr std::uint32_t kJournalAbn = 101;
    static constexpr std::uint32_t kJournalBlocks = 32;
    static constexpr std::uint32_t kTarget1 = 50;
    static constexpr std::uint32_t kTarget2 = 51;
    static constexpr std::uint32_t kTarget3 = 52;

    const std::uint64_t jOff =
        static_cast<std::uint64_t>(kJournalAbn) * fs::hfsplus::kDefaultBlockSize;
    const std::uint64_t jSize =
        static_cast<std::uint64_t>(kJournalBlocks) * fs::hfsplus::kDefaultBlockSize;

    fs::hfsplus::Journal apple;
    apple.bindApple(&m_io, kJibAbn, m_staging.data(), jOff, jSize);
    ASSERT_EQ(apple.createEmpty(), fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> original{};
    original.fill(0xAA);
    for (std::uint32_t abn : {kTarget1, kTarget2, kTarget3})
    {
        ASSERT_EQ(
            m_io.writeBlock(abn, original.data(), static_cast<std::uint32_t>(original.size())),
            fs::kFsOk);
    }

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> updated1{};
    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> updated2{};
    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> updated3{};
    updated1.fill(0xB1);
    updated2.fill(0xB2);
    updated3.fill(0xB3);

    // Log a real 3-block transaction and let it write to the journal area,
    // but stop it before ANY home-location write happens (crash #1, at the
    // original commit -- already covered elsewhere, needed here only to get
    // a genuine multi-block pending transaction on disk).
    ASSERT_EQ(apple.begin(), fs::kFsOk);
    ASSERT_EQ(
        apple.logBlock(kTarget1, updated1.data(), static_cast<std::uint32_t>(updated1.size())),
        fs::kFsOk);
    ASSERT_EQ(
        apple.logBlock(kTarget2, updated2.data(), static_cast<std::uint32_t>(updated2.size())),
        fs::kFsOk);
    ASSERT_EQ(
        apple.logBlock(kTarget3, updated3.data(), static_cast<std::uint32_t>(updated3.size())),
        fs::kFsOk);
    apple.setInjectFailAfterJournalWrite(true);
    EXPECT_EQ(apple.commit(), fs::kFsErrIo);
    ASSERT_TRUE(apple.dirty());
    apple.setInjectFailAfterJournalWrite(false);

    // Crash #2: a first replay attempt gets interrupted partway through
    // applying the block list -- block 1 lands on its home location, then
    // the device fails writing block 2, so block 3 is never even attempted.
    const std::uint32_t sectorsPerBlock = fs::hfsplus::kDefaultBlockSize / fs::kSectorSize;
    test::g_mockDisk.writeErrorAt = static_cast<std::int32_t>(kTarget2 * sectorsPerBlock);

    EXPECT_NE(apple.replay(), fs::kFsOk);
    EXPECT_TRUE(apple.dirty()) << "an interrupted replay must not advance the journal header, "
                                  "or the un-applied remainder of the transaction is lost";

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> readBack{};
    ASSERT_EQ(
        m_io.readBlock(kTarget1, readBack.data(), static_cast<std::uint32_t>(readBack.size())),
        fs::kFsOk);
    EXPECT_EQ(std::memcmp(readBack.data(), updated1.data(), readBack.size()), 0)
        << "block 1 was applied before the injected failure and must stay applied";

    ASSERT_EQ(
        m_io.readBlock(kTarget2, readBack.data(), static_cast<std::uint32_t>(readBack.size())),
        fs::kFsOk);
    EXPECT_EQ(std::memcmp(readBack.data(), original.data(), readBack.size()), 0)
        << "block 2's write was itself interrupted and must not be torn/partial";

    ASSERT_EQ(
        m_io.readBlock(kTarget3, readBack.data(), static_cast<std::uint32_t>(readBack.size())),
        fs::kFsOk);
    EXPECT_EQ(std::memcmp(readBack.data(), original.data(), readBack.size()), 0)
        << "block 3 was never reached and must be untouched";

    // Third boot: the device is healthy again. A subsequent replay must
    // still make progress -- reapplying the whole transaction from the
    // start (including the already-correct block 1) is expected and must
    // be safe -- and fully recover every block.
    test::g_mockDisk.writeErrorAt = -1;
    ASSERT_EQ(apple.replay(), fs::kFsOk);
    EXPECT_FALSE(apple.dirty());

    ASSERT_EQ(
        m_io.readBlock(kTarget1, readBack.data(), static_cast<std::uint32_t>(readBack.size())),
        fs::kFsOk);
    EXPECT_EQ(std::memcmp(readBack.data(), updated1.data(), readBack.size()), 0);
    ASSERT_EQ(
        m_io.readBlock(kTarget2, readBack.data(), static_cast<std::uint32_t>(readBack.size())),
        fs::kFsOk);
    EXPECT_EQ(std::memcmp(readBack.data(), updated2.data(), readBack.size()), 0);
    ASSERT_EQ(
        m_io.readBlock(kTarget3, readBack.data(), static_cast<std::uint32_t>(readBack.size())),
        fs::kFsOk);
    EXPECT_EQ(std::memcmp(readBack.data(), updated3.data(), readBack.size()), 0);
}

TEST_F(JournalTest, BindAppleDisablesWhenJournalPastVolumeEnd)
{
    m_io.setTotalBlocks(256);
    const std::uint64_t volBytes =
        static_cast<std::uint64_t>(m_io.totalBlocks()) * m_io.blockSize();

    fs::hfsplus::Journal apple;
    apple.bindApple(&m_io, kInfoAbn, m_staging.data(), volBytes - 512,
                    fs::hfsplus::kAppleJnlHdrSize + fs::hfsplus::kAppleBlhdrSize + fs::kSectorSize +
                        4096);
    EXPECT_EQ(apple.mode(), fs::hfsplus::JournalMode::Disabled);
}

TEST_F(JournalTest, ReplayAppleRejectsWrappingSectorTarget)
{
    // Craft a dirty Apple transaction whose binfo sector wraps when multiplied
    // by 512, which would otherwise land the replay write on low disk offsets.
    static constexpr std::uint32_t kJibAbn = 100;
    static constexpr std::uint32_t kJournalAbn = 101;
    static constexpr std::uint32_t kJournalBlocks = 8;
    static constexpr std::uint32_t kTargetAbn = 50;

    m_io.setTotalBlocks(2048);

    const std::uint64_t jOff =
        static_cast<std::uint64_t>(kJournalAbn) * fs::hfsplus::kDefaultBlockSize;
    const std::uint64_t jSize =
        static_cast<std::uint64_t>(kJournalBlocks) * fs::hfsplus::kDefaultBlockSize;
    const std::uint32_t jhdr = fs::hfsplus::kAppleJnlHdrSize;
    const std::uint32_t blhdr = fs::hfsplus::kAppleBlhdrSize;
    const std::uint32_t bsize = fs::hfsplus::kDefaultBlockSize;

    fs::hfsplus::Journal apple;
    apple.bindApple(&m_io, kJibAbn, m_staging.data(), jOff, jSize);
    ASSERT_EQ(apple.createEmpty(), fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> payload{};
    payload.fill(0xDE);

    const std::uint64_t start = jhdr;
    const std::uint64_t txnLen = blhdr + bsize;
    const std::uint64_t end = start + txnLen;

    std::array<std::uint8_t, fs::hfsplus::kAppleBlhdrSize> hdr{};
    fs::hfsplus::storeBe16(hdr.data() + 2, 2);
    fs::hfsplus::storeBe32(hdr.data() + 4, static_cast<std::uint32_t>(txnLen));
    // sector such that sector * 512 wraps in uint64.
    const std::uint64_t hostileSector = (UINT64_MAX / fs::kSectorSize) + 1u;
    fs::hfsplus::storeBe64(hdr.data() + 16 + 16, hostileSector);
    fs::hfsplus::storeBe32(hdr.data() + 16 + 16 + 8, bsize);
    const std::uint32_t blhdrCk = fs::hfsplus::Journal::appleChecksum(hdr.data(), blhdr);
    fs::hfsplus::storeBe32(hdr.data() + 8, blhdrCk);
    ASSERT_EQ(m_io.writeBytes(jOff + start, hdr.data(), static_cast<std::uint32_t>(hdr.size())),
              fs::kFsOk);
    ASSERT_EQ(m_io.writeBytes(jOff + start + blhdr, payload.data(),
                              static_cast<std::uint32_t>(payload.size())),
              fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kAppleJnlHdrSize> jh{};
    fs::hfsplus::storeBe32(jh.data(), fs::hfsplus::kAppleJournalMagic);
    fs::hfsplus::storeBe32(jh.data() + 4, fs::hfsplus::kAppleJournalEndian);
    fs::hfsplus::storeBe64(jh.data() + fs::hfsplus::kAppleJnlStartOffset, start);
    fs::hfsplus::storeBe64(jh.data() + fs::hfsplus::kAppleJnlEndOffset, end);
    fs::hfsplus::storeBe64(jh.data() + fs::hfsplus::kAppleJnlSizeOffset, jSize);
    fs::hfsplus::storeBe32(jh.data() + fs::hfsplus::kAppleJnlBlhdrSizeOffset, blhdr);
    fs::hfsplus::storeBe32(jh.data() + fs::hfsplus::kAppleJnlJhdrSizeOffset, jhdr);
    const std::uint32_t ck =
        fs::hfsplus::Journal::appleChecksum(jh.data(), fs::hfsplus::kAppleJnlJhdrSizeOffset + 4);
    fs::hfsplus::storeBe32(jh.data() + fs::hfsplus::kAppleJnlChecksumOffset, ck);
    ASSERT_EQ(m_io.writeBytes(jOff, jh.data(), static_cast<std::uint32_t>(jh.size())), fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> sentinel{};
    sentinel.fill(0x11);
    ASSERT_EQ(
        m_io.writeBlock(kTargetAbn, sentinel.data(), static_cast<std::uint32_t>(sentinel.size())),
        fs::kFsOk);
    // Also stamp ABN 0 so a wrapped write would be visible.
    ASSERT_EQ(m_io.writeBlock(0, sentinel.data(), static_cast<std::uint32_t>(sentinel.size())),
              fs::kFsOk);

    EXPECT_EQ(apple.replay(), fs::kFsErrCorrupt);

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> readBack{};
    ASSERT_EQ(m_io.readBlock(0, readBack.data(), static_cast<std::uint32_t>(readBack.size())),
              fs::kFsOk);
    EXPECT_EQ(std::memcmp(readBack.data(), sentinel.data(), readBack.size()), 0);
}
