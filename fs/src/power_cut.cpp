// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/power_cut.hpp"

#include "hal/sdio.hpp"

#include <cstring>

// ── file-local ───────────────────────────────────────────────
namespace
{
std::uint32_t g_marker_block = 0;
bool g_bound = false;
bool g_armed = false;
std::uint32_t g_written = 0;
std::uint32_t g_bytes_before_reset = 0;
void (*g_reset_fn)() = nullptr;

std::uint32_t marker_crc(const ::elysium::fs::power_cut_marker& m)
{
    return m.magic ^ m.state ^ m.nbytes ^ m.pattern ^ m.bytes_before_reset ^ m.written;
}

void default_reset()
{
    while (true)
    {
    }
}
} // namespace

namespace elysium
{
namespace fs
{
// ── marker ───────────────────────────────────────────────────
void power_cut_bind(std::uint32_t marker_block)
{
    g_marker_block = marker_block;
    g_bound = true;
    g_armed = false;
    g_written = 0;
    g_bytes_before_reset = 0;
}

std::uint32_t power_cut_marker_block()
{
    return g_marker_block;
}

std::int32_t power_cut_write_marker(const power_cut_marker& marker)
{
    if (!g_bound)
    {
        return -1;
    }

    power_cut_marker out = marker;
    out.crc32 = marker_crc(out);
    std::uint8_t sector[512];
    std::memset(sector, 0, sizeof(sector));
    std::memcpy(sector, &out, sizeof(out));
    if (::elysium::hal::sdio_write_block(g_marker_block, sector) != ::elysium::hal::sdio_error::ok)
    {
        return -1;
    }
    return 0;
}

std::int32_t power_cut_read_marker(power_cut_marker& marker)
{
    if (!g_bound)
    {
        return -1;
    }

    std::uint8_t sector[512];
    if (::elysium::hal::sdio_read_block(g_marker_block, sector) != ::elysium::hal::sdio_error::ok)
    {
        return -1;
    }
    std::memcpy(&marker, sector, sizeof(marker));
    if (marker.magic != k_power_cut_magic || marker.crc32 != marker_crc(marker))
    {
        return -1;
    }
    return 0;
}

// ── arm ──────────────────────────────────────────────────────
std::int32_t power_cut_arm(std::uint32_t nbytes, std::uint8_t pattern,
                           std::uint32_t bytes_before_reset)
{
    power_cut_marker m{};
    m.magic = k_power_cut_magic;
    m.state = static_cast<std::uint32_t>(power_cut_state::armed);
    m.nbytes = nbytes;
    m.pattern = pattern;
    m.bytes_before_reset = bytes_before_reset;
    m.written = 0;
    const std::int32_t rc = power_cut_write_marker(m);
    if (rc == 0)
    {
        g_armed = true;
        g_written = 0;
        g_bytes_before_reset = bytes_before_reset;
    }
    return rc;
}

bool power_cut_is_armed()
{
    return g_armed;
}

void power_cut_note_written(std::uint32_t bytes)
{
    if (!g_armed)
    {
        return;
    }
    g_written += bytes;
}

bool power_cut_should_reset()
{
    return g_armed && g_bytes_before_reset != 0 && g_written >= g_bytes_before_reset;
}

void power_cut_set_reset_fn(void (*fn)())
{
    g_reset_fn = fn;
}

void power_cut_reset_if_needed()
{
    if (!power_cut_should_reset())
    {
        return;
    }

    power_cut_marker m{};
    if (power_cut_read_marker(m) == 0)
    {
        m.state = static_cast<std::uint32_t>(power_cut_state::in_flight);
        m.written = g_written;
        if (power_cut_write_marker(m) != 0)
        {
            // The in-flight marker was not stored. Reset still runs.
        }
    }
    g_armed = false;

    if (g_reset_fn != nullptr)
    {
        g_reset_fn();
        return;
    }
    default_reset();
}

// ── evaluate ─────────────────────────────────────────────────
bool power_cut_needs_evaluation()
{
    power_cut_marker m{};
    if (power_cut_read_marker(m) != 0)
    {
        return false;
    }
    return m.state == static_cast<std::uint32_t>(power_cut_state::in_flight);
}

std::int32_t power_cut_evaluate(bool volume_mounted, bool file_consistent, bool* pass)
{
    if (pass == nullptr)
    {
        return -1;
    }

    power_cut_marker m{};
    if (power_cut_read_marker(m) != 0)
    {
        *pass = false;
        return -1;
    }

    *pass = volume_mounted && file_consistent;
    m.state = static_cast<std::uint32_t>(power_cut_state::evaluated);
    if (power_cut_write_marker(m) != 0)
    {
        *pass = false;
        return -1;
    }
    return 0;
}

bool power_cut_file_is_consistent(const std::uint8_t* buf, std::uint32_t len, std::uint8_t pattern)
{
    if (len == 0)
    {
        return true;
    }
    if (buf == nullptr)
    {
        return false;
    }
    for (std::uint32_t i = 0; i < len; ++i)
    {
        if (buf[i] != pattern)
        {
            return false;
        }
    }
    return true;
}

} // namespace fs
} // namespace elysium
