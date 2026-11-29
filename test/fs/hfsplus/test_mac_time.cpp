// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/hfsplus/mac_time.hpp"
#include "mock_registers.hpp"

#include <gtest/gtest.h>

// ── file-local ───────────────────────────────────────────────
namespace
{
using elysium::fs::hfsplus::mac_time;

// ── fixture ──────────────────────────────────────────────────
class mac_time_test : public ::testing::Test
{
protected:
    void SetUp() override
    {
        elysium::test::reset_mock_state();
    }
};
} // namespace

// ── cases ────────────────────────────────────────────────────
TEST_F(mac_time_test, unix_epoch_is2082844800)
{
    EXPECT_EQ(mac_time::from_calendar(1970, 1, 1, 0, 0, 0), mac_time::k_unix_epoch_offset);
}

TEST_F(mac_time_test, y2k_known_value)
{
    // 2000-01-01 00:00:00 UTC = Unix 946684800 + Mac offset.
    EXPECT_EQ(mac_time::from_calendar(2000, 1, 1, 0, 0, 0), 3029529600u);
}

TEST_F(mac_time_test, leap_day2000)
{
    const std::uint32_t feb28 = mac_time::from_calendar(2000, 2, 28, 0, 0, 0);
    const std::uint32_t feb29 = mac_time::from_calendar(2000, 2, 29, 0, 0, 0);
    const std::uint32_t mar1 = mac_time::from_calendar(2000, 3, 1, 0, 0, 0);
    EXPECT_EQ(feb29 - feb28, 86400u);
    EXPECT_EQ(mar1 - feb29, 86400u);
}

TEST_F(mac_time_test, invalid_calendar_falls_back)
{
    EXPECT_EQ(mac_time::from_calendar(1903, 12, 31, 0, 0, 0), mac_time::k_fallback);
    EXPECT_EQ(mac_time::from_calendar(2026, 2, 30, 0, 0, 0), mac_time::k_fallback);
    EXPECT_EQ(mac_time::from_calendar(2026, 13, 1, 0, 0, 0), mac_time::k_fallback);
}

TEST_F(mac_time_test, now_uses_rtc_when_ready)
{
    elysium::test::g_rtc_ready = true;
    elysium::test::g_rtc_year = 26;
    elysium::test::g_rtc_month = 9;
    elysium::test::g_rtc_day = 6;
    elysium::test::g_rtc_hours = 6;
    elysium::test::g_rtc_minutes = 18;
    elysium::test::g_rtc_seconds = 0;

    EXPECT_EQ(mac_time::now(), mac_time::from_calendar(2026, 9, 6, 6, 18, 0));
}

TEST_F(mac_time_test, now_reads_time_before_date)
{
    // STM32F2/F4: TR lock requires TR then DR.
    elysium::test::g_rtc_ready = true;
    elysium::test::g_rtc_get_order.clear();
    const std::uint32_t stamp = mac_time::now();
    ASSERT_GE(elysium::test::g_rtc_get_order.size(), 2u) << stamp;
    EXPECT_EQ(elysium::test::g_rtc_get_order[0], 'T');
    EXPECT_EQ(elysium::test::g_rtc_get_order[1], 'D');
}

TEST_F(mac_time_test, now_falls_back_when_rtc_not_ready)
{
    elysium::test::g_rtc_ready = false;
    EXPECT_EQ(mac_time::now(), mac_time::k_fallback);
}
