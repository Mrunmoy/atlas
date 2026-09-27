#include "msos/Latency.h"

#include <gtest/gtest.h>

TEST(LatencyStats, NotesMinMaxAvgAndCount)
{
    msos::LatencyStats stats;
    stats.note(msos::LatTier::L1, 100);
    stats.note(msos::LatTier::L1, 300);
    stats.note(msos::LatTier::L1, 200);

    EXPECT_EQ(stats.l1.count, 3u);
    EXPECT_EQ(stats.l1.minUs, 100u);
    EXPECT_EQ(stats.l1.maxUs, 300u);
    EXPECT_EQ(stats.l1.avgUs(), 200u);
}

TEST(LatencyStats, SeparateTiersAndReset)
{
    msos::latencyStats().reset();
    msos::latencyStats().note(msos::LatTier::L2, 50);
    msos::latencyStats().note(msos::LatTier::L3, 5000);

    EXPECT_EQ(msos::latencyStats().l2.count, 1u);
    EXPECT_EQ(msos::latencyStats().l3.count, 1u);
    EXPECT_EQ(msos::latencyStats().l1.count, 0u);

    msos::latencyStats().reset();
    EXPECT_EQ(msos::latencyStats().l2.count, 0u);
    EXPECT_EQ(msos::latencyStats().l3.count, 0u);
}

TEST(LatencyStats, ElapsedHandlesWrap)
{
    EXPECT_EQ(msos::latElapsedUs(0xFFFFFFF0u, 0x00000010u), 0x20u);
}

TEST(LatencyStats, L1ModeTagIsWritable)
{
    msos::latencyStats().reset();
    msos::latencyStats().l1Mode = 1;
    EXPECT_EQ(msos::latencyStats().l1Mode, 1u);
    msos::latencyStats().reset();
    EXPECT_EQ(msos::latencyStats().l1Mode, 1u);
}
