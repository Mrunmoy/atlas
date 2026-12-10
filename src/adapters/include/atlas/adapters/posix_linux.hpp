// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file posix_linux.hpp
/// @brief Optional Linux/POSIX execution adapter (mutex, monotonic/wall clocks, optional worker
/// thread).

#pragma once

#if defined(__unix__) || defined(__APPLE__)

#include "atlas/core/sync.hpp"
#include "atlas/core/time.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <time.h>

namespace atlas::adapters
{

/// POSIX/C++20 std::timed_mutex implementing atlas::core::mutex_interface.
class posix_mutex final : public core::mutex_interface
{
public:
    void lock() noexcept override
    {
        m_mtx.lock();
    }

    [[nodiscard]] bool try_lock() noexcept override
    {
        return m_mtx.try_lock();
    }

    [[nodiscard]] bool try_lock_for_us(uint64_t timeout_us) noexcept override
    {
        return m_mtx.try_lock_for(std::chrono::microseconds(timeout_us));
    }

    void unlock() noexcept override
    {
        m_mtx.unlock();
    }

    void yield() noexcept override
    {
        std::this_thread::yield();
    }

private:
    std::timed_mutex m_mtx;
};

/// POSIX/C++20 std::condition_variable_any implementing atlas::core::condvar_interface.
class posix_condvar final : public core::condvar_interface
{
public:
    void wait(core::mutex_interface& locked_mtx) noexcept override
    {
        m_cv.wait(locked_mtx);
    }

    void notify_all() noexcept override
    {
        m_cv.notify_all();
    }

private:
    std::condition_variable_any m_cv;
};

/// POSIX CLOCK_MONOTONIC microsecond clock.
class posix_monotonic_clock final : public core::monotonic_clock
{
public:
    [[nodiscard]] uint64_t now_us() const noexcept override
    {
        struct timespec ts
        {
        };
        if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        {
            return 0U;
        }
        return static_cast<uint64_t>(ts.tv_sec) * 1000000ULL +
               static_cast<uint64_t>(ts.tv_nsec) / 1000ULL;
    }
};

/// POSIX CLOCK_REALTIME UTC epoch clock.
class posix_wall_clock final : public core::wall_clock
{
public:
    [[nodiscard]] uint64_t unix_time_s() const noexcept override
    {
        struct timespec ts
        {
        };
        if (::clock_gettime(CLOCK_REALTIME, &ts) != 0)
        {
            return 0U;
        }
        return static_cast<uint64_t>(ts.tv_sec);
    }
};

/// Optional background worker thread pumping any atlas::scheduler::request_scheduler.
template <typename SchedulerType>
class posix_scheduler_worker
{
public:
    explicit posix_scheduler_worker(SchedulerType& sched, uint32_t idle_sleep_us = 200U) noexcept
        : m_sched(sched)
        , m_idle_sleep_us(idle_sleep_us)
    {
    }

    posix_scheduler_worker(const posix_scheduler_worker&) = delete;
    posix_scheduler_worker& operator=(const posix_scheduler_worker&) = delete;

    ~posix_scheduler_worker()
    {
        stop();
    }

    void start()
    {
        if (m_running.exchange(true))
        {
            return;
        }
        m_thread = std::thread(
            [this]()
            {
                while (m_running.load(std::memory_order_acquire))
                {
                    if (!m_sched.step_one())
                    {
                        std::this_thread::sleep_for(std::chrono::microseconds(m_idle_sleep_us));
                    }
                }
                // Drain remaining queued work cleanly on shutdown
                while (m_sched.step_one())
                {
                }
            });
    }

    void stop()
    {
        if (m_running.exchange(false) && m_thread.joinable())
        {
            m_thread.join();
        }
    }

private:
    SchedulerType& m_sched;
    uint32_t m_idle_sleep_us;
    std::atomic<bool> m_running{false};
    std::thread m_thread;
};

} // namespace atlas::adapters

#endif
