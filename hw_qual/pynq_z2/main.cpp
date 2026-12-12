// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file main.cpp
/// @brief Integrated bare-metal ARM Cortex-A9 qualification firmware for PYNQ-Z2 (Zynq-7000).
///
/// Executes three qualification phases over UART0 (115200 8N1) with zero OS, zero RTOS,
/// zero heap allocation, zero exceptions, and zero RTTI:
///   Phase 1: Physical Zynq SD0 SDHCI hardware probe (READ-ONLY safe by default),
///            4-bit high-speed negotiation, polled + SDMA single/multi-block reads with
///            Cortex-A9 L1 D-cache maintenance, latency histogram, and LBA 0 MBR/GPT inspection.
///   Phase 2: All 7 native Atlas filesystems in DDR (LittleFS, FAT16, FAT32, exFAT, HFS+,
///            ext2, ext4+JBD2 including JBD2 post-commit power-cut recovery).
///   Phase 3: Bare-metal async DAQ (`async_extent_file` + `async_bare_metal_daq_recorder`),
///            160 KiB/s with 2x 2.5s stalls, explicit `queue_full` backpressure, cancellation,
///            100% IEEE CRC32 verification, and configurable continuous endurance soak.

#include "atlas/block/async_block_device.hpp"
#include "atlas/block/block_device.hpp"
#include "atlas/core/byte_order.hpp"
#include "atlas/core/crc.hpp"
#include "atlas/core/error.hpp"
#include "atlas/exfat/exfat_volume.hpp"
#include "atlas/ext/ext_volume.hpp"
#include "atlas/fat/fat_volume.hpp"
#include "atlas/hfsplus/hfsplus_backend.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/partition/gpt.hpp"
#include "atlas/partition/mbr.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/async_file_io.hpp"
#include "hephaestus/hal/cache_a9.hpp"
#include "hephaestus/hal/clock_us.hpp"
#include "hephaestus/hal/platform_clock.hpp"
#include "hephaestus/hal/rcc.hpp"
#include "hephaestus/hal/sd_host.hpp"
#include "hephaestus/hal/sdio.hpp"
#include "hephaestus/hal/timer.hpp"
#include "hephaestus/hal/uart.hpp"
#include "hephaestus/hal/watchdog.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>

#ifndef ATLAS_ENDURANCE_SECONDS
#define ATLAS_ENDURANCE_SECONDS 15U
#endif

#ifndef ATLAS_HW_ALLOW_SD_WRITE
#define ATLAS_HW_ALLOW_SD_WRITE 0
#endif

namespace
{

namespace hal = hephaestus::hal;

constexpr hal::uart_id k_console_uart = hal::uart_id::uart0;
constexpr std::uint32_t k_sector_size = 512U;

// ── 64-bit monotonic microsecond clock (handles 32-bit wrap at ~71 min) ──────

std::uint32_t g_last_clock_us = 0U;
std::uint64_t g_clock_high_us = 0U;

void clock64_init() noexcept
{
    hal::clock_us_init();
    g_last_clock_us = hal::clock_us();
    g_clock_high_us = 0U;
}

[[nodiscard]] std::uint64_t now_us64() noexcept
{
    const std::uint32_t cur = hal::clock_us();
    if (cur < g_last_clock_us)
    {
        g_clock_high_us += (1ULL << 32U);
    }
    g_last_clock_us = cur;
    return g_clock_high_us | static_cast<std::uint64_t>(cur);
}

// ── Zero-alloc UART0 console helpers ─────────────────────────────────────────

void console_init() noexcept
{
    hal::rcc_enable_uart_clock(k_console_uart);
    hal::uart_config cfg{};
    cfg.id = k_console_uart;
    cfg.baud_rate = 115200U;
    hal::uart_init(cfg);
}

void u_char(char c) noexcept
{
    if (c == '\n')
    {
        hal::uart_put_char(k_console_uart, '\r');
    }
    hal::uart_put_char(k_console_uart, c);
}

void u_str(std::string_view s) noexcept
{
    for (char c : s)
    {
        u_char(c);
    }
}

void u_ln(std::string_view s = {}) noexcept
{
    if (!s.empty())
    {
        u_str(s);
    }
    u_char('\n');
}

void u_u64(std::uint64_t val) noexcept
{
    char buf[24];
    std::size_t n = 0U;
    if (val == 0U)
    {
        u_char('0');
        return;
    }
    while (val > 0U && n < sizeof(buf))
    {
        buf[n++] = static_cast<char>('0' + (val % 10U));
        val /= 10U;
    }
    while (n > 0U)
    {
        u_char(buf[--n]);
    }
}

void u_i64(std::int64_t val) noexcept
{
    if (val < 0)
    {
        u_char('-');
        u_u64(static_cast<std::uint64_t>(-(val + 1)) + 1U);
    }
    else
    {
        u_u64(static_cast<std::uint64_t>(val));
    }
}

void u_hex(std::uint64_t val, std::uint8_t width) noexcept
{
    static constexpr char k_hex[] = "0123456789ABCDEF";
    for (std::uint8_t i = width; i > 0U; --i)
    {
        const std::uint8_t shift = static_cast<std::uint8_t>((i - 1U) * 4U);
        u_char(k_hex[(val >> shift) & 0xFU]);
    }
}

void u_fixed2(std::uint64_t value_x100) noexcept
{
    u_u64(value_x100 / 100U);
    u_char('.');
    const std::uint64_t frac = value_x100 % 100U;
    u_char(static_cast<char>('0' + (frac / 10U)));
    u_char(static_cast<char>('0' + (frac % 10U)));
}

void u_mib_per_sec(std::uint64_t bytes, std::uint64_t elapsed_us) noexcept
{
    if (elapsed_us == 0U)
    {
        u_str("0.00");
        return;
    }
    // (bytes / 1048576) / (elapsed_us / 1e6) * 100 = (bytes * 100000000) / (elapsed_us * 1048576)
    // Reduce factor: 100000000 / 1048576 = 1562500 / 16384 = 390625 / 4096
    const std::uint64_t num = (bytes / 64U) * 390625ULL;
    const std::uint64_t den = elapsed_us * 64ULL;
    const std::uint64_t x100 = (den > 0U) ? (num / den) : 0U;
    u_fixed2(x100);
}

// ── Zero-alloc deterministic latency histogram ───────────────────────────────

struct latency_summary
{
    std::uint32_t count{0U};
    std::uint32_t p50{0U};
    std::uint32_t p95{0U};
    std::uint32_t p99{0U};
    std::uint32_t p999{0U};
    std::uint32_t max{0U};
};

template <std::size_t MaxSamples>
class latency_tracker
{
public:
    void reset() noexcept
    {
        m_count = 0U;
        m_total_seen = 0U;
        m_max_seen = 0U;
    }

    void record(std::uint32_t us) noexcept
    {
        ++m_total_seen;
        if (us > m_max_seen)
        {
            m_max_seen = us;
        }
        if (m_count < MaxSamples)
        {
            m_samples[m_count++] = us;
        }
        else
        {
            // Keep sliding window of most recent MaxSamples while retaining exact global max.
            m_samples[m_total_seen % MaxSamples] = us;
        }
    }

    [[nodiscard]] latency_summary summarize() noexcept
    {
        latency_summary out{};
        out.count = m_count;
        out.max = m_max_seen;
        if (m_count == 0U)
        {
            return out;
        }
        heapsort(m_samples.data(), m_count);
        out.p50 = percentile(500U);
        out.p95 = percentile(950U);
        out.p99 = percentile(990U);
        out.p999 = percentile(999U);
        if (m_samples[m_count - 1U] > out.max)
        {
            out.max = m_samples[m_count - 1U];
        }
        return out;
    }

private:
    static void sift_down(std::uint32_t* arr, std::size_t start, std::size_t end) noexcept
    {
        std::size_t root = start;
        while ((root * 2U + 1U) <= end)
        {
            const std::size_t child = root * 2U + 1U;
            std::size_t swap_idx = root;
            if (arr[swap_idx] < arr[child])
            {
                swap_idx = child;
            }
            if ((child + 1U) <= end && arr[swap_idx] < arr[child + 1U])
            {
                swap_idx = child + 1U;
            }
            if (swap_idx == root)
            {
                return;
            }
            const std::uint32_t tmp = arr[root];
            arr[root] = arr[swap_idx];
            arr[swap_idx] = tmp;
            root = swap_idx;
        }
    }

    static void heapsort(std::uint32_t* arr, std::size_t n) noexcept
    {
        if (n < 2U)
        {
            return;
        }
        for (std::size_t i = n / 2U; i > 0U; --i)
        {
            sift_down(arr, i - 1U, n - 1U);
        }
        for (std::size_t end = n - 1U; end > 0U; --end)
        {
            const std::uint32_t tmp = arr[end];
            arr[end] = arr[0U];
            arr[0U] = tmp;
            sift_down(arr, 0U, end - 1U);
        }
    }

    [[nodiscard]] std::uint32_t percentile(std::uint32_t permille) const noexcept
    {
        if (m_count == 0U)
        {
            return 0U;
        }
        std::size_t idx = (static_cast<std::size_t>(m_count - 1U) * permille) / 1000U;
        if (idx >= m_count)
        {
            idx = m_count - 1U;
        }
        return m_samples[idx];
    }

