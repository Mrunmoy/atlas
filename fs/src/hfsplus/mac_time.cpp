// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/hfsplus/mac_time.hpp"

#include "hal/rtc.hpp"

namespace elysium
{
namespace fs
{
namespace hfsplus
{
namespace
{
bool is_leap_year(std::uint16_t year)
{
    if ((year % 4u) != 0u)
    {
        return false;
    }
    if ((year % 100u) != 0u)
    {
        return true;
    }
    return (year % 400u) == 0u;
}

std::uint8_t days_in_month(std::uint16_t year, std::uint8_t month)
{
    static constexpr std::uint8_t k_days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12)
    {
        return 0;
    }
    std::uint8_t d = k_days[month - 1];
    if (month == 2 && is_leap_year(year))
    {
        d = 29;
    }
    return d;
}
} // namespace

// ── convert ──────────────────────────────────────────────────
std::uint32_t mac_time::from_calendar(std::uint16_t year, std::uint8_t month, std::uint8_t day,
                                      std::uint8_t hours, std::uint8_t minutes,
                                      std::uint8_t seconds)
{
    if (year < 1904 || month < 1 || month > 12 || day < 1 || hours > 23 || minutes > 59 ||
        seconds > 59)
    {
        return k_fallback;
    }
    if (day > days_in_month(year, month))
    {
        return k_fallback;
    }

    std::uint32_t days = 0;
    for (std::uint16_t y = 1904; y < year; ++y)
    {
        days += is_leap_year(y) ? 366u : 365u;
    }
    for (std::uint8_t m = 1; m < month; ++m)
    {
        days += days_in_month(year, m);
    }
    days += static_cast<std::uint32_t>(day - 1u);

    const std::uint64_t secs =
        static_cast<std::uint64_t>(days) * 86400ull + static_cast<std::uint64_t>(hours) * 3600ull +
        static_cast<std::uint64_t>(minutes) * 60ull + static_cast<std::uint64_t>(seconds);
    return static_cast<std::uint32_t>(secs);
}

std::uint32_t mac_time::now()
{
    if (!::elysium::hal::rtc_is_ready())
    {
        return k_fallback;
    }

    // STM32F2/F4: reading TR locks calendar shadows until DR is read.
    // Always fetch time first, then date, so midnight crossings stay coherent.
    ::elysium::hal::rtc_time time{};
    ::elysium::hal::rtc_date date{};
    ::elysium::hal::rtc_get_time(time);
    ::elysium::hal::rtc_get_date(date);

    // HAL year is offset from 2000 (0-99).
    const std::uint16_t year = static_cast<std::uint16_t>(2000u + date.year);
    return from_calendar(year, date.month, date.day, time.hours, time.minutes, time.seconds);
}
} // namespace hfsplus
} // namespace fs
} // namespace elysium
