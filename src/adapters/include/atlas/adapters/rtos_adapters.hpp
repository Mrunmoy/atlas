// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file rtos_adapters.hpp
/// @brief Optional zero-allocation RTOS adapters for Bare-Metal, FreeRTOS, ThreadX, Zephyr, and Elysium.

#pragma once

#include "atlas/block/block_device.hpp"
#include "atlas/core/sync.hpp"
#include "atlas/core/time.hpp"

#include <cstdint>

#if defined(ATLAS_ADAPTER_FREERTOS)
#include <FreeRTOS.h>
#include <semphr.h>
#include <task.h>
#endif

#if defined(ATLAS_ADAPTER_THREADX)
#include <tx_api.h>
#endif

#if defined(ATLAS_ADAPTER_ZEPHYR)
#include <zephyr/kernel.h>
#include <zephyr/storage/disk_access.h>
#endif

namespace atlas::adapters
{

/// Cooperative event-driven bare-metal pump (executes up to `max_steps` queued requests per poll).
template <typename SchedulerType>
inline std::size_t bare_metal_poll(SchedulerType& sched, std::size_t max_steps = 4U) noexcept
{
    std::size_t done = 0U;
    while (done < max_steps && sched.step_one())
    {
        ++done;
    }
    return done;
}

#if defined(ATLAS_ADAPTER_FREERTOS)
/// Static-storage FreeRTOS mutex adapter (zero dynamic allocation).
class freertos_mutex final : public core::mutex_interface
{
public:
    freertos_mutex() noexcept
        : m_handle(xSemaphoreCreateMutexStatic(&m_storage))
    {
    }

    void lock() noexcept override
    {
        if (m_handle != nullptr)
        {
            (void)xSemaphoreTake(m_handle, portMAX_DELAY);
        }
    }

    [[nodiscard]] bool try_lock() noexcept override
    {
        return m_handle != nullptr && xSemaphoreTake(m_handle, 0U) == pdTRUE;
    }

    [[nodiscard]] bool try_lock_for_us(uint64_t timeout_us) noexcept override
    {
        if (m_handle == nullptr)
        {
            return false;
        }
        const TickType_t ticks = pdMS_TO_TICKS(timeout_us / 1000ULL);
        return xSemaphoreTake(m_handle, ticks) == pdTRUE;
    }

    void unlock() noexcept override
    {
        if (m_handle != nullptr)
        {
            (void)xSemaphoreGive(m_handle);
        }
    }

    void yield() noexcept override
    {
        vTaskDelay(1);
    }

private:
    StaticSemaphore_t m_storage{};
    SemaphoreHandle_t m_handle{nullptr};
};

/// Static-storage, allocation-free, notification-driven multi-waiter broadcast condition variable
/// for FreeRTOS (supports up to `MaxWaiters` simultaneous blocked tasks of arbitrary priorities).
///
/// Protocol:
/// - `wait(locked_mtx)` MUST be called while holding `locked_mtx`.
/// - The calling task registers its `TaskHandle_t` in the bounded waiter table while holding
///   `locked_mtx`, clears any stale notification count, releases `locked_mtx`, and blocks
///   purely event-driven via `ulTaskNotifyTake(pdTRUE, portMAX_DELAY)` (zero polling, zero
///   lost wakeups because FreeRTOS task notifications latch in the target TCB).
/// - `notify_all()` MUST be called while holding the same `locked_mtx`; it wakes EVERY
///   registered waiter via `xTaskNotifyGive()` and clears the waiter table.
template <std::size_t MaxWaiters = 8U>
class freertos_condvar_t final : public core::condvar_interface
{
public:
    freertos_condvar_t() noexcept = default;

