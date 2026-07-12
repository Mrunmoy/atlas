#include <gtest/gtest.h>

#include <cstring>

#include "fs/CrashDumpStorage.h"
#include "hal/Sdio.h"

namespace test
{
    void setMockSdioWriteErrorAt(std::int32_t block);
}

class CrashDumpStorageTest : public ::testing::Test
{
protected:
    static constexpr std::uint32_t kStartBlock = 100;

    void SetUp() override
    {
        // Reset mock disk
        hal::sdioInit();

        fs::crashDumpStorageInit(kStartBlock);
    }

    fs::CrashDumpEntry makeEntry(std::uint32_t tick, std::uint32_t threadId, const char *threadName,
                                 const char *faultType)
    {
        fs::CrashDumpEntry entry;
        std::memset(&entry, 0, sizeof(entry));
        entry.tick = tick;
        entry.threadId = threadId;
        std::strncpy(entry.threadName, threadName, sizeof(entry.threadName) - 1);
        std::strncpy(entry.faultType, faultType, sizeof(entry.faultType) - 1);
        entry.pc = 0x08001000 + tick;
        entry.lr = 0x08002000 + tick;
        entry.sp = 0x20010000;
        return entry;
    }
};

TEST_F(CrashDumpStorageTest, InitialCountIsZero)
{
    EXPECT_EQ(fs::crashDumpCount(), 0u);
}

TEST_F(CrashDumpStorageTest, InitRejectsStartBlockThatWouldOverflowRange)
{
    fs::crashDumpStorageInit(0xFFFFFFFFu - fs::kCrashDumpSectors + 1u);

    fs::CrashDumpEntry entry = makeEntry(1000, 2, "thread-a", "HardFault");
    EXPECT_NE(fs::crashDumpWrite(&entry), 0);
    EXPECT_EQ(fs::crashDumpCount(), 0u);
}

TEST_F(CrashDumpStorageTest, WriteOneDump)
{
    fs::CrashDumpEntry entry = makeEntry(1000, 2, "thread-a", "HardFault");

    EXPECT_EQ(fs::crashDumpWrite(&entry), 0);
    EXPECT_EQ(fs::crashDumpCount(), 1u);
}

TEST_F(CrashDumpStorageTest, WriteAndReadBack)
{
    fs::CrashDumpEntry entry = makeEntry(5000, 3, "app", "BusFault");

    ASSERT_EQ(fs::crashDumpWrite(&entry), 0);

    fs::CrashDumpEntry readBack;
    ASSERT_EQ(fs::crashDumpRead(0, &readBack), 0);

    EXPECT_EQ(readBack.tick, 5000u);
    EXPECT_EQ(readBack.threadId, 3u);
    EXPECT_STREQ(readBack.threadName, "app");
    EXPECT_STREQ(readBack.faultType, "BusFault");
    EXPECT_EQ(readBack.pc, 0x08001000u + 5000u);
}

TEST_F(CrashDumpStorageTest, WriteMultipleDumps)
{
    for (std::uint32_t i = 0; i < 5; ++i)
    {
        fs::CrashDumpEntry entry = makeEntry(i * 100, i + 1, "thr", "Fault");
        ASSERT_EQ(fs::crashDumpWrite(&entry), 0);
    }

    EXPECT_EQ(fs::crashDumpCount(), 5u);

    // Read them back in order
    for (std::uint32_t i = 0; i < 5; ++i)
    {
        fs::CrashDumpEntry readBack;
        ASSERT_EQ(fs::crashDumpRead(i, &readBack), 0);
        EXPECT_EQ(readBack.tick, i * 100);
    }
}

TEST_F(CrashDumpStorageTest, RingBufferWraps)
{
    // Fill all 31 slots
    for (std::uint32_t i = 0; i < fs::kCrashDumpMaxEntries; ++i)
    {
        fs::CrashDumpEntry entry = makeEntry(i, 1, "thr", "HF");
        ASSERT_EQ(fs::crashDumpWrite(&entry), 0);
    }

    EXPECT_EQ(fs::crashDumpCount(), fs::kCrashDumpMaxEntries);

    // Write one more (should overwrite oldest)
    fs::CrashDumpEntry extra = makeEntry(9999, 1, "thr", "HF");
    ASSERT_EQ(fs::crashDumpWrite(&extra), 0);

    // Count stays at max
    EXPECT_EQ(fs::crashDumpCount(), fs::kCrashDumpMaxEntries);

    // Oldest should now be tick=1 (the original index 0 was overwritten)
    fs::CrashDumpEntry oldest;
    ASSERT_EQ(fs::crashDumpRead(0, &oldest), 0);
    EXPECT_EQ(oldest.tick, 1u);

    // Newest should be tick=9999
    fs::CrashDumpEntry newest;
    ASSERT_EQ(fs::crashDumpRead(fs::kCrashDumpMaxEntries - 1, &newest), 0);
    EXPECT_EQ(newest.tick, 9999u);
}

