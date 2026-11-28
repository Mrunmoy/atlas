// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/power_cut.hpp"
#include "hal/sdio.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>

namespace
{
bool g_reset_fired = false;

void fake_reset()
{
    g_reset_fired = true;
}
} // namespace

class power_cut_test : public ::testing::Test
{
protected:
    void SetUp() override
    {
        g_reset_fired = false;
        ASSERT_EQ(hal::sdio_init(), hal::sdio_error::ok);
        fs::power_cut_bind(47);
        fs::power_cut_set_reset_fn(fake_reset);
    }
};

TEST_F(power_cut_test, arm_write_and_read_round_trip)
{
    ASSERT_EQ(fs::power_cut_arm(4096, 0x5A, 512), 0);
    EXPECT_TRUE(fs::power_cut_is_armed());
    EXPECT_EQ(fs::power_cut_marker_block(), 47u);

    fs::power_cut_marker m{};
    ASSERT_EQ(fs::power_cut_read_marker(m), 0);
    EXPECT_EQ(m.magic, fs::k_power_cut_magic);
    EXPECT_EQ(m.state, static_cast<std::uint32_t>(fs::power_cut_state::armed));
    EXPECT_EQ(m.nbytes, 4096u);
    EXPECT_EQ(m.pattern, 0x5Au);
    EXPECT_EQ(m.bytes_before_reset, 512u);
}

TEST_F(power_cut_test, reset_fires_after_threshold_and_marks_in_flight)
{
    ASSERT_EQ(fs::power_cut_arm(4096, 0x5A, 512), 0);
    fs::power_cut_note_written(256);
    EXPECT_FALSE(fs::power_cut_should_reset());
    fs::power_cut_reset_if_needed();
    EXPECT_FALSE(g_reset_fired);

    fs::power_cut_note_written(256);
    EXPECT_TRUE(fs::power_cut_should_reset());
    fs::power_cut_reset_if_needed();
    EXPECT_TRUE(g_reset_fired);

    fs::power_cut_marker m{};
    ASSERT_EQ(fs::power_cut_read_marker(m), 0);
    EXPECT_EQ(m.state, static_cast<std::uint32_t>(fs::power_cut_state::in_flight));
    EXPECT_TRUE(fs::power_cut_needs_evaluation());
}

TEST_F(power_cut_test, evaluate_pass_when_mounted_and_consistent)
{
    ASSERT_EQ(fs::power_cut_arm(512, 0x5A, 512), 0);
    fs::power_cut_note_written(512);
    fs::power_cut_reset_if_needed();

    bool pass = false;
    ASSERT_EQ(fs::power_cut_evaluate(true, true, &pass), 0);
    EXPECT_TRUE(pass);
    EXPECT_FALSE(fs::power_cut_needs_evaluation());
}

TEST_F(power_cut_test, evaluate_fail_when_mount_failed)
{
    ASSERT_EQ(fs::power_cut_arm(512, 0x5A, 512), 0);
    fs::power_cut_note_written(512);
    fs::power_cut_reset_if_needed();

    bool pass = true;
    ASSERT_EQ(fs::power_cut_evaluate(false, true, &pass), 0);
    EXPECT_FALSE(pass);
}

TEST_F(power_cut_test, file_consistency)
{
    std::array<std::uint8_t, 8> ok{};
    ok.fill(0x5A);
    EXPECT_TRUE(fs::power_cut_file_is_consistent(ok.data(), 8, 0x5A));
    EXPECT_TRUE(fs::power_cut_file_is_consistent(nullptr, 0, 0x5A));
    ok[3] = 0x00;
    EXPECT_FALSE(fs::power_cut_file_is_consistent(ok.data(), 8, 0x5A));
}
