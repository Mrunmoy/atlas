// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "mock_sd_host_controller.hpp"

#include <cstring>

namespace atlas::sd::test
{

::atlas::sd::error
mock_sd_host_controller::send_command(const std::uint8_t index, const std::uint32_t arg,
                                      const ::atlas::sd::response_type resp) noexcept
{
    commands.push_back({index, arg, resp});
    if (next_command_error != ::atlas::sd::error::ok)
    {
        const auto err = next_command_error;
        next_command_error = ::atlas::sd::error::ok;
        return err;
    }

    if (index == 41u && !acmd41_ocr_sequence.empty())
    {
        const std::size_t i = acmd41_index < acmd41_ocr_sequence.size()
                                  ? acmd41_index
                                  : acmd41_ocr_sequence.size() - 1;
        response_words[0] = acmd41_ocr_sequence[i];
        ++acmd41_index;
        return ::atlas::sd::error::ok;
    }

    if (resp == ::atlas::sd::response_type::long_r)
    {
        response_words = long_response;
        return ::atlas::sd::error::ok;
    }

    if (index < 64u && short_response_valid[index])
    {
        response_words[0] = short_response_by_cmd[index];
    }
    return ::atlas::sd::error::ok;
}

std::uint32_t mock_sd_host_controller::response(const std::uint8_t word_index) const noexcept
{
    if (word_index >= response_words.size())
    {
        return 0;
    }
    return response_words[word_index];
}

::atlas::sd::error mock_sd_host_controller::set_data_clock() noexcept
{
    data_clock_set = true;
    return ::atlas::sd::error::ok;
}

::atlas::sd::error
mock_sd_host_controller::begin_read_transfer(const std::uint32_t byte_count) noexcept
{
    begin_read_bytes = byte_count;
    return next_data_error;
}

::atlas::sd::error
mock_sd_host_controller::complete_read_transfer(std::uint8_t* const buf,
                                                const std::uint32_t block_count) noexcept
{
    complete_read_blocks = block_count;
    if (next_data_error != ::atlas::sd::error::ok)
    {
        return next_data_error;
    }
    if (buf != nullptr)
    {
        std::memset(buf, 0xA5, static_cast<std::size_t>(block_count) * 512u);
    }
    return ::atlas::sd::error::ok;
}

::atlas::sd::error
mock_sd_host_controller::begin_write_transfer(const std::uint32_t byte_count) noexcept
{
    begin_write_bytes = byte_count;
    return next_data_error;
}

::atlas::sd::error
mock_sd_host_controller::complete_write_transfer(const std::uint8_t* /*buf*/,
                                                 const std::uint32_t block_count) noexcept
{
    complete_write_blocks = block_count;
    return next_data_error;
}

void mock_sd_host_controller::finish_transfer() noexcept {}

void mock_sd_host_controller::abort_transfer() noexcept {}

} // namespace atlas::sd::test