TEST_F(CrashDumpStorageTest, ReadInvalidIndexFails)
{
    fs::CrashDumpEntry entry;
    EXPECT_NE(fs::crashDumpRead(0, &entry), 0);  // No entries yet
    EXPECT_NE(fs::crashDumpRead(99, &entry), 0);
}

TEST_F(CrashDumpStorageTest, ClearDumps)
{
    fs::CrashDumpEntry entry = makeEntry(100, 1, "thr", "HF");
    ASSERT_EQ(fs::crashDumpWrite(&entry), 0);
    ASSERT_EQ(fs::crashDumpCount(), 1u);

    EXPECT_EQ(fs::crashDumpClear(), 0);
    EXPECT_EQ(fs::crashDumpCount(), 0u);
}

TEST_F(CrashDumpStorageTest, PersistsAcrossReinit)
{
    fs::CrashDumpEntry entry = makeEntry(4242, 5, "svc", "MemManage");
    ASSERT_EQ(fs::crashDumpWrite(&entry), 0);

    // Re-init (simulates reboot)
    fs::crashDumpStorageInit(kStartBlock);

    EXPECT_EQ(fs::crashDumpCount(), 1u);

    fs::CrashDumpEntry readBack;
    ASSERT_EQ(fs::crashDumpRead(0, &readBack), 0);
    EXPECT_EQ(readBack.tick, 4242u);
    EXPECT_STREQ(readBack.faultType, "MemManage");
}

TEST_F(CrashDumpStorageTest, HeaderWriteFailureDoesNotAdvanceInMemoryCount)
{
    fs::CrashDumpEntry entry = makeEntry(111, 1, "svc", "HardFault");
    ASSERT_EQ(fs::crashDumpWrite(&entry), 0);
    ASSERT_EQ(fs::crashDumpCount(), 1u);

    test::setMockSdioWriteErrorAt(static_cast<std::int32_t>(kStartBlock));

    fs::CrashDumpEntry second = makeEntry(222, 2, "svc", "BusFault");
    EXPECT_NE(fs::crashDumpWrite(&second), 0);
    EXPECT_EQ(fs::crashDumpCount(), 1u);

    test::setMockSdioWriteErrorAt(-1);
}

TEST_F(CrashDumpStorageTest, CorruptHeaderResets)
{
    // Write some dumps
    fs::CrashDumpEntry entry = makeEntry(100, 1, "thr", "HF");
    ASSERT_EQ(fs::crashDumpWrite(&entry), 0);

    // Corrupt the header sector by zeroing it
    std::uint8_t zeroBuf[512];
    std::memset(zeroBuf, 0, 512);
    hal::sdioWriteBlock(kStartBlock, zeroBuf);

    // Re-init should detect corruption and reset
    fs::crashDumpStorageInit(kStartBlock);
    EXPECT_EQ(fs::crashDumpCount(), 0u);
}

TEST_F(CrashDumpStorageTest, NullEntryFails)
{
    EXPECT_NE(fs::crashDumpWrite(nullptr), 0);
}

TEST_F(CrashDumpStorageTest, WritePreservesAllFields)
{
    fs::CrashDumpEntry entry;
    std::memset(&entry, 0, sizeof(entry));
    entry.tick = 12345;
    entry.threadId = 7;
    std::strcpy(entry.threadName, "my-thread");
    std::strcpy(entry.faultType, "UsageFault");
    entry.pc = 0x08004000;
    entry.lr = 0x08004100;
    entry.sp = 0x20018000;
    entry.faultRegs[0] = 0xDEAD0001;
    entry.faultRegs[1] = 0xDEAD0002;
    entry.faultRegs[2] = 0xDEAD0003;
    entry.faultRegs[3] = 0xDEAD0004;

    ASSERT_EQ(fs::crashDumpWrite(&entry), 0);

    fs::CrashDumpEntry readBack;
    ASSERT_EQ(fs::crashDumpRead(0, &readBack), 0);

    EXPECT_EQ(readBack.tick, 12345u);
    EXPECT_EQ(readBack.threadId, 7u);
    EXPECT_STREQ(readBack.threadName, "my-thread");
    EXPECT_STREQ(readBack.faultType, "UsageFault");
    EXPECT_EQ(readBack.pc, 0x08004000u);
    EXPECT_EQ(readBack.lr, 0x08004100u);
    EXPECT_EQ(readBack.sp, 0x20018000u);
    EXPECT_EQ(readBack.faultRegs[0], 0xDEAD0001u);
    EXPECT_EQ(readBack.faultRegs[1], 0xDEAD0002u);
    EXPECT_EQ(readBack.faultRegs[2], 0xDEAD0003u);
    EXPECT_EQ(readBack.faultRegs[3], 0xDEAD0004u);
}
