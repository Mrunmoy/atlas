// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

#include "atlas/block/block_device.hpp"
#include "atlas/core/crc.hpp"
#include "atlas/partition/gpt.hpp"
#include "atlas/partition/mbr.hpp"
#include "atlas/sd/card.hpp"
#include "atlas/sd/csd.hpp"
#include "atlas/sd/host_controller.hpp"
#include "shared_axi_pool.hpp"

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <span>

#if !defined(CONFIG_ARCH_POSIX)
#include "hephaestus/core/mmio_bus.hpp"
#include "hephaestus/core/platform_env.hpp"
#include "hephaestus/drivers/cache.hpp"
#include "hephaestus/drivers/sd_driver.hpp"
#endif

namespace atlas::hw_qual
{

struct phase1_result
{
    bool ran{false};
    bool passed{false};
    bool card_present{false};
    bool write_allowed{false};
    uint32_t rca{0U};
    uint32_t block_count{0U};
    uint32_t single_p50_us{0U};
    uint32_t single_p95_us{0U};
    uint32_t single_p99_us{0U};
    uint32_t single_max_us{0U};
    uint32_t multi_16blk_us{0U};
    uint32_t wr_single_p50_us{0U};
    uint32_t wr_single_max_us{0U};
    uint32_t wr_multi_16blk_us{0U};
    uint32_t dma_fallbacks{0U};
};

/// Zero-allocation log2 microsecond latency histogram for long-duration physical SD campaigns.
struct sd_latency_hist
{
    static constexpr std::size_t k_buckets = 24U; // 0..2^23 us (~8.38 s)
    std::array<uint64_t, k_buckets> buckets{};
    uint64_t count{0U};
    uint32_t max_us{0U};

    void reset() noexcept
    {
        buckets.fill(0U);
        count = 0U;
        max_us = 0U;
    }

    void record(uint32_t us) noexcept
    {
        ++count;
        if (us > max_us)
        {
            max_us = us;
        }
        std::size_t b = 0U;
        uint32_t v = us;
        while (v > 0U && (b + 1U) < k_buckets)
        {
            v >>= 1U;
            ++b;
        }
        ++buckets[b];
    }

    [[nodiscard]] uint32_t percentile_us(uint32_t num, uint32_t den) const noexcept
    {
        if (count == 0U)
        {
            return 0U;
        }
        const uint64_t target = (count * num + den - 1U) / den;
        uint64_t acc = 0U;
        for (std::size_t b = 0U; b < k_buckets; ++b)
        {
            acc += buckets[b];
            if (acc >= target)
            {
                if (b == 0U)
                {
                    return 0U;
                }
                const uint32_t upper = (1U << b) - 1U;
                return (upper < max_us) ? upper : max_us;
            }
        }
        return max_us;
    }
};

struct sd_io_telemetry
{
    sd_latency_hist read_us{};
    sd_latency_hist write_us{};
    sd_latency_hist sync_us{};
    uint64_t read_sectors{0U};
    uint64_t write_sectors{0U};
    uint64_t single_read_calls{0U};
    uint64_t multi_read_calls{0U};
    uint64_t single_write_calls{0U};
    uint64_t multi_write_calls{0U};
    uint64_t io_errors{0U};

    void reset() noexcept
    {
        read_us.reset();
        write_us.reset();
        sync_us.reset();
        read_sectors = 0U;
        write_sectors = 0U;
        single_read_calls = 0U;
        multi_read_calls = 0U;
        single_write_calls = 0U;
        multi_write_calls = 0U;
        io_errors = 0U;
    }
};

#if !defined(CONFIG_ARCH_POSIX)

namespace detail
{

inline atlas::sd::error map_sdio_error(hephaestus::hal::sdio_error e) noexcept
{
    switch (e)
    {
        case hephaestus::hal::sdio_error::ok: return atlas::sd::error::ok;
        case hephaestus::hal::sdio_error::timeout: return atlas::sd::error::timeout;
        case hephaestus::hal::sdio_error::crc_fail: return atlas::sd::error::crc_fail;
        case hephaestus::hal::sdio_error::no_card: return atlas::sd::error::no_card;
        case hephaestus::hal::sdio_error::unsupported: return atlas::sd::error::unsupported;
        case hephaestus::hal::sdio_error::write_error: return atlas::sd::error::write_error;
        case hephaestus::hal::sdio_error::read_error: return atlas::sd::error::read_error;
        default: return atlas::sd::error::bus_error;
    }
}

inline hephaestus::hal::sd_response_type map_resp_type(atlas::sd::response_type r) noexcept
{
    switch (r)
    {
        case atlas::sd::response_type::none: return hephaestus::hal::sd_response_type::none;
        case atlas::sd::response_type::short_r: return hephaestus::hal::sd_response_type::short_r;
        case atlas::sd::response_type::r3: return hephaestus::hal::sd_response_type::r3;
        case atlas::sd::response_type::long_r: return hephaestus::hal::sd_response_type::long_r;
    }
    return hephaestus::hal::sd_response_type::none;
}

class arm_m7_barrier_ops final : public hephaestus::core::dma_cache_ops
{
public:
    void clean_for_device(std::uintptr_t /*addr*/, std::size_t /*size*/) noexcept override
    {
        data_sync_barrier();
    }

