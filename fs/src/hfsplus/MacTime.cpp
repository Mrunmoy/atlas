#include "fs/hfsplus/MacTime.h"

#include "hal/Rtc.h"

namespace fs
{
    namespace hfsplus
    {
        namespace
        {
            bool isLeapYear(std::uint16_t year)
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

            std::uint8_t daysInMonth(std::uint16_t year, std::uint8_t month)
            {
                static constexpr std::uint8_t kDays[] = {31, 28, 31, 30, 31, 30,
                                                        31, 31, 30, 31, 30, 31};
                if (month < 1 || month > 12)
                {
                    return 0;
                }
                std::uint8_t d = kDays[month - 1];
                if (month == 2 && isLeapYear(year))
                {
                    d = 29;
                }
                return d;
            }
        }  // namespace

        std::uint32_t MacTime::fromCalendar(std::uint16_t year, std::uint8_t month,
                                            std::uint8_t day, std::uint8_t hours,
                                            std::uint8_t minutes, std::uint8_t seconds)
        {
            if (year < 1904 || month < 1 || month > 12 || day < 1 || hours > 23 || minutes > 59 ||
                seconds > 59)
            {
                return kFallback;
            }
            if (day > daysInMonth(year, month))
            {
                return kFallback;
            }

            std::uint32_t days = 0;
            for (std::uint16_t y = 1904; y < year; ++y)
            {
                days += isLeapYear(y) ? 366u : 365u;
            }
            for (std::uint8_t m = 1; m < month; ++m)
            {
                days += daysInMonth(year, m);
            }
            days += static_cast<std::uint32_t>(day - 1u);

            const std::uint64_t secs = static_cast<std::uint64_t>(days) * 86400ull +
                                       static_cast<std::uint64_t>(hours) * 3600ull +
                                       static_cast<std::uint64_t>(minutes) * 60ull +
                                       static_cast<std::uint64_t>(seconds);
            return static_cast<std::uint32_t>(secs);
        }

        std::uint32_t MacTime::now()
        {
            if (!hal::rtcIsReady())
            {
                return kFallback;
            }

            // STM32F2/F4: reading TR locks calendar shadows until DR is read.
            // Always fetch time first, then date, so midnight crossings stay coherent.
            hal::RtcTime time{};
            hal::RtcDate date{};
            hal::rtcGetTime(time);
            hal::rtcGetDate(date);

            // HAL year is offset from 2000 (0-99).
            const std::uint16_t year = static_cast<std::uint16_t>(2000u + date.year);
            return fromCalendar(year, date.month, date.day, time.hours, time.minutes, time.seconds);
        }
    }  // namespace hfsplus
}  // namespace fs
