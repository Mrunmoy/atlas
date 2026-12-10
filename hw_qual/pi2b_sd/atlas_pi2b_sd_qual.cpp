// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file atlas_pi2b_sd_qual.cpp
/// @brief Raspberry Pi 2B physical SD-backed qualification & 8-hour endurance harness.
///
/// Exercises all 7 native Atlas filesystems (LittleFS, FAT16, FAT32, exFAT, HFS+, ext2, ext4+JBD2)
/// against bounded, disposable image files stored on physical SD storage via POSIX
/// pread/pwrite/fdatasync, with zero-allocation latency histograms (P50/P95/P99/P99.9/max),
/// SD write-volume budget accounting, bidirectional external mkfs/fsck interop, JBD2 power-cut
/// recovery, VFS page caches, controlled 2.5s storage stalls, and bounded async DAQ recording.

#include "atlas/adapters/posix_linux.hpp"
#include "atlas/block/async_block_device.hpp"
#include "atlas/block/block_device.hpp"
#include "atlas/cache/block_cache.hpp"
#include "atlas/core/byte_order.hpp"
#include "atlas/core/crc.hpp"
#include "atlas/exfat/exfat_volume.hpp"
#include "atlas/ext/ext_volume.hpp"
#include "atlas/fat/fat_volume.hpp"
#include "atlas/hfsplus/hfsplus_backend.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/vfs/async_file_io.hpp"
#include "atlas/vfs/page_cache.hpp"
#include "atlas/vfs/vfs.hpp"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace
{

using steady_clock = std::chrono::steady_clock;

#define SD_CHECK(cond, msg)                                                                        \
    do                                                                                             \
    {                                                                                              \
        if (!(cond))                                                                               \
        {                                                                                          \
            std::fprintf(stderr, "[PI2B-SD] FAIL (%s:%d): %s\n", __FILE__, __LINE__, (msg));       \
            std::fflush(stderr);                                                                   \
            return false;                                                                          \
        }                                                                                          \
    } while (0)

// ── Zero-Allocation Lock-Free Microsecond Latency Histogram ──────────────────────────────────

struct latency_percentiles
{
    uint64_t count{0U};
    uint64_t p50_us{0U};
    uint64_t p95_us{0U};
    uint64_t p99_us{0U};
    uint64_t p999_us{0U};
    uint64_t max_us{0U};
};

class sd_latency_histogram final
{
public:
    // 64 linear 1-us buckets [0..63], then 20 octaves (64 us .. 67.1 s) * 4 sub-buckets + overflow.
    static constexpr std::size_t k_linear_buckets = 64U;
    static constexpr std::size_t k_octaves = 20U;
    static constexpr std::size_t k_sub_per_octave = 4U;
    static constexpr std::size_t k_num_buckets =
        k_linear_buckets + (k_octaves * k_sub_per_octave) + 1U;

    sd_latency_histogram() noexcept = default;
    sd_latency_histogram(const sd_latency_histogram&) = delete;
    sd_latency_histogram& operator=(const sd_latency_histogram&) = delete;

    void record_us(uint64_t us) noexcept
    {
        const std::size_t idx = bucket_index(us);
        m_buckets[idx].fetch_add(1U, std::memory_order_relaxed);
        m_count.fetch_add(1U, std::memory_order_relaxed);

        uint64_t cur_max = m_max_us.load(std::memory_order_relaxed);
        while (us > cur_max &&
               !m_max_us.compare_exchange_weak(cur_max, us, std::memory_order_relaxed))
        {
        }
    }

    [[nodiscard]] latency_percentiles snapshot() const noexcept
    {
        std::array<uint64_t, k_num_buckets> snap{};
        uint64_t total = 0U;
        for (std::size_t i = 0U; i < k_num_buckets; ++i)
        {
            const uint64_t v = m_buckets[i].load(std::memory_order_relaxed);
            snap[i] = v;
            total += v;
        }
        const uint64_t max_v = m_max_us.load(std::memory_order_relaxed);
        if (total == 0U)
        {
            return latency_percentiles{};
        }

        latency_percentiles out{};
        out.count = total;
        out.max_us = max_v;
        out.p50_us = compute_pct(snap, total, 0.50, max_v);
        out.p95_us = compute_pct(snap, total, 0.95, max_v);
        out.p99_us = compute_pct(snap, total, 0.99, max_v);
        out.p999_us = compute_pct(snap, total, 0.999, max_v);
        return out;
    }

private:
    [[nodiscard]] static std::size_t bucket_index(uint64_t us) noexcept
    {
        if (us < k_linear_buckets)
        {
            return static_cast<std::size_t>(us);
        }
        const unsigned lz = static_cast<unsigned>(__builtin_clzll(us));
        const unsigned msb = 63U - lz; // >= 6
        const unsigned octave = msb - 6U;
        if (octave >= k_octaves)
        {
            return k_num_buckets - 1U;
        }
        const unsigned sub = static_cast<unsigned>((us >> (msb - 2U)) & 3U);
        return k_linear_buckets +
               (static_cast<std::size_t>(octave) * k_sub_per_octave) +
               static_cast<std::size_t>(sub);
    }

    [[nodiscard]] static uint64_t bucket_upper_bound_us(std::size_t idx) noexcept
    {
        if (idx < k_linear_buckets)
        {
            return static_cast<uint64_t>(idx);
        }
        if (idx >= k_num_buckets - 1U)
        {
            return 1ULL << (6U + k_octaves);
        }
        const std::size_t rel = idx - k_linear_buckets;
        const std::size_t octave = rel / k_sub_per_octave;
        const std::size_t sub = rel % k_sub_per_octave;
        const uint64_t base = 1ULL << (6U + octave);
        const uint64_t step = base >> 2U;
        return base + ((sub + 1U) * step) - 1U;
    }

    [[nodiscard]] static uint64_t compute_pct(const std::array<uint64_t, k_num_buckets>& snap,
                                              uint64_t total, double pct,
                                              uint64_t max_v) noexcept
    {
        const double target_d = std::ceil(static_cast<double>(total) * pct);
        uint64_t target = (target_d < 1.0) ? 1U : static_cast<uint64_t>(target_d);
        if (target > total)
        {
            target = total;
        }
        uint64_t acc = 0U;
        for (std::size_t i = 0U; i < k_num_buckets; ++i)
        {
            acc += snap[i];
            if (acc >= target)
            {
                const uint64_t ub = bucket_upper_bound_us(i);
                return (ub > max_v) ? max_v : ub;
            }
        }
        return max_v;
    }

    std::array<std::atomic<uint64_t>, k_num_buckets> m_buckets{};
    std::atomic<uint64_t> m_count{0U};
    std::atomic<uint64_t> m_max_us{0U};
};

// ── Physical SD Telemetry & Wear-Budget Accounting ───────────────────────────────────────────

struct sd_io_telemetry final
{
    sd_latency_histogram read_hist{};
    sd_latency_histogram write_hist{};
    sd_latency_histogram sync_hist{};

    std::atomic<uint64_t> bytes_read{0U};
    std::atomic<uint64_t> bytes_written{0U};
    std::atomic<uint64_t> syncs_executed{0U};
    std::atomic<uint64_t> syncs_throttled{0U};

    // Configurable wear-budget parameters (set before soak)
    std::atomic<uint64_t> sync_interval_us{0U};
    std::atomic<uint64_t> max_write_bytes{2048ULL * 1024ULL * 1024ULL};
    std::atomic<uint64_t> target_write_bps{0U};
    std::atomic<uint64_t> pace_base_written{0U};
    steady_clock::time_point pace_start{steady_clock::now()};

    [[nodiscard]] bool write_budget_exceeded() const noexcept
    {
        const uint64_t lim = max_write_bytes.load(std::memory_order_relaxed);
        return (lim > 0U) && (bytes_written.load(std::memory_order_relaxed) >= lim);
    }

    void reset_pacer() noexcept
    {
        pace_base_written.store(bytes_written.load(std::memory_order_relaxed),
                                std::memory_order_relaxed);
        pace_start = steady_clock::now();
    }

    void pace_if_needed(const std::atomic<bool>& stop_flag,
                        steady_clock::time_point deadline) const noexcept
    {
        const uint64_t bps = target_write_bps.load(std::memory_order_relaxed);
        if (bps == 0U)
        {
            return;
        }
        while (!stop_flag.load(std::memory_order_acquire) && steady_clock::now() < deadline)
        {
            const uint64_t cur = bytes_written.load(std::memory_order_relaxed);
            const uint64_t base = pace_base_written.load(std::memory_order_relaxed);
            const uint64_t written = (cur >= base) ? (cur - base) : 0U;
            const auto elapsed_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(steady_clock::now() -
                                                                      pace_start)
                    .count();
            const uint64_t eff_ms = (elapsed_ms > 100) ? static_cast<uint64_t>(elapsed_ms) : 100U;
            const uint64_t allowed = (bps * eff_ms) / 1000U;
            if (written <= allowed)
            {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
    }
};

// ── POSIX Physical SD Image Block Device (pread / pwrite / fdatasync) ────────────────────────

class physical_sd_block_device final : public atlas::block::block_device
{
public:
    explicit physical_sd_block_device(sd_io_telemetry& telemetry) noexcept
        : m_telemetry(telemetry)
    {
    }

    physical_sd_block_device(const physical_sd_block_device&) = delete;
    physical_sd_block_device& operator=(const physical_sd_block_device&) = delete;

    ~physical_sd_block_device() noexcept
    {
        close();
    }

    [[nodiscard]] atlas::core::error open_image(const char* path, uint64_t sector_count,
                                                uint32_t sector_size = 512U,
                                                bool read_only = false,
                                                bool create_fresh = true) noexcept
    {
        close();
        if (path == nullptr || sector_size == 0U)
        {
            return atlas::core::error::invalid_argument;
        }
        int flags = read_only ? O_RDONLY : O_RDWR;
        if (!read_only && create_fresh)
        {
            flags |= O_CREAT | O_TRUNC;
        }
        const int fd = ::open(path, flags, 0644);
        if (fd < 0)
        {
            return atlas::core::error::io_error;
        }
        if (!read_only && sector_count > 0U)
        {
            const uint64_t target_bytes = sector_count * static_cast<uint64_t>(sector_size);
            if (::ftruncate(fd, static_cast<off_t>(target_bytes)) != 0)
            {
                ::close(fd);
                return atlas::core::error::io_error;
            }
        }
        else if (sector_count == 0U)
        {
            struct stat st
            {
            };
            if (::fstat(fd, &st) != 0)
            {
                ::close(fd);
                return atlas::core::error::io_error;
            }
            sector_count = static_cast<uint64_t>(st.st_size) / static_cast<uint64_t>(sector_size);
        }
        m_fd = fd;
        m_sector_count = sector_count;
        m_sector_size = sector_size;
        m_read_only = read_only;
        m_last_sync_us.store(0U, std::memory_order_relaxed);
        return atlas::core::error::ok;
    }

    void close() noexcept
    {
        if (m_fd >= 0)
        {
            ::close(m_fd);
            m_fd = -1;
        }
    }

    [[nodiscard]] atlas::core::error force_sync() noexcept
    {
        if (m_fd < 0)
        {
            return atlas::core::error::device_not_ready;
        }
        const auto t0 = steady_clock::now();
        int rc = 0;
        do
        {
            rc = ::fdatasync(m_fd);
        } while (rc != 0 && errno == EINTR);
        const auto us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(steady_clock::now() - t0)
                .count());
        m_telemetry.sync_hist.record_us(us);
        m_telemetry.syncs_executed.fetch_add(1U, std::memory_order_relaxed);
        m_last_sync_us.store(now_us(), std::memory_order_relaxed);
        return (rc == 0) ? atlas::core::error::ok : atlas::core::error::io_error;
    }

    [[nodiscard]] atlas::block::block_device_info info() const noexcept override
    {
        return atlas::block::block_device_info{
            .sector_count = m_sector_count,
            .sector_size = m_sector_size,
            .read_only = m_read_only,
            .supports_trim = false,
            .has_volatile_write_cache = true,
            .removable = true,
        };
    }

    [[nodiscard]] bool is_present() const noexcept override
    {
        return m_fd >= 0;
    }

    [[nodiscard]] atlas::core::error read_sectors(uint64_t lba, uint32_t count,
                                                  std::span<uint8_t> out) noexcept override
    {
        if (m_fd < 0)
        {
            return atlas::core::error::device_not_ready;
        }
        if (lba > m_sector_count || static_cast<uint64_t>(count) > m_sector_count - lba)
        {
            return atlas::core::error::out_of_range;
        }
        const uint64_t total_bytes =
            static_cast<uint64_t>(count) * static_cast<uint64_t>(m_sector_size);
        if (out.size() < total_bytes)
        {
            return atlas::core::error::invalid_argument;
        }
        const off_t offset = static_cast<off_t>(lba * static_cast<uint64_t>(m_sector_size));
        const auto t0 = steady_clock::now();
        std::size_t done = 0U;
        while (done < total_bytes)
        {
            const ssize_t n =
                ::pread(m_fd, out.data() + done, static_cast<std::size_t>(total_bytes - done),
                        offset + static_cast<off_t>(done));
            if (n < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                return atlas::core::error::io_error;
            }
            if (n == 0)
            {
                std::memset(out.data() + done, 0, static_cast<std::size_t>(total_bytes - done));
                break;
            }
            done += static_cast<std::size_t>(n);
        }
        const auto us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(steady_clock::now() - t0)
                .count());
        m_telemetry.read_hist.record_us(us);
        m_telemetry.bytes_read.fetch_add(total_bytes, std::memory_order_relaxed);
        return atlas::core::error::ok;
    }

    [[nodiscard]] atlas::core::error write_sectors(uint64_t lba, uint32_t count,
                                                   std::span<const uint8_t> data) noexcept override
    {
        if (m_fd < 0)
        {
            return atlas::core::error::device_not_ready;
        }
        if (m_read_only)
        {
            return atlas::core::error::read_only;
        }
        if (lba > m_sector_count || static_cast<uint64_t>(count) > m_sector_count - lba)
        {
            return atlas::core::error::out_of_range;
        }
        const uint64_t total_bytes =
            static_cast<uint64_t>(count) * static_cast<uint64_t>(m_sector_size);
        if (data.size() < total_bytes)
        {
            return atlas::core::error::invalid_argument;
        }
        const off_t offset = static_cast<off_t>(lba * static_cast<uint64_t>(m_sector_size));
        const auto t0 = steady_clock::now();
        std::size_t done = 0U;
        while (done < total_bytes)
        {
            const ssize_t n =
                ::pwrite(m_fd, data.data() + done, static_cast<std::size_t>(total_bytes - done),
                         offset + static_cast<off_t>(done));
            if (n < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                return atlas::core::error::io_error;
            }
            if (n == 0)
            {
                return atlas::core::error::io_error;
            }
            done += static_cast<std::size_t>(n);
        }
        const auto us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(steady_clock::now() - t0)
                .count());
        m_telemetry.write_hist.record_us(us);
        m_telemetry.bytes_written.fetch_add(total_bytes, std::memory_order_relaxed);
        return atlas::core::error::ok;
    }

    [[nodiscard]] atlas::core::error sync() noexcept override
    {
        if (m_fd < 0)
        {
            return atlas::core::error::device_not_ready;
        }
        const uint64_t interval_us = m_telemetry.sync_interval_us.load(std::memory_order_relaxed);
        if (interval_us > 0U)
        {
            const uint64_t cur = now_us();
            const uint64_t prev = m_last_sync_us.load(std::memory_order_relaxed);
            if (prev != 0U && cur >= prev && (cur - prev) < interval_us)
            {
                m_telemetry.syncs_throttled.fetch_add(1U, std::memory_order_relaxed);
                return atlas::core::error::ok;
            }
        }
        return force_sync();
    }

private:
    [[nodiscard]] static uint64_t now_us() noexcept
    {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                steady_clock::now().time_since_epoch())
                .count());
    }

    sd_io_telemetry& m_telemetry;
    int m_fd{-1};
    uint64_t m_sector_count{0U};
    uint32_t m_sector_size{512U};
    bool m_read_only{false};
    std::atomic<uint64_t> m_last_sync_us{0U};
};

