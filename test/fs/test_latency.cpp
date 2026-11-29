// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "elysium/latency.hpp"

#include <gtest/gtest.h>

// ── cases ────────────────────────────────────────────────────
TEST(latency_stats, notes_min_max_avg_and_count)
{
    elysium::latency_stats stats;
    stats.note(elysium::lat_tier::L1, 100);
    stats.note(elysium::lat_tier::L1, 300);
    stats.note(elysium::lat_tier::L1, 200);

    EXPECT_EQ(stats.l1.count, 3u);
    EXPECT_EQ(stats.l1.min_us, 100u);
    EXPECT_EQ(stats.l1.max_us, 300u);
    EXPECT_EQ(stats.l1.avg_us(), 200u);
}

TEST(latency_stats, separate_tiers_and_reset)
{
    elysium::shared_latency_stats().reset();
    elysium::shared_latency_stats().note(elysium::lat_tier::L2, 50);
    elysium::shared_latency_stats().note(elysium::lat_tier::L3, 5000);

    EXPECT_EQ(elysium::shared_latency_stats().l2.count, 1u);
    EXPECT_EQ(elysium::shared_latency_stats().l3.count, 1u);
    EXPECT_EQ(elysium::shared_latency_stats().l1.count, 0u);

    elysium::shared_latency_stats().reset();
    EXPECT_EQ(elysium::shared_latency_stats().l2.count, 0u);
    EXPECT_EQ(elysium::shared_latency_stats().l3.count, 0u);
}

TEST(latency_stats, elapsed_handles_wrap)
{
    EXPECT_EQ(elysium::lat_elapsed_us(0xFFFFFFF0u, 0x00000010u), 0x20u);
}

TEST(latency_stats, l1_mode_tag_is_writable)
{
    elysium::shared_latency_stats().reset();
    elysium::shared_latency_stats().l1_mode = 1;
    EXPECT_EQ(elysium::shared_latency_stats().l1_mode, 1u);
    elysium::shared_latency_stats().reset();
    EXPECT_EQ(elysium::shared_latency_stats().l1_mode, 1u);
}
