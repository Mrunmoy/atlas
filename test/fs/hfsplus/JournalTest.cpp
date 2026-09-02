#include "MockBlockDevice.h"
#include "fs/hfsplus/BlockIo.h"
#include "fs/hfsplus/HfsPlusVolume.h"
#include "fs/hfsplus/Journal.h"
#include "fs/hfsplus/OnDisk.h"

#include <gtest/gtest.h>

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
    ASSERT_EQ(m_io.writeBlock(kTargetAbn, original.data(),
                              static_cast<std::uint32_t>(original.size())),
              fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> updated{};
    updated.fill(0x22);

    ASSERT_EQ(m_journal.begin(), fs::kFsOk);
    ASSERT_EQ(m_journal.logBlock(kTargetAbn, updated.data(),
                                 static_cast<std::uint32_t>(updated.size())),
              fs::kFsOk);
    ASSERT_EQ(m_journal.commit(), fs::kFsOk);
    EXPECT_FALSE(m_journal.dirty());

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> readBack{};
    ASSERT_EQ(m_io.readBlock(kTargetAbn, readBack.data(),
                             static_cast<std::uint32_t>(readBack.size())),
              fs::kFsOk);
    EXPECT_EQ(std::memcmp(readBack.data(), updated.data(), updated.size()), 0);
}

TEST_F(JournalTest, InjectFailLeavesDirtyAndReplayRestores)
{
    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> original{};
    original.fill(0xAA);
    ASSERT_EQ(m_io.writeBlock(kTargetAbn, original.data(),
                              static_cast<std::uint32_t>(original.size())),
              fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> updated{};
    updated.fill(0xBB);

    ASSERT_EQ(m_journal.begin(), fs::kFsOk);
    ASSERT_EQ(m_journal.logBlock(kTargetAbn, updated.data(),
                                 static_cast<std::uint32_t>(updated.size())),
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
    ASSERT_EQ(m_io.writeBlock(kTargetAbn, cleared.data(),
                              static_cast<std::uint32_t>(cleared.size())),
              fs::kFsOk);

    m_journal.setInjectFailAfterJournalWrite(false);
    ASSERT_EQ(m_journal.replay(), fs::kFsOk);
    EXPECT_FALSE(m_journal.dirty());

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> restored{};
    ASSERT_EQ(m_io.readBlock(kTargetAbn, restored.data(),
                             static_cast<std::uint32_t>(restored.size())),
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
    // Simulate dirty=1 with no JNL2 header (crash between info write and journal area).
    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> info{};
    fs::hfsplus::storeBe32(info.data(), fs::hfsplus::kJournalInfoDirty);
    ASSERT_EQ(m_io.writeBlock(kInfoAbn, info.data(), static_cast<std::uint32_t>(info.size())),
              fs::kFsOk);

    std::array<std::uint8_t, fs::hfsplus::kDefaultBlockSize> empty{};
    ASSERT_EQ(m_io.writeBlock(kJournalStartAbn, empty.data(),
                              static_cast<std::uint32_t>(empty.size())),
              fs::kFsOk);

    ASSERT_EQ(m_journal.replay(), fs::kFsOk);
    EXPECT_FALSE(m_journal.dirty());
}

TEST_F(JournalTest, FormattedVolumeJournalReplaysOnMount)
{
    fs::hfsplus::HfsPlusVolume vol;
    vol.bind(&test::g_mockBlockDev);
    ASSERT_EQ(vol.format(), fs::kFsOk);
    EXPECT_EQ(vol.mount(), fs::kFsOk);
    EXPECT_FALSE(vol.journal().dirty());
    EXPECT_EQ(vol.unmount(), fs::kFsOk);
}