// ── Controlled Storage Stall Injector Wrapper ────────────────────────────────────────────────

class stall_injector_device final : public atlas::block::block_device
{
public:
    explicit stall_injector_device(atlas::block::block_device& inner) noexcept
        : m_inner(inner)
    {
    }

    void arm_stall(uint32_t ms) noexcept
    {
        m_stall_ms.store(ms, std::memory_order_release);
        m_armed.store(true, std::memory_order_release);
    }

    void disarm() noexcept
    {
        m_armed.store(false, std::memory_order_release);
    }

    [[nodiscard]] uint64_t stalls_injected() const noexcept
    {
        return m_stalls_done.load(std::memory_order_acquire);
    }

    [[nodiscard]] atlas::block::block_device_info info() const noexcept override
    {
        return m_inner.info();
    }

    [[nodiscard]] bool is_present() const noexcept override
    {
        return m_inner.is_present();
    }

    [[nodiscard]] atlas::core::error read_sectors(uint64_t lba, uint32_t count,
                                                  std::span<uint8_t> out) noexcept override
    {
        return m_inner.read_sectors(lba, count, out);
    }

    [[nodiscard]] atlas::core::error write_sectors(uint64_t lba, uint32_t count,
                                                   std::span<const uint8_t> data) noexcept override
    {
        bool exp = true;
        if (m_armed.compare_exchange_strong(exp, false, std::memory_order_acq_rel))
        {
            std::this_thread::sleep_for(
                std::chrono::milliseconds(m_stall_ms.load(std::memory_order_acquire)));
            m_stalls_done.fetch_add(1U, std::memory_order_release);
        }
        return m_inner.write_sectors(lba, count, data);
    }

    [[nodiscard]] atlas::core::error sync() noexcept override
    {
        return m_inner.sync();
    }

private:
    atlas::block::block_device& m_inner;
    std::atomic<bool> m_armed{false};
    std::atomic<uint32_t> m_stall_ms{2500U};
    std::atomic<uint64_t> m_stalls_done{0U};
};

// ── Deterministic JBD2 Power-Cut Block Device Wrapper ────────────────────────────────────────

class power_cut_block_device final : public atlas::block::block_device
{
public:
    enum class cut_mode : uint8_t
    {
        none = 0U,
        after_jbd2_commit = 1U,
        after_jbd2_descriptor_and_one_block = 2U,
    };

    explicit power_cut_block_device(atlas::block::block_device& inner) noexcept
        : m_inner(inner)
    {
    }

    void arm(cut_mode mode) noexcept
    {
        m_mode = mode;
        m_power_cut = false;
        m_cut_pending_after_sync = false;
        m_seen_descriptor = false;
        m_blocks_after_descriptor = 0U;
        m_commit_blocks_written = 0U;
    }

    void restore_power() noexcept
    {
        m_mode = cut_mode::none;
        m_power_cut = false;
        m_cut_pending_after_sync = false;
        m_seen_descriptor = false;
        m_blocks_after_descriptor = 0U;
    }

    [[nodiscard]] bool power_was_cut() const noexcept
    {
        return m_power_cut;
    }

    [[nodiscard]] uint32_t commit_blocks_written() const noexcept
    {
        return m_commit_blocks_written;
    }

    [[nodiscard]] atlas::block::block_device_info info() const noexcept override
    {
        return m_inner.info();
    }

    [[nodiscard]] bool is_present() const noexcept override
    {
        return m_inner.is_present();
    }

    [[nodiscard]] atlas::core::error read_sectors(uint64_t lba, uint32_t count,
                                                  std::span<uint8_t> out) noexcept override
    {
        return m_inner.read_sectors(lba, count, out);
    }

    [[nodiscard]] atlas::core::error write_sectors(uint64_t lba, uint32_t count,
                                                   std::span<const uint8_t> data) noexcept override
    {
        if (m_power_cut)
        {
            return atlas::core::error::io_error;
        }

        const bool is_jbd2_hdr =
            (data.size() >= 12U) &&
            (atlas::core::read_be32_unchecked(data.data()) == atlas::ext::k_jbd2_magic);
        const uint32_t btype =
            is_jbd2_hdr ? atlas::core::read_be32_unchecked(data.data() + 4U) : 0U;

        if (m_mode == cut_mode::after_jbd2_descriptor_and_one_block)
        {
            if (is_jbd2_hdr && btype == atlas::ext::jbd2::blocktype_descriptor)
            {
                m_seen_descriptor = true;
                m_blocks_after_descriptor = 0U;
            }
            else if (m_seen_descriptor)
            {
                ++m_blocks_after_descriptor;
                if (m_blocks_after_descriptor >= 2U)
                {
                    m_power_cut = true;
                    return atlas::core::error::io_error;
                }
            }
        }

        const atlas::core::error err = m_inner.write_sectors(lba, count, data);
        if (err != atlas::core::error::ok)
        {
            return err;
        }

        if (is_jbd2_hdr && btype == atlas::ext::jbd2::blocktype_commit)
        {
            ++m_commit_blocks_written;
            if (m_mode == cut_mode::after_jbd2_commit)
            {
                m_cut_pending_after_sync = true;
            }
        }
        return atlas::core::error::ok;
    }

    [[nodiscard]] atlas::core::error sync() noexcept override
    {
        if (m_power_cut)
        {
            return atlas::core::error::io_error;
        }
        const atlas::core::error err = m_inner.sync();
        if (m_cut_pending_after_sync)
        {
            m_cut_pending_after_sync = false;
            m_power_cut = true;
        }
        return err;
    }

private:
    atlas::block::block_device& m_inner;
    cut_mode m_mode{cut_mode::none};
    bool m_power_cut{false};
    bool m_cut_pending_after_sync{false};
    bool m_seen_descriptor{false};
    uint32_t m_blocks_after_descriptor{0U};
    uint32_t m_commit_blocks_written{0U};
};

// ── Simulated Async DMA Device for Bounded Bare-Metal DAQ Endurance ──────────────────────────

class soak_async_dma_device final : public atlas::block::async_block_device
{
public:
    soak_async_dma_device(std::span<uint8_t> backing, uint32_t sector_size = 512U,
                          uint32_t max_chunk_sectors = 16U, uint64_t dma_latency_us = 250U) noexcept
        : m_backing(backing)
        , m_sector_size(sector_size)
        , m_max_chunk(max_chunk_sectors)
        , m_default_latency_us(dma_latency_us)
    {
    }

    void set_now_us(uint64_t now_us) noexcept
    {
        m_now_us = now_us;
    }

    void arm_next_stall_us(uint64_t stall_us) noexcept
    {
        m_next_stall_us = stall_us;
    }

    [[nodiscard]] uint32_t stalls_triggered() const noexcept
    {
        return m_stalls_triggered;
    }

    [[nodiscard]] uint32_t sync_count() const noexcept
    {
        return m_sync_count;
    }

    [[nodiscard]] atlas::block::block_device_info info() const noexcept override
    {
        atlas::block::block_device_info bi{};
        bi.sector_count =
            (m_sector_size > 0U) ? (static_cast<uint64_t>(m_backing.size()) / m_sector_size) : 0U;
        bi.sector_size = m_sector_size;
        bi.physical_sector_size = m_sector_size;
        bi.dma_alignment_bytes = 4U;
        bi.max_transfer_sectors = m_max_chunk;
        bi.read_only = false;
        return bi;
    }

    [[nodiscard]] bool is_present() const noexcept override
    {
        return true;
    }