    void wait(core::mutex_interface& locked_mtx) noexcept override
    {
        TaskHandle_t self = xTaskGetCurrentTaskHandle();
        std::size_t slot = MaxWaiters;
        for (std::size_t i = 0U; i < MaxWaiters; ++i)
        {
            if (m_waiters[i] == nullptr)
            {
                m_waiters[i] = self;
                slot = i;
                break;
            }
        }
        // Clear any stale pending notification before unlocking so we don't spin spuriously.
        (void)ulTaskNotifyTake(pdTRUE, 0);
        locked_mtx.unlock();
        if (slot < MaxWaiters)
        {
            // Purely event-driven sleep; xTaskNotifyGive() from notify_all() latches even if
            // notify_all() ran between unlock() and ulTaskNotifyTake() -> zero lost wakeups.
            (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        }
        else
        {
            // Waiter table full (> MaxWaiters concurrent waiters): bounded priority-safe fallback.
            vTaskDelay(1);
        }
        locked_mtx.lock();
        if (slot < MaxWaiters && m_waiters[slot] == self)
        {
            m_waiters[slot] = nullptr;
        }
    }

    void notify_all() noexcept override
    {
        for (std::size_t i = 0U; i < MaxWaiters; ++i)
        {
            TaskHandle_t waiter = m_waiters[i];
            if (waiter != nullptr)
            {
                m_waiters[i] = nullptr;
                xTaskNotifyGive(waiter);
            }
        }
    }

private:
    TaskHandle_t m_waiters[MaxWaiters]{};
};

using freertos_condvar = freertos_condvar_t<8U>;
#endif

#if defined(ATLAS_ADAPTER_THREADX)
/// Static-storage Azure RTOS ThreadX mutex adapter (zero dynamic allocation).
class threadx_mutex final : public core::mutex_interface
{
public:
    explicit threadx_mutex(char* name = const_cast<char*>("atlas_mtx")) noexcept
    {
        (void)tx_mutex_create(&m_mtx, name, TX_INHERIT);
    }

    ~threadx_mutex() noexcept
    {
        (void)tx_mutex_delete(&m_mtx);
    }

    void lock() noexcept override
    {
        (void)tx_mutex_get(&m_mtx, TX_WAIT_FOREVER);
    }

    [[nodiscard]] bool try_lock() noexcept override
    {
        return tx_mutex_get(&m_mtx, TX_NO_WAIT) == TX_SUCCESS;
    }

    void unlock() noexcept override
    {
        (void)tx_mutex_put(&m_mtx);
    }

    void yield() noexcept override
    {
        (void)tx_thread_sleep(1);
    }

private:
    TX_MUTEX m_mtx{};
};

/// Static-storage ThreadX quiescence waiter (zero dynamic allocation).
/// Semantics: single-token semaphore wake with 1-tick bounded sleep fallback so multiple
/// simultaneous waiters cannot stall indefinitely on a single-token wake. For strict
/// multi-waiter broadcast without 1-tick fallback, wrap `TX_EVENT_FLAGS_GROUP` or a
/// per-thread waiter table matching `freertos_condvar_t`.
class threadx_condvar final : public core::condvar_interface
{
public:
    explicit threadx_condvar(char* name = const_cast<char*>("atlas_cv")) noexcept
    {
        (void)tx_semaphore_create(&m_sem, name, 0U);
    }

    ~threadx_condvar() noexcept
    {
        (void)tx_semaphore_delete(&m_sem);
    }

    void wait(core::mutex_interface& locked_mtx) noexcept override
    {
        locked_mtx.unlock();
        (void)tx_semaphore_get(&m_sem, 1U);
        locked_mtx.lock();
    }

    void notify_all() noexcept override
    {
        (void)tx_semaphore_ceiling_put(&m_sem, 1U);
    }

private:
    TX_SEMAPHORE m_sem{};
};
#endif

#if defined(ATLAS_ADAPTER_ZEPHYR)
/// Zephyr RTOS mutex adapter.
class zephyr_mutex final : public core::mutex_interface
{
public:
    zephyr_mutex() noexcept
    {
        k_mutex_init(&m_mtx);
    }

    void lock() noexcept override
    {
        (void)k_mutex_lock(&m_mtx, K_FOREVER);
    }

    [[nodiscard]] bool try_lock() noexcept override
    {
        return k_mutex_lock(&m_mtx, K_NO_WAIT) == 0;
    }

    [[nodiscard]] bool try_lock_for_us(uint64_t timeout_us) noexcept override
    {
        return k_mutex_lock(&m_mtx, K_USEC(timeout_us)) == 0;
    }

    void unlock() noexcept override
    {
        (void)k_mutex_unlock(&m_mtx);
    }

    void yield() noexcept override
    {
        k_sleep(K_MSEC(1));
    }

private:
    struct k_mutex m_mtx{};
};

/// Zephyr RTOS quiescence waiter adapter.
/// Semantics: single-token `k_sem` wake with 1 ms bounded sleep fallback (abstract
/// `mutex_interface` cannot pass `struct k_mutex*` directly to `k_condvar_wait`).
class zephyr_condvar final : public core::condvar_interface
{
public:
    zephyr_condvar() noexcept
    {
        k_sem_init(&m_sem, 0U, 1U);
    }

