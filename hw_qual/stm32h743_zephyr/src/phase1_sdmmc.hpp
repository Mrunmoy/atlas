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
    uint32_t dma_fallbacks{0U};
};

#if !defined(CONFIG_ARCH_POSIX)

namespace detail
{

inline atlas::sd::error map_sdio_error(hephaestus::hal::sdio_error e) noexcept
{
    switch (e)
    {
        case hephaestus::hal::sdio_error::ok:
            return atlas::sd::error::ok;
        case hephaestus::hal::sdio_error::timeout:
            return atlas::sd::error::timeout;
        case hephaestus::hal::sdio_error::crc_fail:
            return atlas::sd::error::crc_fail;
        case hephaestus::hal::sdio_error::no_card:
            return atlas::sd::error::no_card;
        case hephaestus::hal::sdio_error::unsupported:
            return atlas::sd::error::unsupported;
        case hephaestus::hal::sdio_error::write_error:
            return atlas::sd::error::write_error;
        case hephaestus::hal::sdio_error::read_error:
            return atlas::sd::error::read_error;
        default:
            return atlas::sd::error::bus_error;
    }
}

inline hephaestus::hal::sd_response_type map_resp_type(atlas::sd::response_type r) noexcept
{
    switch (r)
    {
        case atlas::sd::response_type::none:
            return hephaestus::hal::sd_response_type::none;
        case atlas::sd::response_type::short_r:
            return hephaestus::hal::sd_response_type::short_r;
        case atlas::sd::response_type::r3:
            return hephaestus::hal::sd_response_type::r3;
        case atlas::sd::response_type::long_r:
            return hephaestus::hal::sd_response_type::long_r;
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

private:
    hephaestus::drivers::stm32_sdmmc_h7& m_drv;
    hephaestus::core::mmio_bus& m_bus;
};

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
        const auto err = (count == 1U)
                             ? atlas::sd::read_block(m_host, m_state, static_cast<uint32_t>(lba),
                                                     out.data())
                             : atlas::sd::read_blocks(m_host, m_state, static_cast<uint32_t>(lba),
                                                      out.data(), count);
        return (err == atlas::sd::error::ok) ? atlas::core::error::ok : atlas::core::error::io_error;
    }

    [[nodiscard]] atlas::core::error write_sectors(uint64_t /*lba*/, uint32_t /*count*/,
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
           res.write_allowed ? "WRITE-ENABLED (CONFIG_ATLAS_HW_ALLOW_SD_WRITE=y)"
                             : "READ-ONLY SAFE (CONFIG_ATLAS_HW_ALLOW_SD_WRITE=n)");

    hephaestus::core::direct_mmio_bus mmio{};
    detail::arm_m7_barrier_ops barriers{};
    hephaestus::drivers::cortex_m7_dcache_ops dcache{mmio, barriers,
                                                     hephaestus::core::execution_domain::rtos_kernel};
    detail::zephyr_clock clk{};
    hephaestus::core::environment env{&mmio,   nullptr, nullptr,
                                      nullptr, &dcache, &clk,
                                      hephaestus::core::execution_domain::rtos_kernel};
    detail::fk743m2_sdmmc_hooks hooks{};
    hephaestus::drivers::stm32_sdmmc_h7 sdmmc{hephaestus::drivers::k_stm32h743_sdmmc_desc, env,
                                              &hooks};
    sdmmc.set_transfer_mode(hephaestus::hal::sdio_transfer_mode::dma);

    printk("[PHASE1] Cortex-M7 D-cache enabled=%u, maintenance_line=%u B\n",
           dcache.is_dcache_enabled() ? 1U : 0U,
           static_cast<unsigned>(dcache.maintenance_line_bytes()));

    const auto bringup_err = sdmmc.bringup();
    if (bringup_err != hephaestus::hal::sdio_error::ok)
    {
        printk("[PHASE1] FAIL: SDMMC1 bringup error=%d\n", static_cast<int>(bringup_err));
        return res;
    }

    detail::hephaestus_sd_host_adapter adapter{sdmmc, mmio};
    atlas::sd::card_state card{};
    const auto init_err = atlas::sd::initialize_card(adapter, card);
    if (init_err != atlas::sd::error::ok || !card.present)
    {
        printk("[PHASE1] Card not detected or init failed (err=%d, present=%u)\n",
               static_cast<int>(init_err), card.present ? 1U : 0U);
        return res;
    }

    res.card_present = true;
    res.rca = card.info.rca;
    res.block_count = card.info.block_count;
    const uint64_t cap_mib = (static_cast<uint64_t>(card.info.block_count) * 512ULL) / (1024ULL * 1024ULL);