    void invalidate_from_device(std::uintptr_t /*addr*/, std::size_t /*size*/) noexcept override
    {
        data_memory_barrier();
    }

    void data_memory_barrier() noexcept override
    {
        __asm volatile("dmb sy" ::: "memory");
    }

    void data_sync_barrier() noexcept override
    {
        __asm volatile("dsb sy" ::: "memory");
    }
};

class zephyr_clock final : public hephaestus::core::monotonic_clock
{
public:
    [[nodiscard]] std::uint64_t now_us() noexcept override
    {
        return k_cyc_to_us_floor64(static_cast<uint64_t>(k_cycle_get_32()));
    }

    void delay_us(std::uint32_t us) noexcept override
    {
        k_busy_wait(us);
    }
};

inline void config_sdmmc_af12_pin(hephaestus::core::mmio_bus& bus, std::uintptr_t gpio_base,
                                  std::uint32_t pin, bool pull_up) noexcept
{
    bus.modify32(gpio_base, 0x00U, 3U << (pin * 2U), 2U << (pin * 2U));
    bus.clear_bits32(gpio_base, 0x04U, 1U << pin);
    bus.modify32(gpio_base, 0x08U, 3U << (pin * 2U), 3U << (pin * 2U));
    bus.modify32(gpio_base, 0x0CU, 3U << (pin * 2U), (pull_up ? 1U : 0U) << (pin * 2U));
    const std::uint32_t afr_off = (pin < 8U) ? 0x20U : 0x24U;
    const std::uint32_t afr_shift = (pin % 8U) * 4U;
    bus.modify32(gpio_base, afr_off, 0xFU << afr_shift, 12U << afr_shift);
}

class fk743m2_sdmmc_hooks final : public hephaestus::drivers::stm32_sdmmc_board_hooks
{
public:
    void prepare_pins_and_clocks(hephaestus::core::mmio_bus& bus) noexcept override
    {
        constexpr std::uintptr_t k_rcc = 0x58024400U;
        constexpr std::uintptr_t k_gpioc = 0x58020800U;
        constexpr std::uintptr_t k_gpiod = 0x58020C00U;

        bus.set_bits32(k_rcc, 0xD4U, 1U << 16U);
        bus.set_bits32(k_rcc, 0x7CU, 1U << 16U);
        bus.clear_bits32(k_rcc, 0x7CU, 1U << 16U);
        bus.set_bits32(k_rcc, 0xE0U, (1U << 2U) | (1U << 3U));

        config_sdmmc_af12_pin(bus, k_gpioc, 8U, true);   // PC8:  SDMMC1_D0
        config_sdmmc_af12_pin(bus, k_gpioc, 9U, true);   // PC9:  SDMMC1_D1
        config_sdmmc_af12_pin(bus, k_gpioc, 10U, true);  // PC10: SDMMC1_D2
        config_sdmmc_af12_pin(bus, k_gpioc, 11U, true);  // PC11: SDMMC1_D3
        config_sdmmc_af12_pin(bus, k_gpioc, 12U, false); // PC12: SDMMC1_CK
        config_sdmmc_af12_pin(bus, k_gpiod, 2U, true);   // PD2:  SDMMC1_CMD
    }
};

class hephaestus_sd_host_adapter final : public atlas::sd::host_controller
{
public:
    hephaestus_sd_host_adapter(hephaestus::drivers::stm32_sdmmc_h7& drv,
                               hephaestus::core::mmio_bus& bus) noexcept
        : m_drv(drv)
        , m_bus(bus)
    {
    }

