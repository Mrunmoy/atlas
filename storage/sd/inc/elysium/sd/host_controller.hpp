// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file host_controller.hpp
/// @brief Narrow SD host-controller operations for the portable card protocol.
/// @note No MMIO, no HAL, no kernel. Implemented by board HAL (e.g. F407 SDIO).

#include "elysium/sd/types.hpp"

#include <cstdint>

namespace elysium::sd
{

/// @brief Expected command response shape (SD PLS simplified spec response types).
enum class response_type : std::uint8_t
{
    none,    ///< No response (e.g. CMD0).
    short_r, ///< 48-bit response with CRC (R1/R6/R7).
    r3,      ///< 48-bit OCR response without CRC (ACMD41).
    long_r,  ///< 136-bit response (CID/CSD).
};

/// @brief Hardware mechanisms only: command engine + data path.
/// @note Threading: single context. Protocol owns sequencing.
class host_controller
{
public:
    /// @brief Issue a command and wait for command-path completion.
    [[nodiscard]] virtual error send_command(std::uint8_t index, std::uint32_t arg,
                                             response_type resp) noexcept = 0;

    /// @brief Read a response word after a successful @ref send_command.
    /// @param word_index 0 = RESP1 … 3 = RESP4 (long responses).
    [[nodiscard]] virtual std::uint32_t response(std::uint8_t word_index) const noexcept = 0;

    /// @brief Switch from identification clock to data-transfer clock (1-bit).
    [[nodiscard]] virtual error set_data_clock() noexcept = 0;

    /// @brief Arm the receive data path (DTIMER/DLEN/DCTRL and optional DMA).
    /// @note Call before CMD17/CMD18 on this controller (RM0090 data-path order).
    [[nodiscard]] virtual error begin_read_transfer(std::uint32_t byte_count) noexcept = 0;

    /// @brief Complete a previously armed read into @p buf (@p block_count × 512).
    [[nodiscard]] virtual error complete_read_transfer(std::uint8_t* buf,
                                                       std::uint32_t block_count) noexcept = 0;

    /// @brief Arm the transmit data path after CMD24/CMD25.
    [[nodiscard]] virtual error begin_write_transfer(std::uint32_t byte_count) noexcept = 0;

    /// @brief Push @p block_count blocks and wait for data-path completion.
    [[nodiscard]] virtual error complete_write_transfer(const std::uint8_t* buf,
                                                        std::uint32_t block_count) noexcept = 0;

    /// @brief Disable the data path and clear data status after a successful transfer.
    virtual void finish_transfer() noexcept = 0;

    /// @brief Abort and drain the data path after an error.
    virtual void abort_transfer() noexcept = 0;

protected:
    ~host_controller() noexcept = default;
};

} // namespace elysium::sd
