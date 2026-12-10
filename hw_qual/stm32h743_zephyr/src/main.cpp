// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "phase1_sdmmc.hpp"
#include "phase2_all_fs.hpp"
#include "phase3_daq_soak.hpp"

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

int main()
{
    printk("\n################################################################\n");
    printk("# Atlas C++20 Embedded Storage -- STM32H743 Zephyr Qualification\n");
    printk("# Profile: STRICT (ATLAS_ALLOW_HEAP=0, -fno-exceptions -fno-rtti)\n");
    printk("# Shared AXI pool: %u KiB (Phase2=%u KiB, Phase3=%u KiB)\n",
           static_cast<unsigned>(sizeof(atlas::hw_qual::g_axi_pool) / 1024U),
           static_cast<unsigned>(sizeof(atlas::hw_qual::g_axi_pool.p2) / 1024U),
           static_cast<unsigned>(sizeof(atlas::hw_qual::g_axi_pool.p3) / 1024U));
    printk("################################################################\n");

    const auto p1 = atlas::hw_qual::run_phase1_sdmmc_probe();
    const auto p2 = atlas::hw_qual::run_phase2_all_filesystems();
    const auto p3 = atlas::hw_qual::run_phase3_daq_soak();
    const bool post_ok = atlas::hw_qual::run_post_soak_sd_fs_checks();

    const bool all_ok =
        (!p1.ran || p1.passed) && (p2.passed_count == p2.total_count) && p3.passed && post_ok;

    printk("\n################################################################\n");
    printk("# QUALIFICATION VERDICT: %s\n", all_ok ? "ALL PHASES PASSED" : "FAILED");
    printk("#   Phase 1 (SDMMC1 HW Probe):  %s\n",
           p1.ran ? (p1.passed ? "PASS" : (p1.card_present ? "FAIL" : "NO_CARD")) : "SKIPPED_SIM");
    printk("#   Phase 2 (7 Native FSes):    %u/%u PASS (%s)\n",
           static_cast<unsigned>(p2.passed_count), static_cast<unsigned>(p2.total_count),
           p2.physical_sd_backed ? "PHYSICAL_SD" : "AXI_RAM");
    printk("#   Phase 3 (DAQ + Stalls):     %s (%s)\n", p3.passed ? "PASS" : "FAIL",
           p3.physical_sd_backed ? "PHYSICAL_SD" : "AXI_RAM");
    printk("#   Post-Soak 7-FS Check:       %s\n", post_ok ? "PASS" : "FAIL");
    printk("################################################################\n");

    return all_ok ? 0 : 1;
}