    [[nodiscard]] atlas::sd::error send_command(std::uint8_t index, std::uint32_t arg,
                                                atlas::sd::response_type resp) noexcept override
    {
        return map_sdio_error(m_drv.send_command(index, arg, map_resp_type(resp)));
    }

    [[nodiscard]] std::uint32_t response(std::uint8_t word_index) const noexcept override
    {
        return m_drv.response(word_index);
    }

    [[nodiscard]] atlas::sd::error set_data_clock() noexcept override
    {
        return map_sdio_error(m_drv.set_data_clock());
    }

    [[nodiscard]] atlas::sd::error begin_read_transfer(std::uint32_t byte_count) noexcept override
    {
        return map_sdio_error(m_drv.begin_read_transfer(byte_count));
    }

    [[nodiscard]] atlas::sd::error
    complete_read_transfer(std::uint8_t* buf, std::uint32_t block_count) noexcept override
    {
        return map_sdio_error(m_drv.complete_read_transfer(buf, block_count));
    }

    [[nodiscard]] atlas::sd::error begin_write_transfer(std::uint32_t byte_count) noexcept override
    {
#if IS_ENABLED(CONFIG_ATLAS_HW_ALLOW_SD_WRITE)
        return map_sdio_error(m_drv.begin_write_transfer(byte_count));
#else
        (void)byte_count;
        return atlas::sd::error::unsupported;
#endif
    }

    [[nodiscard]] atlas::sd::error
    complete_write_transfer(const std::uint8_t* buf, std::uint32_t block_count) noexcept override
    {
#if IS_ENABLED(CONFIG_ATLAS_HW_ALLOW_SD_WRITE)
        return map_sdio_error(m_drv.complete_write_transfer(buf, block_count));
#else
        (void)buf;
        (void)block_count;
        return atlas::sd::error::unsupported;
#endif
    }

    void finish_transfer() noexcept override
    {
        m_drv.finish_transfer();
    }

    void abort_transfer() noexcept override
    {
        m_drv.abort_transfer();
    }

    /// Issue CMD55 + ACMD6(2) for 4-bit bus width and configure stm32_sdmmc_h7 + CLKCR.
    [[nodiscard]] bool switch_to_4bit_high_speed(std::uint32_t rca) noexcept
    {
        if (m_drv.send_command(55U, rca << 16U, hephaestus::hal::sd_response_type::short_r) !=
            hephaestus::hal::sdio_error::ok)
        {
            return false;
        }
        if (m_drv.send_command(6U, 2U, hephaestus::hal::sd_response_type::short_r) !=
            hephaestus::hal::sdio_error::ok)
        {
            return false;
        }
        m_drv.set_rca(rca);
        if (m_drv.set_bus_width_4bit(true) != hephaestus::hal::sdio_error::ok)
        {
            return false;
        }
        const bool clk_ok = (m_drv.set_data_clock() == hephaestus::hal::sdio_error::ok);
        (void)m_bus;
        return clk_ok;
    }

    [[nodiscard]] bool wait_card_tran(std::uint32_t rca) noexcept
    {
        for (std::uint32_t tries = 0U; tries < 200000U; ++tries)
        {
            if (m_drv.send_command(13U, rca << 16U, hephaestus::hal::sd_response_type::short_r) ==
                hephaestus::hal::sdio_error::ok)
            {
                const std::uint32_t st = m_drv.response(0U);
                const std::uint32_t cur_state = (st >> 9U) & 0xFU;
                const bool ready_for_data = (st & (1U << 8U)) != 0U;
                if (cur_state == 4U && ready_for_data)
                {
                    return true;
                }
            }
        }
        return false;
    }

private:
    hephaestus::drivers::stm32_sdmmc_h7& m_drv;
    hephaestus::core::mmio_bus& m_bus;
};

/// Persistent static SDMMC1 hardware session shared across Phases 1, 2, and 3 (zero heap).
struct sd_hw_session
{
    hephaestus::core::direct_mmio_bus mmio{};
    arm_m7_barrier_ops barriers{};
    hephaestus::drivers::cortex_m7_dcache_ops dcache{
        mmio, barriers, hephaestus::core::execution_domain::rtos_kernel};
    zephyr_clock clk{};
    hephaestus::core::environment env{&mmio,
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      &dcache,
                                      &clk,
                                      hephaestus::core::execution_domain::rtos_kernel};
    fk743m2_sdmmc_hooks hooks{};
    hephaestus::drivers::stm32_sdmmc_h7 sdmmc{hephaestus::drivers::k_stm32h743_sdmmc_desc, env,
                                              &hooks};
    hephaestus_sd_host_adapter adapter{sdmmc, mmio};
    atlas::sd::card_state card{};
    bool ready{false};
};

inline sd_hw_session g_sd_session{};
inline K_MUTEX_DEFINE(g_sd_mutex);
inline sd_io_telemetry g_sd_telemetry{};

/// Strictly read-only block_device wrapper over an already-initialized physical SD card.
class readonly_sd_probe_device final : public atlas::block::block_device
{
public:
    readonly_sd_probe_device(atlas::sd::host_controller& host,
                             const atlas::sd::card_state& state) noexcept
        : m_host(host)
        , m_state(state)
    {
    }

