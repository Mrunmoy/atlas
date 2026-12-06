// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file mac_time.hpp
/// @brief Convert between Mac epoch (1904-01-01) and Gregorian / Unix time (zero HAL coupling).

#include "atlas/core/time.hpp"

#include <cstdint>

namespace atlas::hfsplus
{

class mac_time
{
public:
    static constexpr std::uint32_t k_unix_epoch_offset = 2082844800U;
    static constexpr std::uint32_t k_fallback = 0xC0000000U;

    [[nodiscard]] static std::uint32_t from_calendar(std::uint16_t year,
                                                     std::uint8_t month,
                                                     std::uint8_t day,
                                                     std::uint8_t hours,
                                                     std::uint8_t minutes,
                                                     std::uint8_t seconds) noexcept;

    [[nodiscard]] static std::uint32_t from_unix(std::uint64_t unix_s) noexcept;

    [[nodiscard]] static std::uint32_t now(const core::wall_clock* clk = nullptr) noexcept;
};

} // namespace atlas::hfsplus
