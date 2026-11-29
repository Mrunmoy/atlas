// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file mac_time.hpp
/// @brief Convert between Mac and Unix time.

// HFS+ Mac epoch timestamps (seconds since 1904-01-01 00:00:00 UTC).
// Reads wall time from HAL RTC when ready; otherwise returns a fixed fallback.

#include <cstdint>

namespace elysium
{
namespace fs
{
namespace hfsplus
{
/// @brief Converts calendar dates to the Mac epoch.
class mac_time
{
public:
    /// @brief Classic HFS+/TN1150: Unix epoch is this many seconds after Mac epoch.
    // ── constants ────────────────────────────────────────────
    static constexpr std::uint32_t k_unix_epoch_offset = 2082844800u;

    /// @brief Used when RTC is not ready (host stubs, early boot).
    static constexpr std::uint32_t k_fallback = 0xC0000000u;

    /// @brief Convert a Gregorian calendar instant to Mac epoch seconds (uint32 wrap). year is full
    /// (e.g. 2026). month 1-12, day 1-31, hours 0-23, etc.
    /// @param year Calendar year.
    /// @param month Month, from 1 to 12.
    /// @param day Day of the month.
    /// @param hours Hour.
    /// @param minutes Minute.
    /// @param seconds Seconds since the Mac epoch.
    /// @return The Mac epoch time.
    // ── convert ──────────────────────────────────────────────
    static std::uint32_t from_calendar(std::uint16_t year, std::uint8_t month, std::uint8_t day,
                                       std::uint8_t hours, std::uint8_t minutes,
                                       std::uint8_t seconds);

    /// @brief Current Mac time from RTC, or k_fallback if !::elysium::hal::rtc_is_ready().
    /// @return The time value.
    [[nodiscard]] static std::uint32_t now();
};
} // namespace hfsplus
} // namespace fs
} // namespace elysium