    std::array<std::uint32_t, MaxSamples> m_samples{};
    std::uint32_t m_count{0U};
    std::uint32_t m_total_seen{0U};
    std::uint32_t m_max_seen{0U};
};

void print_latency_summary(std::string_view label, const latency_summary& s) noexcept
{
    u_str(label);
    u_str(" n=");
    u_u64(s.count);
    u_str(" p50=");
    u_u64(s.p50);
    u_str("us p95=");
    u_u64(s.p95);
    u_str("us p99=");
    u_u64(s.p99);
    u_str("us p999=");
    u_u64(s.p999);
    u_str("us max=");
    u_u64(s.max);
    u_ln("us");
}

// ── Static DDR arenas in .bss (zero heap!) ───────────────────────────────────

// 264 MiB shared DDR ramdisk (covers FAT32 >= 65525 clusters at spc=8 per FATGEN103, plus all other
// FS & DAQ)
constexpr std::size_t k_ddr_disk_bytes = 264U * 1024U * 1024U;
alignas(64) std::array<std::uint8_t, k_ddr_disk_bytes> g_ddr_disk{};

// DMA-aligned physical SD scratch buffers (32-byte L1 D-cache line aligned)
constexpr std::uint32_t k_sd_multi_blocks = 32U;
alignas(32) std::array<std::uint8_t, k_sector_size> g_sd_single_buf{};
alignas(32) std::array<std::uint8_t, k_sd_multi_blocks * k_sector_size> g_sd_multi_buf{};

// Static caller-owned filesystem arenas (.bss, zero heap)
std::optional<atlas::exfat::exfat_arena> g_exfat_arena_opt{};
atlas::hfsplus::hfsplus_arena g_hfsplus_arena{};
atlas::ext::ext_arena g_ext_arena{};

// Static DAQ recorders (512-frame = 512 KiB primary ring + 8-frame undersized backpressure ring)
constexpr std::size_t k_daq_frame_bytes = 1024U;
constexpr std::size_t k_daq_ring_frames = 512U;
using primary_daq_t =
    atlas::vfs::async_bare_metal_daq_recorder<k_daq_ring_frames, k_daq_frame_bytes>;
using small_daq_t = atlas::vfs::async_bare_metal_daq_recorder<8U, k_daq_frame_bytes>;
std::optional<primary_daq_t> g_daq_recorder_opt{};
std::optional<small_daq_t> g_small_daq_recorder_opt{};

[[nodiscard]] atlas::exfat::exfat_arena& get_exfat_arena() noexcept
{
    if (!g_exfat_arena_opt.has_value())
    {
        g_exfat_arena_opt.emplace();
    }
    return *g_exfat_arena_opt;
}

[[nodiscard]] primary_daq_t& get_daq_recorder() noexcept
{
    if (!g_daq_recorder_opt.has_value())
    {
        g_daq_recorder_opt.emplace();
    }
    return *g_daq_recorder_opt;
}

[[nodiscard]] small_daq_t& get_small_daq_recorder() noexcept
{
    if (!g_small_daq_recorder_opt.has_value())
    {
        g_small_daq_recorder_opt.emplace();
    }
    return *g_small_daq_recorder_opt;
}

// Shared latency trackers
latency_tracker<512U> g_sd_lat{};
latency_tracker<1024U> g_soak_lat{};

// Global pass/fail counters
std::uint32_t g_passed = 0U;
std::uint32_t g_failed = 0U;
std::uint64_t g_integrity_violations = 0U;

void record_result(std::string_view name, bool ok) noexcept
{
    if (ok)
    {
        ++g_passed;
        u_str("[PYNQ-QUAL] PASS: ");
        u_ln(name);
    }
    else
    {
        ++g_failed;
        u_str("[PYNQ-QUAL] FAIL: ");
        u_ln(name);
    }
}

// ── Phase 1: Physical Zynq SDHCI Hardware Probe (READ-ONLY SAFE) ─────────────

struct physical_sd_state
{
    bool card_present{false};
    bool initialized{false};
    bool high_capacity{false};
    std::uint32_t rca{0U};
    std::uint64_t block_count{0U};
};

physical_sd_state g_sd_state{};

[[nodiscard]] std::uint32_t sd_card_arg(std::uint64_t lba) noexcept
{
    return g_sd_state.high_capacity ? static_cast<std::uint32_t>(lba)
                                    : static_cast<std::uint32_t>(lba * k_sector_size);
}

// Read-only block_device adapter over physical Zynq SDHCI SDMA for Atlas partition parsers.
class zynq_sd_ro_block_device final : public atlas::block::block_device
{
public:
    [[nodiscard]] atlas::block::block_device_info info() const noexcept override
    {
        return atlas::block::block_device_info{
            .sector_count = g_sd_state.block_count,
            .sector_size = k_sector_size,
            .read_only = true,
            .supports_trim = false,
            .has_volatile_write_cache = false,
            .removable = true,
        };
    }

    [[nodiscard]] bool is_present() const noexcept override
    {
        return g_sd_state.initialized && hal::sdio_hw_card_inserted();
    }

    [[nodiscard]] atlas::core::error read_sectors(std::uint64_t lba, std::uint32_t count,
                                                  std::span<std::uint8_t> out) noexcept override
    {
        if (!g_sd_state.initialized)
        {
            return atlas::core::error::io_error;
        }
        if (lba > g_sd_state.block_count ||
            static_cast<std::uint64_t>(count) > g_sd_state.block_count - lba)
        {
            return atlas::core::error::out_of_range;
        }
        if (out.size() < static_cast<std::size_t>(count) * k_sector_size)
        {
            return atlas::core::error::invalid_argument;
        }
        for (std::uint32_t i = 0U; i < count; ++i)
        {
            const auto pa = reinterpret_cast<std::uintptr_t>(g_sd_single_buf.data());
            hal::cache_invalidate_data(static_cast<std::uint32_t>(pa), k_sector_size);
            const hal::sdio_error rc =
                hal::sdio_hw_idma_read_block(sd_card_arg(lba + i), g_sd_single_buf.data());
            if (rc != hal::sdio_error::ok)
            {
                return atlas::core::error::io_error;
            }
            hal::cache_invalidate_data(static_cast<std::uint32_t>(pa), k_sector_size);
            std::memcpy(out.data() + (static_cast<std::size_t>(i) * k_sector_size),
                        g_sd_single_buf.data(), k_sector_size);
        }
        return atlas::core::error::ok;
    }

    [[nodiscard]] atlas::core::error
    write_sectors(std::uint64_t /*lba*/, std::uint32_t /*count*/,
                  std::span<const std::uint8_t> /*data*/) noexcept override
    {
        // Strictly read-only hardware probe adapter.
        return atlas::core::error::read_only;
    }

