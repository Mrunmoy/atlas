// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file time.hpp
/// @brief OS-independent monotonic and wall clock PAL interfaces.

#pragma once

#include <cstdint>

namespace atlas::core
{

/// Monotonic microsecond clock for latency instrumentation, timeouts, and scheduling.
class monotonic_clock
{
public:
    virtual ~monotonic_clock() = default;

    /// Return current monotonic timestamp in microseconds.
    [[nodiscard]] virtual uint64_t now_us() const noexcept = 0;
};

/// Wall-clock UTC epoch seconds for filesystem timestamps (FAT, HFS+, GPT GUID seeds).
class wall_clock
{
public:
    virtual ~wall_clock() = default;

    /// Return current UTC Unix timestamp (seconds since 1970-01-01T00:00:00Z), or 0 if unavailable.
    [[nodiscard]] virtual uint64_t unix_time_s() const noexcept = 0;
};

/// Deterministic null/stub monotonic clock returning a fixed or manually advanced timestamp.
class steady_stub_clock final : public monotonic_clock
{
public:
    explicit constexpr steady_stub_clock(uint64_t initial_us = 0U) noexcept
        : m_now_us(initial_us)
    {
    }

    [[nodiscard]] uint64_t now_us() const noexcept override
    {
        return m_now_us;
    }

    void advance_us(uint64_t delta_us) noexcept
    {
        m_now_us += delta_us;
    }

    void set_us(uint64_t now_us) noexcept
    {
        m_now_us = now_us;
    }

private:
    uint64_t m_now_us{0U};
};

/// Deterministic wall clock returning a configurable Unix epoch timestamp.
class fixed_wall_clock final : public wall_clock
{
public:
    explicit constexpr fixed_wall_clock(uint64_t unix_s = 1735689600U) noexcept
        : m_unix_s(unix_s)
    {
    }

    [[nodiscard]] uint64_t unix_time_s() const noexcept override
    {
        return m_unix_s;
    }

    void set_unix_time_s(uint64_t unix_s) noexcept
    {
        m_unix_s = unix_s;
    }

private:
    uint64_t m_unix_s;
};

} // namespace atlas::core
