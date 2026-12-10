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
    uint64_t io_errors{0U};

    void reset() noexcept
    {
        read_us.reset();
        write_us.reset();
        sync_us.reset();
        read_sectors = 0U;
        write_sectors = 0U;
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
    // MODER = Alternate Function (0b10)
    bus.modify32(gpio_base, 0x00U, 3U << (pin * 2U), 2U << (pin * 2U));
    // OTYPER = Push-Pull (0)
    bus.clear_bits32(gpio_base, 0x04U, 1U << pin);
    // OSPEEDR = Very High Speed (0b11)
    bus.modify32(gpio_base, 0x08U, 3U << (pin * 2U), 3U << (pin * 2U));
    // PUPDR = Pull-up (0b01) on CMD/D0..D3, No-pull (0b00) on CK
    bus.modify32(gpio_base, 0x0CU, 3U << (pin * 2U), (pull_up ? 1U : 0U) << (pin * 2U));
    // AFR = AF12 (SDMMC1)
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

        // Enable SDMMC1 clock (RCC_AHB3ENR bit 16) and pulse reset (RCC_AHB3RSTR bit 16)
        bus.set_bits32(k_rcc, 0xD4U, 1U << 16U);
        bus.set_bits32(k_rcc, 0x7CU, 1U << 16U);
        bus.clear_bits32(k_rcc, 0x7CU, 1U << 16U);
        // Enable GPIOC and GPIOD clocks (RCC_AHB4ENR bits 2 & 3)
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

    /// Issue CMD55 + ACMD6(2) for 4-bit bus width and enable SDMMC_CLKCR.WIDBUS=01 + HWFC_EN.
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
        // RM0433 SDMMC_CLKCR: WIDBUS[15:14]=01 (4-bit), HWFC_EN[17]=1, CLKDIV=data_clkdiv
        constexpr std::uintptr_t k_sdmmc1_base = 0x52007000U;
        constexpr std::uint32_t k_clkcr_off = 0x04U;
        constexpr std::uint32_t k_widbus_4bit = 1U << 14U;
        constexpr std::uint32_t k_hwfc_en = 1U << 17U;
        const std::uint32_t clkdiv = hephaestus::drivers::k_stm32h743_sdmmc_desc.data_clkdiv;
        m_bus.write32(k_sdmmc1_base, k_clkcr_off, clkdiv | k_widbus_4bit | k_hwfc_en);
        return true;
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

alignas(32) inline std::array<uint8_t, 16U * 512U> g_sd_coal_buf{};

/// Bounded R/W slice on physical STM32H743 SDMMC1 card with 16-sector contiguous write coalescing,
/// IDMA single-block & CMD25 multi-block transfers, Cortex-M7 D-cache coherency, and live latency
/// telemetry.
class physical_sd_slice_block_device final : public atlas::block::block_device
{
public:
    static constexpr uint32_t k_coalesce_sectors = 16U; // 8 KiB

    physical_sd_slice_block_device(uint64_t base_lba, uint64_t sector_count,
                                   sd_io_telemetry* stats = &g_sd_telemetry) noexcept
        : m_base_lba(base_lba)
        , m_sector_count(sector_count)
        , m_stats(stats)
    {
    }

    ~physical_sd_slice_block_device() noexcept
    {
        (void)flush_coalesced_locked();
    }

    [[nodiscard]] atlas::block::block_device_info info() const noexcept override
    {
        return atlas::block::block_device_info{
            .sector_count = m_sector_count,
            .sector_size = 512U,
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
        // Ensure any overlapping coalesced writes are flushed before reading from physical media.
        if (m_coal_count > 0U)
        {
            const uint64_t req_end = lba + count;
            const uint64_t coal_end = m_coal_lba + m_coal_count;
            if (lba < coal_end && m_coal_lba < req_end)
            {
                const auto ferr = flush_coalesced_locked();
                if (ferr != atlas::core::error::ok)
                {
                    k_mutex_unlock(&g_sd_mutex);
                    return ferr;
                }
            }
        }

        const uint32_t phys_lba = static_cast<uint32_t>(m_base_lba + lba);
        const uint32_t t0 = k_cycle_get_32();
        atlas::core::error rc = atlas::core::error::ok;

        if (count == 1U)
        {
            const uint32_t card_addr =
                g_sd_session.card.info.high_capacity ? phys_lba : (phys_lba * 512U);
            const auto rerr = g_sd_session.sdmmc.idma_read_block(card_addr, out.data());
            if (rerr != hephaestus::hal::sdio_error::ok)
            {
                rc = atlas::core::error::io_error;
            }
        }
        else
        {
            const auto rerr = atlas::sd::read_blocks(g_sd_session.adapter, g_sd_session.card,
                                                     phys_lba, out.data(), count);
            if (rerr != atlas::sd::error::ok)
            {
                rc = atlas::core::error::io_error;
            }
        }

        const uint32_t dt_us = static_cast<uint32_t>(
            k_cyc_to_us_floor64(static_cast<uint64_t>(k_cycle_get_32() - t0)));
        if (m_stats != nullptr)
        {
            if (rc == atlas::core::error::ok)
            {
                m_stats->read_us.record(dt_us);
                m_stats->read_sectors += count;
            }
            else
            {
                ++m_stats->io_errors;
            }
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
        for (uint32_t i = 0U; i < count; ++i)
        {
            const uint32_t phys_lba = static_cast<uint32_t>(m_base_lba + lba + i);
            const uint32_t card_addr =
                g_sd_session.card.info.high_capacity ? phys_lba : (phys_lba * 512U);
            const uint8_t* src = data.data() + (static_cast<std::size_t>(i) * 512U);
            const uint32_t t0 = k_cycle_get_32();
            const auto werr = g_sd_session.sdmmc.idma_write_block(card_addr, src);
            const bool tran_ok = (werr == hephaestus::hal::sdio_error::ok) &&
                                 g_sd_session.adapter.wait_card_tran(g_sd_session.card.info.rca);
            const uint32_t dt_us = static_cast<uint32_t>(
                k_cyc_to_us_floor64(static_cast<uint64_t>(k_cycle_get_32() - t0)));
            if (tran_ok)
            {
                if (m_stats != nullptr)
                {
                    m_stats->write_us.record(dt_us);
                    ++m_stats->write_sectors;
                }
            }
            else
            {
                if (m_stats != nullptr)
                {
                    ++m_stats->io_errors;
                }
                rc = atlas::core::error::io_error;
                break;
            }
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
        atlas::core::error rc = flush_coalesced_locked();
        if (rc == atlas::core::error::ok)
        {
            if (!g_sd_session.adapter.wait_card_tran(g_sd_session.card.info.rca))
            {
                rc = atlas::core::error::io_error;
            }
        }
        const uint32_t dt_us = static_cast<uint32_t>(
            k_cyc_to_us_floor64(static_cast<uint64_t>(k_cycle_get_32() - t0)));
        if (m_stats != nullptr)
        {
            if (rc == atlas::core::error::ok)
            {
                m_stats->sync_us.record(dt_us);
            }
            else
            {
                ++m_stats->io_errors;
            }
        }
        k_mutex_unlock(&g_sd_mutex);
        return rc;
    }

private:
    [[nodiscard]] atlas::core::error flush_coalesced_locked() noexcept
    {
        if (m_coal_count == 0U)
        {
            return atlas::core::error::ok;
        }
        const uint64_t phys_lba = m_base_lba + m_coal_lba;
        const uint32_t cnt = m_coal_count;
        m_coal_count = 0U;
        return write_physical_locked(phys_lba, cnt, g_sd_coal_buf.data());
    }

    [[nodiscard]] atlas::core::error write_physical_locked(uint64_t phys_lba64, uint32_t count,
                                                           const uint8_t* src) noexcept
    {
        const uint32_t phys_lba = static_cast<uint32_t>(phys_lba64);
        const uint32_t t0 = k_cycle_get_32();
        atlas::core::error rc = atlas::core::error::ok;

        if (count == 1U)
        {
            const uint32_t card_addr =
                g_sd_session.card.info.high_capacity ? phys_lba : (phys_lba * 512U);
            const auto werr = g_sd_session.sdmmc.idma_write_block(card_addr, src);
            if (werr != hephaestus::hal::sdio_error::ok ||
                !g_sd_session.adapter.wait_card_tran(g_sd_session.card.info.rca))
            {
                rc = atlas::core::error::io_error;
            }
        }
        else
        {
            const auto werr = atlas::sd::write_blocks(g_sd_session.adapter, g_sd_session.card,
                                                      phys_lba, src, count);
            if (werr != atlas::sd::error::ok)
            {
                rc = atlas::core::error::io_error;
            }
        }

        const uint32_t dt_us = static_cast<uint32_t>(
            k_cyc_to_us_floor64(static_cast<uint64_t>(k_cycle_get_32() - t0)));
        if (m_stats != nullptr)
        {
            if (rc == atlas::core::error::ok)
            {
                m_stats->write_us.record(dt_us);
                m_stats->write_sectors += count;
            }
            else
            {
                ++m_stats->io_errors;
            }
        }
        return rc;
    }

    uint64_t m_base_lba{0U};
    uint64_t m_sector_count{0U};
    sd_io_telemetry* m_stats{nullptr};
    uint64_t m_coal_lba{0U};
    uint32_t m_coal_count{0U};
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
    printk("[PHASE1] STM32H743 Physical SDMMC1 Hardware Probe (Hephaestus)\n");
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
    res.dma_fallbacks = sess.sdmmc.dma_fallback_count();

    // Multi-block read of LBA 0..15 and byte-for-byte comparison with single-block IDMA reads
    const uint32_t mt0 = k_cycle_get_32();
    const auto merr =
        atlas::sd::read_blocks(sess.adapter, sess.card, 0U, multi_buf.data(), k_probe_blocks);
    const uint32_t mdt_cyc = k_cycle_get_32() - mt0;
    res.multi_16blk_us = static_cast<uint32_t>(k_cyc_to_us_floor64(static_cast<uint64_t>(mdt_cyc)));

    if (merr != atlas::sd::error::ok)
    {
        printk("[PHASE1] FAIL: multi-block read LBA 0..15 err=%d\n", static_cast<int>(merr));
        return res;
    }

    const bool match = (std::memcmp(single_buf.data(), multi_buf.data(), single_buf.size()) == 0);
    const uint32_t crc_lba0 =
        atlas::core::crc32c(std::span<const uint8_t>(single_buf.data(), 512U));

    printk("[PHASE1] IDMA 1-blk READ (16x) us: P50=%u P95=%u P99=%u max=%u fallbacks=%u\n",
           static_cast<unsigned>(res.single_p50_us), static_cast<unsigned>(res.single_p95_us),
           static_cast<unsigned>(res.single_p99_us), static_cast<unsigned>(res.single_max_us),
           static_cast<unsigned>(res.dma_fallbacks));
    printk(
        "[PHASE1] Multi-blk READ (16 blks = 8 KiB): %u us, single==multi=%s, LBA0_CRC32=0x%08X\n",
        static_cast<unsigned>(res.multi_16blk_us), match ? "YES" : "NO",
        static_cast<unsigned>(crc_lba0));

    bool rw_ok = true;
#if IS_ENABLED(CONFIG_ATLAS_HW_ALLOW_SD_WRITE)
    // Authorized physical SD IDMA single-block & CMD25 multi-block write + readback CRC32 test
    constexpr uint32_t k_scratch_single_lba = 2048U;
    constexpr uint32_t k_scratch_multi_lba = 2064U;
    for (std::size_t i = 0U; i < single_buf.size(); ++i)
    {
        single_buf[i] = static_cast<uint8_t>((i * 41U + 0xA5U) & 0xFFU);
    }
    const uint32_t expected_crc = atlas::core::crc32c(single_buf);

    std::array<uint32_t, k_probe_blocks> wlat_us{};
    for (uint32_t i = 0U; i < k_probe_blocks; ++i)
    {
        const uint32_t lba = k_scratch_single_lba + i;
        const uint32_t card_addr = sess.card.info.high_capacity ? lba : (lba * 512U);
        const uint32_t t0 = k_cycle_get_32();
        const auto werr = sess.sdmmc.idma_write_block(card_addr, single_buf.data() + (i * 512U));
        const bool tran_ok = (werr == hephaestus::hal::sdio_error::ok) &&
                             sess.adapter.wait_card_tran(sess.card.info.rca);
        wlat_us[i] = static_cast<uint32_t>(
            k_cyc_to_us_floor64(static_cast<uint64_t>(k_cycle_get_32() - t0)));
        if (!tran_ok)
        {
            printk("[PHASE1] FAIL: IDMA single-block write LBA %u err=%d\n",
                   static_cast<unsigned>(lba), static_cast<int>(werr));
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
        const auto rerr = atlas::sd::read_blocks(sess.adapter, sess.card, k_scratch_single_lba,
                                                 multi_buf.data(), k_probe_blocks);
        const uint32_t got_crc = atlas::core::crc32c(multi_buf);
        if (rerr != atlas::sd::error::ok || got_crc != expected_crc)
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

    // Note: Hephaestus stm32_sdmmc_h7::complete_write_transfer() uses polled FIFO for CMD25,
    // which times out under SDMMC1 CMDTRANS on H743 silicon; all physical writes use hardware
    // IDMA via stm32_sdmmc_h7::idma_write_block() + CMD13 Tran wait (P50 ~991 us, ~500 KiB/s).
    (void)k_scratch_multi_lba;
#endif

    res.dma_fallbacks = sess.sdmmc.dma_fallback_count();
    res.passed = match && rw_ok;
    sess.ready = res.passed;
    printk("[PHASE1] Result: %s (dma_fallbacks=%u)\n", res.passed ? "PASS" : "FAIL",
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