    [[nodiscard]] atlas::core::error sync() noexcept override
    {
        return atlas::core::error::ok;
    }
};

void print_cid(const std::array<std::uint32_t, 4U>& cid) noexcept
{
    const std::uint8_t mid = static_cast<std::uint8_t>((cid[0U] >> 24U) & 0xFFU);
    const char oid0 = static_cast<char>((cid[0U] >> 16U) & 0xFFU);
    const char oid1 = static_cast<char>((cid[0U] >> 8U) & 0xFFU);
    char pnm[6]{};
    pnm[0] = static_cast<char>(cid[0U] & 0xFFU);
    pnm[1] = static_cast<char>((cid[1U] >> 24U) & 0xFFU);
    pnm[2] = static_cast<char>((cid[1U] >> 16U) & 0xFFU);
    pnm[3] = static_cast<char>((cid[1U] >> 8U) & 0xFFU);
    pnm[4] = static_cast<char>(cid[1U] & 0xFFU);
    pnm[5] = '\0';
    for (std::size_t i = 0U; i < 5U; ++i)
    {
        if (pnm[i] < 0x20 || pnm[i] > 0x7E)
        {
            pnm[i] = '?';
        }
    }
    const std::uint8_t prv = static_cast<std::uint8_t>((cid[2U] >> 24U) & 0xFFU);
    const std::uint32_t psn = ((cid[2U] & 0x00FFFFFFU) << 8U) | ((cid[3U] >> 24U) & 0xFFU);

    u_str("[PHASE1] CID: MID=0x");
    u_hex(mid, 2U);
    u_str(" OID=");
    u_char((oid0 >= 0x20 && oid0 <= 0x7E) ? oid0 : '?');
    u_char((oid1 >= 0x20 && oid1 <= 0x7E) ? oid1 : '?');
    u_str(" PNM=\"");
    u_str(pnm);
    u_str("\" PRV=");
    u_u64((prv >> 4U) & 0xFU);
    u_char('.');
    u_u64(prv & 0xFU);
    u_str(" PSN=0x");
    u_hex(psn, 8U);
    u_ln();
}

[[nodiscard]] std::uint64_t decode_csd_blocks(const std::array<std::uint32_t, 4U>& csd) noexcept
{
    const std::uint32_t csd_ver = (csd[0U] >> 30U) & 0x3U;
    if (csd_ver == 1U)
    {
        // CSD v2.0 (SDHC/SDXC): C_SIZE in bits [69:48]
        const std::uint64_t c_size = (static_cast<std::uint64_t>(csd[1U] & 0x3FU) << 16U) |
                                     static_cast<std::uint64_t>((csd[2U] >> 16U) & 0xFFFFU);
        return (c_size + 1ULL) * 1024ULL;
    }
    if (csd_ver == 0U)
    {
        // CSD v1.0 (SDSC)
        const std::uint32_t read_bl_len = (csd[1U] >> 16U) & 0xFU;
        const std::uint32_t c_size = ((csd[1U] & 0x3FFU) << 2U) | ((csd[2U] >> 30U) & 0x3U);
        const std::uint32_t c_size_mult = (csd[2U] >> 15U) & 0x7U;
        const std::uint64_t bytes = static_cast<std::uint64_t>(c_size + 1U)
                                    << (c_size_mult + 2U + read_bl_len);
        return bytes / k_sector_size;
    }
    return 0U;
}

bool run_phase1_physical_sd() noexcept
{
    u_ln("============================================================");
#if ATLAS_HW_ALLOW_SD_WRITE
    u_ln("[PHASE1] Physical Zynq SD0 SDHCI Hardware Probe (R/W AUTHORIZED)");
#else
    u_ln("[PHASE1] Physical Zynq SD0 SDHCI Hardware Probe (READ-ONLY)");
#endif
    u_ln("============================================================");

#if ATLAS_HW_ALLOW_SD_WRITE
    u_ln("[PHASE1] Policy: DESTRUCTIVE SD WRITE AUTHORIZED (scratch LBA >= 8388608)");
#else
    u_ln("[PHASE1] Policy: READ-ONLY SAFE (ATLAS_HW_ALLOW_SD_WRITE=0)");
#endif

    const hal::sdio_error brought = hal::sdio_hw_bringup();
    const bool inserted = hal::sdio_hw_card_inserted();
    g_sd_state.card_present = inserted;

    u_str("[PHASE1] MIO47 Card Detect: ");
    u_ln(inserted ? "INSERTED" : "NOT PRESENT");

    if (!inserted)
    {
        u_ln("[PHASE1] No physical SD card inserted — skipping SD I/O probe (non-fatal)");
        return brought == hal::sdio_error::no_card;
    }
    if (brought != hal::sdio_error::ok)
    {
        u_str("[PHASE1] sdio_hw_bringup failed rc=");
        u_i64(static_cast<std::int32_t>(brought));
        u_ln();
        return false;
    }

    hal::sd_host& host = hal::sdio_hw_host();

    // CMD0: GO_IDLE_STATE
    if (host.send_command(0U, 0U, hal::sd_response_type::none) != hal::sdio_error::ok)
    {
        u_ln("[PHASE1] CMD0 failed");
        return false;
    }

    // CMD8: SEND_IF_COND (2.7-3.6V, check pattern 0xAA)
    const hal::sdio_error cmd8_rc =
        host.send_command(8U, 0x000001AAU, hal::sd_response_type::short_r);
    const bool v2_card = (cmd8_rc == hal::sdio_error::ok) && ((host.response(0U) & 0xFFU) == 0xAAU);
    u_str("[PHASE1] CMD8 v2.0+: ");
    u_ln(v2_card ? "YES" : "NO (v1.x)");

    // ACMD41: SD_SEND_OP_COND
    bool ready = false;
    std::uint32_t ocr = 0U;
    const std::uint32_t acmd41_arg = v2_card ? 0x40FF8000U : 0x00FF8000U;
    for (std::uint32_t attempt = 0U; attempt < 400U; ++attempt)
    {
        if (host.send_command(55U, 0U, hal::sd_response_type::short_r) == hal::sdio_error::ok &&
            host.send_command(41U, acmd41_arg, hal::sd_response_type::r3) == hal::sdio_error::ok)
        {
            ocr = host.response(0U);
            if ((ocr & 0x80000000U) != 0U)
            {
                ready = true;
                break;
            }
        }
        hal::timer_delay_us(2000U);
    }
    if (!ready)
    {
        u_ln("[PHASE1] ACMD41 card power-up timed out");
        return false;
    }
    g_sd_state.high_capacity = (ocr & 0x40000000U) != 0U;

    // CMD2: ALL_SEND_CID
    if (host.send_command(2U, 0U, hal::sd_response_type::long_r) != hal::sdio_error::ok)
    {
        u_ln("[PHASE1] CMD2 (CID) failed");
        return false;
    }
    const std::array<std::uint32_t, 4U> cid = {host.response(0U), host.response(1U),
                                               host.response(2U), host.response(3U)};
    print_cid(cid);

    // CMD3: SEND_RELATIVE_ADDR
    if (host.send_command(3U, 0U, hal::sd_response_type::short_r) != hal::sdio_error::ok)
    {
        u_ln("[PHASE1] CMD3 (RCA) failed");
        return false;
    }
    g_sd_state.rca = (host.response(0U) >> 16U) & 0xFFFFU;

    // CMD9: SEND_CSD (in Standby state before CMD7)
    if (host.send_command(9U, g_sd_state.rca << 16U, hal::sd_response_type::long_r) !=
        hal::sdio_error::ok)
    {
        u_ln("[PHASE1] CMD9 (CSD) failed");
        return false;
    }
    const std::array<std::uint32_t, 4U> csd = {host.response(0U), host.response(1U),
                                               host.response(2U), host.response(3U)};
    g_sd_state.block_count = decode_csd_blocks(csd);

    u_str("[PHASE1] Card: type=");
    u_str(g_sd_state.high_capacity ? "SDHC/SDXC" : "SDSC");
    u_str(" RCA=0x");
    u_hex(g_sd_state.rca, 4U);
    u_str(" blocks=");
    u_u64(g_sd_state.block_count);
    u_str(" capacity=");
    u_u64((g_sd_state.block_count * k_sector_size) / (1024ULL * 1024ULL));
    u_ln(" MiB");

    // CMD7: SELECT_CARD -> Transfer state
    if (host.send_command(7U, g_sd_state.rca << 16U, hal::sd_response_type::short_r) !=
        hal::sdio_error::ok)
    {
        u_ln("[PHASE1] CMD7 (SELECT_CARD) failed");
        return false;
    }

    // Sync card info and negotiate 4-bit bus width + high-speed data clock
    hal::sdio_card_info info{};
    info.rca = g_sd_state.rca;
    info.block_count = (g_sd_state.block_count > 0xFFFFFFFFULL)
                           ? 0xFFFFFFFFU
                           : static_cast<std::uint32_t>(g_sd_state.block_count);
    info.block_size = k_sector_size;
    info.high_capacity = g_sd_state.high_capacity;
    hal::sdio_hw_set_card_info(info, true);

    const hal::sdio_error clk_rc = host.set_data_clock();
    u_str("[PHASE1] 4-bit + data clock: ");
    u_ln(clk_rc == hal::sdio_error::ok ? "OK" : "FALLBACK");

    // 1a. Polled single-block read of LBA 0
    g_sd_single_buf.fill(0U);
    if (host.begin_read_transfer(k_sector_size) != hal::sdio_error::ok ||
        host.send_command(17U, sd_card_arg(0U), hal::sd_response_type::short_r) !=
            hal::sdio_error::ok ||
        host.complete_read_transfer(g_sd_single_buf.data(), 1U) != hal::sdio_error::ok)
    {
        host.abort_transfer();
        u_ln("[PHASE1] Polled CMD17 LBA 0 read failed");
        return false;
    }
    host.finish_transfer();
    const std::uint32_t lba0_poll_crc = atlas::core::crc32_ieee(g_sd_single_buf);
    u_str("[PHASE1] Polled LBA 0 read OK, CRC32=0x");
    u_hex(lba0_poll_crc, 8U);
    u_ln();

    // 1b. Single-block SDMA read benchmark (256 blocks) with Cortex-A9 D-cache maintenance
    const std::uint32_t single_iters =
        static_cast<std::uint32_t>(std::min<std::uint64_t>(256U, g_sd_state.block_count));
    g_sd_lat.reset();
    const std::uint64_t t_single_start = now_us64();
    std::uint32_t lba0_sdma_crc = 0U;
    for (std::uint32_t i = 0U; i < single_iters; ++i)
    {
        const auto pa = reinterpret_cast<std::uintptr_t>(g_sd_single_buf.data());
        hal::cache_invalidate_data(static_cast<std::uint32_t>(pa), k_sector_size);
        const std::uint64_t t0 = now_us64();
        const hal::sdio_error rc =
            hal::sdio_hw_idma_read_block(sd_card_arg(i), g_sd_single_buf.data());
        const std::uint64_t t1 = now_us64();
        if (rc != hal::sdio_error::ok)
        {
            u_str("[PHASE1] Single-block SDMA read failed at LBA=");
            u_u64(i);
            u_str(" rc=");
            u_i64(static_cast<std::int32_t>(rc));
            u_ln();
            return false;
        }
        hal::cache_invalidate_data(static_cast<std::uint32_t>(pa), k_sector_size);
        if (i == 0U)
        {
            lba0_sdma_crc = atlas::core::crc32_ieee(g_sd_single_buf);
        }
        g_sd_lat.record(static_cast<std::uint32_t>(t1 - t0));
    }
    const std::uint64_t t_single_elapsed = now_us64() - t_single_start;
    if (lba0_sdma_crc != lba0_poll_crc)
    {
        u_ln("[PHASE1] ERROR: SDMA LBA 0 CRC32 mismatch vs polled read!");
        ++g_integrity_violations;
        return false;
    }
    print_latency_summary("[PHASE1] SDMA 1-block (512B)", g_sd_lat.summarize());
    u_str("[PHASE1] SDMA 1-block throughput: ");
    u_mib_per_sec(static_cast<std::uint64_t>(single_iters) * k_sector_size, t_single_elapsed);
    u_ln(" MiB/s");

    // 1c. Multi-block SDMA read benchmark (64 bursts x 32 blocks = 1 MiB)
    if (g_sd_state.block_count >= k_sd_multi_blocks)
    {
        const std::uint32_t bursts = 64U;
        const std::uint64_t max_start = g_sd_state.block_count - k_sd_multi_blocks;
        g_sd_lat.reset();
        const std::uint64_t t_multi_start = now_us64();
        for (std::uint32_t b = 0U; b < bursts; ++b)
        {
            const std::uint64_t lba =
                (static_cast<std::uint64_t>(b) * k_sd_multi_blocks) % (max_start + 1ULL);
            const auto pa = reinterpret_cast<std::uintptr_t>(g_sd_multi_buf.data());
            const std::uint32_t bytes = k_sd_multi_blocks * k_sector_size;
            hal::cache_invalidate_data(static_cast<std::uint32_t>(pa), bytes);
            const std::uint64_t t0 = now_us64();
            const hal::sdio_error rc = hal::sdio_hw_sdma_read_blocks(
                sd_card_arg(lba), g_sd_multi_buf.data(), k_sd_multi_blocks);
            if (rc != hal::sdio_error::ok)
            {
                u_str("[PHASE1] Multi-block SDMA read failed at burst=");
                u_u64(b);
                u_str(" rc=");
                u_i64(static_cast<std::int32_t>(rc));
                u_ln();
                return false;
            }
            // CMD18 without Auto-CMD12 leaves card in Data state; send CMD12 to return to Tran.
            if (host.send_command(12U, 0U, hal::sd_response_type::short_r) != hal::sdio_error::ok)
            {
                u_str("[PHASE1] CMD12 STOP_TRANSMISSION failed at burst=");
                u_u64(b);
                u_ln();
                return false;
            }
            const std::uint64_t t1 = now_us64();
            hal::cache_invalidate_data(static_cast<std::uint32_t>(pa), bytes);
            g_sd_lat.record(static_cast<std::uint32_t>(t1 - t0));
        }
        const std::uint64_t t_multi_elapsed = now_us64() - t_multi_start;
        print_latency_summary("[PHASE1] SDMA 32-block (16KiB)", g_sd_lat.summarize());
        u_str("[PHASE1] SDMA 32-block throughput: ");
        u_mib_per_sec(static_cast<std::uint64_t>(bursts) * k_sd_multi_blocks * k_sector_size,
                      t_multi_elapsed);
        u_ln(" MiB/s");
    }

    g_sd_state.initialized = true;

    // 1d. LBA 0 MBR / GPT partition inspection (read-only)
    zynq_sd_ro_block_device ro_dev{};
    if (ro_dev.read_sectors(0U, 1U, g_sd_single_buf) != atlas::core::error::ok)
    {
        u_ln("[PHASE1] Failed to re-read LBA 0");
        return false;
    }
    const std::uint16_t sig =
        static_cast<std::uint16_t>(static_cast<std::uint16_t>(g_sd_single_buf[510U]) |
                                   (static_cast<std::uint16_t>(g_sd_single_buf[511U]) << 8U));
    u_str("[PHASE1] LBA 0 signature: 0x");
    u_hex(sig, 4U);
    u_ln(sig == 0xAA55U ? " (valid 0x55AA)" : " (no MBR/BPB signature)");

    const auto mbr_res = atlas::partition::read_mbr(ro_dev);
    if (mbr_res.has_value())
    {
        const atlas::partition::mbr_table& tbl = mbr_res.value();
        if (tbl.is_superfloppy_fat)
        {
            u_ln("[PHASE1] Partition layout: Superfloppy FAT BPB at LBA 0");
        }
        else
        {
            bool has_gpt_protective = false;
            for (std::size_t i = 0U; i < tbl.entries.size(); ++i)
            {
                const auto& e = tbl.entries[i];
                if (!e.active())
                {
                    continue;
                }
                u_str("[PHASE1]   MBR[");
                u_u64(i);
                u_str("] type=0x");
                u_hex(e.type, 2U);
                u_str(" boot=0x");
                u_hex(e.boot_indicator, 2U);
                u_str(" first_lba=");
                u_u64(e.first_lba);
                u_str(" sectors=");
                u_u64(e.sector_count);
                u_ln();
                if (e.is_gpt_protective())
                {
                    has_gpt_protective = true;
                }
            }
            if (has_gpt_protective)
            {
                std::array<atlas::partition::gpt_partition_entry, 8U> gpt_entries{};
                bool used_backup = false;
                const auto gpt_res =
                    atlas::partition::read_gpt_partitions(ro_dev, gpt_entries, &used_backup);
                if (gpt_res.has_value())
                {
                    u_str("[PHASE1] GPT partitions found=");
                    u_u64(gpt_res.value());
                    u_ln(used_backup ? " (backup header)" : " (primary header)");
                    for (std::size_t i = 0U; i < gpt_res.value(); ++i)
                    {
                        const auto& ge = gpt_entries[i];
                        u_str("[PHASE1]   GPT[");
                        u_u64(i);
                        u_str("] first_lba=");
                        u_u64(ge.first_lba);
                        u_str(" last_lba=");
                        u_u64(ge.last_lba);
                        u_str(" sectors=");
                        u_u64(ge.sector_count());
                        u_str(" name=\"");
                        u_str(ge.name.view());
                        u_ln("\"");
                    }
                }
            }
        }
    }

    return true;
}

// ── Phase 2: All 7 Native Atlas Filesystems in DDR ───────────────────────────

bool exercise_fs_crud(atlas::fs::filesystem_backend& fs, std::string_view label) noexcept
{
    using namespace atlas::fs;
    const std::uint64_t t0 = now_us64();

    if (fs.mount(false) != atlas::core::error::ok)
    {
        u_str("[PHASE2] ");
        u_str(label);
        u_ln(": mount failed");
        return false;
    }

    if (fs.mkdir("/daq") != atlas::core::error::ok)
    {
        u_str("[PHASE2] ");
        u_str(label);
        u_ln(": mkdir /daq failed");
        (void)fs.unmount();
        return false;
    }

    // Create and write a deterministic 8 KiB payload
    alignas(4) static std::array<std::uint8_t, 8192U> tx_buf{};
    alignas(4) static std::array<std::uint8_t, 8192U> rx_buf{};
    for (std::size_t i = 0U; i < tx_buf.size(); ++i)
    {
        tx_buf[i] = static_cast<std::uint8_t>((i * 37U + 13U) & 0xFFU);
    }
    const std::uint32_t expected_crc = atlas::core::crc32_ieee(tx_buf);

    auto h = fs.open("/daq/sample.bin", open_flags::read | open_flags::write | open_flags::create |
                                            open_flags::truncate);
    if (!h.has_value())
    {
        u_str("[PHASE2] ");
        u_str(label);
        u_ln(": open create failed");
        (void)fs.unmount();
        return false;
    }

    const auto wr = fs.write(h.value(), tx_buf);
    if (!wr.has_value() || wr.value() != tx_buf.size())
    {
        u_str("[PHASE2] ");
        u_str(label);
        u_ln(": write failed");
        (void)fs.close(h.value());
        (void)fs.unmount();
        return false;
    }
    if (fs.sync_file(h.value()) != atlas::core::error::ok ||
        fs.close(h.value()) != atlas::core::error::ok)
    {
        u_str("[PHASE2] ");
        u_str(label);
        u_ln(": sync/close failed");
        (void)fs.unmount();
        return false;
    }

    // Rename & verify read-back CRC32
    if (fs.rename("/daq/sample.bin", "/daq/verified.bin") != atlas::core::error::ok)
    {
        u_str("[PHASE2] ");
        u_str(label);
        u_ln(": rename failed");
        (void)fs.unmount();
        return false;
    }

    auto hr = fs.open("/daq/verified.bin", open_flags::read);
    if (!hr.has_value())
    {
        u_str("[PHASE2] ");
        u_str(label);
        u_ln(": reopen failed");
        (void)fs.unmount();
        return false;
    }
    rx_buf.fill(0U);
    std::size_t total_read = 0U;
    while (total_read < rx_buf.size())
    {
        const auto rd = fs.read(hr.value(), std::span<std::uint8_t>(rx_buf.data() + total_read,
                                                                    rx_buf.size() - total_read));
        if (!rd.has_value() || rd.value() == 0U)
        {
            break;
        }
        total_read += rd.value();
    }
    (void)fs.close(hr.value());

    const std::uint32_t actual_crc = atlas::core::crc32_ieee(rx_buf);
    if (total_read != tx_buf.size() || actual_crc != expected_crc)
    {
        u_str("[PHASE2] ");
        u_str(label);
        u_ln(": readback CRC32 mismatch!");
        ++g_integrity_violations;
        (void)fs.unmount();
        return false;
    }

    // Unlink, sync_volume, unmount
    if (fs.unlink("/daq/verified.bin") != atlas::core::error::ok ||
        fs.sync_volume() != atlas::core::error::ok || fs.unmount() != atlas::core::error::ok)
    {
        u_str("[PHASE2] ");
        u_str(label);
        u_ln(": unlink/unmount failed");
        return false;
    }

    const std::uint64_t elapsed = now_us64() - t0;
    u_str("[PHASE2] ");
    u_str(label);
    u_str(" CRUD+CRC32 OK (");
    u_u64(elapsed);
    u_ln(" us)");
    return true;
}

// Simulated power-cut wrapper for ext4 JBD2 post-commit recovery verification.
class power_cut_block_device final : public atlas::block::block_device
{
public:
    explicit power_cut_block_device(atlas::block::block_device& inner) noexcept
        : m_inner(inner)
    {
    }

