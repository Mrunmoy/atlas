// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/cache/block_cache.hpp"
#include "atlas/observability/metrics.hpp"
#include "atlas/sim/fault_block_device.hpp"
#include "atlas/sim/ram_block_device.hpp"

#include <gtest/gtest.h>

#include <array>

namespace atlas::cache
{

namespace
{

TEST(BlockCache, WriteBackCoalescesAndSyncEstablishesDurability)
{
    sim::static_ram_block_device<16U> ram;
    core::steady_stub_clock clk{0U};
    sim::fault_block_device<16U> fault(ram, &clk);
    fault.config().write_latency_us = 200U;
    fault.config().sync_latency_us = 500U;

    observability::storage_metrics metrics;
    observability::instrumented_block_device dev(fault, metrics, &clk);

    block_cache<4U> cache(dev,
                          cache_config{.policy = write_policy::write_back,
                                       .on_full = full_cache_policy::evict_and_writeback},
                          &metrics, &clk);

    std::array<uint8_t, 512> sec{};
    sec.fill(0xAAU);

    // 5 repeated writes to LBA 0 coalesce in cache -> 0 physical writes yet!
    for (int i = 0; i < 5; ++i)
    {
        sec[0] = static_cast<uint8_t>(i);
        ASSERT_EQ(cache.write_sectors(0U, 1U, sec), core::error::ok);
    }
    EXPECT_EQ(cache.dirty_count(), 1U);
    EXPECT_EQ(cache.durability(), durability_state::volatile_dirty);
    EXPECT_EQ(ram.inner().write_ops(), 0U);

    // Sync barrier flushes exactly 1 physical sector and restores durable state
    ASSERT_EQ(cache.sync(), core::error::ok);
    EXPECT_EQ(cache.dirty_count(), 0U);
    EXPECT_EQ(cache.durability(), durability_state::durable);
    EXPECT_EQ(ram.inner().write_ops(), 1U);

    const auto snap = metrics.snapshot();
    EXPECT_EQ(snap.physical_writes, 1U);
    EXPECT_EQ(snap.cache_writebacks, 1U);
    EXPECT_EQ(snap.cache_hits, 4U);
    EXPECT_EQ(metrics.latency(observability::layer_id::device).max_us(), 200U);
    EXPECT_GE(metrics.latency(observability::layer_id::sync).max_us(), 500U);
}

TEST(BlockCache, RejectBackpressureNeverDropsDirtyData)
{
    sim::static_ram_block_device<16U> ram;
    observability::storage_metrics metrics;
    block_cache<2U> cache(ram,
                          cache_config{.policy = write_policy::write_back,
                                       .on_full = full_cache_policy::reject_backpressure},
                          &metrics);

    std::array<uint8_t, 512> sec{};
    sec.fill(0x11U);
    ASSERT_EQ(cache.write_sectors(0U, 1U, sec), core::error::ok);
    ASSERT_EQ(cache.write_sectors(1U, 1U, sec), core::error::ok);

    // 3rd distinct dirty sector MUST return cache_full (never silent drop!)
    EXPECT_EQ(cache.write_sectors(2U, 1U, sec), core::error::cache_full);
    EXPECT_EQ(metrics.snapshot().cache_full_rejects, 1U);

    // Invalidate without force must refuse while dirty
    EXPECT_EQ(cache.invalidate_all(false), core::error::busy);

    // After sync, space is available again
    ASSERT_EQ(cache.sync(), core::error::ok);
    ASSERT_EQ(cache.write_sectors(2U, 1U, sec), core::error::ok);
}

TEST(BlockCache, FailedSyncMarksIndeterminateAndExplicitRecoveryClears)
{
    sim::static_ram_block_device<8U> ram;
    sim::fault_block_device<8U> fault(ram);
    observability::storage_metrics metrics;
    block_cache<2U> cache(fault, cache_config{.policy = write_policy::write_back}, &metrics);

    std::array<uint8_t, 512> sec{};
    sec.fill(0x77U);
    ASSERT_EQ(cache.write_sectors(0U, 1U, sec), core::error::ok);

    // Device fails during sync -> indeterminate durability state!
    fault.set_removed(true);
    EXPECT_EQ(cache.sync(), core::error::device_removed);
    EXPECT_EQ(cache.durability(), durability_state::indeterminate);
    EXPECT_EQ(metrics.snapshot().indeterminate_writes, 1U);

    // Explicit recovery discards unflushable dirty buffers
    ASSERT_EQ(cache.invalidate_all(true), core::error::ok);
    EXPECT_EQ(cache.durability(), durability_state::durable);
    EXPECT_EQ(metrics.snapshot().recovery_events, 1U);
}

} // namespace

} // namespace atlas::cache
