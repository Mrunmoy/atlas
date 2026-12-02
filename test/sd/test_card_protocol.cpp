// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

/// @file test_card_protocol.cpp
/// @brief Exercises production elysium::sd::card_protocol against a mock host.

#include "elysium/sd/card.hpp"
#include "mock_sd_host_controller.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>

using elysium::sd::card_state;
using elysium::sd::error;
using elysium::sd::initialize_card;
using elysium::sd::read_block;
using elysium::sd::response_type;
using elysium::sd::write_block;
using elysium::test::mock_sd_host_controller;

TEST(sd_card_protocol, initialize_card_runs_sd2_sequence_and_parses_csd)
{
    mock_sd_host_controller host;
    host.acmd41_ocr_sequence = {0x00FF8000u, 0xC0FF8000u}; // busy, then ready+CCS
    host.set_short_response(8, 0x000001AAu);               // CMD8 R7 echo
    host.set_short_response(3, 0x00010000u);               // CMD3 RCA=1
    host.set_short_response(7, 0u);
    host.set_short_response(13, 0x00000800u); // Tran state for later waiters
    // CSD v2, C_SIZE=1 → 2048 blocks
    host.long_response = {0x40000000u, 0x00000000u, 0x00010000u, 0u};

    card_state state{};
    ASSERT_EQ(initialize_card(host, state), error::ok);
    EXPECT_TRUE(state.present);
    EXPECT_TRUE(state.info.high_capacity);
    EXPECT_EQ(state.info.rca, 1u);
    EXPECT_EQ(state.info.block_size, 512u);
    EXPECT_EQ(state.info.block_count, 2048u);
    EXPECT_TRUE(host.data_clock_set);

    // Expect CMD0, CMD8, CMD55, ACMD41, CMD55, ACMD41, CMD2, CMD3, CMD9, CMD7
    ASSERT_GE(host.commands.size(), 10u);
    EXPECT_EQ(host.commands[0].index, 0u);
    EXPECT_EQ(host.commands[0].resp, response_type::none);
    EXPECT_EQ(host.commands[1].index, 8u);
    EXPECT_EQ(host.commands[2].index, 55u);
    EXPECT_EQ(host.commands[3].index, 41u);
    EXPECT_EQ(host.commands[3].resp, response_type::r3);
}

TEST(sd_card_protocol, initialize_card_rejects_bad_cmd8_echo)
{
    mock_sd_host_controller host;
    host.set_short_response(8, 0x00000100u);
    card_state state{};
    EXPECT_EQ(initialize_card(host, state), error::unsupported);
    EXPECT_FALSE(state.present);
}

TEST(sd_card_protocol, read_block_issues_cmd17_after_arming_receive)
{
    mock_sd_host_controller host;
    host.set_short_response(17, 0u);
    host.set_short_response(13, 0x00000800u);

    card_state state{};
    state.present = true;
    state.info.high_capacity = true;
    state.info.rca = 1;
    state.info.block_count = 100;
    state.info.block_size = 512;

    std::array<std::uint8_t, 512> buf{};
    ASSERT_EQ(read_block(host, state, 7u, buf.data()), error::ok);
    EXPECT_EQ(host.begin_read_bytes, 512u);
    EXPECT_EQ(host.complete_read_blocks, 1u);
    ASSERT_FALSE(host.commands.empty());
    EXPECT_EQ(host.commands.back().index, 17u);
    EXPECT_EQ(host.commands.back().arg, 7u); // SDHC block addressing
    EXPECT_EQ(buf[0], 0xA5u);
}

TEST(sd_card_protocol, write_block_issues_cmd24_before_transmit)
{
    mock_sd_host_controller host;
    host.set_short_response(24, 0u);
    host.set_short_response(13, 0x00000800u); // Tran

    card_state state{};
    state.present = true;
    state.info.high_capacity = false;
    state.info.rca = 2;
    state.info.block_count = 100;
    state.info.block_size = 512;

    std::array<std::uint8_t, 512> buf{};
    ASSERT_EQ(write_block(host, state, 3u, buf.data()), error::ok);
    EXPECT_EQ(host.begin_write_bytes, 512u);
    EXPECT_EQ(host.complete_write_blocks, 1u);
    ASSERT_GE(host.commands.size(), 2u);
    EXPECT_EQ(host.commands[0].index, 24u);
    EXPECT_EQ(host.commands[0].arg, 3u * 512u); // SDSC byte addressing
    EXPECT_EQ(host.commands.back().index, 13u);  // wait_card_ready
    // begin_write is armed before CMD24 (host records begin_write_bytes).
}
