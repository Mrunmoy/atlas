#include "fs/hfsplus/MacTime.h"

#include "MockRegisters.h"

#include <gtest/gtest.h>

namespace
{
    using fs::hfsplus::MacTime;

    class MacTimeTest : public ::testing::Test
    {
    protected:
        void SetUp() override
        {
            test::resetMockState();
        }
    };
}  // namespace

TEST_F(MacTimeTest, UnixEpochIs2082844800)
{
    EXPECT_EQ(MacTime::fromCalendar(1970, 1, 1, 0, 0, 0), MacTime::kUnixEpochOffset);
}

TEST_F(MacTimeTest, Y2kKnownValue)
{
    // 2000-01-01 00:00:00 UTC = Unix 946684800 + Mac offset.
    EXPECT_EQ(MacTime::fromCalendar(2000, 1, 1, 0, 0, 0), 3029529600u);
}

TEST_F(MacTimeTest, LeapDay2000)
{
    const std::uint32_t feb28 = MacTime::fromCalendar(2000, 2, 28, 0, 0, 0);
    const std::uint32_t feb29 = MacTime::fromCalendar(2000, 2, 29, 0, 0, 0);
    const std::uint32_t mar1 = MacTime::fromCalendar(2000, 3, 1, 0, 0, 0);
    EXPECT_EQ(feb29 - feb28, 86400u);
    EXPECT_EQ(mar1 - feb29, 86400u);
}

TEST_F(MacTimeTest, InvalidCalendarFallsBack)
{
    EXPECT_EQ(MacTime::fromCalendar(1903, 12, 31, 0, 0, 0), MacTime::kFallback);
    EXPECT_EQ(MacTime::fromCalendar(2026, 2, 30, 0, 0, 0), MacTime::kFallback);
    EXPECT_EQ(MacTime::fromCalendar(2026, 13, 1, 0, 0, 0), MacTime::kFallback);
}

TEST_F(MacTimeTest, NowUsesRtcWhenReady)
{
    test::g_rtcReady = true;
    test::g_rtcYear = 26;
    test::g_rtcMonth = 9;
    test::g_rtcDay = 6;
    test::g_rtcHours = 6;
    test::g_rtcMinutes = 18;
    test::g_rtcSeconds = 0;

    EXPECT_EQ(MacTime::now(), MacTime::fromCalendar(2026, 9, 6, 6, 18, 0));
}

TEST_F(MacTimeTest, NowReadsTimeBeforeDate)
{
    // STM32F2/F4: TR lock requires TR then DR.
    test::g_rtcReady = true;
    test::g_rtcGetOrder.clear();
    (void)MacTime::now();
    ASSERT_GE(test::g_rtcGetOrder.size(), 2u);
    EXPECT_EQ(test::g_rtcGetOrder[0], 'T');
    EXPECT_EQ(test::g_rtcGetOrder[1], 'D');
}

TEST_F(MacTimeTest, NowFallsBackWhenRtcNotReady)
{
    test::g_rtcReady = false;
    EXPECT_EQ(MacTime::now(), MacTime::kFallback);
}
