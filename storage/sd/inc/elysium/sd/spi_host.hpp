// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file spi_host.hpp
/// @brief Narrow SPI byte-pipe for SPI-mode SD card protocol (no MMIO).

#include "elysium/sd/types.hpp"

#include <cstdint>

namespace elysium::sd
{

/// @brief SPI master + CS mechanisms used by SPI-mode card protocol.
/// @note Threading: single context.
class spi_host
{
public:
    /// @brief Assert chip-select (active low on typical boards).
    virtual void select() noexcept = 0;

    /// @brief Deassert chip-select.
    virtual void deselect() noexcept = 0;

    /// @brief Clock out @p n idle bytes (0xFF) with CS inactive or as required by caller.
    virtual void idle_clocks(std::uint32_t n) noexcept = 0;

    /// @brief Full-duplex SPI transfer of one byte.
    [[nodiscard]] virtual std::uint8_t transfer(std::uint8_t tx) noexcept = 0;

    /// @brief Configure SPI for identification baud (≤400 kHz class).
    [[nodiscard]] virtual error set_init_clock() noexcept = 0;

    /// @brief Configure SPI for data-transfer baud.
    [[nodiscard]] virtual error set_data_clock() noexcept = 0;

    /// @brief Board-specific settle delay after pin/clock bring-up (preserves prior busy-wait).
    virtual void settle_after_power() noexcept = 0;

protected:
    ~spi_host() noexcept = default;
};

} // namespace elysium::sd
