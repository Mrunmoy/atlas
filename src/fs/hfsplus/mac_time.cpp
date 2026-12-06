// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/hfsplus/mac_time.hpp"

namespace atlas::hfsplus
{

namespace
{

[[nodiscard]] bool is_leap_year(std::uint16_t year) noexcept
{
    if ((year % 4U) != 0U)
    {
        return false;
    }
    if ((year % 100U) != 0U)
    {
        return true;
    }
    return (year % 400U) == 0U;
}

[[nodiscard]] std::uint8_t days_in_month(std::uint16_t year, std::uint8_t month) noexcept
{
    static constexpr std::uint8_t k_days[] = {31U, 28U, 31U, 30U, 31U, 30U,
                                              31U, 31U, 30U, 31U, 30U, 31U};
    if (month < 1U || month > 12U)
    {
        return 0U;
    }
    std::uint8_t d = k_days[month - 1U];
    if (month == 2U && is_leap_year(year))
    {
        d = 29U;
    }
    return d;
}

} // namespace

std::uint32_t mac_time::from_calendar(std::uint16_t year,
                                      std::uint8_t month,
                                      std::uint8_t day,
                                      std::uint8_t hours,
                                      std::uint8_t minutes,
                                      std::uint8_t seconds) noexcept
{
    if (year < 1904U || month < 1U || month > 12U || day < 1U || hours > 23U || minutes > 59U ||
        seconds > 59U)
    {
        return k_fallback;
    }
    if (day > days_in_month(year, month))
    {
        return k_fallback;
    }

    std::uint32_t days = 0U;
    for (std::uint16_t y = 1904U; y < year; ++y)
    {
        days += is_leap_year(y) ? 366U : 365U;
    }
    for (std::uint8_t m = 1U; m < month; ++m)
    {
        days += days_in_month(year, m);
    }
    days += static_cast<std::uint32_t>(day - 1U);

    const std::uint64_t secs = static_cast<std::uint64_t>(days) * 86400ULL +
                               static_cast<std::uint64_t>(hours) * 3600ULL +
                               static_cast<std::uint64_t>(minutes) * 60ULL +
                               static_cast<std::uint64_t>(seconds);
    return static_cast<std::uint32_t>(secs);
}

std::uint32_t mac_time::from_unix(std::uint64_t unix_s) noexcept
{
    return static_cast<std::uint32_t>(unix_s + k_unix_epoch_offset);
}

std::uint32_t mac_time::now(const core::wall_clock* clk) noexcept
{
    if (clk == nullptr)
    {
        return k_fallback;
    }
    const std::uint64_t unix_s = clk->unix_time_s();
    return (unix_s == 0U) ? k_fallback : from_unix(unix_s);
}

} // namespace atlas::hfsplus
