// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file test_freertos_posix.cpp
/// @brief Real FreeRTOS-Kernel V11.3.3 Linux POSIX-port multi-task integration test
///        exercising atlas::adapters::freertos_mutex + atlas::vfs::vfs_instance.

#define ATLAS_ADAPTER_FREERTOS 1

#include "atlas/adapters/rtos_adapters.hpp"
#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/sim/ram_block_device.hpp"
#include "atlas/vfs/vfs.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace
{

atlas::sim::static_ram_block_device<256U> g_ram;
atlas::littlefs::littlefs_volume g_lfs(g_ram);
atlas::adapters::freertos_mutex* g_vfs_mtx = nullptr;
atlas::adapters::freertos_mutex* g_vol_mtx = nullptr;
atlas::vfs::vfs_instance<2U, 8U, 4U>* g_vfs = nullptr;

std::atomic<int> g_tasks_done{0};
std::atomic<int> g_errors{0};

StaticTask_t g_idle_tcb{};
StackType_t g_idle_stack[configMINIMAL_STACK_SIZE];

StaticTask_t g_tcb_a{};
StackType_t g_stack_a[configMINIMAL_STACK_SIZE * 2];

StaticTask_t g_tcb_b{};
StackType_t g_stack_b[configMINIMAL_STACK_SIZE * 2];

void worker_task(void* arg)
{
    const int worker_id = static_cast<int>(reinterpret_cast<intptr_t>(arg));
    char path[32];
    std::snprintf(path, sizeof(path), "/rtos_task_%d.bin", worker_id);

    std::array<uint8_t, 256U> wbuf{};
    std::array<uint8_t, 256U> rbuf{};

    for (uint32_t iter = 0; iter < 40U; ++iter)
    {
        wbuf.fill(static_cast<uint8_t>((worker_id * 37U + iter) & 0xFFU));
        auto fw = g_vfs->open(path, atlas::fs::open_flags::write | atlas::fs::open_flags::create |
                                        atlas::fs::open_flags::truncate);
        if (!fw.has_value())
        {
            g_errors.fetch_add(1);
            break;
        }
        auto nw = g_vfs->write(fw.value(), wbuf);
        if (!nw.has_value() || nw.value() != wbuf.size() ||
            g_vfs->sync(fw.value()) != atlas::core::error::ok ||
            g_vfs->close(fw.value()) != atlas::core::error::ok)
        {
            g_errors.fetch_add(1);
            break;
        }

        auto fr = g_vfs->open(path, atlas::fs::open_flags::read);
        if (!fr.has_value())
        {
            g_errors.fetch_add(1);
            break;
        }
        auto nr = g_vfs->read(fr.value(), rbuf);
        (void)g_vfs->close(fr.value());
        if (!nr.has_value() || nr.value() != rbuf.size() ||
            std::memcmp(wbuf.data(), rbuf.data(), wbuf.size()) != 0)
        {
            g_errors.fetch_add(1);
            break;
        }
        vTaskDelay(1);
    }

    if (g_tasks_done.fetch_add(1) + 1 == 2)
    {
        const int errs = g_errors.load();
        if (errs == 0)
        {
            std::printf("[INTEGRATION] PASS: FreeRTOS V11.3.3 POSIX port (2 concurrent tasks x 40 verified VFS cycles using freertos_mutex)\n");
            std::fflush(stdout);
            std::_Exit(0);
        }
        std::fprintf(stderr, "FAIL: FreeRTOS POSIX integration encountered %d errors\n", errs);
        std::_Exit(1);
    }

    vTaskDelete(nullptr);
}

} // namespace

extern "C" void vApplicationGetIdleTaskMemory(StaticTask_t** ppxIdleTaskTCBBuffer,
                                              StackType_t** ppxIdleTaskStackBuffer,
                                              StackType_t* pulIdleTaskStackSize)
{
    *ppxIdleTaskTCBBuffer = &g_idle_tcb;
    *ppxIdleTaskStackBuffer = g_idle_stack;
    *pulIdleTaskStackSize = configMINIMAL_STACK_SIZE;
}

int main()
{
    if (g_lfs.format(atlas::partition::destructive_authorization::authorize()) !=
        atlas::core::error::ok)
    {
        std::fprintf(stderr, "FAIL: LittleFS format failed\n");
        return 1;
    }

    static atlas::adapters::freertos_mutex vfs_mtx;
    static atlas::adapters::freertos_mutex vol_mtx;
    static atlas::vfs::vfs_instance<2U, 8U, 4U> vfs(&vfs_mtx);
    g_vfs_mtx = &vfs_mtx;
    g_vol_mtx = &vol_mtx;
    g_vfs = &vfs;

    atlas::vfs::mount_options opts{};
    opts.volume_mutex = &vol_mtx;
    if (vfs.mount("/", g_lfs, opts) != atlas::core::error::ok)
    {
        std::fprintf(stderr, "FAIL: vfs.mount failed\n");
        return 1;
    }

    xTaskCreateStatic(worker_task, "atlas_a", configMINIMAL_STACK_SIZE * 2,
                      reinterpret_cast<void*>(static_cast<intptr_t>(1)), tskIDLE_PRIORITY + 2,
                      g_stack_a, &g_tcb_a);
    xTaskCreateStatic(worker_task, "atlas_b", configMINIMAL_STACK_SIZE * 2,
                      reinterpret_cast<void*>(static_cast<intptr_t>(2)), tskIDLE_PRIORITY + 2,
                      g_stack_b, &g_tcb_b);

    vTaskStartScheduler();
    return 1;
}