    [[nodiscard]] atlas::block::block_device_info info() const noexcept override
    {
        return atlas::block::block_device_info{
            .sector_count = m_state.info.block_count,
            .sector_size = 512U,
            .read_only = true,
            .supports_trim = false,
            .has_volatile_write_cache = false,
            .removable = true,
        };
    }

    [[nodiscard]] atlas::core::error read_sectors(uint64_t lba, uint32_t count,
                                                  std::span<uint8_t> out) noexcept override
    {
        if (count == 0U)
        {
            return atlas::core::error::ok;
        }
        if (lba > 0xFFFFFFFFULL || out.size() < static_cast<std::size_t>(count) * 512U)
        {
            return atlas::core::error::invalid_argument;
        }
        const auto err =
            (count == 1U)
                ? atlas::sd::read_block(m_host, m_state, static_cast<uint32_t>(lba), out.data())
                : atlas::sd::read_blocks(m_host, m_state, static_cast<uint32_t>(lba), out.data(),
                                         count);
        return (err == atlas::sd::error::ok) ? atlas::core::error::ok
                                             : atlas::core::error::io_error;
    }

    [[nodiscard]] atlas::core::error
    write_sectors(uint64_t /*lba*/, uint32_t /*count*/,
                  std::span<const uint8_t> /*data*/) noexcept override
    {
        return atlas::core::error::read_only;
    }

    [[nodiscard]] atlas::core::error sync() noexcept override
    {
        return atlas::core::error::ok;
    }

private:
    atlas::sd::host_controller& m_host;
    const atlas::sd::card_state& m_state;
};

#if IS_ENABLED(CONFIG_ATLAS_HW_ALLOW_SD_WRITE)

// D1 AXI SRAM 32B-aligned IDMA staging buffer (used only when caller buffer is unaligned or
// non-AXI).
inline constexpr uint32_t k_idma_bounce_sectors = 32U; // 16 KiB
alignas(32) inline std::array<uint8_t, k_idma_bounce_sectors * 512U> g_idma_bounce{};

[[nodiscard]] inline bool is_d1_axi_cacheline_aligned(const void* ptr, std::size_t bytes) noexcept
{
    const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
    constexpr std::uintptr_t k_axi_start = 0x24000000U;
    constexpr std::uintptr_t k_axi_end = 0x24080000U;
    return (addr >= k_axi_start) && (bytes <= (k_axi_end - addr)) && ((addr & 31U) == 0U);
}

/// Bounded R/W slice on physical STM32H743 SDMMC1 card using Hephaestus stm32_sdmmc_h7 genuine
/// multi-block hardware IDMA (idma_read_blocks / idma_write_blocks) + Cortex-M7 D-cache coherency.
class physical_sd_slice_block_device final : public atlas::block::block_device
{
public:
    physical_sd_slice_block_device(uint64_t base_lba, uint64_t sector_count,
                                   sd_io_telemetry* stats = &g_sd_telemetry) noexcept
        : m_base_lba(base_lba)
        , m_sector_count(sector_count)
        , m_stats(stats)
    {
    }

    [[nodiscard]] atlas::block::block_device_info info() const noexcept override
    {
        return atlas::block::block_device_info{
            .sector_count = m_sector_count,
            .sector_size = 512U,
            .max_transfer_sectors = k_idma_bounce_sectors,
            .read_only = false,
            .supports_trim = false,
            .has_volatile_write_cache = false,
            .removable = true,
        };
    }

    [[nodiscard]] bool is_present() const noexcept override
    {
        return g_sd_session.ready && g_sd_session.card.present;
    }