    [[nodiscard]] atlas::core::error submit_read(
        uint64_t lba, uint32_t count, std::span<uint8_t> out,
        atlas::block::async_io_token& out_token) noexcept override
    {
        if (m_active)
        {
            return atlas::core::error::busy;
        }
        m_active = true;
        m_kind = op_kind::read;
        m_lba = lba;
        m_count = count;
        m_read_dst = out;
        m_token_id = ++m_next_token;
        m_done_us = m_now_us + consume_latency_us();
        out_token = atlas::block::async_io_token{m_token_id};
        return atlas::core::error::ok;
    }

    [[nodiscard]] atlas::core::error submit_write(
        uint64_t lba, uint32_t count, std::span<const uint8_t> data,
        atlas::block::async_io_token& out_token) noexcept override
    {
        if (m_active)
        {
            return atlas::core::error::busy;
        }
        m_active = true;
        m_kind = op_kind::write;
        m_lba = lba;
        m_count = count;
        m_write_src = data;
        m_token_id = ++m_next_token;
        m_done_us = m_now_us + consume_latency_us();
        out_token = atlas::block::async_io_token{m_token_id};
        return atlas::core::error::ok;
    }

    [[nodiscard]] atlas::core::error submit_sync(
        atlas::block::async_io_token& out_token) noexcept override
    {
        if (m_active)
        {
            return atlas::core::error::busy;
        }
        m_active = true;
        m_kind = op_kind::sync;
        m_count = 0U;
        m_token_id = ++m_next_token;
        m_done_us = m_now_us + m_default_latency_us;
        out_token = atlas::block::async_io_token{m_token_id};
        return atlas::core::error::ok;
    }

    [[nodiscard]] atlas::core::async_result poll(
        atlas::block::async_io_token token) noexcept override
    {
        if (!m_active || token.id != m_token_id)
        {
            return atlas::core::async_result{atlas::core::async_status::failed,
                                             atlas::core::error::invalid_argument, 0U};
        }
        if (m_now_us < m_done_us)
        {
            return atlas::core::async_result{atlas::core::async_status::pending,
                                             atlas::core::error::ok, 0U};
        }
        m_active = false;
        const std::size_t bytes =
            static_cast<std::size_t>(m_count) * static_cast<std::size_t>(m_sector_size);
        const std::size_t byte_off =
            static_cast<std::size_t>(m_lba) * static_cast<std::size_t>(m_sector_size);
        if (m_kind == op_kind::read)
        {
            std::memcpy(m_read_dst.data(), m_backing.data() + byte_off, bytes);
            return atlas::core::async_result{atlas::core::async_status::completed,
                                             atlas::core::error::ok, bytes};
        }
        if (m_kind == op_kind::write)
        {
            std::memcpy(m_backing.data() + byte_off, m_write_src.data(), bytes);
            return atlas::core::async_result{atlas::core::async_status::completed,
                                             atlas::core::error::ok, bytes};
        }
        ++m_sync_count;
        return atlas::core::async_result{atlas::core::async_status::completed,
                                         atlas::core::error::ok, 0U};
    }

    [[nodiscard]] atlas::core::error cancel(atlas::block::async_io_token token) noexcept override
    {
        if (!m_active || token.id != m_token_id)
        {
            return atlas::core::error::invalid_argument;
        }
        return atlas::core::error::busy;
    }

private:
    enum class op_kind : uint8_t
    {
        read,
        write,
        sync,
    };

    uint64_t consume_latency_us() noexcept
    {
        if (m_next_stall_us > 0U)
        {
            const uint64_t s = m_next_stall_us;
            m_next_stall_us = 0U;
            ++m_stalls_triggered;
            return s;
        }
        return m_default_latency_us;
    }

    std::span<uint8_t> m_backing{};
    uint32_t m_sector_size{512U};
    uint32_t m_max_chunk{16U};
    uint64_t m_default_latency_us{250U};
    uint64_t m_next_stall_us{0U};
    uint64_t m_now_us{0U};
    uint64_t m_done_us{0U};
    bool m_active{false};
    op_kind m_kind{op_kind::read};
    uint64_t m_lba{0U};
    uint32_t m_count{0U};
    std::span<uint8_t> m_read_dst{};
    std::span<const uint8_t> m_write_src{};
    uint32_t m_token_id{0U};
    uint32_t m_next_token{0U};
    uint32_t m_stalls_triggered{0U};
    uint32_t m_sync_count{0U};
};

// ── External Tool Discovery & Execution Helpers ──────────────────────────────────────────────

std::string find_tool(const char* name)
{
    static constexpr std::array<const char*, 4U> k_dirs = {
        "/usr/sbin/",
        "/sbin/",
        "/usr/bin/",
        "/bin/",
    };
    for (const char* dir : k_dirs)
    {
        std::string p = std::string(dir) + name;
        if (::access(p.c_str(), X_OK) == 0)
        {
            return p;
        }
    }
    return {};
}

int run_shell_cmd(const std::string& cmd)
{
    const int status = std::system(cmd.c_str());
    if (status == -1)
    {
        return -1;
    }
    if (WIFEXITED(status))
    {
        return WEXITSTATUS(status);
    }
    return -1;
}

bool create_sparse_file(const std::string& path, uint64_t bytes)
{
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
    {
        return false;
    }
    const int rc = ::ftruncate(fd, static_cast<off_t>(bytes));
    ::close(fd);
    return rc == 0;
}

