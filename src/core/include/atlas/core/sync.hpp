// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file sync.hpp
/// @brief OS-independent synchronisation primitives (bare-metal null mutex + RTOS/POSIX hook).

#pragma once

#include <cstdint>

namespace atlas::core
{

/// Abstract mutual-exclusion primitive injected by OS adapters (FreeRTOS, ThreadX, Zephyr, POSIX).
class mutex_interface
{
public:
    virtual ~mutex_interface() = default;

    virtual void lock() noexcept = 0;
    [[nodiscard]] virtual bool try_lock() noexcept = 0;
    [[nodiscard]] virtual bool try_lock_for_us(uint64_t timeout_us) noexcept
    {
        (void)timeout_us;
        return try_lock();
    }
    virtual void unlock() noexcept = 0;
};

/// No-op mutex for single-threaded bare-metal configurations.
class null_mutex final : public mutex_interface
{
public:
    void lock() noexcept override {}
    [[nodiscard]] bool try_lock() noexcept override
    {
        return true;
    }
    [[nodiscard]] bool try_lock_for_us(uint64_t /*timeout_us*/) noexcept override
    {
        return true;
    }
    void unlock() noexcept override {}
};

/// RAII scoped lock for any mutex_interface (null-safe for optional locking).
class scoped_lock final
{
public:
    explicit scoped_lock(mutex_interface* mtx) noexcept
        : m_mtx(mtx)
    {
        if (m_mtx != nullptr)
        {
            m_mtx->lock();
        }
    }

    scoped_lock(const scoped_lock&) = delete;
    scoped_lock& operator=(const scoped_lock&) = delete;

    ~scoped_lock() noexcept
    {
        if (m_mtx != nullptr)
        {
            m_mtx->unlock();
        }
    }

private:
    mutex_interface* m_mtx;
};

} // namespace atlas::core