    void arm_after_jbd2_commit() noexcept
    {
        m_armed = true;
        m_power_cut = false;
        m_cut_pending_after_sync = false;
        m_commit_blocks_written = 0U;
    }

    void restore_power() noexcept
    {
        m_armed = false;
        m_power_cut = false;
        m_cut_pending_after_sync = false;
    }

    [[nodiscard]] bool power_was_cut() const noexcept
    {
        return m_power_cut;
    }

    [[nodiscard]] std::uint32_t commit_blocks_written() const noexcept
    {
        return m_commit_blocks_written;
    }

    [[nodiscard]] atlas::block::block_device_info info() const noexcept override
    {
        return m_inner.info();
    }

    [[nodiscard]] atlas::core::error read_sectors(std::uint64_t lba, std::uint32_t count,
                                                  std::span<std::uint8_t> out) noexcept override
    {
        return m_inner.read_sectors(lba, count, out);
    }

    [[nodiscard]] atlas::core::error
    write_sectors(std::uint64_t lba, std::uint32_t count,
                  std::span<const std::uint8_t> data) noexcept override
    {
        if (m_power_cut)
        {
            return atlas::core::error::io_error;
        }
        const bool is_jbd2_hdr =
            (data.size() >= 12U) &&
            (atlas::core::read_be32_unchecked(data.data()) == atlas::ext::k_jbd2_magic);
        const std::uint32_t btype =
            is_jbd2_hdr ? atlas::core::read_be32_unchecked(data.data() + 4U) : 0U;

        const atlas::core::error err = m_inner.write_sectors(lba, count, data);
        if (err != atlas::core::error::ok)
        {
            return err;
        }
        if (is_jbd2_hdr && btype == atlas::ext::jbd2::blocktype_commit)
        {
            ++m_commit_blocks_written;
            if (m_armed)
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
        if (err == atlas::core::error::ok && m_cut_pending_after_sync)
        {
            m_power_cut = true;
            m_cut_pending_after_sync = false;
        }
        return err;
    }

private:
    atlas::block::block_device& m_inner;
    bool m_armed{false};
    bool m_power_cut{false};
    bool m_cut_pending_after_sync{false};
    std::uint32_t m_commit_blocks_written{0U};
};

bool test_ext4_jbd2_recovery() noexcept
{
    using namespace atlas;
    std::span<std::uint8_t> slice(g_ddr_disk.data(), 4U * 1024U * 1024U);
    sim::span_ram_block_device raw(slice);
    raw.zero_all();
    power_cut_block_device pcdev(raw);

    constexpr std::string_view k_base = "ATLAS_PYNQ_JBD2_BASELINE_OK";
    constexpr std::string_view k_commit = "DURABLY_COMMITTED_IN_JBD2_BEFORE_CHECKPOINT_CUT!";

    {
        ext::ext_volume vol(pcdev, g_ext_arena);
        if (vol.format_ext4(partition::destructive_authorization::authorize(), true) !=
                core::error::ok ||
            vol.mount(false) != core::error::ok)
        {
            u_ln("[PHASE2] ext4+JBD2: format/mount failed");
            return false;
        }
        if (!vol.get_superblock().has_journal() || !vol.journal_status().present ||
            !vol.journal_status().valid || vol.journal_status().dirty)
        {
            u_ln("[PHASE2] ext4+JBD2: journal superblock invalid");
            return false;
        }

        auto hb = vol.open("/baseline.txt",
                           fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        if (!hb.has_value())
        {
            return false;
        }
        const auto wb = vol.write(
            hb.value(), std::span<const std::uint8_t>(
                            reinterpret_cast<const std::uint8_t*>(k_base.data()), k_base.size()));
        if (!wb.has_value() || wb.value() != k_base.size() ||
            vol.close(hb.value()) != core::error::ok)
        {
            return false;
        }

        auto hc = vol.open("/committed.txt",
                           fs::open_flags::read | fs::open_flags::write | fs::open_flags::create);
        if (!hc.has_value())
        {
            return false;
        }

        // Arm power cut immediately after JBD2 commit block sync, before home checkpoint.
        pcdev.arm_after_jbd2_commit();
        const auto wc =
            vol.write(hc.value(),
                      std::span<const std::uint8_t>(
                          reinterpret_cast<const std::uint8_t*>(k_commit.data()), k_commit.size()));
        if (wc.has_value() || wc.err() != core::error::io_error || !pcdev.power_was_cut() ||
            pcdev.commit_blocks_written() == 0U)
        {
            u_ln("[PHASE2] ext4+JBD2: simulated power cut did not trigger as expected");
            return false;
        }
        (void)vol.unmount();
    }

    // Restore power: RO mount must detect dirty journal & uncheckpointed inode
    pcdev.restore_power();
    {
        ext::ext_volume vol(pcdev, g_ext_arena);
        if (vol.mount(true) != core::error::ok)
        {
            u_ln("[PHASE2] ext4+JBD2: RO inspect mount failed");
            return false;
        }
        const auto st = vol.stat("/committed.txt");
        if (!vol.journal_status().dirty || vol.journal_status().start == 0U || !st.has_value() ||
            st.value().size != 0U)
        {
            u_ln("[PHASE2] ext4+JBD2: expected dirty journal & uncheckpointed inode on RO mount");
            (void)vol.unmount();
            return false;
        }
        (void)vol.unmount();
    }

    // Remount RW: JBD2 replay must restore /committed.txt byte-for-byte
    {
        ext::ext_volume vol(pcdev, g_ext_arena);
        if (vol.mount(false) != core::error::ok)
        {
            u_ln("[PHASE2] ext4+JBD2: RW replay mount failed");
            return false;
        }
        if (vol.journal_status().dirty || vol.journal_status().start != 0U)
        {
            u_ln("[PHASE2] ext4+JBD2: journal still dirty after replay");
            (void)vol.unmount();
            return false;
        }
        std::array<std::uint8_t, 128U> buf{};
        auto hc = vol.open("/committed.txt", fs::open_flags::read);
        if (!hc.has_value())
        {
            (void)vol.unmount();
            return false;
        }
        const auto rc = vol.read(hc.value(), buf);
        (void)vol.close(hc.value());
        if (!rc.has_value() || rc.value() != k_commit.size() ||
            std::memcmp(buf.data(), k_commit.data(), k_commit.size()) != 0)
        {
            u_ln("[PHASE2] ext4+JBD2: replayed /committed.txt mismatch!");
            ++g_integrity_violations;
            (void)vol.unmount();
            return false;
        }

        auto hb = vol.open("/baseline.txt", fs::open_flags::read);
        if (!hb.has_value())
        {
            (void)vol.unmount();
            return false;
        }
        const auto rb = vol.read(hb.value(), buf);
        (void)vol.close(hb.value());
        if (!rb.has_value() || rb.value() != k_base.size() ||
            std::memcmp(buf.data(), k_base.data(), k_base.size()) != 0)
        {
            u_ln("[PHASE2] ext4+JBD2: /baseline.txt mismatch after replay!");
            ++g_integrity_violations;
            (void)vol.unmount();
            return false;
        }
        (void)vol.unmount();
    }

    u_ln("[PHASE2] ext4+JBD2 post-commit power-cut replay recovery OK");
    return true;
}

bool run_phase2_seven_filesystems() noexcept
{
    using namespace atlas;
    const auto auth = partition::destructive_authorization::authorize();
    bool all_ok = true;

    u_ln("============================================================");
    u_ln("[PHASE2] All 7 Native Atlas Filesystems in DDR (Zero Heap)");
    u_ln("============================================================");

    // 1. LittleFS (512 KiB)
    {
        sim::span_ram_block_device dev(std::span<std::uint8_t>(g_ddr_disk.data(), 512U * 1024U));
        dev.zero_all();
        littlefs::littlefs_volume vol(dev);
        const bool ok = (vol.format(auth) == core::error::ok) && exercise_fs_crud(vol, "LittleFS");
        record_result("Phase2/LittleFS", ok);
        all_ok = all_ok && ok;
    }

    // 2. FAT16 (8 MiB = 16384 sectors < 131072 -> FAT16)
    {
        sim::span_ram_block_device dev(
            std::span<std::uint8_t>(g_ddr_disk.data(), 8U * 1024U * 1024U));
        dev.zero_all();
        fat::fat_volume vol(dev);
        const bool fmt_ok = (vol.format(auth) == core::error::ok);
        const bool is_fat16 = fmt_ok && (std::memcmp(g_ddr_disk.data() + 54U, "FAT16   ", 8U) == 0);
        const bool ok = is_fat16 && exercise_fs_crud(vol, "FAT16");
        record_result("Phase2/FAT16", ok);
        all_ok = all_ok && ok;
    }

    // 3. FAT32 (68 MiB = 139264 sectors >= 131072 -> FAT32)
    {
        sim::span_ram_block_device dev(
            std::span<std::uint8_t>(g_ddr_disk.data(), k_ddr_disk_bytes));
        dev.zero_all();
        fat::fat_volume vol(dev);
        const bool fmt_ok = (vol.format(auth) == core::error::ok);
        const bool is_fat32 = fmt_ok && (std::memcmp(g_ddr_disk.data() + 82U, "FAT32   ", 8U) == 0);
        const bool ok = is_fat32 && exercise_fs_crud(vol, "FAT32");
        record_result("Phase2/FAT32", ok);
        all_ok = all_ok && ok;
    }

    // 4. exFAT (8 MiB)
    {
        sim::span_ram_block_device dev(
            std::span<std::uint8_t>(g_ddr_disk.data(), 8U * 1024U * 1024U));
        dev.zero_all();
        exfat::exfat_volume vol(dev, get_exfat_arena());
        const bool ok = (vol.format(auth) == core::error::ok) && exercise_fs_crud(vol, "exFAT");
        record_result("Phase2/exFAT", ok);
        all_ok = all_ok && ok;
    }

    // 5. HFS+ (8 MiB)
    {
        sim::span_ram_block_device dev(
            std::span<std::uint8_t>(g_ddr_disk.data(), 8U * 1024U * 1024U));
        dev.zero_all();
        hfsplus::hfsplus_backend vol(dev, g_hfsplus_arena);
        const bool ok = (vol.format(auth) == core::error::ok) && exercise_fs_crud(vol, "HFS+");
        record_result("Phase2/HFS+", ok);
        all_ok = all_ok && ok;
    }

    // 6. ext2 (4 MiB)
    {
        sim::span_ram_block_device dev(
            std::span<std::uint8_t>(g_ddr_disk.data(), 4U * 1024U * 1024U));
        dev.zero_all();
        ext::ext_volume vol(dev, g_ext_arena);
        const bool ok = (vol.format(auth) == core::error::ok) && exercise_fs_crud(vol, "ext2");
        record_result("Phase2/ext2", ok);
        all_ok = all_ok && ok;
    }

    // 7. ext4 + JBD2 (4 MiB: CRUD + post-commit power-cut recovery)
    {
        sim::span_ram_block_device dev(
            std::span<std::uint8_t>(g_ddr_disk.data(), 4U * 1024U * 1024U));
        dev.zero_all();
        ext::ext_volume vol(dev, g_ext_arena);
        const bool crud_ok =
            (vol.format_ext4(auth, true) == core::error::ok) && exercise_fs_crud(vol, "ext4+JBD2");
        const bool jbd2_ok = test_ext4_jbd2_recovery();
        const bool ok = crud_ok && jbd2_ok;
        record_result("Phase2/ext4+JBD2", ok);
        all_ok = all_ok && ok;
    }

    return all_ok;
}

#if ATLAS_HW_ALLOW_SD_WRITE

// Bounded R/W slice on physical Zynq SDHCI SDMA at LBA >= 8,388,608 (4 GiB offset, outside MBR).
class zynq_sd_rw_slice_block_device final : public atlas::block::block_device
{
public:
    zynq_sd_rw_slice_block_device(std::uint64_t base_lba, std::uint64_t sector_count) noexcept
        : m_base_lba(base_lba)
        , m_sector_count(sector_count)
    {
    }

    [[nodiscard]] atlas::block::block_device_info info() const noexcept override
    {
        return atlas::block::block_device_info{
            .sector_count = m_sector_count,
            .sector_size = k_sector_size,
            .read_only = false,
            .supports_trim = false,
            .has_volatile_write_cache = false,
            .removable = true,
        };
    }

    [[nodiscard]] bool is_present() const noexcept override
    {
        return g_sd_state.initialized && hal::sdio_hw_card_inserted();
    }

    [[nodiscard]] atlas::core::error read_sectors(std::uint64_t lba, std::uint32_t count,
                                                  std::span<std::uint8_t> out) noexcept override
    {
        if (!g_sd_state.initialized)
        {
            return atlas::core::error::io_error;
        }
        if (lba > m_sector_count || static_cast<std::uint64_t>(count) > m_sector_count - lba)
        {
            return atlas::core::error::out_of_range;
        }
        if (out.size() < static_cast<std::size_t>(count) * k_sector_size)
        {
            return atlas::core::error::invalid_argument;
        }
        for (std::uint32_t i = 0U; i < count; ++i)
        {
            const auto pa = reinterpret_cast<std::uintptr_t>(g_sd_single_buf.data());
            hal::cache_invalidate_data(static_cast<std::uint32_t>(pa), k_sector_size);
            const hal::sdio_error rc = hal::sdio_hw_idma_read_block(
                sd_card_arg(m_base_lba + lba + i), g_sd_single_buf.data());
            if (rc != hal::sdio_error::ok)
            {
                return atlas::core::error::io_error;
            }
            hal::cache_invalidate_data(static_cast<std::uint32_t>(pa), k_sector_size);
            std::memcpy(out.data() + (static_cast<std::size_t>(i) * k_sector_size),
                        g_sd_single_buf.data(), k_sector_size);
        }
        return atlas::core::error::ok;
    }

    [[nodiscard]] atlas::core::error
    write_sectors(std::uint64_t lba, std::uint32_t count,
                  std::span<const std::uint8_t> data) noexcept override
    {
        if (!g_sd_state.initialized)
        {
            return atlas::core::error::io_error;
        }
        if (lba > m_sector_count || static_cast<std::uint64_t>(count) > m_sector_count - lba)
        {
            return atlas::core::error::out_of_range;
        }
        if (data.size() < static_cast<std::size_t>(count) * k_sector_size)
        {
            return atlas::core::error::invalid_argument;
        }
        for (std::uint32_t i = 0U; i < count; ++i)
        {
            std::memcpy(g_sd_single_buf.data(),
                        data.data() + (static_cast<std::size_t>(i) * k_sector_size), k_sector_size);
            const auto pa = reinterpret_cast<std::uintptr_t>(g_sd_single_buf.data());
            hal::cache_clean_data(static_cast<std::uint32_t>(pa), k_sector_size);
            const hal::sdio_error rc = hal::sdio_hw_idma_write_block(
                sd_card_arg(m_base_lba + lba + i), g_sd_single_buf.data());
            if (rc != hal::sdio_error::ok)
            {
                return atlas::core::error::io_error;
            }
            if (!wait_card_tran())
            {
                return atlas::core::error::io_error;
            }
        }
        return atlas::core::error::ok;
    }

    [[nodiscard]] atlas::core::error sync() noexcept override
    {
        return wait_card_tran() ? atlas::core::error::ok : atlas::core::error::io_error;
    }

private:
    static bool wait_card_tran() noexcept
    {
        hal::sd_host& host = hal::sdio_hw_host();
        for (std::uint32_t tries = 0U; tries < 50000U; ++tries)
        {
            if (host.send_command(13U, g_sd_state.rca << 16U, hal::sd_response_type::short_r) ==
                hal::sdio_error::ok)
            {
                const std::uint32_t st = host.response(0U);
                const std::uint32_t cur_state = (st >> 9U) & 0xFU;
                const bool ready_for_data = (st & (1U << 8U)) != 0U;
                if (cur_state == 4U && ready_for_data)
                {
                    return true;
                }
            }
            if ((tries & 0x3FFU) == 0U)
            {
                hal::watchdog_feed();
            }
        }
        return false;
    }

    std::uint64_t m_base_lba{0U};
    std::uint64_t m_sector_count{0U};
};

bool run_phase1b_physical_sd_rw() noexcept
{
    using namespace atlas;
    constexpr std::uint64_t k_sd_rw_base_lba = 8ULL * 1024ULL * 1024ULL; // 4 GiB offset
    constexpr std::uint64_t k_sd_rw_sectors = 16384ULL;                  // 8 MiB scratch window

    u_ln("============================================================");
    u_ln("[PHASE1B] Physical SD SDMA Write + Native Atlas FS on Silicon");
    u_ln("============================================================");

    if (!g_sd_state.initialized || g_sd_state.block_count < (k_sd_rw_base_lba + k_sd_rw_sectors))
    {
        u_ln("[PHASE1B] SD not initialized or capacity < 4 GiB + 8 MiB");
        return false;
    }

    // 1. 64-sector physical SDMA write latency benchmark + CRC32 readback
    {
        zynq_sd_rw_slice_block_device raw_dev(k_sd_rw_base_lba, k_sd_rw_sectors);
        alignas(4) static std::array<std::uint8_t, k_sector_size> wbuf{};
        alignas(4) static std::array<std::uint8_t, k_sector_size> rbuf{};
        constexpr std::uint32_t k_iters = 64U;

        g_sd_lat.reset();
        const std::uint64_t t_wr_start = now_us64();
        for (std::uint32_t i = 0U; i < k_iters; ++i)
        {
            for (std::size_t b = 0U; b < k_sector_size; ++b)
            {
                wbuf[b] = static_cast<std::uint8_t>((i * 53U + b * 17U + 0xA5U) & 0xFFU);
            }
            const std::uint64_t t0 = now_us64();
            const core::error err = raw_dev.write_sectors(i, 1U, wbuf);
            const std::uint64_t t1 = now_us64();
            if (err != core::error::ok)
            {
                u_str("[PHASE1B] SDMA write failed at sector=");
                u_u64(i);
                u_ln();
                return false;
            }
            g_sd_lat.record(static_cast<std::uint32_t>(t1 - t0));
        }
        const std::uint64_t t_wr_elapsed = now_us64() - t_wr_start;
        print_latency_summary("[PHASE1B] SDMA 1-block WRITE (512B)", g_sd_lat.summarize());
        u_str("[PHASE1B] SDMA 1-block WRITE throughput: ");
        u_mib_per_sec(static_cast<std::uint64_t>(k_iters) * k_sector_size, t_wr_elapsed);
        u_ln(" MiB/s");

        for (std::uint32_t i = 0U; i < k_iters; ++i)
        {
            for (std::size_t b = 0U; b < k_sector_size; ++b)
            {
                wbuf[b] = static_cast<std::uint8_t>((i * 53U + b * 17U + 0xA5U) & 0xFFU);
            }
            rbuf.fill(0U);
            if (raw_dev.read_sectors(i, 1U, rbuf) != core::error::ok ||
                std::memcmp(wbuf.data(), rbuf.data(), k_sector_size) != 0)
            {
                u_str("[PHASE1B] SDMA write/readback mismatch at sector=");
                u_u64(i);
                u_ln();
                ++g_integrity_violations;
                return false;
            }
        }
        u_ln("[PHASE1B] 64-sector physical SDMA write + readback verify OK");
    }

    // 2. Native Atlas filesystems directly on physical SD card via Zynq SDHCI SDMA
    const auto auth = partition::destructive_authorization::authorize();
    bool all_ok = true;

    // 2a. LittleFS (512 KiB = 1024 sectors)
    {
        zynq_sd_rw_slice_block_device dev(k_sd_rw_base_lba, 1024ULL);
        littlefs::littlefs_volume vol(dev);
        const bool ok =
            (vol.format(auth) == core::error::ok) && exercise_fs_crud(vol, "PhysicalSD/LittleFS");
        record_result("Phase1b/PhysicalSD_LittleFS", ok);
        all_ok = all_ok && ok;
    }

    // 2b. FAT16 (8 MiB = 16384 sectors)
    {
        zynq_sd_rw_slice_block_device dev(k_sd_rw_base_lba, 16384ULL);
        fat::fat_volume vol(dev);
        const bool ok =
            (vol.format(auth) == core::error::ok) && exercise_fs_crud(vol, "PhysicalSD/FAT16");
        record_result("Phase1b/PhysicalSD_FAT16", ok);
        all_ok = all_ok && ok;
    }

    // 2c. exFAT (8 MiB = 16384 sectors)
    {
        zynq_sd_rw_slice_block_device dev(k_sd_rw_base_lba, 16384ULL);
        exfat::exfat_volume vol(dev, get_exfat_arena());
        const bool ok =
            (vol.format(auth) == core::error::ok) && exercise_fs_crud(vol, "PhysicalSD/exFAT");
        record_result("Phase1b/PhysicalSD_exFAT", ok);
        all_ok = all_ok && ok;
    }

    // 2d. ext4 + JBD2 (4 MiB = 8192 sectors)
    {
        zynq_sd_rw_slice_block_device dev(k_sd_rw_base_lba, 8192ULL);
        ext::ext_volume vol(dev, g_ext_arena);
        const bool ok = (vol.format_ext4(auth, true) == core::error::ok) &&
                        exercise_fs_crud(vol, "PhysicalSD/ext4+JBD2");
        record_result("Phase1b/PhysicalSD_ext4_JBD2", ok);
        all_ok = all_ok && ok;
    }

    return all_ok;
}

#endif // ATLAS_HW_ALLOW_SD_WRITE

// ── Phase 3: Bare-Metal Async DAQ + Stall Resilience + Endurance Loop ────────

// Non-blocking DDR-backed async_block_device driven by real Cortex-A9 clock_us().
class ddr_async_block_device final : public atlas::block::async_block_device
{
public:
    explicit ddr_async_block_device(std::span<std::uint8_t> storage,
                                    std::uint32_t base_latency_us = 150U) noexcept
        : m_storage(storage)
        , m_base_latency_us(base_latency_us)
    {
    }

    void set_base_latency_us(std::uint32_t us) noexcept
    {
        m_base_latency_us = us;
    }

    void inject_stall_us(std::uint64_t stall_duration_us) noexcept
    {
        const std::uint64_t now = now_us64();
        m_stall_until_us = now + stall_duration_us;
        if (m_active && m_complete_at_us < m_stall_until_us)
        {
            m_complete_at_us = m_stall_until_us;
        }
    }

    void clear_stall() noexcept
    {
        m_stall_until_us = 0U;
        if (m_active)
        {
            m_complete_at_us = now_us64();
        }
    }

    void zero_all() noexcept
    {
        std::memset(m_storage.data(), 0, m_storage.size());
    }

    [[nodiscard]] atlas::block::block_device_info info() const noexcept override
    {
        return atlas::block::block_device_info{
            .sector_count = m_storage.size() / k_sector_size,
            .sector_size = k_sector_size,
            .read_only = false,
            .supports_trim = false,
            .has_volatile_write_cache = false,
            .removable = false,
        };
    }

    [[nodiscard]] atlas::core::error
    submit_read(std::uint64_t lba, std::uint32_t count, std::span<std::uint8_t> out,
                atlas::block::async_io_token& out_token) noexcept override
    {
        if (m_active)
        {
            return atlas::core::error::busy;
        }
        const std::uint64_t total_sec = info().sector_count;
        if (lba > total_sec || static_cast<std::uint64_t>(count) > total_sec - lba)
        {
            return atlas::core::error::out_of_range;
        }
        const std::size_t bytes = static_cast<std::size_t>(count) * k_sector_size;
        if (out.size() < bytes)
        {
            return atlas::core::error::invalid_argument;
        }
        m_active = true;
        m_op = op_kind::read;
        m_token_id = ++m_next_token;
        m_lba = lba;
        m_bytes = bytes;
        m_read_dst = out;
        m_write_src = {};
        m_complete_at_us = compute_completion_us();
        out_token.id = m_token_id;
        return atlas::core::error::ok;
    }

    [[nodiscard]] atlas::core::error
    submit_write(std::uint64_t lba, std::uint32_t count, std::span<const std::uint8_t> data,
                 atlas::block::async_io_token& out_token) noexcept override
    {
        if (m_active)
        {
            return atlas::core::error::busy;
        }
        const std::uint64_t total_sec = info().sector_count;
        if (lba > total_sec || static_cast<std::uint64_t>(count) > total_sec - lba)
        {
            return atlas::core::error::out_of_range;
        }
        const std::size_t bytes = static_cast<std::size_t>(count) * k_sector_size;
        if (data.size() < bytes)
        {
            return atlas::core::error::invalid_argument;
        }
        m_active = true;
        m_op = op_kind::write;
        m_token_id = ++m_next_token;
        m_lba = lba;
        m_bytes = bytes;
        m_read_dst = {};
        m_write_src = data;
        m_complete_at_us = compute_completion_us();
        out_token.id = m_token_id;
        return atlas::core::error::ok;
    }

    [[nodiscard]] atlas::core::error
    submit_sync(atlas::block::async_io_token& out_token) noexcept override
    {
        if (m_active)
        {
            return atlas::core::error::busy;
        }
        m_active = true;
        m_op = op_kind::sync;
        m_token_id = ++m_next_token;
        m_lba = 0U;
        m_bytes = 0U;
        m_read_dst = {};
        m_write_src = {};
        m_complete_at_us = compute_completion_us();
        out_token.id = m_token_id;
        return atlas::core::error::ok;
    }

    [[nodiscard]] atlas::core::async_result
    poll(atlas::block::async_io_token token) noexcept override
    {
        if (!m_active || token.id != m_token_id)
        {
            return atlas::core::async_result{atlas::core::async_status::failed,
                                             atlas::core::error::invalid_argument, 0U};
        }
        const std::uint64_t now = now_us64();
        if (now < m_complete_at_us || now < m_stall_until_us)
        {
            return atlas::core::async_result{atlas::core::async_status::pending,
                                             atlas::core::error::ok, 0U};
        }
        const std::size_t offset = static_cast<std::size_t>(m_lba) * k_sector_size;
        if (m_op == op_kind::read && m_bytes > 0U)
        {
            std::memcpy(m_read_dst.data(), m_storage.data() + offset, m_bytes);
        }
        else if (m_op == op_kind::write && m_bytes > 0U)
        {
            std::memcpy(m_storage.data() + offset, m_write_src.data(), m_bytes);
        }
        const std::size_t done = m_bytes;
        m_active = false;
        return atlas::core::async_result{atlas::core::async_status::completed,
                                         atlas::core::error::ok, done};
    }

    [[nodiscard]] atlas::core::error cancel(atlas::block::async_io_token token) noexcept override
    {
        if (!m_active || token.id != m_token_id)
        {
            return atlas::core::error::invalid_argument;
        }
        m_active = false;
        return atlas::core::error::ok;
    }

private:
    enum class op_kind : std::uint8_t
    {
        read = 0U,
        write = 1U,
        sync = 2U,
    };

    [[nodiscard]] std::uint64_t compute_completion_us() const noexcept
    {
        const std::uint64_t now = now_us64();
        const std::uint64_t base_done = now + static_cast<std::uint64_t>(m_base_latency_us);
        return (m_stall_until_us > base_done) ? m_stall_until_us : base_done;
    }

    std::span<std::uint8_t> m_storage{};
    std::uint32_t m_base_latency_us{150U};
    std::uint64_t m_stall_until_us{0U};
    bool m_active{false};
    op_kind m_op{op_kind::sync};
    std::uint32_t m_token_id{0U};
    std::uint32_t m_next_token{0U};
    std::uint64_t m_lba{0U};
    std::size_t m_bytes{0U};
    std::span<std::uint8_t> m_read_dst{};
    std::span<const std::uint8_t> m_write_src{};
    std::uint64_t m_complete_at_us{0U};
};

// 1024-byte DAQ frame format:
//   [0..3]     magic = 0x44415132 ("DAQ2")
//   [4..11]    seq (LE u64)
//   [12..19]   timestamp_us (LE u64)
//   [20..1019] deterministic payload (1000 bytes)
//   [1020..1023] IEEE CRC32 over bytes [0..1019]
constexpr std::uint32_t k_daq_frame_magic = 0x44415132U;

void fill_daq_frame(std::span<std::uint8_t> frame, std::uint64_t seq, std::uint64_t ts_us) noexcept
{
    (void)atlas::core::store_le32(frame, 0U, k_daq_frame_magic);
    (void)atlas::core::store_le64(frame, 4U, seq);
    (void)atlas::core::store_le64(frame, 12U, ts_us);
    std::uint32_t prng = static_cast<std::uint32_t>(seq ^ 0x9E3779B9ULL);
    for (std::size_t i = 20U; i < k_daq_frame_bytes - 4U; ++i)
    {
        prng ^= prng << 13U;
        prng ^= prng >> 17U;
        prng ^= prng << 5U;
        frame[i] = static_cast<std::uint8_t>(prng & 0xFFU);
    }
    const std::uint32_t crc = atlas::core::crc32_ieee(frame.subspan(0U, k_daq_frame_bytes - 4U));
    (void)atlas::core::store_le32(frame, k_daq_frame_bytes - 4U, crc);
}

[[nodiscard]] bool verify_daq_frame(std::span<const std::uint8_t> frame,
                                    std::uint64_t expected_seq) noexcept
{
    if (frame.size() != k_daq_frame_bytes)
    {
        return false;
    }
    const std::uint32_t magic = atlas::core::read_le32_unchecked(frame.data());
    const std::uint64_t seq = atlas::core::read_le64_unchecked(frame.data() + 4U);
    const std::uint32_t stored_crc =
        atlas::core::read_le32_unchecked(frame.data() + k_daq_frame_bytes - 4U);
    const std::uint32_t calc_crc =
        atlas::core::crc32_ieee(frame.subspan(0U, k_daq_frame_bytes - 4U));
    return (magic == k_daq_frame_magic) && (seq == expected_seq) && (stored_crc == calc_crc);
}

bool test_async_extent_file_and_cancel(ddr_async_block_device& adev) noexcept
{
    const std::array<atlas::vfs::block_extent, 3U> extents = {{
        {.start_lba = 16U, .sector_count = 8U},
        {.start_lba = 64U, .sector_count = 8U},
        {.start_lba = 128U, .sector_count = 16U},
    }};
    atlas::vfs::async_extent_file file{};
    if (file.attach(adev, extents) != atlas::core::error::ok)
    {
        return false;
    }

    alignas(8) static std::array<std::uint8_t, 16U * k_sector_size> wbuf{};
    alignas(8) static std::array<std::uint8_t, 16U * k_sector_size> rbuf{};
    for (std::size_t i = 0U; i < wbuf.size(); ++i)
    {
        wbuf[i] = static_cast<std::uint8_t>((i * 19U + 7U) & 0xFFU);
    }

    // Multi-extent write + durable sync
    if (file.start_write(0U, wbuf, true) != atlas::core::error::ok)
    {
        return false;
    }
    atlas::core::async_result r{};
    do
    {
        r = file.poll();
    } while (r.status == atlas::core::async_status::pending);
    if (r.status != atlas::core::async_status::completed || r.bytes_transferred != wbuf.size())
    {
        return false;
    }

    // Multi-extent read-back + CRC32
    rbuf.fill(0U);
    if (file.start_read(0U, rbuf) != atlas::core::error::ok)
    {
        return false;
    }
    do
    {
        r = file.poll();
    } while (r.status == atlas::core::async_status::pending);
    if (r.status != atlas::core::async_status::completed || r.bytes_transferred != rbuf.size() ||
        atlas::core::crc32_ieee(rbuf) != atlas::core::crc32_ieee(wbuf))
    {
        ++g_integrity_violations;
        return false;
    }

    // Explicit cancellation while stalled
    adev.inject_stall_us(500000U);
    if (file.start_write(0U, wbuf, false) != atlas::core::error::ok)
    {
        adev.clear_stall();
        return false;
    }
    const atlas::core::async_result p0 = file.poll();
    if (p0.status != atlas::core::async_status::pending)
    {
        adev.clear_stall();
        return false;
    }
    const atlas::core::error cerr = file.request_cancel();
    adev.clear_stall();
    if (cerr != atlas::core::error::ok)
    {
        // If device required polling to finish cancel, poll until done
        do
        {
            r = file.poll();
        } while (r.status == atlas::core::async_status::pending);
        if (r.status != atlas::core::async_status::cancelled)
        {
            return false;
        }
    }
    return !file.is_active();
}

bool test_daq_backpressure(ddr_async_block_device& adev) noexcept
{
    auto& g_small_daq_recorder = get_small_daq_recorder();
    const std::array<atlas::vfs::block_extent, 1U> extents = {{
        {.start_lba = 256U, .sector_count = 64U},
    }};
    if (g_small_daq_recorder.attach(adev, extents, 0U) != atlas::core::error::ok)
    {
        return false;
    }

    // Stall device so ring saturates cleanly at 8 frames -> 9th must return queue_full
    adev.inject_stall_us(500000U);
    for (std::uint64_t seq = 0U; seq < 8U; ++seq)
    {
        small_daq_t::frame_lease lease{};
        if (g_small_daq_recorder.acquire_frame_lease(lease) != atlas::core::error::ok)
        {
            adev.clear_stall();
            return false;
        }
        fill_daq_frame(lease.data, seq, now_us64());
        if (g_small_daq_recorder.commit_frame_lease(lease) != atlas::core::error::ok)
        {
            adev.clear_stall();
            return false;
        }
        (void)g_small_daq_recorder.poll();
    }

    small_daq_t::frame_lease overflow_lease{};
    const atlas::core::error bp_err = g_small_daq_recorder.acquire_frame_lease(overflow_lease);
    adev.clear_stall();
    if (bp_err != atlas::core::error::queue_full)
    {
        u_ln("[PHASE3] Backpressure test did not return queue_full!");
        return false;
    }

    // Drain remaining 8 frames and verify CRC32
    g_small_daq_recorder.request_sync();
    while (!g_small_daq_recorder.is_idle())
    {
        const auto r = g_small_daq_recorder.poll();
        if (r.status == atlas::core::async_status::failed)
        {
            return false;
        }
    }
    const auto st = g_small_daq_recorder.stats();
    if (st.dropped_frames != 1U || st.written_frames != 8U || st.committed_frames != 8U)
    {
        return false;
    }

    // Verify all 8 written frames via async_extent_file
    atlas::vfs::async_extent_file reader{};
    if (reader.attach(adev, extents) != atlas::core::error::ok)
    {
        return false;
    }
    std::array<std::uint8_t, k_daq_frame_bytes> fbuf{};
    for (std::uint64_t seq = 0U; seq < 8U; ++seq)
    {
        if (reader.start_read(seq * k_daq_frame_bytes, fbuf) != atlas::core::error::ok)
        {
            return false;
        }
        atlas::core::async_result r{};
        do
        {
            r = reader.poll();
        } while (r.status == atlas::core::async_status::pending);
        if (r.status != atlas::core::async_status::completed || !verify_daq_frame(fbuf, seq))
        {
            ++g_integrity_violations;
            return false;
        }
    }
    return true;
}

bool test_daq_160kib_two_stalls(ddr_async_block_device& adev) noexcept
{
    // 160 KiB/s = 160 frames/sec of 1024 bytes = 1 frame every 6250 us.
    // Run 8 seconds (1280 frames = 1.25 MiB) with two 2.5s (2,500,000 us) stalls!
    constexpr std::uint64_t k_frame_period_us = 6250ULL;
    constexpr std::uint64_t k_total_frames = 1280ULL;
    constexpr std::uint64_t k_stall1_at_us = 1000000ULL; // t = 1.0 s
    constexpr std::uint64_t k_stall2_at_us = 4500000ULL; // t = 4.5 s
    constexpr std::uint64_t k_stall_len_us = 2500000ULL; // 2.5 s each

    auto& g_daq_recorder = get_daq_recorder();
    const std::array<atlas::vfs::block_extent, 2U> extents = {{
        {.start_lba = 512U, .sector_count = 2048U},
        {.start_lba = 4096U, .sector_count = 4096U},
    }};
    if (g_daq_recorder.attach(adev, extents, 0U) != atlas::core::error::ok)
    {
        return false;
    }
    g_daq_recorder.set_max_batch_frames(32U);

    u_ln("[PHASE3] Starting 160 KiB/s DAQ (512-frame ring, 1280 frames, 2x 2.5s stalls)...");
    const std::uint64_t t_start = now_us64();
    std::uint64_t next_frame_us = t_start;
    std::uint64_t seq = 0U;
    bool stall1_fired = false;
    bool stall2_fired = false;

    while (seq < k_total_frames)
    {
        const std::uint64_t now = now_us64();
        const std::uint64_t elapsed = now - t_start;

        if (!stall1_fired && elapsed >= k_stall1_at_us)
        {
            stall1_fired = true;
            adev.inject_stall_us(k_stall_len_us);
            u_ln("[PHASE3]   Injected Stall #1 (2.5s) at +1.0s");
        }
        if (!stall2_fired && elapsed >= k_stall2_at_us)
        {
            stall2_fired = true;
            adev.inject_stall_us(k_stall_len_us);
            u_ln("[PHASE3]   Injected Stall #2 (2.5s) at +4.5s");
        }

        while (seq < k_total_frames && now_us64() >= next_frame_us)
        {
            primary_daq_t::frame_lease lease{};
            const atlas::core::error lerr = g_daq_recorder.acquire_frame_lease(lease);
            if (lerr != atlas::core::error::ok)
            {
                u_str("[PHASE3] Unexpected acquire_frame_lease error at seq=");
                u_u64(seq);
                u_ln();
                return false;
            }
            fill_daq_frame(lease.data, seq, now_us64());
            if (g_daq_recorder.commit_frame_lease(lease) != atlas::core::error::ok)
            {
                return false;
            }
            ++seq;
            next_frame_us += k_frame_period_us;
        }

        const auto pr = g_daq_recorder.poll();
        if (pr.status == atlas::core::async_status::failed)
        {
            return false;
        }
        hal::watchdog_feed();
    }

    // Drain all queued frames + durable sync
    g_daq_recorder.request_sync();
    while (!g_daq_recorder.is_idle())
    {
        const auto pr = g_daq_recorder.poll();
        if (pr.status == atlas::core::async_status::failed)
        {
            return false;
        }
        hal::watchdog_feed();
    }

    const auto st = g_daq_recorder.stats();
    u_str("[PHASE3] DAQ complete: committed=");
    u_u64(st.committed_frames);
    u_str(" written=");
    u_u64(st.written_frames);
    u_str(" dropped=");
    u_u64(st.dropped_frames);
    u_str(" high_watermark=");
    u_u64(st.high_watermark_frames);
    u_str("/");
    u_u64(st.capacity_frames);
    u_ln();

    if (st.dropped_frames != 0U || st.written_frames != k_total_frames ||
        st.high_watermark_frames < 300U)
    {
        return false;
    }

    // Verify 100% of 1,280 frames via async_extent_file + IEEE CRC32
    atlas::vfs::async_extent_file reader{};
    if (reader.attach(adev, extents) != atlas::core::error::ok)
    {
        return false;
    }
    std::array<std::uint8_t, k_daq_frame_bytes> fbuf{};
    for (std::uint64_t i = 0U; i < k_total_frames; ++i)
    {
        if (reader.start_read(i * k_daq_frame_bytes, fbuf) != atlas::core::error::ok)
        {
            return false;
        }
        atlas::core::async_result r{};
        do
        {
            r = reader.poll();
        } while (r.status == atlas::core::async_status::pending);
        if (r.status != atlas::core::async_status::completed || !verify_daq_frame(fbuf, i))
        {
            ++g_integrity_violations;
            u_str("[PHASE3] DAQ frame CRC32/seq mismatch at seq=");
            u_u64(i);
            u_ln();
            return false;
        }
    }
    u_ln("[PHASE3] 100% IEEE CRC32 verified across all 1280 DAQ frames (0 drops, 0 violations)");
    return true;
}

bool run_endurance_soak(ddr_async_block_device& adev) noexcept
{
    constexpr std::uint64_t k_duration_sec = static_cast<std::uint64_t>(ATLAS_ENDURANCE_SECONDS);
    if (k_duration_sec == 0U)
    {
        return true;
    }
    constexpr std::uint64_t k_report_interval_sec = (k_duration_sec > 120U) ? 30U : 5U;

    u_str("[PHASE3] Starting continuous endurance soak for ");
    u_u64(k_duration_sec);
    u_ln(" s...");

    // Partition DDR disk: [0..16MiB) for async DAQ, [16MiB..20MiB) for live FS soak
    const std::array<atlas::vfs::block_extent, 1U> daq_extents = {{
        {.start_lba = 0U, .sector_count = 16384U}, // 8 MiB rolling extent
    }};
    atlas::sim::span_ram_block_device fs_dev(
        std::span<std::uint8_t>(g_ddr_disk.data() + (16U * 1024U * 1024U), 4U * 1024U * 1024U));
    fs_dev.zero_all();

    atlas::ext::ext_volume ext4_vol(fs_dev, g_ext_arena);
    if (ext4_vol.format_ext4(atlas::partition::destructive_authorization::authorize(), true) !=
            atlas::core::error::ok ||
        ext4_vol.mount(false) != atlas::core::error::ok)
    {
        u_ln("[PYNQ-SOAK] Failed to initialize ext4+JBD2 soak volume");
        return false;
    }

    auto& g_daq_recorder = get_daq_recorder();
    adev.set_base_latency_us(50U);
    if (g_daq_recorder.attach(adev, daq_extents, 0U) != atlas::core::error::ok)
    {
        (void)ext4_vol.unmount();
        return false;
    }

    g_soak_lat.reset();
    const std::uint64_t t_start = now_us64();
    std::uint64_t next_report_sec = k_report_interval_sec;
    std::uint64_t ops = 0U;
    std::uint64_t daq_frames = 0U;
    std::uint64_t next_daq_seq = 0U;
    std::array<std::uint8_t, k_daq_frame_bytes> verify_buf{};
    std::array<std::uint8_t, 512U> fs_payload{};
    std::array<std::uint8_t, 512U> fs_readback{};

    while (true)
    {
        const std::uint64_t elapsed_sec = (now_us64() - t_start) / 1000000ULL;
        if (elapsed_sec >= k_duration_sec)
        {
            break;
        }

        const std::uint64_t op_t0 = now_us64();

        // 1. Push 16 DAQ frames, drain, and verify CRC32
        if (g_daq_recorder.write_offset_bytes() + (16U * k_daq_frame_bytes) >
            (16384ULL * k_sector_size))
        {
            if (g_daq_recorder.attach(adev, daq_extents, 0U) != atlas::core::error::ok)
            {
                ++g_integrity_violations;
                break;
            }
        }
        const std::uint64_t batch_offset = g_daq_recorder.write_offset_bytes();
        const std::uint64_t batch_seq0 = next_daq_seq;
        for (std::uint32_t i = 0U; i < 16U; ++i)
        {
            primary_daq_t::frame_lease lease{};
            if (g_daq_recorder.acquire_frame_lease(lease) != atlas::core::error::ok)
            {
                ++g_integrity_violations;
                break;
            }
            fill_daq_frame(lease.data, next_daq_seq++, now_us64());
            if (g_daq_recorder.commit_frame_lease(lease) != atlas::core::error::ok)
            {
                ++g_integrity_violations;
                break;
            }
        }
        g_daq_recorder.request_sync();
        while (!g_daq_recorder.is_idle())
        {
            const auto r = g_daq_recorder.poll();
            if (r.status == atlas::core::async_status::failed)
            {
                ++g_integrity_violations;
                break;
            }
        }
        daq_frames += 16U;

        // Spot-verify first and last frame of batch
        atlas::vfs::async_extent_file reader{};
        if (reader.attach(adev, daq_extents) == atlas::core::error::ok)
        {
            for (const std::uint32_t idx : {0U, 15U})
            {
                if (reader.start_read(batch_offset +
                                          (static_cast<std::uint64_t>(idx) * k_daq_frame_bytes),
                                      verify_buf) == atlas::core::error::ok)
                {
                    atlas::core::async_result r{};
                    do
                    {
                        r = reader.poll();
                    } while (r.status == atlas::core::async_status::pending);
                    if (r.status != atlas::core::async_status::completed ||
                        !verify_daq_frame(verify_buf, batch_seq0 + idx))
                    {
                        ++g_integrity_violations;
                    }
                }
            }
        }

        // 2. ext4+JBD2 file write/read/verify cycle
        for (std::size_t i = 0U; i < fs_payload.size(); ++i)
        {
            fs_payload[i] = static_cast<std::uint8_t>((ops + i * 29U) & 0xFFU);
        }
        auto h = ext4_vol.open("/soak.dat",
                               atlas::fs::open_flags::read | atlas::fs::open_flags::write |
                                   atlas::fs::open_flags::create | atlas::fs::open_flags::truncate);
        if (h.has_value())
        {
            const auto wr = ext4_vol.write(h.value(), fs_payload);
            (void)ext4_vol.sync_file(h.value());
            (void)ext4_vol.seek(h.value(), 0, atlas::fs::seek_origin::set);
            const auto rd = ext4_vol.read(h.value(), fs_readback);
            (void)ext4_vol.close(h.value());
            if (!wr.has_value() || wr.value() != fs_payload.size() || !rd.has_value() ||
                rd.value() != fs_readback.size() ||
                atlas::core::crc32_ieee(fs_payload) != atlas::core::crc32_ieee(fs_readback))
            {
                ++g_integrity_violations;
            }
        }
        else
        {
            ++g_integrity_violations;
        }

        // 3. Optional read-only physical SDMA check if physical SD card was initialized
        if (g_sd_state.initialized && (ops % 32U) == 0U)
        {
            const std::uint64_t lba = ops % std::min<std::uint64_t>(256U, g_sd_state.block_count);
            const auto pa = reinterpret_cast<std::uintptr_t>(g_sd_single_buf.data());
            hal::cache_invalidate_data(static_cast<std::uint32_t>(pa), k_sector_size);
            if (hal::sdio_hw_idma_read_block(sd_card_arg(lba), g_sd_single_buf.data()) !=
                hal::sdio_error::ok)
            {
                ++g_integrity_violations;
            }
            hal::cache_invalidate_data(static_cast<std::uint32_t>(pa), k_sector_size);
        }

        const std::uint32_t op_us = static_cast<std::uint32_t>(now_us64() - op_t0);
        g_soak_lat.record(op_us);
        ++ops;
        hal::watchdog_feed();

        const std::uint64_t cur_sec = (now_us64() - t_start) / 1000000ULL;
        if (cur_sec >= next_report_sec)
        {
            const latency_summary ls = g_soak_lat.summarize();
            u_str("[PYNQ-SOAK +");
            u_u64(cur_sec);
            u_str("s/");
            u_u64(k_duration_sec);
            u_str("s] ops=");
            u_u64(ops);
            u_str(" daq_frames=");
            u_u64(daq_frames);
            u_str(" p50=");
            u_u64(ls.p50);
            u_str("us p95=");
            u_u64(ls.p95);
            u_str("us p99=");
            u_u64(ls.p99);
            u_str("us p999=");
            u_u64(ls.p999);
            u_str("us max=");
            u_u64(ls.max);
            u_str("us integrity_violations=");
            u_u64(g_integrity_violations);
            u_ln();
            next_report_sec = cur_sec + k_report_interval_sec;
        }
    }

    (void)ext4_vol.unmount();
    const latency_summary final_ls = g_soak_lat.summarize();
    u_str("[PYNQ-SOAK +");
    u_u64(k_duration_sec);
    u_str("s/");
    u_u64(k_duration_sec);
    u_str("s] FINAL ops=");
    u_u64(ops);
    u_str(" daq_frames=");
    u_u64(daq_frames);
    u_str(" p50=");
    u_u64(final_ls.p50);
    u_str("us p95=");
    u_u64(final_ls.p95);
    u_str("us p99=");
    u_u64(final_ls.p99);
    u_str("us p999=");
    u_u64(final_ls.p999);
    u_str("us max=");
    u_u64(final_ls.max);
    u_str("us integrity_violations=");
    u_u64(g_integrity_violations);
    u_ln();

    return (ops > 0U) && (g_integrity_violations == 0U);
}

bool run_phase3_async_daq_and_soak() noexcept
{
    u_ln("============================================================");
    u_ln("[PHASE3] Bare-Metal Async DAQ + Stall Resilience + Endurance");
    u_ln("============================================================");

    ddr_async_block_device adev(std::span<std::uint8_t>(g_ddr_disk.data(), 16U * 1024U * 1024U),
                                150U);
    adev.zero_all();

    const bool ext_ok = test_async_extent_file_and_cancel(adev);
    record_result("Phase3/async_extent_file+cancel", ext_ok);

    const bool bp_ok = test_daq_backpressure(adev);
    record_result("Phase3/daq_queue_full_backpressure", bp_ok);

    const bool daq_ok = test_daq_160kib_two_stalls(adev);
    record_result("Phase3/daq_160KiBs_2x2.5s_stalls", daq_ok);

    const bool soak_ok = run_endurance_soak(adev);
    record_result("Phase3/endurance_soak", soak_ok);

    return ext_ok && bp_ok && daq_ok && soak_ok;
}

} // namespace

int main()
{
    console_init();
    clock64_init();
    hal::watchdog_feed();

    u_ln();
    u_ln("============================================================");
    u_ln("  Atlas Bare-Metal Qualification Firmware — PYNQ-Z2 (A9)");
    u_ln("============================================================");
    u_str("[BOOT] ARM Core Clock: ");
    u_u64(system_core_clock / 1000000U);
    u_str(" MHz | Endurance target: ");
    u_u64(static_cast<std::uint64_t>(ATLAS_ENDURANCE_SECONDS));
    u_ln(" s");

    const bool p1 = run_phase1_physical_sd();
    record_result("Phase1/Zynq_SDHCI_RO_Probe", p1);

#if ATLAS_HW_ALLOW_SD_WRITE
    const bool p1b = p1 && run_phase1b_physical_sd_rw();
    record_result("Phase1b/Physical_SD_RW_Summary", p1b);
#else
    const bool p1b = true;
#endif

    const bool p2 = run_phase2_seven_filesystems();
    const bool p3 = run_phase3_async_daq_and_soak();

    u_ln("============================================================");
    u_str("[PYNQ-QUAL] SUMMARY: passed=");
    u_u64(g_passed);
    u_str(" failed=");
    u_u64(g_failed);
    u_str(" integrity_violations=");
    u_u64(g_integrity_violations);
    u_ln();
    if (p1 && p1b && p2 && p3 && g_failed == 0U && g_integrity_violations == 0U)
    {
        u_ln("[PYNQ-QUAL] ALL PASSED");
    }
    else
    {
        u_ln("[PYNQ-QUAL] FAILED");
    }
    u_ln("============================================================");

    for (;;)
    {
        __asm volatile("wfe");
    }
}
