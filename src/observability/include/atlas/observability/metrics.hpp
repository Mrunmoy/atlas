// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file metrics.hpp
/// @brief Zero-allocation storage observability, latency histograms, and instrumented block
/// decorator.

#pragma once

#include "atlas/block/block_device.hpp"
#include "atlas/core/error.hpp"
#include "atlas/core/time.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace atlas::observability
{

/// Storage stack layer for latency attribution.
enum class layer_id : uint8_t
{
    vfs = 0U,
    scheduler = 1U,
    filesystem = 2U,
    cache = 3U,
    device = 4U,
    sync = 5U,
    count = 6U,
};

/// Fixed-bucket latency distribution tracker (zero dynamic allocation, thread-safe atomics).
class latency_histogram
{
public:
    static constexpr std::size_t k_num_buckets = 10U;
    static constexpr std::array<uint64_t, k_num_buckets - 1U> k_upper_bounds_us = {
        10U, 50U, 100U, 500U, 1000U, 5000U, 20000U, 100000U, 500000U,
    };

    void record_us(uint64_t us) noexcept
    {
        m_count.fetch_add(1U, std::memory_order_relaxed);
        m_total_us.fetch_add(us, std::memory_order_relaxed);

        uint64_t prev_max = m_max_us.load(std::memory_order_relaxed);
        while (us > prev_max &&
               !m_max_us.compare_exchange_weak(prev_max, us, std::memory_order_relaxed))
        {
        }

        std::size_t bucket = k_num_buckets - 1U;
        for (std::size_t i = 0; i < k_upper_bounds_us.size(); ++i)
        {
            if (us <= k_upper_bounds_us[i])
            {
                bucket = i;
                break;
            }
        }
        m_buckets[bucket].fetch_add(1U, std::memory_order_relaxed);
    }

    void reset() noexcept
    {
        m_count.store(0U, std::memory_order_relaxed);
        m_total_us.store(0U, std::memory_order_relaxed);
        m_max_us.store(0U, std::memory_order_relaxed);
        for (auto& b : m_buckets)
        {
            b.store(0U, std::memory_order_relaxed);
        }
    }

    [[nodiscard]] uint64_t count() const noexcept
    {
        return m_count.load(std::memory_order_relaxed);
    }
    [[nodiscard]] uint64_t total_us() const noexcept
    {
        return m_total_us.load(std::memory_order_relaxed);
    }
    [[nodiscard]] uint64_t max_us() const noexcept
    {
        return m_max_us.load(std::memory_order_relaxed);
    }
    [[nodiscard]] uint64_t mean_us() const noexcept
    {
        const uint64_t c = count();
        return (c == 0U) ? 0U : (total_us() / c);
    }
    [[nodiscard]] uint64_t bucket_count(std::size_t idx) const noexcept
    {
        return (idx < k_num_buckets) ? m_buckets[idx].load(std::memory_order_relaxed) : 0U;
    }

private:
    std::atomic<uint64_t> m_count{0U};
    std::atomic<uint64_t> m_total_us{0U};
    std::atomic<uint64_t> m_max_us{0U};
    std::array<std::atomic<uint64_t>, k_num_buckets> m_buckets{};
};

/// Snapshot of bounded storage metrics (copyable POD for reporting).
struct metrics_snapshot
{
    uint64_t logical_reads{0U};
    uint64_t logical_writes{0U};
    uint64_t logical_read_bytes{0U};
    uint64_t logical_write_bytes{0U};
    uint64_t physical_reads{0U};
    uint64_t physical_writes{0U};
    uint64_t physical_read_bytes{0U};
    uint64_t physical_write_bytes{0U};

    uint64_t cache_hits{0U};
    uint64_t cache_misses{0U};
    uint64_t cache_evictions{0U};
    uint64_t cache_writebacks{0U};
    uint64_t cache_dirty_current{0U};
    uint64_t cache_dirty_high_water{0U};
    uint64_t cache_full_rejects{0U};

    uint64_t queue_pending_requests{0U};
    uint64_t queue_pending_bytes{0U};
    uint64_t queue_high_water{0U};
    uint64_t queue_rejects{0U};

    uint64_t sync_ops{0U};
    uint64_t timeouts{0U};
    uint64_t cancellations{0U};
    uint64_t io_errors{0U};
    uint64_t indeterminate_writes{0U};
    uint64_t recovery_events{0U};
    uint64_t handle_exhaustions{0U};

    [[nodiscard]] double cache_hit_rate() const noexcept
    {
        const uint64_t tot = cache_hits + cache_misses;
        return (tot == 0U) ? 0.0 : (static_cast<double>(cache_hits) / static_cast<double>(tot));
    }

    [[nodiscard]] double write_amplification() const noexcept
    {
        return (logical_write_bytes == 0U) ? 0.0
                                           : (static_cast<double>(physical_write_bytes) /
                                              static_cast<double>(logical_write_bytes));
    }
};

/// Caller-owned, zero-allocation atomic telemetry collector spanning all Atlas storage layers.
class storage_metrics
{
public:
    std::atomic<uint64_t> logical_reads{0U};
    std::atomic<uint64_t> logical_writes{0U};
    std::atomic<uint64_t> logical_read_bytes{0U};
    std::atomic<uint64_t> logical_write_bytes{0U};
    std::atomic<uint64_t> physical_reads{0U};
    std::atomic<uint64_t> physical_writes{0U};
    std::atomic<uint64_t> physical_read_bytes{0U};
    std::atomic<uint64_t> physical_write_bytes{0U};

    std::atomic<uint64_t> cache_hits{0U};
    std::atomic<uint64_t> cache_misses{0U};
    std::atomic<uint64_t> cache_evictions{0U};
    std::atomic<uint64_t> cache_writebacks{0U};
    std::atomic<uint64_t> cache_dirty_current{0U};
    std::atomic<uint64_t> cache_dirty_high_water{0U};
    std::atomic<uint64_t> cache_full_rejects{0U};

    std::atomic<uint64_t> queue_pending_requests{0U};
    std::atomic<uint64_t> queue_pending_bytes{0U};
    std::atomic<uint64_t> queue_high_water{0U};
    std::atomic<uint64_t> queue_rejects{0U};

    std::atomic<uint64_t> sync_ops{0U};
    std::atomic<uint64_t> timeouts{0U};
    std::atomic<uint64_t> cancellations{0U};
    std::atomic<uint64_t> io_errors{0U};
    std::atomic<uint64_t> indeterminate_writes{0U};
    std::atomic<uint64_t> recovery_events{0U};
    std::atomic<uint64_t> handle_exhaustions{0U};

    [[nodiscard]] latency_histogram& latency(layer_id layer) noexcept
    {
        return m_latencies[static_cast<std::size_t>(layer)];
    }

    [[nodiscard]] const latency_histogram& latency(layer_id layer) const noexcept
    {
        return m_latencies[static_cast<std::size_t>(layer)];
    }

    void update_high_water(std::atomic<uint64_t>& high_water, uint64_t value) noexcept
    {
        uint64_t prev = high_water.load(std::memory_order_relaxed);
        while (value > prev &&
               !high_water.compare_exchange_weak(prev, value, std::memory_order_relaxed))
        {
        }
    }

    [[nodiscard]] metrics_snapshot snapshot() const noexcept
    {
        return metrics_snapshot{
            .logical_reads = logical_reads.load(std::memory_order_relaxed),
            .logical_writes = logical_writes.load(std::memory_order_relaxed),
            .logical_read_bytes = logical_read_bytes.load(std::memory_order_relaxed),
            .logical_write_bytes = logical_write_bytes.load(std::memory_order_relaxed),
            .physical_reads = physical_reads.load(std::memory_order_relaxed),
            .physical_writes = physical_writes.load(std::memory_order_relaxed),
            .physical_read_bytes = physical_read_bytes.load(std::memory_order_relaxed),
            .physical_write_bytes = physical_write_bytes.load(std::memory_order_relaxed),
            .cache_hits = cache_hits.load(std::memory_order_relaxed),
            .cache_misses = cache_misses.load(std::memory_order_relaxed),
            .cache_evictions = cache_evictions.load(std::memory_order_relaxed),
            .cache_writebacks = cache_writebacks.load(std::memory_order_relaxed),
            .cache_dirty_current = cache_dirty_current.load(std::memory_order_relaxed),
            .cache_dirty_high_water = cache_dirty_high_water.load(std::memory_order_relaxed),
            .cache_full_rejects = cache_full_rejects.load(std::memory_order_relaxed),
            .queue_pending_requests = queue_pending_requests.load(std::memory_order_relaxed),
            .queue_pending_bytes = queue_pending_bytes.load(std::memory_order_relaxed),
            .queue_high_water = queue_high_water.load(std::memory_order_relaxed),
            .queue_rejects = queue_rejects.load(std::memory_order_relaxed),
            .sync_ops = sync_ops.load(std::memory_order_relaxed),
            .timeouts = timeouts.load(std::memory_order_relaxed),
            .cancellations = cancellations.load(std::memory_order_relaxed),
            .io_errors = io_errors.load(std::memory_order_relaxed),
            .indeterminate_writes = indeterminate_writes.load(std::memory_order_relaxed),
            .recovery_events = recovery_events.load(std::memory_order_relaxed),
            .handle_exhaustions = handle_exhaustions.load(std::memory_order_relaxed),
        };
    }

private:
    std::array<latency_histogram, static_cast<std::size_t>(layer_id::count)> m_latencies{};
};

/// RAII latency measurement helper (no-op if clock or metrics is null).
class scoped_latency final
{
public:
    scoped_latency(const core::monotonic_clock* clk, storage_metrics* metrics,
                   layer_id layer) noexcept
        : m_clk(clk)
        , m_metrics(metrics)
        , m_layer(layer)
        , m_start_us((clk != nullptr && metrics != nullptr) ? clk->now_us() : 0U)
    {
    }

    ~scoped_latency() noexcept
    {
        if (m_clk != nullptr && m_metrics != nullptr)
        {
            const uint64_t end_us = m_clk->now_us();
            const uint64_t delta = (end_us >= m_start_us) ? (end_us - m_start_us) : 0U;
            m_metrics->latency(m_layer).record_us(delta);
        }
    }

private:
    const core::monotonic_clock* m_clk;
    storage_metrics* m_metrics;
    layer_id m_layer;
    uint64_t m_start_us;
};

/// Zero-alloc block_device decorator recording physical I/O counts, bytes, errors, and device
/// latency.
class instrumented_block_device final : public block::block_device
{
public:
    instrumented_block_device(block::block_device& backend, storage_metrics& metrics,
                              const core::monotonic_clock* clk = nullptr) noexcept
        : m_backend(backend)
        , m_metrics(metrics)
        , m_clk(clk)
    {
    }

    [[nodiscard]] block::block_device_info info() const noexcept override
    {
        return m_backend.info();
    }

    [[nodiscard]] bool is_present() const noexcept override
    {
        return m_backend.is_present();
    }

    [[nodiscard]] core::error read_sectors(uint64_t lba, uint32_t count,
                                           std::span<uint8_t> out) noexcept override
    {
        const scoped_latency timer(m_clk, &m_metrics, layer_id::device);
        const core::error err = m_backend.read_sectors(lba, count, out);
        if (err == core::error::ok)
        {
            m_metrics.physical_reads.fetch_add(1U, std::memory_order_relaxed);
            m_metrics.physical_read_bytes.fetch_add(static_cast<uint64_t>(count) *
                                                        m_backend.info().sector_size,
                                                    std::memory_order_relaxed);
        }
        else
        {
            m_metrics.io_errors.fetch_add(1U, std::memory_order_relaxed);
        }
        return err;
    }

    [[nodiscard]] core::error write_sectors(uint64_t lba, uint32_t count,
                                            std::span<const uint8_t> data) noexcept override
    {
        const scoped_latency timer(m_clk, &m_metrics, layer_id::device);
        const core::error err = m_backend.write_sectors(lba, count, data);
        if (err == core::error::ok)
        {
            m_metrics.physical_writes.fetch_add(1U, std::memory_order_relaxed);
            m_metrics.physical_write_bytes.fetch_add(static_cast<uint64_t>(count) *
                                                         m_backend.info().sector_size,
                                                     std::memory_order_relaxed);
        }
        else
        {
            m_metrics.io_errors.fetch_add(1U, std::memory_order_relaxed);
        }
        return err;
    }

    [[nodiscard]] core::error sync() noexcept override
    {
        const scoped_latency timer(m_clk, &m_metrics, layer_id::sync);
        const core::error err = m_backend.sync();
        if (err == core::error::ok)
        {
            m_metrics.sync_ops.fetch_add(1U, std::memory_order_relaxed);
        }
        else
        {
            m_metrics.io_errors.fetch_add(1U, std::memory_order_relaxed);
        }
        return err;
    }

    [[nodiscard]] core::error trim(uint64_t lba, uint32_t count) noexcept override
    {
        return m_backend.trim(lba, count);
    }

private:
    block::block_device& m_backend;
    storage_metrics& m_metrics;
    const core::monotonic_clock* m_clk;
};

} // namespace atlas::observability
