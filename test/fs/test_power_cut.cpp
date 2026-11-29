// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/power_cut.hpp"
#include "hal/sdio.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>

// ── file-local ───────────────────────────────────────────────
namespace
{
bool g_reset_fired = false;

void fake_reset()
{
    g_reset_fired = true;
}
} // namespace

// ── fixture ──────────────────────────────────────────────────
class power_cut_test : public ::testing::Test
{
protected:
    void SetUp() override
    {
        g_reset_fired = false;
        ASSERT_EQ(elysium::hal::sdio_init(), elysium::hal::sdio_error::ok);
        elysium::fs::power_cut_bind(47);
        elysium::fs::power_cut_set_reset_fn(fake_reset);
    }
};

// ── cases ────────────────────────────────────────────────────
TEST_F(power_cut_test, arm_write_and_read_round_trip)
{
    ASSERT_EQ(elysium::fs::power_cut_arm(4096, 0x5A, 512), 0);
    EXPECT_TRUE(elysium::fs::power_cut_is_armed());
    EXPECT_EQ(elysium::fs::power_cut_marker_block(), 47u);

    elysium::fs::power_cut_marker m{};
    ASSERT_EQ(elysium::fs::power_cut_read_marker(m), 0);
    EXPECT_EQ(m.magic, elysium::fs::k_power_cut_magic);
    EXPECT_EQ(m.state, static_cast<std::uint32_t>(elysium::fs::power_cut_state::armed));
    EXPECT_EQ(m.nbytes, 4096u);
    EXPECT_EQ(m.pattern, 0x5Au);
    EXPECT_EQ(m.bytes_before_reset, 512u);
}

TEST_F(power_cut_test, reset_fires_after_threshold_and_marks_in_flight)
{
    ASSERT_EQ(elysium::fs::power_cut_arm(4096, 0x5A, 512), 0);
    elysium::fs::power_cut_note_written(256);
    EXPECT_FALSE(elysium::fs::power_cut_should_reset());
    elysium::fs::power_cut_reset_if_needed();
    EXPECT_FALSE(g_reset_fired);

    elysium::fs::power_cut_note_written(256);
    EXPECT_TRUE(elysium::fs::power_cut_should_reset());
    elysium::fs::power_cut_reset_if_needed();
    EXPECT_TRUE(g_reset_fired);

    elysium::fs::power_cut_marker m{};
    ASSERT_EQ(elysium::fs::power_cut_read_marker(m), 0);
    EXPECT_EQ(m.state, static_cast<std::uint32_t>(elysium::fs::power_cut_state::in_flight));
    EXPECT_TRUE(elysium::fs::power_cut_needs_evaluation());
}

TEST_F(power_cut_test, evaluate_pass_when_mounted_and_consistent)
{
    ASSERT_EQ(elysium::fs::power_cut_arm(512, 0x5A, 512), 0);
    elysium::fs::power_cut_note_written(512);
    elysium::fs::power_cut_reset_if_needed();

    bool pass = false;
    ASSERT_EQ(elysium::fs::power_cut_evaluate(true, true, &pass), 0);
    EXPECT_TRUE(pass);
    EXPECT_FALSE(elysium::fs::power_cut_needs_evaluation());
}

TEST_F(power_cut_test, evaluate_fail_when_mount_failed)
{
    ASSERT_EQ(elysium::fs::power_cut_arm(512, 0x5A, 512), 0);
    elysium::fs::power_cut_note_written(512);
    elysium::fs::power_cut_reset_if_needed();

    bool pass = true;
    ASSERT_EQ(elysium::fs::power_cut_evaluate(false, true, &pass), 0);
    EXPECT_FALSE(pass);
}

TEST_F(power_cut_test, file_consistency)
{
    std::array<std::uint8_t, 8> ok{};
    ok.fill(0x5A);
    EXPECT_TRUE(elysium::fs::power_cut_file_is_consistent(ok.data(), 8, 0x5A));
    EXPECT_TRUE(elysium::fs::power_cut_file_is_consistent(nullptr, 0, 0x5A));
    ok[3] = 0x00;
    EXPECT_FALSE(elysium::fs::power_cut_file_is_consistent(ok.data(), 8, 0x5A));
}