    [[nodiscard]] atlas::core::error read_sectors(uint64_t lba, uint32_t count,
                                                  std::span<uint8_t> out) noexcept override
    {
        if (!g_sd_session.ready)
        {
            return atlas::core::error::io_error;
        }
        if (count == 0U)
        {
            return atlas::core::error::ok;
        }
        if (lba > m_sector_count || static_cast<uint64_t>(count) > m_sector_count - lba)
        {
            return atlas::core::error::out_of_range;
        }
        if (out.size() < static_cast<std::size_t>(count) * 512U)
        {
            return atlas::core::error::invalid_argument;
        }

        k_mutex_lock(&g_sd_mutex, K_FOREVER);
        atlas::core::error rc = atlas::core::error::ok;
        uint32_t done = 0U;

        while (done < count)
        {
            const uint32_t chunk = std::min<uint32_t>(count - done, k_idma_bounce_sectors);
            const uint32_t phys_lba = static_cast<uint32_t>(m_base_lba + lba + done);
            const uint32_t card_addr =
                g_sd_session.card.info.high_capacity ? phys_lba : (phys_lba * 512U);
            uint8_t* dst = out.data() + (static_cast<std::size_t>(done) * 512U);
            const std::size_t chunk_bytes = static_cast<std::size_t>(chunk) * 512U;
            const bool direct = is_d1_axi_cacheline_aligned(dst, chunk_bytes);
            uint8_t* dma_buf = direct ? dst : g_idma_bounce.data();

            const uint32_t t0 = k_cycle_get_32();
            const auto rerr = g_sd_session.sdmmc.idma_read_blocks(card_addr, dma_buf, chunk);
            const uint32_t dt_us = static_cast<uint32_t>(
                k_cyc_to_us_floor64(static_cast<uint64_t>(k_cycle_get_32() - t0)));

            if (rerr != hephaestus::hal::sdio_error::ok)
            {
                if (m_stats != nullptr)
                {
                    ++m_stats->io_errors;
                }
                rc = atlas::core::error::io_error;
                break;
            }
            if (!direct)
            {
                std::memcpy(dst, dma_buf, chunk_bytes);
            }
            if (m_stats != nullptr)
            {
                m_stats->read_us.record(dt_us);
                m_stats->read_sectors += chunk;
                if (chunk == 1U)
                {
                    ++m_stats->single_read_calls;
                }
                else
                {
                    ++m_stats->multi_read_calls;
                }
            }
            done += chunk;
        }
        k_mutex_unlock(&g_sd_mutex);
        return rc;
    }

    [[nodiscard]] atlas::core::error write_sectors(uint64_t lba, uint32_t count,
                                                   std::span<const uint8_t> data) noexcept override
    {
        if (!g_sd_session.ready)
        {
            return atlas::core::error::io_error;
        }
        if (count == 0U)
        {
            return atlas::core::error::ok;
        }
        if (lba > m_sector_count || static_cast<uint64_t>(count) > m_sector_count - lba)
        {
            return atlas::core::error::out_of_range;
        }
        if (data.size() < static_cast<std::size_t>(count) * 512U)
        {
            return atlas::core::error::invalid_argument;
        }

        k_mutex_lock(&g_sd_mutex, K_FOREVER);
        atlas::core::error rc = atlas::core::error::ok;
        uint32_t done = 0U;

        while (done < count)
        {
            const uint32_t chunk = std::min<uint32_t>(count - done, k_idma_bounce_sectors);
            const uint32_t phys_lba = static_cast<uint32_t>(m_base_lba + lba + done);
            const uint32_t card_addr =
                g_sd_session.card.info.high_capacity ? phys_lba : (phys_lba * 512U);
            const uint8_t* src = data.data() + (static_cast<std::size_t>(done) * 512U);
            const std::size_t chunk_bytes = static_cast<std::size_t>(chunk) * 512U;
            const bool direct = is_d1_axi_cacheline_aligned(src, chunk_bytes);
            const uint8_t* dma_buf = src;
            if (!direct)
            {
                std::memcpy(g_idma_bounce.data(), src, chunk_bytes);
                dma_buf = g_idma_bounce.data();
            }

            const uint32_t t0 = k_cycle_get_32();
            const auto werr = g_sd_session.sdmmc.idma_write_blocks(card_addr, dma_buf, chunk);
            const uint32_t dt_us = static_cast<uint32_t>(
                k_cyc_to_us_floor64(static_cast<uint64_t>(k_cycle_get_32() - t0)));

            if (werr != hephaestus::hal::sdio_error::ok)
            {
                if (m_stats != nullptr)
                {
                    ++m_stats->io_errors;
                }
                rc = atlas::core::error::io_error;
                break;
            }
            if (m_stats != nullptr)
            {
                m_stats->write_us.record(dt_us);
                m_stats->write_sectors += chunk;
                if (chunk == 1U)
                {
                    ++m_stats->single_write_calls;
                }
                else
                {
                    ++m_stats->multi_write_calls;
                }
            }
            done += chunk;
        }
        k_mutex_unlock(&g_sd_mutex);
        return rc;
    }

