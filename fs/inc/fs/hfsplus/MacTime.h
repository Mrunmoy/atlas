#pragma once

// HFS+ Mac epoch timestamps (seconds since 1904-01-01 00:00:00 UTC).
// Reads wall time from HAL RTC when ready; otherwise returns a fixed fallback.

#include <cstdint>

namespace fs
{
    namespace hfsplus
    {
        class MacTime
        {
        public:
            // Classic HFS+/TN1150: Unix epoch is this many seconds after Mac epoch.
            static constexpr std::uint32_t kUnixEpochOffset = 2082844800u;

            // Used when RTC is not ready (host stubs, early boot).
            static constexpr std::uint32_t kFallback = 0xC0000000u;

            // Convert a Gregorian calendar instant to Mac epoch seconds (uint32 wrap).
            // year is full (e.g. 2026). month 1-12, day 1-31, hours 0-23, etc.
            static std::uint32_t fromCalendar(std::uint16_t year, std::uint8_t month,
                                             std::uint8_t day, std::uint8_t hours,
                                             std::uint8_t minutes, std::uint8_t seconds);

            // Current Mac time from RTC, or kFallback if !hal::rtcIsReady().
            static std::uint32_t now();
        };
    }  // namespace hfsplus
}  // namespace fs