    void wait(core::mutex_interface& locked_mtx) noexcept override
    {
        locked_mtx.unlock();
        (void)k_sem_take(&m_sem, K_MSEC(1));
        locked_mtx.lock();
    }

    void notify_all() noexcept override
    {
        k_sem_give(&m_sem);
    }

private:
    struct k_sem m_sem{};
};

/// Zephyr Disk Access block_device bridge (integrates with Zephyr's existing Disk Access API).
class zephyr_disk_block_device final : public block::block_device
{
public:
    explicit zephyr_disk_block_device(const char* pdrv) noexcept
        : m_pdrv(pdrv)
    {
        (void)disk_access_init(m_pdrv);
        (void)disk_access_ioctl(m_pdrv, DISK_IOCTL_GET_SECTOR_COUNT, &m_sectors);
        (void)disk_access_ioctl(m_pdrv, DISK_IOCTL_GET_SECTOR_SIZE, &m_sec_size);
    }

    [[nodiscard]] block::block_device_info info() const noexcept override
    {
        return block::block_device_info{
            .sector_count = m_sectors,
            .sector_size = m_sec_size == 0U ? 512U : m_sec_size,
        };
    }

    [[nodiscard]] core::error read_sectors(uint64_t lba,
                                           uint32_t count,
                                           std::span<uint8_t> out) noexcept override
    {
        return (disk_access_read(m_pdrv, out.data(), static_cast<uint32_t>(lba), count) == 0)
                   ? core::error::ok
                   : core::error::io_error;
    }

    [[nodiscard]] core::error write_sectors(uint64_t lba,
                                            uint32_t count,
                                            std::span<const uint8_t> data) noexcept override
    {
        return (disk_access_write(m_pdrv, data.data(), static_cast<uint32_t>(lba), count) == 0)
                   ? core::error::ok
                   : core::error::io_error;
    }

    [[nodiscard]] core::error sync() noexcept override
    {
        return (disk_access_ioctl(m_pdrv, DISK_IOCTL_CTRL_SYNC, nullptr) == 0)
                   ? core::error::ok
                   : core::error::io_error;
    }

private:
    const char* m_pdrv;
    uint32_t m_sectors{0U};
    uint32_t m_sec_size{512U};
};
#endif

/// Generic C-callback block_device adapter (bridges legacy Elysium/FatFs/vendor drivers into Atlas).
struct c_block_vtable
{
    void* ctx{nullptr};
    int32_t (*read)(void* ctx, uint64_t lba, uint32_t count, uint8_t* out){nullptr};
    int32_t (*write)(void* ctx, uint64_t lba, uint32_t count, const uint8_t* data){nullptr};
    int32_t (*sync)(void* ctx){nullptr};
    uint64_t sector_count{0U};
    uint32_t sector_size{512U};
};

class c_callback_block_device final : public block::block_device
{
public:
    explicit c_callback_block_device(c_block_vtable vt) noexcept
        : m_vt(vt)
    {
    }

    [[nodiscard]] block::block_device_info info() const noexcept override
    {
        return block::block_device_info{
            .sector_count = m_vt.sector_count,
            .sector_size = m_vt.sector_size == 0U ? 512U : m_vt.sector_size,
        };
    }

    [[nodiscard]] core::error read_sectors(uint64_t lba,
                                           uint32_t count,
                                           std::span<uint8_t> out) noexcept override
    {
        if (m_vt.read == nullptr)
        {
            return core::error::unsupported;
        }
        return (m_vt.read(m_vt.ctx, lba, count, out.data()) == 0) ? core::error::ok
                                                                  : core::error::io_error;
    }

    [[nodiscard]] core::error write_sectors(uint64_t lba,
                                            uint32_t count,
                                            std::span<const uint8_t> data) noexcept override
    {
        if (m_vt.write == nullptr)
        {
            return core::error::unsupported;
        }
        return (m_vt.write(m_vt.ctx, lba, count, data.data()) == 0) ? core::error::ok
                                                                    : core::error::io_error;
    }

    [[nodiscard]] core::error sync() noexcept override
    {
        if (m_vt.sync == nullptr)
        {
            return core::error::ok;
        }
        return (m_vt.sync(m_vt.ctx) == 0) ? core::error::ok : core::error::io_error;
    }

private:
    c_block_vtable m_vt;
};

} // namespace atlas::adapters