    // Re-read CID (CMD10) and CSD (CMD9) while deselected? Card is already in Transfer state,
    // so report initialized RCA, capacity, and switch to 4-bit bus + high-speed clock.
    const bool wide_ok = adapter.switch_to_4bit_high_speed(card.info.rca);
    printk("[PHASE1] Card present=1 RCA=0x%04X type=%s blocks=%u (%llu MiB) bus_4bit=%u\n",
           static_cast<unsigned>(card.info.rca), card.info.high_capacity ? "SDHC/SDXC" : "SDSC",
           static_cast<unsigned>(card.info.block_count), static_cast<unsigned long long>(cap_mib),
           wide_ok ? 1U : 0U);

    // Single-block IDMA reads of LBA 0..15 with D-cache maintenance + per-block latency
    constexpr uint32_t k_probe_blocks = static_cast<uint32_t>(k_phase1_probe_blocks);
    auto& single_buf = g_axi_pool.p1.single_buf;
    auto& multi_buf = g_axi_pool.p1.multi_buf;
    std::array<uint32_t, k_probe_blocks> lat_us{};

    for (uint32_t lba = 0U; lba < k_probe_blocks; ++lba)
    {
        const uint32_t card_addr = card.info.high_capacity ? lba : (lba * 512U);
        const uint32_t t0 = k_cycle_get_32();
        const auto rerr = sdmmc.idma_read_block(card_addr, single_buf.data() + (lba * 512U));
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
    res.dma_fallbacks = sdmmc.dma_fallback_count();

    // Multi-block read of LBA 0..15 and byte-for-byte comparison with single-block IDMA reads
    const uint32_t mt0 = k_cycle_get_32();
    const auto merr = atlas::sd::read_blocks(adapter, card, 0U, multi_buf.data(), k_probe_blocks);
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

    printk("[PHASE1] IDMA 1-blk (16x) latency us: P50=%u P95=%u P99=%u max=%u fallbacks=%u\n",
           static_cast<unsigned>(res.single_p50_us), static_cast<unsigned>(res.single_p95_us),
           static_cast<unsigned>(res.single_p99_us), static_cast<unsigned>(res.single_max_us),
           static_cast<unsigned>(res.dma_fallbacks));
    printk("[PHASE1] Multi-blk (16 blks = 8 KiB): %u us, single==multi=%s, LBA0_CRC32=0x%08X\n",
           static_cast<unsigned>(res.multi_16blk_us), match ? "YES" : "NO",
           static_cast<unsigned>(crc_lba0));

    // Partition table inspection (strictly read-only)
    detail::readonly_sd_probe_device ro_dev{adapter, card};
    const auto mbr_res = atlas::partition::read_mbr(ro_dev);
    if (!mbr_res.has_value())
    {
        printk("[PHASE1] Partition inspection: LBA 0 has NO valid MBR/FAT signature (card appears BLANK/RAW)\n");
    }
    else
    {
        const auto& mbr = mbr_res.value();
        if (mbr.is_superfloppy_fat)
        {
            printk("[PHASE1] Partition inspection: Superfloppy FAT BPB detected on LBA 0 (EXISTING DATA)\n");
        }
        else
        {
            uint32_t active_parts = 0U;
            bool has_gpt = false;
            for (std::size_t i = 0U; i < mbr.entries.size(); ++i)
            {
                const auto& e = mbr.entries[i];
                if (e.active())
                {
                    ++active_parts;
                    printk("[PHASE1] MBR[%u]: type=0x%02X first_lba=%u sectors=%u%s\n",
                           static_cast<unsigned>(i), static_cast<unsigned>(e.type),
                           static_cast<unsigned>(e.first_lba),
                           static_cast<unsigned>(e.sector_count),
                           e.is_gpt_protective() ? " (GPT Protective)" : "");
                    if (e.is_gpt_protective())
                    {
                        has_gpt = true;
                    }
                }
            }
            if (active_parts == 0U)
            {
                printk("[PHASE1] Partition inspection: 0x55AA signature present, 0 active partitions (DISPOSABLE/EMPTY)\n");
            }
            if (has_gpt)
            {
                std::array<atlas::partition::gpt_partition_entry, 4U> gpt_entries{};
                bool used_backup = false;
                const auto gpt_res =
                    atlas::partition::read_gpt_partitions(ro_dev, gpt_entries, &used_backup);
                if (gpt_res.has_value())
                {
                    printk("[PHASE1] GPT: %u partition(s) found (backup=%u)\n",
                           static_cast<unsigned>(gpt_res.value()), used_backup ? 1U : 0U);
                }
            }
        }
    }

    res.passed = match;
    printk("[PHASE1] Result: %s\n", res.passed ? "PASS" : "FAIL");
    return res;
}

#else // CONFIG_ARCH_POSIX (native_sim)

inline phase1_result run_phase1_sdmmc_probe() noexcept
{
    phase1_result res{};
    res.ran = false;
    res.passed = true;
    printk("\n================================================================\n");
    printk("[PHASE1] Physical SDMMC1 MMIO probe skipped on native_sim (compiled for fk743m5_xih6)\n");
    return res;
}

#endif

} // namespace atlas::hw_qual
