// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file spi_card.hpp
/// @brief SPI-mode SD card protocol over @ref spi_host.

#include "atlas/sd/spi_host.hpp"
#include "atlas/sd/types.hpp"

#include <cstdint>

namespace atlas::sd
{

/// @brief Runtime state for an SPI-mode SD card.
struct spi_card_state
{
    card_info info{};
    bool present = false;
    std::uint8_t last_cmd0_r1 = 0xFF;
};

/// @brief SPI-mode init (CMD0/8/ACMD41/58/16/9) — SD PLS SPI chapter behaviour.
[[nodiscard]] error initialize_spi_card(spi_host& host, spi_card_state& state) noexcept;

[[nodiscard]] error spi_read_block(spi_host& host, const spi_card_state& state, std::uint32_t block,
                                   std::uint8_t* buf) noexcept;

[[nodiscard]] error spi_write_block(spi_host& host, const spi_card_state& state,
                                    std::uint32_t block, const std::uint8_t* buf) noexcept;

[[nodiscard]] error spi_read_blocks(spi_host& host, const spi_card_state& state,
                                    std::uint32_t block, std::uint8_t* buf,
                                    std::uint32_t count) noexcept;

[[nodiscard]] error spi_write_blocks(spi_host& host, const spi_card_state& state,
                                     std::uint32_t block, const std::uint8_t* buf,
                                     std::uint32_t count) noexcept;

} // namespace atlas::sd
