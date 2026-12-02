// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

#include "elysium/sd/host_controller.hpp"

#include <array>
#include <cstdint>
#include <vector>

namespace elysium::test
{

struct recorded_command
{
    std::uint8_t index = 0;
    std::uint32_t arg = 0;
    ::elysium::sd::response_type resp = ::elysium::sd::response_type::none;
};

/// @brief Scriptable host_controller for production protocol tests.
class mock_sd_host_controller final : public ::elysium::sd::host_controller
{
public:
    std::vector<recorded_command> commands;
    bool data_clock_set = false;
    std::uint32_t begin_read_bytes = 0;
    std::uint32_t begin_write_bytes = 0;
    std::uint32_t complete_read_blocks = 0;
    std::uint32_t complete_write_blocks = 0;
    std::array<std::uint32_t, 4> response_words{};
    ::elysium::sd::error next_command_error = ::elysium::sd::error::ok;
    ::elysium::sd::error next_data_error = ::elysium::sd::error::ok;

    /// @brief OCR values returned for successive ACMD41 (index 41) commands.
    std::vector<std::uint32_t> acmd41_ocr_sequence;
    std::size_t acmd41_index = 0;

    /// @brief Optional per-command short response (key = command index).
    std::array<std::uint32_t, 64> short_response_by_cmd{};
    bool short_response_valid[64] = {};

    /// @brief Long response payload used for CMD2/CMD9.
    std::array<std::uint32_t, 4> long_response{};

    void set_short_response(std::uint8_t cmd, std::uint32_t value) noexcept
    {
        short_response_by_cmd[cmd] = value;
        short_response_valid[cmd] = true;
    }

    [[nodiscard]] ::elysium::sd::error send_command(std::uint8_t index, std::uint32_t arg,
                                                    ::elysium::sd::response_type resp) noexcept override;

    [[nodiscard]] std::uint32_t response(std::uint8_t word_index) const noexcept override;

    [[nodiscard]] ::elysium::sd::error set_data_clock() noexcept override;

    [[nodiscard]] ::elysium::sd::error begin_read_transfer(std::uint32_t byte_count) noexcept override;

    [[nodiscard]] ::elysium::sd::error complete_read_transfer(std::uint8_t* buf,
                                                              std::uint32_t block_count) noexcept override;

    [[nodiscard]] ::elysium::sd::error begin_write_transfer(std::uint32_t byte_count) noexcept override;

    [[nodiscard]] ::elysium::sd::error
    complete_write_transfer(const std::uint8_t* buf, std::uint32_t block_count) noexcept override;

    void finish_transfer() noexcept override;
    void abort_transfer() noexcept override;
};

} // namespace elysium::test