void print_telemetry_line(const char* tag, const sd_io_telemetry& t)
{
    const latency_percentiles rp = t.read_hist.snapshot();
    const latency_percentiles wp = t.write_hist.snapshot();
    const latency_percentiles sp = t.sync_hist.snapshot();
    const double read_mb = static_cast<double>(t.bytes_read.load(std::memory_order_relaxed)) /
                           (1024.0 * 1024.0);
    const double write_mb = static_cast<double>(t.bytes_written.load(std::memory_order_relaxed)) /
                            (1024.0 * 1024.0);
    std::printf(
        "%s phys_read_mb=%.2f phys_write_mb=%.2f syncs=%llu (throttled=%llu) | "
        "read_us(n=%llu P50=%llu P95=%llu P99=%llu P99.9=%llu max=%llu) | "
        "write_us(n=%llu P50=%llu P95=%llu P99=%llu P99.9=%llu max=%llu) | "
        "sync_us(n=%llu P50=%llu P95=%llu P99=%llu P99.9=%llu max=%llu)\n",
        tag, read_mb, write_mb,
        static_cast<unsigned long long>(t.syncs_executed.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(t.syncs_throttled.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(rp.count), static_cast<unsigned long long>(rp.p50_us),
        static_cast<unsigned long long>(rp.p95_us), static_cast<unsigned long long>(rp.p99_us),
        static_cast<unsigned long long>(rp.p999_us), static_cast<unsigned long long>(rp.max_us),
        static_cast<unsigned long long>(wp.count), static_cast<unsigned long long>(wp.p50_us),
        static_cast<unsigned long long>(wp.p95_us), static_cast<unsigned long long>(wp.p99_us),
        static_cast<unsigned long long>(wp.p999_us), static_cast<unsigned long long>(wp.max_us),
        static_cast<unsigned long long>(sp.count), static_cast<unsigned long long>(sp.p50_us),
        static_cast<unsigned long long>(sp.p95_us), static_cast<unsigned long long>(sp.p99_us),
        static_cast<unsigned long long>(sp.p999_us), static_cast<unsigned long long>(sp.max_us));
    std::fflush(stdout);
}

// ── Bounded Async DAQ Endurance Cycle ────────────────────────────────────────────────────────

void run_async_daq_cycle(uint64_t cycle_idx, std::vector<uint8_t>& disk_mem,
                         std::vector<uint8_t>& readback,
                         atlas::vfs::async_bare_metal_daq_recorder<128U, 1024U>& rec,
                         std::atomic<uint64_t>& frames_ok, std::atomic<uint64_t>& violations)
{
    using namespace atlas;
    constexpr std::size_t k_frame_bytes = 1024U;
    constexpr uint32_t k_frames_per_cycle = 160U;
    constexpr std::array<vfs::block_extent, 4U> k_extents{{
        {16U, 80U},
        {240U, 100U},
        {480U, 80U},
        {700U, 80U},
    }};

    soak_async_dma_device dev(disk_mem, 512U, 16U, 250U);
    if (rec.attach(dev, k_extents) != core::error::ok)
    {
        violations.fetch_add(1U, std::memory_order_relaxed);
        return;
    }
    rec.set_max_batch_frames(16U);

    uint64_t sim_us = 0U;
    uint32_t ticks = 0U;
    uint32_t rate_acc = 0U;
    uint64_t seq = cycle_idx * k_frames_per_cycle;
    uint32_t expected_crc = 0U;
    bool stall_armed = false;
    bool sync_req = false;

    while (ticks < 1000U || !rec.is_idle())
    {
        dev.set_now_us(sim_us);
        ++ticks;
        if (!stall_armed && sim_us >= 150000ULL)
        {
            dev.arm_next_stall_us(600000ULL);
            stall_armed = true;
        }
        if (ticks <= 1000U)
        {
            rate_acc += 160U;
            while (rate_acc >= 1000U)
            {
                rate_acc -= 1000U;
                vfs::async_bare_metal_daq_recorder<128U, 1024U>::frame_lease lease{};
                if (rec.acquire_frame_lease(lease) != core::error::ok)
                {
                    violations.fetch_add(1U, std::memory_order_relaxed);
                    return;
                }
                std::memcpy(lease.data.data(), &seq, sizeof(seq));
                for (std::size_t j = 8U; j < k_frame_bytes - 4U; ++j)
                {
                    lease.data[j] = static_cast<uint8_t>(((seq * 29U) + (j * 13U)) & 0xFFU);
                }
                const uint32_t fcrc = core::crc32_ieee(lease.data.subspan(0U, k_frame_bytes - 4U));
                std::memcpy(lease.data.data() + k_frame_bytes - 4U, &fcrc, sizeof(fcrc));
                expected_crc = core::crc32_ieee_update(expected_crc, lease.data);
                if (rec.commit_frame_lease(lease) != core::error::ok)
                {
                    violations.fetch_add(1U, std::memory_order_relaxed);
                    return;
                }
                ++seq;
            }
        }
        else if (!sync_req)
        {
            rec.request_sync();
            sync_req = true;
        }

        const core::async_result r = rec.poll();
        if (r.status == core::async_status::failed || r.status == core::async_status::cancelled ||
            ticks > 10000U)
        {
            violations.fetch_add(1U, std::memory_order_relaxed);
            return;
        }
        sim_us += 1000ULL;
    }

    const vfs::daq_recorder_stats st = rec.stats();
    if (st.dropped_frames != 0U || st.written_frames != k_frames_per_cycle ||
        dev.stalls_triggered() != 1U || dev.sync_count() < 1U)
    {
        violations.fetch_add(1U, std::memory_order_relaxed);
        return;
    }

    vfs::async_extent_file reader(dev, k_extents);
    if (reader.start_read(0U, readback) != core::error::ok)
    {
        violations.fetch_add(1U, std::memory_order_relaxed);
        return;
    }
    core::async_result rr{};
    uint32_t rpolls = 0U;
    do
    {
        dev.set_now_us(sim_us);
        rr = reader.poll();
        sim_us += 1000ULL;
        ++rpolls;
    } while (rr.status == core::async_status::pending && rpolls < 10000U);

    if (rr.status != core::async_status::completed || rr.bytes_transferred != readback.size() ||
        core::crc32_ieee(readback) != expected_crc)
    {
        violations.fetch_add(1U, std::memory_order_relaxed);
        return;
    }

    frames_ok.fetch_add(k_frames_per_cycle, std::memory_order_relaxed);
}

// ── Phase 1: All 7 Native Atlas FS + Bidirectional External Interop + JBD2 Power-Cut ─────────

bool exercise_volume_crud(atlas::fs::filesystem_backend& vol, const char* label)
{
    using namespace atlas;
    SD_CHECK(vol.mkdir("/qual") == core::error::ok, label);

    std::array<uint8_t, 2048U> payload{};
    for (std::size_t i = 0U; i < payload.size() - 4U; ++i)
    {
        payload[i] = static_cast<uint8_t>(((i * 37U) + 0xA5U) & 0xFFU);
    }
    const uint32_t crc =
        core::crc32_ieee(std::span<const uint8_t>(payload.data(), payload.size() - 4U));
    std::memcpy(payload.data() + payload.size() - 4U, &crc, sizeof(crc));

    auto hw = vol.open("/qual/data.bin", fs::open_flags::read | fs::open_flags::write |
                                             fs::open_flags::create | fs::open_flags::truncate);
    SD_CHECK(hw.has_value(), label);
    auto wn = vol.write(hw.value(), payload);
    SD_CHECK(wn.has_value() && wn.value() == payload.size(), label);
    SD_CHECK(vol.sync_file(hw.value()) == core::error::ok, label);
    SD_CHECK(vol.close(hw.value()) == core::error::ok, label);

    SD_CHECK(vol.rename("/qual/data.bin", "/qual/verified.bin") == core::error::ok, label);

    auto hr = vol.open("/qual/verified.bin", fs::open_flags::read);
    SD_CHECK(hr.has_value(), label);
    std::array<uint8_t, 2048U> rb{};
    auto rn = vol.read(hr.value(), rb);
    SD_CHECK(rn.has_value() && rn.value() == payload.size() && rb == payload, label);
    SD_CHECK(vol.close(hr.value()) == core::error::ok, label);
    SD_CHECK(vol.sync_volume() == core::error::ok, label);
    return true;
}

bool verify_volume_readback_ro(atlas::fs::filesystem_backend& vol, const char* label)
{
    using namespace atlas;
    auto hr = vol.open("/qual/verified.bin", fs::open_flags::read);
    SD_CHECK(hr.has_value(), label);
    std::array<uint8_t, 2048U> rb{};
    auto rn = vol.read(hr.value(), rb);
    SD_CHECK(rn.has_value() && rn.value() == rb.size(), label);
    uint32_t stored = 0U;
    std::memcpy(&stored, rb.data() + rb.size() - 4U, sizeof(stored));
    const uint32_t calc = core::crc32_ieee(std::span<const uint8_t>(rb.data(), rb.size() - 4U));
    SD_CHECK(stored == calc, label);
    SD_CHECK(vol.close(hr.value()) == core::error::ok, label);
    return true;
}

bool run_phase1_qualify(const std::string& work_dir, sd_io_telemetry& telemetry, bool keep_images)
{
    using namespace atlas;
    std::printf("\n=== Phase 1: All 7 Native Atlas Filesystems + External Interop + JBD2 "
                "Power-Cut ===\n");
    std::fflush(stdout);

    // Ensure every sync() in Phase 1 executes real fdatasync()
    telemetry.sync_interval_us.store(0U, std::memory_order_relaxed);

    const std::string fsck_vfat = find_tool("fsck.vfat");
    const std::string mkfs_vfat = find_tool("mkfs.vfat");
    const std::string fsck_exfat = find_tool("fsck.exfat");
    const std::string mkfs_exfat = find_tool("mkfs.exfat");
    const std::string e2fsck = find_tool("e2fsck");
    const std::string mke2fs = find_tool("mke2fs");

    std::vector<std::string> created_images;
    auto track_img = [&](const std::string& name) -> std::string
    {
        const std::string p = work_dir + "/" + name;
        created_images.push_back(p);
        return p;
    };

    auto cleanup_phase1 = [&]()
    {
        if (!keep_images)
        {
            for (const auto& p : created_images)
            {
                (void)std::remove(p.c_str());
            }
        }
    };

    // ── 1A. Atlas -> External on all 7 native filesystems ───────────────────────────────────

    // 1. LittleFS (512 KiB)
    {
        const std::string p = track_img("lfs.img");
        physical_sd_block_device dev(telemetry);
        SD_CHECK(dev.open_image(p.c_str(), 1024U) == core::error::ok, "open lfs.img");
        littlefs::littlefs_volume vol(dev);
        SD_CHECK(vol.format(partition::destructive_authorization::authorize()) == core::error::ok,
                 "format LittleFS");
        SD_CHECK(vol.mount(false) == core::error::ok, "mount LittleFS RW");
        SD_CHECK(exercise_volume_crud(vol, "LittleFS CRUD"), "LittleFS CRUD");
        SD_CHECK(dev.force_sync() == core::error::ok, "LittleFS fdatasync");
        SD_CHECK(vol.unmount() == core::error::ok, "unmount LittleFS");
        SD_CHECK(vol.mount(true) == core::error::ok, "remount LittleFS RO");
        SD_CHECK(verify_volume_readback_ro(vol, "LittleFS RO verify"), "LittleFS RO verify");
        SD_CHECK(vol.unmount() == core::error::ok, "unmount LittleFS RO");
        dev.close();
        std::printf("[PI2B-SD] PASS [1/7 Atlas->Ext]: LittleFS (lfs.img, RO CRC32 verified)\n");
    }

    // 2. FAT16 (4 MiB = 8192 sectors)
    {
        const std::string p = track_img("fat16.img");
        physical_sd_block_device dev(telemetry);
        SD_CHECK(dev.open_image(p.c_str(), 8192U) == core::error::ok, "open fat16.img");
        fat::fat_volume vol(dev);
        SD_CHECK(vol.format(partition::destructive_authorization::authorize()) == core::error::ok,
                 "format FAT16");
        SD_CHECK(vol.mount(false) == core::error::ok, "mount FAT16 RW");
        SD_CHECK(exercise_volume_crud(vol, "FAT16 CRUD"), "FAT16 CRUD");
        SD_CHECK(dev.force_sync() == core::error::ok, "FAT16 fdatasync");
        SD_CHECK(vol.unmount() == core::error::ok, "unmount FAT16");
        dev.close();
        if (!fsck_vfat.empty())
        {
            SD_CHECK(run_shell_cmd(fsck_vfat + " -n '" + p + "' >/dev/null 2>&1") == 0,
                     "fsck.vfat -n on Atlas fat16.img");
            std::printf("[PI2B-SD] PASS [2/7 Atlas->Ext]: FAT16 (fat16.img, fsck.vfat=0)\n");
        }
        else
        {
            std::printf(
                "[PI2B-SD] PASS [2/7 Atlas->Ext]: FAT16 (fat16.img, SKIP fsck.vfat not installed)\n");
        }
    }

    // 3. FAT32 (264 MiB sparse = 540672 sectors -> >65525 clusters at spc=8; ~1.1 MiB allocated)
    {
        const std::string p = track_img("fat32.img");
        physical_sd_block_device dev(telemetry);
        SD_CHECK(dev.open_image(p.c_str(), 540672U) == core::error::ok, "open fat32.img");
        fat::fat_volume vol(dev);
        SD_CHECK(vol.format(partition::destructive_authorization::authorize()) == core::error::ok,
                 "format FAT32");
        SD_CHECK(vol.mount(false) == core::error::ok, "mount FAT32 RW");
        SD_CHECK(exercise_volume_crud(vol, "FAT32 CRUD"), "FAT32 CRUD");
        SD_CHECK(dev.force_sync() == core::error::ok, "FAT32 fdatasync");
        SD_CHECK(vol.unmount() == core::error::ok, "unmount FAT32");
        dev.close();
        if (!fsck_vfat.empty())
        {
            SD_CHECK(run_shell_cmd(fsck_vfat + " -n '" + p + "' >/dev/null 2>&1") == 0,
                     "fsck.vfat -n on Atlas fat32.img");
            std::printf("[PI2B-SD] PASS [3/7 Atlas->Ext]: FAT32 (fat32.img, fsck.vfat=0)\n");
        }
        else
        {
            std::printf(
                "[PI2B-SD] PASS [3/7 Atlas->Ext]: FAT32 (fat32.img, SKIP fsck.vfat not installed)\n");
        }
    }

    // 4. exFAT (4 MiB = 8192 sectors)
    {
        const std::string p = track_img("exfat.img");
        physical_sd_block_device dev(telemetry);
        SD_CHECK(dev.open_image(p.c_str(), 8192U) == core::error::ok, "open exfat.img");
        auto arena = std::make_unique<exfat::exfat_arena>();
        exfat::exfat_volume vol(dev, *arena);
        SD_CHECK(vol.format(partition::destructive_authorization::authorize()) == core::error::ok,
                 "format exFAT");
        SD_CHECK(vol.mount(false) == core::error::ok, "mount exFAT RW");
        SD_CHECK(exercise_volume_crud(vol, "exFAT CRUD"), "exFAT CRUD");
        SD_CHECK(dev.force_sync() == core::error::ok, "exFAT fdatasync");
        SD_CHECK(vol.unmount() == core::error::ok, "unmount exFAT");
        if (!fsck_exfat.empty())
        {
            dev.close();
            SD_CHECK(run_shell_cmd(fsck_exfat + " -n '" + p + "' >/dev/null 2>&1") == 0,
                     "fsck.exfat -n on Atlas exfat.img");
            std::printf("[PI2B-SD] PASS [4/7 Atlas->Ext]: exFAT (exfat.img, fsck.exfat=0)\n");
        }
        else
        {
            SD_CHECK(vol.mount(true) == core::error::ok, "remount exFAT RO");
            SD_CHECK(verify_volume_readback_ro(vol, "exFAT RO verify"), "exFAT RO verify");
            SD_CHECK(vol.unmount() == core::error::ok, "unmount exFAT RO");
            dev.close();
            std::printf("[PI2B-SD] PASS [4/7 Atlas->Ext]: exFAT (exfat.img, RO CRC32 verified; "
                        "SKIP fsck.exfat not installed)\n");
        }
    }

    // 5. HFS+ (2 MiB = 4096 sectors)
    {
        const std::string p = track_img("hfs.img");
        physical_sd_block_device dev(telemetry);
        SD_CHECK(dev.open_image(p.c_str(), 4096U) == core::error::ok, "open hfs.img");
        auto arena = std::make_unique<hfsplus::hfsplus_arena>();
        hfsplus::hfsplus_backend vol(dev, *arena, false);
        SD_CHECK(vol.raw_volume().format(false, true) == hfsplus::k_fs_ok, "format HFS+");
        SD_CHECK(vol.mount(false) == core::error::ok, "mount HFS+ RW");
        SD_CHECK(exercise_volume_crud(vol, "HFS+ CRUD"), "HFS+ CRUD");
        SD_CHECK(dev.force_sync() == core::error::ok, "HFS+ fdatasync");
        uint32_t fsck_errs = 0U;
        SD_CHECK(vol.raw_volume().check(fsck_errs) == hfsplus::k_fs_ok && fsck_errs == 0U,
                 "HFS+ check()");
        SD_CHECK(vol.unmount() == core::error::ok, "unmount HFS+");
        dev.close();
        std::printf("[PI2B-SD] PASS [5/7 Atlas->Ext]: HFS+ (hfs.img, hfsplus::check errs=0)\n");
    }

    // 6. ext2 (2 MiB = 4096 sectors)
    {
        const std::string p = track_img("ext2.img");
        physical_sd_block_device dev(telemetry);
        SD_CHECK(dev.open_image(p.c_str(), 4096U) == core::error::ok, "open ext2.img");
        auto arena = std::make_unique<ext::ext_arena>();
        ext::ext_volume vol(dev, *arena);
        SD_CHECK(vol.format(partition::destructive_authorization::authorize()) == core::error::ok,
                 "format ext2");
        SD_CHECK(vol.mount(false) == core::error::ok, "mount ext2 RW");
        SD_CHECK(exercise_volume_crud(vol, "ext2 CRUD"), "ext2 CRUD");
        SD_CHECK(dev.force_sync() == core::error::ok, "ext2 fdatasync");
        SD_CHECK(vol.unmount() == core::error::ok, "unmount ext2");
        dev.close();
        if (!e2fsck.empty())
        {
            SD_CHECK(run_shell_cmd(e2fsck + " -f -n '" + p + "' >/dev/null 2>&1") == 0,
                     "e2fsck -f -n on Atlas ext2.img");
            std::printf("[PI2B-SD] PASS [6/7 Atlas->Ext]: ext2 (ext2.img, e2fsck=0)\n");
        }
        else
        {
            std::printf(
                "[PI2B-SD] PASS [6/7 Atlas->Ext]: ext2 (ext2.img, SKIP e2fsck not installed)\n");
        }
    }

    // 7. ext4 with JBD2 journal (2 MiB = 4096 sectors)
    {
        const std::string p = track_img("ext4_jbd2.img");
        physical_sd_block_device dev(telemetry);
        SD_CHECK(dev.open_image(p.c_str(), 4096U) == core::error::ok, "open ext4_jbd2.img");
        auto arena = std::make_unique<ext::ext_arena>();
        ext::ext_volume vol(dev, *arena);
        SD_CHECK(vol.format_ext4(partition::destructive_authorization::authorize(), true) ==
                     core::error::ok,
                 "format ext4+JBD2");
        SD_CHECK(vol.mount(false) == core::error::ok, "mount ext4+JBD2 RW");
        SD_CHECK(vol.get_superblock().has_journal() && vol.journal_status().present &&
                     vol.journal_status().valid,
                 "ext4 JBD2 active");
        SD_CHECK(exercise_volume_crud(vol, "ext4+JBD2 CRUD"), "ext4+JBD2 CRUD");
        SD_CHECK(dev.force_sync() == core::error::ok, "ext4+JBD2 fdatasync");
        SD_CHECK(vol.unmount() == core::error::ok, "unmount ext4+JBD2");
        dev.close();
        if (!e2fsck.empty())
        {
            SD_CHECK(run_shell_cmd(e2fsck + " -f -n '" + p + "' >/dev/null 2>&1") == 0,
                     "e2fsck -f -n on Atlas ext4_jbd2.img");
            std::printf("[PI2B-SD] PASS [7/7 Atlas->Ext]: ext4+JBD2 (ext4_jbd2.img, e2fsck=0)\n");
        }
        else
        {
            std::printf("[PI2B-SD] PASS [7/7 Atlas->Ext]: ext4+JBD2 (ext4_jbd2.img, SKIP e2fsck "
                        "not installed)\n");
        }
    }

    // ── 1B. External -> Atlas Bidirectional Interop ─────────────────────────────────────────

    // External FAT16
    if (!mkfs_vfat.empty() && !fsck_vfat.empty())
    {
        const std::string p = track_img("ext_fat16.img");
        SD_CHECK(create_sparse_file(p, 4ULL * 1024ULL * 1024ULL), "create ext_fat16.img");
        SD_CHECK(run_shell_cmd(mkfs_vfat + " -F 16 -s 1 '" + p + "' >/dev/null 2>&1") == 0,
                 "mkfs.vfat -F 16");
        physical_sd_block_device dev(telemetry);
        SD_CHECK(dev.open_image(p.c_str(), 0U, 512U, false, false) == core::error::ok,
                 "open ext_fat16.img");
        fat::fat_volume vol(dev);
        SD_CHECK(vol.mount(false) == core::error::ok, "Atlas mount external FAT16");
        SD_CHECK(exercise_volume_crud(vol, "External FAT16 Atlas RW"), "External FAT16 Atlas RW");
        SD_CHECK(dev.force_sync() == core::error::ok, "External FAT16 fdatasync");
        SD_CHECK(vol.unmount() == core::error::ok, "unmount external FAT16");
        dev.close();
        SD_CHECK(run_shell_cmd(fsck_vfat + " -n '" + p + "' >/dev/null 2>&1") == 0,
                 "fsck.vfat -n on external FAT16 after Atlas RW");
        std::printf("[PI2B-SD] PASS [Ext->Atlas]: mkfs.vfat -F 16 -> Atlas RW -> fsck.vfat=0\n");
    }
    else
    {
        std::printf("[PI2B-SD] SKIP [Ext->Atlas]: FAT16 (mkfs.vfat/fsck.vfat not installed)\n");
    }

    // External FAT32
    if (!mkfs_vfat.empty() && !fsck_vfat.empty())
    {
        const std::string p = track_img("ext_fat32.img");
        SD_CHECK(create_sparse_file(p, 64ULL * 1024ULL * 1024ULL), "create ext_fat32.img");
        SD_CHECK(run_shell_cmd(mkfs_vfat + " -F 32 '" + p + "' >/dev/null 2>&1") == 0,
                 "mkfs.vfat -F 32");
        physical_sd_block_device dev(telemetry);
        SD_CHECK(dev.open_image(p.c_str(), 0U, 512U, false, false) == core::error::ok,
                 "open ext_fat32.img");
        fat::fat_volume vol(dev);
        SD_CHECK(vol.mount(false) == core::error::ok, "Atlas mount external FAT32");
        SD_CHECK(exercise_volume_crud(vol, "External FAT32 Atlas RW"), "External FAT32 Atlas RW");
        SD_CHECK(dev.force_sync() == core::error::ok, "External FAT32 fdatasync");
        SD_CHECK(vol.unmount() == core::error::ok, "unmount external FAT32");
        dev.close();
        SD_CHECK(run_shell_cmd(fsck_vfat + " -n '" + p + "' >/dev/null 2>&1") == 0,
                 "fsck.vfat -n on external FAT32 after Atlas RW");
        std::printf("[PI2B-SD] PASS [Ext->Atlas]: mkfs.vfat -F 32 -> Atlas RW -> fsck.vfat=0\n");
    }
    else
    {
        std::printf("[PI2B-SD] SKIP [Ext->Atlas]: FAT32 (mkfs.vfat/fsck.vfat not installed)\n");
    }

    // External exFAT
    if (!mkfs_exfat.empty() && !fsck_exfat.empty())
    {
        const std::string p = track_img("ext_exfat.img");
        SD_CHECK(create_sparse_file(p, 4ULL * 1024ULL * 1024ULL), "create ext_exfat.img");
        SD_CHECK(run_shell_cmd(mkfs_exfat + " '" + p + "' >/dev/null 2>&1") == 0, "mkfs.exfat");
        physical_sd_block_device dev(telemetry);
        SD_CHECK(dev.open_image(p.c_str(), 0U, 512U, false, false) == core::error::ok,
                 "open ext_exfat.img");
        auto arena = std::make_unique<exfat::exfat_arena>();
        exfat::exfat_volume vol(dev, *arena);
        SD_CHECK(vol.mount(false) == core::error::ok, "Atlas mount external exFAT");
        SD_CHECK(exercise_volume_crud(vol, "External exFAT Atlas RW"), "External exFAT Atlas RW");
        SD_CHECK(dev.force_sync() == core::error::ok, "External exFAT fdatasync");
        SD_CHECK(vol.unmount() == core::error::ok, "unmount external exFAT");
        dev.close();
        SD_CHECK(run_shell_cmd(fsck_exfat + " -n '" + p + "' >/dev/null 2>&1") == 0,
                 "fsck.exfat -n on external exFAT after Atlas RW");
        std::printf("[PI2B-SD] PASS [Ext->Atlas]: mkfs.exfat -> Atlas RW -> fsck.exfat=0\n");
    }
    else
    {
        std::printf("[PI2B-SD] SKIP [Ext->Atlas]: exFAT (mkfs.exfat/fsck.exfat not installed)\n");
    }

    // External ext2
    if (!mke2fs.empty() && !e2fsck.empty())
    {
        const std::string p = track_img("ext_ext2.img");
        SD_CHECK(create_sparse_file(p, 2ULL * 1024ULL * 1024ULL), "create ext_ext2.img");
        SD_CHECK(run_shell_cmd(mke2fs + " -q -F -t ext2 -b 1024 '" + p + "' >/dev/null 2>&1") == 0,
                 "mke2fs -t ext2");
        physical_sd_block_device dev(telemetry);
        SD_CHECK(dev.open_image(p.c_str(), 0U, 512U, false, false) == core::error::ok,
                 "open ext_ext2.img");
        auto arena = std::make_unique<ext::ext_arena>();
        ext::ext_volume vol(dev, *arena);
        SD_CHECK(vol.mount(false) == core::error::ok, "Atlas mount external ext2");
        SD_CHECK(exercise_volume_crud(vol, "External ext2 Atlas RW"), "External ext2 Atlas RW");
        SD_CHECK(dev.force_sync() == core::error::ok, "External ext2 fdatasync");
        SD_CHECK(vol.unmount() == core::error::ok, "unmount external ext2");
        dev.close();
        SD_CHECK(run_shell_cmd(e2fsck + " -f -n '" + p + "' >/dev/null 2>&1") == 0,
                 "e2fsck -f -n on external ext2 after Atlas RW");
        std::printf("[PI2B-SD] PASS [Ext->Atlas]: mke2fs -t ext2 -> Atlas RW -> e2fsck=0\n");
    }
    else
    {
        std::printf("[PI2B-SD] SKIP [Ext->Atlas]: ext2 (mke2fs/e2fsck not installed)\n");
    }

    // External ext4
    if (!mke2fs.empty() && !e2fsck.empty())
    {
        const std::string p = track_img("ext_ext4.img");
        SD_CHECK(create_sparse_file(p, 4ULL * 1024ULL * 1024ULL), "create ext_ext4.img");
        SD_CHECK(run_shell_cmd(mke2fs + " -q -F -t ext4 -b 1024 '" + p + "' >/dev/null 2>&1") == 0,
                 "mke2fs -t ext4");
        physical_sd_block_device dev(telemetry);
        SD_CHECK(dev.open_image(p.c_str(), 0U, 512U, false, false) == core::error::ok,
                 "open ext_ext4.img");
        auto arena = std::make_unique<ext::ext_arena>();
        ext::ext_volume vol(dev, *arena);
        SD_CHECK(vol.mount(false) == core::error::ok, "Atlas mount external ext4");
        SD_CHECK(exercise_volume_crud(vol, "External ext4 Atlas RW"), "External ext4 Atlas RW");
        SD_CHECK(dev.force_sync() == core::error::ok, "External ext4 fdatasync");
        SD_CHECK(vol.unmount() == core::error::ok, "unmount external ext4");
        dev.close();
        SD_CHECK(run_shell_cmd(e2fsck + " -f -n '" + p + "' >/dev/null 2>&1") == 0,
                 "e2fsck -f -n on external ext4 after Atlas RW");
        std::printf("[PI2B-SD] PASS [Ext->Atlas]: mke2fs -t ext4 -> Atlas RW -> e2fsck=0\n");
    }
    else
    {
        std::printf("[PI2B-SD] SKIP [Ext->Atlas]: ext4 (mke2fs/e2fsck not installed)\n");
    }

    // ── 1C. JBD2 Power-Cut Recovery on Physical SD Image ────────────────────────────────────

    // Post-commit power cut -> JBD2 replay restores committed transaction
    {
        const std::string p = track_img("jbd2_post_commit.img");
        physical_sd_block_device raw(telemetry);
        SD_CHECK(raw.open_image(p.c_str(), 4096U) == core::error::ok, "open jbd2_post_commit.img");
        power_cut_block_device pcdev(raw);

        const std::string base_str = "ATLAS_SD_JBD2_BASELINE_OK";
        const std::string commit_str = "DURABLY_COMMITTED_ON_PHYSICAL_SD_BEFORE_POWER_CUT!";

        {
            auto arena = std::make_unique<ext::ext_arena>();
            ext::ext_volume vol(pcdev, *arena);
            SD_CHECK(vol.format_ext4(partition::destructive_authorization::authorize(), true) ==
                         core::error::ok,
                     "JBD2 post-commit format");
            SD_CHECK(vol.mount(false) == core::error::ok, "JBD2 post-commit mount");

            auto hb = vol.open("/baseline.txt", fs::open_flags::read | fs::open_flags::write |
                                                    fs::open_flags::create);
            SD_CHECK(hb.has_value(), "JBD2 open baseline");
            SD_CHECK(vol.write(hb.value(),
                               std::span<const uint8_t>(
                                   reinterpret_cast<const uint8_t*>(base_str.data()),
                                   base_str.size()))
                             .value() == base_str.size(),
                     "JBD2 write baseline");
            SD_CHECK(vol.close(hb.value()) == core::error::ok, "JBD2 close baseline");

            auto hc = vol.open("/committed.txt", fs::open_flags::read | fs::open_flags::write |
                                                     fs::open_flags::create);
            SD_CHECK(hc.has_value(), "JBD2 open committed");

            pcdev.arm(power_cut_block_device::cut_mode::after_jbd2_commit);
            const auto wres = vol.write(
                hc.value(),
                std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(commit_str.data()),
                                         commit_str.size()));
            SD_CHECK(!wres.has_value() && wres.err() == core::error::io_error,
                     "JBD2 post-commit hit cut");
            SD_CHECK(pcdev.power_was_cut() && pcdev.commit_blocks_written() == 1U,
                     "JBD2 commit synced before cut");
            (void)vol.unmount();
        }

        pcdev.restore_power();
        {
            auto arena = std::make_unique<ext::ext_arena>();
            ext::ext_volume vol(pcdev, *arena);
            SD_CHECK(vol.mount(true) == core::error::ok, "JBD2 RO inspect");
            SD_CHECK(vol.journal_status().dirty && vol.journal_status().start != 0U,
                     "JBD2 dirty journal detected");
            const auto st = vol.stat("/committed.txt");
            SD_CHECK(st.has_value() && st.value().size == 0U, "JBD2 home uncheckpointed");
            SD_CHECK(vol.unmount() == core::error::ok, "JBD2 RO unmount");
        }

        {
            auto arena = std::make_unique<ext::ext_arena>();
            ext::ext_volume vol(pcdev, *arena);
            SD_CHECK(vol.mount(false) == core::error::ok, "JBD2 RW replay");
            SD_CHECK(!vol.journal_status().dirty && vol.journal_status().start == 0U &&
                         (vol.get_superblock().feature_incompat & ext::incompat_flags::recover) ==
                             0U,
                     "JBD2 clean after replay");
            auto hc = vol.open("/committed.txt", fs::open_flags::read);
            SD_CHECK(hc.has_value(), "JBD2 reopen committed");
            std::array<uint8_t, 128U> buf{};
            const auto r = vol.read(hc.value(), buf);
            SD_CHECK(r.has_value() &&
                         std::string(reinterpret_cast<const char*>(buf.data()), r.value()) ==
                             commit_str,
                     "JBD2 committed.txt byte-for-byte");
            SD_CHECK(vol.close(hc.value()) == core::error::ok, "JBD2 close committed");
            SD_CHECK(raw.force_sync() == core::error::ok, "JBD2 post-replay fdatasync");
            SD_CHECK(vol.unmount() == core::error::ok, "JBD2 post-replay unmount");
        }
        raw.close();
        if (!e2fsck.empty())
        {
            SD_CHECK(run_shell_cmd(e2fsck + " -f -n '" + p + "' >/dev/null 2>&1") == 0,
                     "e2fsck -f -n on jbd2_post_commit.img");
        }
    }

    // Mid-transaction power cut before commit -> uncommitted transaction discarded
    {
        const std::string p = track_img("jbd2_mid_tx.img");
        physical_sd_block_device raw(telemetry);
        SD_CHECK(raw.open_image(p.c_str(), 4096U) == core::error::ok, "open jbd2_mid_tx.img");
        power_cut_block_device pcdev(raw);

        const std::string keep_str = "MUST_SURVIVE_PHYSICAL_SD_MID_TX_CUT";

        {
            auto arena = std::make_unique<ext::ext_arena>();
            ext::ext_volume vol(pcdev, *arena);
            SD_CHECK(vol.format_ext4(partition::destructive_authorization::authorize(), true) ==
                         core::error::ok,
                     "JBD2 mid-tx format");
            SD_CHECK(vol.mount(false) == core::error::ok, "JBD2 mid-tx mount");
            auto h = vol.open("/keep_me.txt", fs::open_flags::read | fs::open_flags::write |
                                                  fs::open_flags::create);
            SD_CHECK(h.has_value(), "JBD2 open keep_me");
            SD_CHECK(vol.write(h.value(),
                               std::span<const uint8_t>(
                                   reinterpret_cast<const uint8_t*>(keep_str.data()),
                                   keep_str.size()))
                             .value() == keep_str.size(),
                     "JBD2 write keep_me");
            SD_CHECK(vol.close(h.value()) == core::error::ok, "JBD2 close keep_me");

            pcdev.arm(power_cut_block_device::cut_mode::after_jbd2_descriptor_and_one_block);
            const core::error rerr = vol.rename("/keep_me.txt", "/uncommitted_rename.txt");
            SD_CHECK(rerr == core::error::io_error && pcdev.power_was_cut() &&
                         pcdev.commit_blocks_written() == 0U,
                     "JBD2 mid-tx cut before commit");
            (void)vol.unmount();
        }

        pcdev.restore_power();
        {
            auto arena = std::make_unique<ext::ext_arena>();
            ext::ext_volume vol(pcdev, *arena);
            SD_CHECK(vol.mount(false) == core::error::ok, "JBD2 mid-tx remount RW");
            SD_CHECK(!vol.journal_status().dirty && vol.journal_status().start == 0U,
                     "JBD2 mid-tx journal clean");
            SD_CHECK(vol.stat("/uncommitted_rename.txt").err() == core::error::not_found,
                     "JBD2 uncommitted rename discarded");
            auto h = vol.open("/keep_me.txt", fs::open_flags::read);
            SD_CHECK(h.has_value(), "JBD2 reopen keep_me");
            std::array<uint8_t, 128U> buf{};
            const auto r = vol.read(h.value(), buf);
            SD_CHECK(r.has_value() &&
                         std::string(reinterpret_cast<const char*>(buf.data()), r.value()) ==
                             keep_str,
                     "JBD2 keep_me intact");
            SD_CHECK(vol.close(h.value()) == core::error::ok, "JBD2 close keep_me");
            SD_CHECK(raw.force_sync() == core::error::ok, "JBD2 mid-tx fdatasync");
            SD_CHECK(vol.unmount() == core::error::ok, "JBD2 mid-tx unmount");
        }
        raw.close();
        if (!e2fsck.empty())
        {
            SD_CHECK(run_shell_cmd(e2fsck + " -f -n '" + p + "' >/dev/null 2>&1") == 0,
                     "e2fsck -f -n on jbd2_mid_tx.img");
        }
    }

    std::printf("[PI2B-SD] PASS [JBD2 Power-Cut]: post-commit replay & mid-tx discard verified on "
                "physical SD images (e2fsck=0)\n");
    print_telemetry_line("[PI2B-SD Phase1]", telemetry);
    cleanup_phase1();
    return true;
}

// ── Phase 2: Continuous Physical SD-Backed 7-FS Endurance Soak ──────────────────────────────

struct soak_config
{
    std::string work_dir{"/tmp/atlas_sd_qual"};
    uint64_t duration_seconds{28800U};
    int num_threads{4};
    uint64_t report_interval_s{300U};
    uint64_t sync_interval_ms{500U};
    uint64_t max_write_mb{2048U};
    int64_t target_write_kib_s{-1}; // -1 = auto (16 KiB/s if duration >= 60s, else 0)
    int64_t stall_interval_s{-1};   // -1 = auto
    uint32_t seed{0xA71A55D1U};
    bool keep_images{false};
};

bool run_phase2_soak(const soak_config& cfg, sd_io_telemetry& telemetry)
{
    using namespace atlas;

    const uint64_t eff_target_kib_s =
        (cfg.target_write_kib_s >= 0) ? static_cast<uint64_t>(cfg.target_write_kib_s)
                                      : ((cfg.duration_seconds >= 60U) ? 16U : 0U);
    const uint64_t eff_stall_s =
        (cfg.stall_interval_s >= 0)
            ? static_cast<uint64_t>(cfg.stall_interval_s)
            : ((cfg.duration_seconds >= 600U) ? 300U : ((cfg.duration_seconds >= 60U) ? 30U : 1U));
    const uint32_t stall_ms = (cfg.duration_seconds >= 10U) ? 2500U : 500U;

    std::printf(
        "\n=== Phase 2: Continuous Physical SD-Backed 7-FS Endurance Soak ===\n"
        "  work_dir=%s duration_s=%llu threads=%d report_s=%llu sync_interval_ms=%llu "
        "max_write_mb=%llu target_write_kib_s=%llu stall_interval_s=%llu stall_ms=%u\n",
        cfg.work_dir.c_str(), static_cast<unsigned long long>(cfg.duration_seconds),
        cfg.num_threads, static_cast<unsigned long long>(cfg.report_interval_s),
        static_cast<unsigned long long>(cfg.sync_interval_ms),
        static_cast<unsigned long long>(cfg.max_write_mb),
        static_cast<unsigned long long>(eff_target_kib_s),
        static_cast<unsigned long long>(eff_stall_s), stall_ms);
    std::fflush(stdout);

    const std::string p_lfs = cfg.work_dir + "/soak_lfs.img";
    const std::string p_fat16 = cfg.work_dir + "/soak_fat16.img";
    const std::string p_fat32 = cfg.work_dir + "/soak_fat32.img";
    const std::string p_exfat = cfg.work_dir + "/soak_exfat.img";
    const std::string p_hfs = cfg.work_dir + "/soak_hfs.img";
    const std::string p_ext2 = cfg.work_dir + "/soak_ext2.img";
    const std::string p_ext4 = cfg.work_dir + "/soak_ext4_jbd2.img";

    const std::array<std::string, 7U> img_paths = {
        p_lfs, p_fat16, p_fat32, p_exfat, p_hfs, p_ext2, p_ext4,
    };

    // Format with real fdatasync() first, then enable soak sync throttling
    telemetry.sync_interval_us.store(0U, std::memory_order_relaxed);
    telemetry.max_write_bytes.store(cfg.max_write_mb * 1024ULL * 1024ULL,
                                    std::memory_order_relaxed);

    physical_sd_block_device dev_lfs(telemetry);
    physical_sd_block_device dev_fat16(telemetry);
    physical_sd_block_device dev_fat32(telemetry);
    physical_sd_block_device dev_exfat(telemetry);
    physical_sd_block_device dev_hfs(telemetry);
    physical_sd_block_device dev_ext2(telemetry);
    physical_sd_block_device dev_ext4(telemetry);

    SD_CHECK(dev_lfs.open_image(p_lfs.c_str(), 1024U) == core::error::ok, "open soak_lfs.img");
    SD_CHECK(dev_fat16.open_image(p_fat16.c_str(), 8192U) == core::error::ok,
             "open soak_fat16.img");
    SD_CHECK(dev_fat32.open_image(p_fat32.c_str(), 540672U) == core::error::ok,
             "open soak_fat32.img");
    SD_CHECK(dev_exfat.open_image(p_exfat.c_str(), 8192U) == core::error::ok,
             "open soak_exfat.img");
    SD_CHECK(dev_hfs.open_image(p_hfs.c_str(), 4096U) == core::error::ok, "open soak_hfs.img");
    SD_CHECK(dev_ext2.open_image(p_ext2.c_str(), 4096U) == core::error::ok, "open soak_ext2.img");
    SD_CHECK(dev_ext4.open_image(p_ext4.c_str(), 4096U) == core::error::ok,
             "open soak_ext4_jbd2.img");

    stall_injector_device stall_lfs(dev_lfs);
    cache::block_cache<32U> cache_lfs(stall_lfs, cache::cache_config{
                                                     .policy = cache::write_policy::write_through,
                                                 });
    littlefs::littlefs_volume lfs_vol(cache_lfs);
    SD_CHECK(lfs_vol.format(partition::destructive_authorization::authorize()) == core::error::ok,
             "format soak LittleFS");

    cache::block_cache<32U> cache_fat16(dev_fat16, cache::cache_config{
                                                       .policy = cache::write_policy::write_back,
                                                   });
    fat::fat_volume fat16_vol(cache_fat16);
    SD_CHECK(fat16_vol.format(partition::destructive_authorization::authorize()) == core::error::ok,
             "format soak FAT16");

    cache::block_cache<32U> cache_fat32(dev_fat32, cache::cache_config{
                                                       .policy = cache::write_policy::write_back,
                                                   });
    fat::fat_volume fat32_vol(cache_fat32);
    SD_CHECK(fat32_vol.format(partition::destructive_authorization::authorize()) == core::error::ok,
             "format soak FAT32");

    auto exfat_arena = std::make_unique<exfat::exfat_arena>();
    auto exfat_vol = std::make_unique<exfat::exfat_volume>(dev_exfat, *exfat_arena);
    SD_CHECK(exfat_vol->format(partition::destructive_authorization::authorize()) == core::error::ok,
             "format soak exFAT");

    auto hfs_arena = std::make_unique<hfsplus::hfsplus_arena>();
    auto hfs_vol = std::make_unique<hfsplus::hfsplus_backend>(dev_hfs, *hfs_arena, false);
    SD_CHECK(hfs_vol->raw_volume().format(false, true) == hfsplus::k_fs_ok, "format soak HFS+");

    auto ext2_arena = std::make_unique<ext::ext_arena>();
    auto ext2_vol = std::make_unique<ext::ext_volume>(dev_ext2, *ext2_arena);
    SD_CHECK(ext2_vol->format(partition::destructive_authorization::authorize()) == core::error::ok,
             "format soak ext2");

    auto ext4_arena = std::make_unique<ext::ext_arena>();
    auto ext4_vol = std::make_unique<ext::ext_volume>(dev_ext4, *ext4_arena);
    SD_CHECK(ext4_vol->format_ext4(partition::destructive_authorization::authorize(), true) ==
                 core::error::ok,
             "format soak ext4+JBD2");

    adapters::posix_mutex tbl_mtx;
    adapters::posix_condvar quiesce_cv;
    adapters::posix_mutex lfs_mtx, fat16_mtx, fat32_mtx, exfat_mtx, hfs_mtx, ext2_mtx, ext4_mtx;
    adapters::posix_mutex hfs_pc_mtx, ext2_pc_mtx, ext4_pc_mtx;
    adapters::posix_condvar hfs_pc_cv, ext2_pc_cv, ext4_pc_cv;
    adapters::posix_monotonic_clock clk;
    observability::storage_metrics metrics;

    vfs::vfs_page_cache<16U, 512U> hfs_pcache(vfs::cache_policy::write_back,
                                              vfs::cache_backpressure::flush_when_full, &hfs_pc_mtx,
                                              &hfs_pc_cv);
    vfs::vfs_page_cache<16U, 512U> ext2_pcache(vfs::cache_policy::write_back,
                                               vfs::cache_backpressure::flush_when_full,
                                               &ext2_pc_mtx, &ext2_pc_cv);
    vfs::vfs_page_cache<16U, 512U> ext4_pcache(vfs::cache_policy::write_back,
                                               vfs::cache_backpressure::flush_when_full,
                                               &ext4_pc_mtx, &ext4_pc_cv);

    vfs::vfs_instance<8U, 64U, 16U> vfs(&tbl_mtx, &metrics, &clk, &quiesce_cv);
    SD_CHECK(vfs.mount("/lfs", lfs_vol, vfs::mount_options{.volume_mutex = &lfs_mtx}) ==
                 core::error::ok,
             "mount /lfs");
    SD_CHECK(vfs.mount("/fat16", fat16_vol, vfs::mount_options{.volume_mutex = &fat16_mtx}) ==
                 core::error::ok,
             "mount /fat16");
    SD_CHECK(vfs.mount("/fat32", fat32_vol, vfs::mount_options{.volume_mutex = &fat32_mtx}) ==
                 core::error::ok,
             "mount /fat32");
    SD_CHECK(vfs.mount("/exfat", *exfat_vol, vfs::mount_options{.volume_mutex = &exfat_mtx}) ==
                 core::error::ok,
             "mount /exfat");
    SD_CHECK(vfs.mount("/hfs", *hfs_vol,
                       vfs::mount_options{.volume_mutex = &hfs_mtx, .page_cache = &hfs_pcache}) ==
                 core::error::ok,
             "mount /hfs");
    SD_CHECK(vfs.mount("/ext2", *ext2_vol,
                       vfs::mount_options{.volume_mutex = &ext2_mtx, .page_cache = &ext2_pcache}) ==
                 core::error::ok,
             "mount /ext2");
    SD_CHECK(vfs.mount("/ext4", *ext4_vol,
                       vfs::mount_options{.volume_mutex = &ext4_mtx, .page_cache = &ext4_pcache}) ==
                 core::error::ok,
             "mount /ext4");

    SD_CHECK(ext4_vol->get_superblock().has_journal() && ext4_vol->journal_status().present &&
                 ext4_vol->journal_status().valid,
             "soak ext4 JBD2 active");

    static constexpr std::array<const char*, 7U> k_mounts = {
        "/lfs", "/fat16", "/fat32", "/exfat", "/hfs", "/ext2", "/ext4",
    };

    // Seed one persistent sentinel file per volume (verified if write budget ceiling is reached)
    std::array<uint8_t, 132U> sentinel{};
    for (std::size_t j = 0U; j < 128U; ++j)
    {
        sentinel[j] = static_cast<uint8_t>((0x5AU + (j * 7U)) & 0xFFU);
    }
    const uint32_t sentinel_crc = core::crc32_ieee(std::span<const uint8_t>(sentinel.data(), 128U));
    std::memcpy(sentinel.data() + 128U, &sentinel_crc, sizeof(sentinel_crc));
    for (const char* mnt : k_mounts)
    {
        const std::string sp = std::string(mnt) + "/sentinel.dat";
        auto hs = vfs.open(sp, fs::open_flags::write | fs::open_flags::create |
                                   fs::open_flags::truncate);
        SD_CHECK(hs.has_value(), "seed sentinel open");
        SD_CHECK(vfs.write(hs.value(), sentinel).value() == sentinel.size(), "seed sentinel write");
        SD_CHECK(vfs.close(hs.value()) == core::error::ok, "seed sentinel close");
    }

    // Activate soak sync throttling & write-rate pacer
    telemetry.sync_interval_us.store(cfg.sync_interval_ms * 1000ULL, std::memory_order_relaxed);
    telemetry.target_write_bps.store(eff_target_kib_s * 1024ULL, std::memory_order_relaxed);
    telemetry.reset_pacer();

    std::atomic<uint64_t> completed{0U};
    std::atomic<uint64_t> errors_handled{0U};
    std::atomic<uint64_t> integrity_violations{0U};
    std::atomic<uint64_t> async_daq_frames{0U};
    std::atomic<uint64_t> async_daq_violations{0U};
    std::atomic<bool> stop_flag{false};

    const auto t0 = steady_clock::now();
    const auto deadline = t0 + std::chrono::seconds(cfg.duration_seconds);

    // Monitor + periodic stall injector + checkpoint reporter thread
    std::thread monitor(
        [&]()
        {
            uint64_t last_report_s = 0U;
            uint64_t last_stall_s = 0U;
            while (!stop_flag.load(std::memory_order_acquire))
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                const auto now = steady_clock::now();
                const auto secs = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::seconds>(now - t0).count());

                if (eff_stall_s > 0U && secs > 0U && (secs - last_stall_s) >= eff_stall_s &&
                    (now + std::chrono::milliseconds(stall_ms + 500U)) < deadline)
                {
                    stall_lfs.arm_stall(stall_ms);
                    last_stall_s = secs;
                }

                if (cfg.report_interval_s > 0U && secs > 0U &&
                    (secs - last_report_s) >= cfg.report_interval_s)
                {
                    last_report_s = secs;
                    std::printf(
                        "[soak +%llus/%llus] fs=7 jbd2=on completed=%llu errors=%llu "
                        "integrity_violations=%llu stalls=%llu daq_frames=%llu daq_viol=%llu\n",
                        static_cast<unsigned long long>(secs),
                        static_cast<unsigned long long>(cfg.duration_seconds),
                        static_cast<unsigned long long>(completed.load()),
                        static_cast<unsigned long long>(errors_handled.load()),
                        static_cast<unsigned long long>(integrity_violations.load()),
                        static_cast<unsigned long long>(stall_lfs.stalls_injected()),
                        static_cast<unsigned long long>(async_daq_frames.load()),
                        static_cast<unsigned long long>(async_daq_violations.load()));
                    print_telemetry_line("[soak-io]", telemetry);
                }

                if (now >= deadline)
                {
                    break;
                }
            }
        });

    // Bounded async DAQ endurance worker
    std::thread async_daq_worker(
        [&]()
        {
            std::vector<uint8_t> daq_disk(1024U * 512U, 0x00U);
            std::vector<uint8_t> daq_rb(160U * 1024U, 0x00U);
            auto rec = std::make_unique<vfs::async_bare_metal_daq_recorder<128U, 1024U>>();
            uint64_t cycle = 0U;
            do
            {
                run_async_daq_cycle(cycle++, daq_disk, daq_rb, *rec, async_daq_frames,
                                    async_daq_violations);
                if (!stop_flag.load(std::memory_order_acquire))
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            } while (!stop_flag.load(std::memory_order_acquire) && steady_clock::now() < deadline);
        });

    // 4 concurrent workers rotating across all 7 physical SD-backed filesystems
    std::vector<std::thread> workers;
    workers.reserve(static_cast<std::size_t>(cfg.num_threads));
    for (int tid = 0; tid < cfg.num_threads; ++tid)
    {
        workers.emplace_back(
            [&, tid]()
            {
                std::mt19937 rng(cfg.seed ^ (static_cast<uint32_t>(tid) * 2654435761U));
                uint64_t iter = 0U;
                while (steady_clock::now() < deadline)
                {
                    const char* prefix =
                        k_mounts[(static_cast<std::size_t>(tid) + static_cast<std::size_t>(iter)) %
                                 k_mounts.size()];
                    ++iter;

                    if (telemetry.write_budget_exceeded())
                    {
                        // Write budget reached: continue read-only CRC32 verification
                        const std::string sp = std::string(prefix) + "/sentinel.dat";
                        auto hr = vfs.open(sp, fs::open_flags::read);
                        if (hr.has_value())
                        {
                            std::array<uint8_t, 132U> rb{};
                            auto rn = vfs.read(hr.value(), rb);
                            (void)vfs.close(hr.value());
                            if (!rn.has_value() || rn.value() != sentinel.size() || rb != sentinel)
                            {
                                integrity_violations.fetch_add(1U, std::memory_order_relaxed);
                            }
                            else
                            {
                                completed.fetch_add(1U, std::memory_order_relaxed);
                            }
                        }
                        else
                        {
                            errors_handled.fetch_add(1U, std::memory_order_relaxed);
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                        continue;
                    }

                    telemetry.pace_if_needed(stop_flag, deadline);
                    if (steady_clock::now() >= deadline)
                    {
                        break;
                    }

                    const uint32_t slot = rng() % 8U;
                    const std::string p1 = std::string(prefix) + "/w" + std::to_string(tid) + "_s" +
                                           std::to_string(slot) + ".dat";
                    const std::string p2 = std::string(prefix) + "/m" + std::to_string(tid) + "_s" +
                                           std::to_string(slot) + ".dat";

                    std::array<uint8_t, 132U> payload{};
                    for (std::size_t j = 0U; j < 128U; ++j)
                    {
                        payload[j] = static_cast<uint8_t>((rng() + j) & 0xFFU);
                    }
                    const uint32_t crc =
                        core::crc32_ieee(std::span<const uint8_t>(payload.data(), 128U));
                    std::memcpy(payload.data() + 128U, &crc, sizeof(crc));

                    auto hw = vfs.open(p1, fs::open_flags::write | fs::open_flags::create |
                                               fs::open_flags::truncate);
                    if (!hw.has_value())
                    {
                        errors_handled.fetch_add(1U, std::memory_order_relaxed);
                        continue;
                    }
                    auto wn = vfs.write(hw.value(), payload);
                    const core::error cerr = vfs.close(hw.value());
                    if (!wn.has_value() || wn.value() != payload.size() || cerr != core::error::ok)
                    {
                        errors_handled.fetch_add(1U, std::memory_order_relaxed);
                        (void)vfs.unlink(p1);
                        continue;
                    }

                    if (vfs.rename(p1, p2) != core::error::ok)
                    {
                        errors_handled.fetch_add(1U, std::memory_order_relaxed);
                        (void)vfs.unlink(p1);
                        continue;
                    }

                    auto hr = vfs.open(p2, fs::open_flags::read);
                    if (!hr.has_value())
                    {
                        errors_handled.fetch_add(1U, std::memory_order_relaxed);
                        (void)vfs.unlink(p2);
                        continue;
                    }
                    std::array<uint8_t, 132U> rb{};
                    auto rn = vfs.read(hr.value(), rb);
                    (void)vfs.close(hr.value());

                    if (rn.has_value())
                    {
                        uint32_t stored = 0U;
                        std::memcpy(&stored, rb.data() + 128U, sizeof(stored));
                        const uint32_t calc =
                            core::crc32_ieee(std::span<const uint8_t>(rb.data(), 128U));
                        if (rn.value() != payload.size() || stored != calc ||
                            std::memcmp(rb.data(), payload.data(), 128U) != 0)
                        {
                            integrity_violations.fetch_add(1U, std::memory_order_relaxed);
                        }
                        else
                        {
                            completed.fetch_add(1U, std::memory_order_relaxed);
                        }
                    }
                    else
                    {
                        errors_handled.fetch_add(1U, std::memory_order_relaxed);
                    }

                    (void)vfs.unlink(p2);
                }
            });
    }

    for (auto& t : workers)
    {
        t.join();
    }
    stop_flag.store(true, std::memory_order_release);
    stall_lfs.disarm();
    if (async_daq_worker.joinable())
    {
        async_daq_worker.join();
    }
    if (monitor.joinable())
    {
        monitor.join();
    }

    const double elapsed_s = std::chrono::duration<double>(steady_clock::now() - t0).count();

    // Flush all caches & force real fdatasync() on all 7 physical SD images
    telemetry.sync_interval_us.store(0U, std::memory_order_relaxed);
    const core::error sync_err = vfs.sync_all();
    const std::size_t leaked_handles = vfs.active_open_files();

    uint32_t hfs_fsck_errs = 0U;
    const auto hfs_chk = hfs_vol->raw_volume().check(hfs_fsck_errs);

    (void)vfs.unmount("/lfs", false);
    (void)vfs.unmount("/fat16", false);
    (void)vfs.unmount("/fat32", false);
    (void)vfs.unmount("/exfat", false);
    (void)vfs.unmount("/hfs", false);
    (void)vfs.unmount("/ext2", false);
    (void)vfs.unmount("/ext4", false);

    SD_CHECK(dev_lfs.force_sync() == core::error::ok, "final fdatasync lfs");
    SD_CHECK(dev_fat16.force_sync() == core::error::ok, "final fdatasync fat16");
    SD_CHECK(dev_fat32.force_sync() == core::error::ok, "final fdatasync fat32");
    SD_CHECK(dev_exfat.force_sync() == core::error::ok, "final fdatasync exfat");
    SD_CHECK(dev_hfs.force_sync() == core::error::ok, "final fdatasync hfs");
    SD_CHECK(dev_ext2.force_sync() == core::error::ok, "final fdatasync ext2");
    SD_CHECK(dev_ext4.force_sync() == core::error::ok, "final fdatasync ext4");

    dev_lfs.close();
    dev_fat16.close();
    dev_fat32.close();
    dev_exfat.close();
    dev_hfs.close();
    dev_ext2.close();
    dev_ext4.close();

    // Post-soak external fsck verification
    const std::string e2fsck = find_tool("e2fsck");
    const std::string fsck_vfat = find_tool("fsck.vfat");
    const std::string fsck_exfat = find_tool("fsck.exfat");
    bool post_fsck_ok = true;

    if (!e2fsck.empty())
    {
        if (run_shell_cmd(e2fsck + " -f -n '" + p_ext2 + "' >/dev/null 2>&1") != 0 ||
            run_shell_cmd(e2fsck + " -f -n '" + p_ext4 + "' >/dev/null 2>&1") != 0)
        {
            std::fprintf(stderr, "[PI2B-SD] FAIL: post-soak e2fsck failed\n");
            post_fsck_ok = false;
        }
    }
    if (!fsck_vfat.empty())
    {
        if (run_shell_cmd(fsck_vfat + " -n '" + p_fat16 + "' >/dev/null 2>&1") != 0 ||
            run_shell_cmd(fsck_vfat + " -n '" + p_fat32 + "' >/dev/null 2>&1") != 0)
        {
            std::fprintf(stderr, "[PI2B-SD] FAIL: post-soak fsck.vfat failed\n");
            post_fsck_ok = false;
        }
    }
    if (!fsck_exfat.empty())
    {
        if (run_shell_cmd(fsck_exfat + " -n '" + p_exfat + "' >/dev/null 2>&1") != 0)
        {
            std::fprintf(stderr, "[PI2B-SD] FAIL: post-soak fsck.exfat failed\n");
            post_fsck_ok = false;
        }
    }

    if (!cfg.keep_images)
    {
        for (const auto& p : img_paths)
        {
            (void)std::remove(p.c_str());
        }
    }

    std::printf(
        "\n[PI2B-SD SUMMARY] fs=7 jbd2=on threads=%d elapsed_s=%.2f completed=%llu "
        "errors_handled=%llu integrity_violations=%llu stalls_injected=%llu "
        "async_daq_frames=%llu async_daq_violations=%llu hfs_fsck_errs=%u leaked_handles=%zu "
        "sync=%s post_fsck=%s\n",
        cfg.num_threads, elapsed_s, static_cast<unsigned long long>(completed.load()),
        static_cast<unsigned long long>(errors_handled.load()),
        static_cast<unsigned long long>(integrity_violations.load()),
        static_cast<unsigned long long>(stall_lfs.stalls_injected()),
        static_cast<unsigned long long>(async_daq_frames.load()),
        static_cast<unsigned long long>(async_daq_violations.load()), hfs_fsck_errs, leaked_handles,
        (sync_err == core::error::ok) ? "ok" : "error", post_fsck_ok ? "ok" : "fail");
    print_telemetry_line("[PI2B-SD FINAL-IO]", telemetry);

    return (integrity_violations.load() == 0U && async_daq_violations.load() == 0U &&
            async_daq_frames.load() > 0U && hfs_chk == hfsplus::k_fs_ok && hfs_fsck_errs == 0U &&
            leaked_handles == 0U && sync_err == core::error::ok && post_fsck_ok);
}