    [[nodiscard]] atlas::core::error sync() noexcept override
    {
        if (!g_sd_session.ready)
        {
            return atlas::core::error::io_error;
        }
        k_mutex_lock(&g_sd_mutex, K_FOREVER);
        const uint32_t t0 = k_cycle_get_32();
        const bool ok = g_sd_session.adapter.wait_card_tran(g_sd_session.card.info.rca);
        const uint32_t dt_us = static_cast<uint32_t>(
            k_cyc_to_us_floor64(static_cast<uint64_t>(k_cycle_get_32() - t0)));
        if (m_stats != nullptr)
        {
            if (ok)
            {
                m_stats->sync_us.record(dt_us);
            }
            else
            {
                ++m_stats->io_errors;
            }
        }
        k_mutex_unlock(&g_sd_mutex);
        return ok ? atlas::core::error::ok : atlas::core::error::io_error;
    }

private:
    uint64_t m_base_lba{0U};
    uint64_t m_sector_count{0U};
    sd_io_telemetry* m_stats{nullptr};
};

#endif // CONFIG_ATLAS_HW_ALLOW_SD_WRITE

} // namespace detail

inline phase1_result run_phase1_sdmmc_probe() noexcept
{
    phase1_result res{};
    res.ran = true;
#if IS_ENABLED(CONFIG_ATLAS_HW_ALLOW_SD_WRITE)
    res.write_allowed = true;
#else
    res.write_allowed = false;
#endif

    printk("\n================================================================\n");
    printk("[PHASE1] STM32H743 Physical SDMMC1 Hardware Probe (Hephaestus IDMA)\n");
    printk("[PHASE1] Write policy: %s\n",
           res.write_allowed ? "DESTRUCTIVE SD R/W AUTHORIZED (CONFIG_ATLAS_HW_ALLOW_SD_WRITE=y)"
                             : "READ-ONLY SAFE (CONFIG_ATLAS_HW_ALLOW_SD_WRITE=n)");

    auto& sess = detail::g_sd_session;
    sess.ready = false;
    detail::g_sd_telemetry.reset();
    sess.sdmmc.set_transfer_mode(hephaestus::hal::sdio_transfer_mode::dma);

    printk("[PHASE1] Cortex-M7 D-cache enabled=%u, maintenance_line=%u B\n",
           sess.dcache.is_dcache_enabled() ? 1U : 0U,
           static_cast<unsigned>(sess.dcache.maintenance_line_bytes()));

    const auto bringup_err = sess.sdmmc.bringup();
    if (bringup_err != hephaestus::hal::sdio_error::ok)
    {
        printk("[PHASE1] FAIL: SDMMC1 bringup error=%d\n", static_cast<int>(bringup_err));
        return res;
    }

    const auto init_err = atlas::sd::initialize_card(sess.adapter, sess.card);
    if (init_err != atlas::sd::error::ok || !sess.card.present)
    {
        printk("[PHASE1] Card not detected or init failed (err=%d, present=%u)\n",
               static_cast<int>(init_err), sess.card.present ? 1U : 0U);
        return res;
    }

    res.card_present = true;
    res.rca = sess.card.info.rca;
    res.block_count = sess.card.info.block_count;
    const uint64_t cap_mib =
        (static_cast<uint64_t>(sess.card.info.block_count) * 512ULL) / (1024ULL * 1024ULL);

    const bool wide_ok = sess.adapter.switch_to_4bit_high_speed(sess.card.info.rca);
    printk("[PHASE1] Card present=1 RCA=0x%04X type=%s blocks=%u (%llu MiB) bus_4bit=%u\n",
           static_cast<unsigned>(sess.card.info.rca),
           sess.card.info.high_capacity ? "SDHC/SDXC" : "SDSC",
           static_cast<unsigned>(sess.card.info.block_count),
           static_cast<unsigned long long>(cap_mib), wide_ok ? 1U : 0U);

    // Single-block IDMA reads of LBA 0..15 with D-cache maintenance + per-block latency
    constexpr uint32_t k_probe_blocks = static_cast<uint32_t>(k_phase1_probe_blocks);
    auto& single_buf = g_axi_pool.p1.single_buf;
    auto& multi_buf = g_axi_pool.p1.multi_buf;
    std::array<uint32_t, k_probe_blocks> lat_us{};

    for (uint32_t lba = 0U; lba < k_probe_blocks; ++lba)
    {
        const uint32_t card_addr = sess.card.info.high_capacity ? lba : (lba * 512U);
        const uint32_t t0 = k_cycle_get_32();
        const auto rerr = sess.sdmmc.idma_read_block(card_addr, single_buf.data() + (lba * 512U));
        const uint32_t dt_cyc = k_cycle_get_32() - t0;
        lat_us[lba] = static_cast<uint32_t>(k_cyc_to_us_floor64(static_cast<uint64_t>(dt_cyc)));
        if (rerr != hephaestus::hal::sdio_error::ok)
        {
            printk("[PHASE1] FAIL: IDMA single-block read LBA %u err=%d\n",
                   static_cast<unsigned>(lba), static_cast<int>(rerr));
            return res;
        }
    }

    std::sort(lat_us.begin(), lat_us.end());
    res.single_p50_us = lat_us[k_probe_blocks / 2U];
    res.single_p95_us = lat_us[(k_probe_blocks * 95U) / 100U];
    res.single_p99_us = lat_us[k_probe_blocks - 1U];
    res.single_max_us = lat_us[k_probe_blocks - 1U];

    // Multi-block IDMA read of LBA 0..15 and byte-for-byte comparison with single-block IDMA reads
    const uint32_t mt0 = k_cycle_get_32();
    const auto merr = sess.sdmmc.idma_read_blocks(0U, multi_buf.data(), k_probe_blocks);
    const uint32_t mdt_cyc = k_cycle_get_32() - mt0;
    res.multi_16blk_us = static_cast<uint32_t>(k_cyc_to_us_floor64(static_cast<uint64_t>(mdt_cyc)));

    if (merr != hephaestus::hal::sdio_error::ok)
    {
        printk("[PHASE1] FAIL: IDMA multi-block read LBA 0..15 err=%d\n", static_cast<int>(merr));
        return res;
    }

    const bool match = (std::memcmp(single_buf.data(), multi_buf.data(), single_buf.size()) == 0);
    const uint32_t crc_lba0 =
        atlas::core::crc32c(std::span<const uint8_t>(single_buf.data(), 512U));

    printk("[PHASE1] IDMA 1-blk READ (16x) us: P50=%u P95=%u P99=%u max=%u\n",
           static_cast<unsigned>(res.single_p50_us), static_cast<unsigned>(res.single_p95_us),
           static_cast<unsigned>(res.single_p99_us), static_cast<unsigned>(res.single_max_us));
    printk(
        "[PHASE1] IDMA 16-blk READ (8 KiB): %u us (~%u KiB/s), single==multi=%s, "
        "LBA0_CRC32=0x%08X\n",
        static_cast<unsigned>(res.multi_16blk_us),
        static_cast<unsigned>(res.multi_16blk_us > 0U ? (8U * 1000000U) / res.multi_16blk_us : 0U),
        match ? "YES" : "NO", static_cast<unsigned>(crc_lba0));

    bool rw_ok = true;
#if IS_ENABLED(CONFIG_ATLAS_HW_ALLOW_SD_WRITE)
    constexpr uint32_t k_scratch_single_lba = 2048U;
    constexpr uint32_t k_scratch_multi_lba = 2064U;
    for (std::size_t i = 0U; i < single_buf.size(); ++i)
    {
        single_buf[i] = static_cast<uint8_t>((i * 41U + 0xA5U) & 0xFFU);
    }
    const uint32_t expected_crc = atlas::core::crc32c(single_buf);

    // 16x single-block IDMA writes
    std::array<uint32_t, k_probe_blocks> wlat_us{};
    for (uint32_t i = 0U; i < k_probe_blocks; ++i)
    {
        const uint32_t lba = k_scratch_single_lba + i;
        const uint32_t card_addr = sess.card.info.high_capacity ? lba : (lba * 512U);
        const uint32_t t0 = k_cycle_get_32();
        const auto werr =
            sess.sdmmc.idma_write_blocks(card_addr, single_buf.data() + (i * 512U), 1U);
        wlat_us[i] = static_cast<uint32_t>(
            k_cyc_to_us_floor64(static_cast<uint64_t>(k_cycle_get_32() - t0)));
        if (werr != hephaestus::hal::sdio_error::ok)
        {
            printk("[PHASE1] FAIL: IDMA 1-blk write LBA %u err=%d\n", static_cast<unsigned>(lba),
                   static_cast<int>(werr));
            rw_ok = false;
            break;
        }
    }
    if (rw_ok)
    {
        std::sort(wlat_us.begin(), wlat_us.end());
        res.wr_single_p50_us = wlat_us[k_probe_blocks / 2U];
        res.wr_single_max_us = wlat_us[k_probe_blocks - 1U];

        multi_buf.fill(0U);
        const uint32_t raddr =
            sess.card.info.high_capacity ? k_scratch_single_lba : (k_scratch_single_lba * 512U);
        const auto rerr = sess.sdmmc.idma_read_blocks(raddr, multi_buf.data(), k_probe_blocks);
        const uint32_t got_crc = atlas::core::crc32c(multi_buf);
        if (rerr != hephaestus::hal::sdio_error::ok || got_crc != expected_crc)
        {
            printk("[PHASE1] FAIL: IDMA 1-blk write readback mismatch exp=0x%08X got=0x%08X\n",
                   static_cast<unsigned>(expected_crc), static_cast<unsigned>(got_crc));
            rw_ok = false;
        }
        else
        {
            printk("[PHASE1] IDMA 1-blk WRITE (16x) us: P50=%u max=%u readback_CRC32=0x%08X OK\n",
                   static_cast<unsigned>(res.wr_single_p50_us),
                   static_cast<unsigned>(res.wr_single_max_us), static_cast<unsigned>(got_crc));
        }
    }

    // 16-block (8 KiB) genuine multi-block IDMA CMD25 write + IDMA CMD18 readback
    if (rw_ok)
    {
        const uint32_t maddr =
            sess.card.info.high_capacity ? k_scratch_multi_lba : (k_scratch_multi_lba * 512U);
        const uint32_t wt0 = k_cycle_get_32();
        const auto mwerr = sess.sdmmc.idma_write_blocks(maddr, single_buf.data(), k_probe_blocks);
        res.wr_multi_16blk_us = static_cast<uint32_t>(
            k_cyc_to_us_floor64(static_cast<uint64_t>(k_cycle_get_32() - wt0)));
        multi_buf.fill(0U);
        const auto mrerr = sess.sdmmc.idma_read_blocks(maddr, multi_buf.data(), k_probe_blocks);
        const uint32_t got_crc = atlas::core::crc32c(multi_buf);
        if (mwerr != hephaestus::hal::sdio_error::ok || mrerr != hephaestus::hal::sdio_error::ok ||
            got_crc != expected_crc)
        {
            printk("[PHASE1] FAIL: IDMA 16-blk CMD25 write/readback err=%d/%d crc=0x%08X\n",
                   static_cast<int>(mwerr), static_cast<int>(mrerr),
                   static_cast<unsigned>(got_crc));
            rw_ok = false;
        }
        else
        {
            const uint32_t kib_s =
                (res.wr_multi_16blk_us > 0U) ? (8U * 1000000U) / res.wr_multi_16blk_us : 0U;
            printk("[PHASE1] IDMA 16-blk WRITE (8 KiB): %u us (~%u KiB/s), "
                   "readback_CRC32=0x%08X OK\n",
                   static_cast<unsigned>(res.wr_multi_16blk_us), static_cast<unsigned>(kib_s),
                   static_cast<unsigned>(got_crc));
        }
    }
#endif

    res.dma_fallbacks = sess.sdmmc.dma_fallback_count();
    res.passed = match && rw_ok && (res.dma_fallbacks == 0U);
    sess.ready = res.passed;
    printk("[PHASE1] Result: %s (idma_xfers=%u dma_fallbacks=%u)\n", res.passed ? "PASS" : "FAIL",
           static_cast<unsigned>(sess.sdmmc.idma_transfer_count()),
           static_cast<unsigned>(res.dma_fallbacks));
    return res;
}

#else // CONFIG_ARCH_POSIX (native_sim)

inline phase1_result run_phase1_sdmmc_probe() noexcept
{
    phase1_result res{};
    res.ran = false;
    res.passed = true;
    printk("\n================================================================\n");
    printk(
        "[PHASE1] Physical SDMMC1 MMIO probe skipped on native_sim (compiled for fk743m5_xih6)\n");
    return res;
}

#endif

} // namespace atlas::hw_qual