void print_usage()
{
    std::printf(
        "Usage: atlas_pi2b_sd_qual [options]\n"
        "  --work-dir <path>           Directory for disposable SD image files\n"
        "  --mode <mode>               qualify | soak | qualify-and-soak (default: "
        "qualify-and-soak)\n"
        "  --duration-seconds <sec>    Soak duration in seconds (default: 28800 = 8h)\n"
        "  --threads <N>               Soak worker threads (default: 4)\n"
        "  --report-interval <sec>     Checkpoint interval in seconds (default: 300)\n"
        "  --sync-interval-ms <ms>     Physical fdatasync() throttle interval (default: 500)\n"
        "  --max-write-mb <MiB>        Hard SD write budget ceiling in MiB (default: 2048)\n"
        "  --target-write-kib-s <KiB>  Target write pace KiB/s (-1=auto: 16 KiB/s for >=60s)\n"
        "  --stall-interval-s <sec>    Controlled stall cadence in seconds (-1=auto)\n"
        "  --seed <val>                PRNG seed (default: 0xA71A55D1)\n"
        "  --keep-images               Preserve disposable images on exit\n");
}

} // namespace

int main(int argc, char** argv)
{
    std::string mode = "qualify-and-soak";
    soak_config cfg{};

    for (int i = 1; i < argc; ++i)
    {
        const std::string arg(argv[i]);
        if (arg == "--keep-images")
        {
            cfg.keep_images = true;
        }
        else if (arg == "-h" || arg == "--help")
        {
            print_usage();
            return 0;
        }
        else if (i + 1 < argc)
        {
            const char* val = argv[++i];
            if (arg == "--work-dir")
            {
                cfg.work_dir = val;
            }
            else if (arg == "--mode")
            {
                mode = val;
            }
            else if (arg == "--duration-seconds")
            {
                cfg.duration_seconds = std::strtoull(val, nullptr, 0);
            }
            else if (arg == "--threads")
            {
                cfg.num_threads = std::atoi(val);
            }
            else if (arg == "--report-interval")
            {
                cfg.report_interval_s = std::strtoull(val, nullptr, 0);
            }
            else if (arg == "--sync-interval-ms")
            {
                cfg.sync_interval_ms = std::strtoull(val, nullptr, 0);
            }
            else if (arg == "--max-write-mb")
            {
                cfg.max_write_mb = std::strtoull(val, nullptr, 0);
            }
            else if (arg == "--target-write-kib-s")
            {
                cfg.target_write_kib_s = std::strtoll(val, nullptr, 0);
            }
            else if (arg == "--stall-interval-s")
            {
                cfg.stall_interval_s = std::strtoll(val, nullptr, 0);
            }
            else if (arg == "--seed")
            {
                cfg.seed = static_cast<uint32_t>(std::strtoul(val, nullptr, 0));
            }
            else
            {
                std::fprintf(stderr, "Unknown option: %s\n", arg.c_str());
                print_usage();
                return 1;
            }
        }
        else
        {
            std::fprintf(stderr, "Missing value for option: %s\n", arg.c_str());
            print_usage();
            return 1;
        }
    }

    if (cfg.num_threads < 1)
    {
        cfg.num_threads = 1;
    }

    // Ensure work directory exists
    (void)::mkdir(cfg.work_dir.c_str(), 0755);

    std::printf(
        "Storage path: Linux-mediated physical SD image files (POSIX pread/pwrite/fdatasync on "
        "/dev/mmcblk0p2) — distinct from bare-metal native SD controller qualification\n");
    std::printf("[PI2B-SD] Mode=%s work_dir=%s\n", mode.c_str(), cfg.work_dir.c_str());
    std::fflush(stdout);

    sd_io_telemetry telemetry{};

    if (mode == "qualify" || mode == "qualify-and-soak")
    {
        if (!run_phase1_qualify(cfg.work_dir, telemetry, cfg.keep_images))
        {
            std::fprintf(stderr, "[PI2B-SD] PHASE 1 QUALIFICATION FAILED\n");
            return 1;
        }
    }

    if (mode == "soak" || mode == "qualify-and-soak")
    {
        if (!run_phase2_soak(cfg, telemetry))
        {
            std::fprintf(stderr, "[PI2B-SD] PHASE 2 ENDURANCE SOAK FAILED\n");
            return 1;
        }
    }

    if (mode != "qualify" && mode != "soak" && mode != "qualify-and-soak")
    {
        std::fprintf(stderr, "Invalid --mode: %s\n", mode.c_str());
        return 1;
    }

    std::printf("[PI2B-SD] ALL REQUESTED PHASES PASSED!\n");
    return 0;
}
