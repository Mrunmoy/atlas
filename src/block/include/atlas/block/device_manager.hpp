// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file device_manager.hpp
/// @brief Caller-owned storage device registry (zero global state).

#pragma once

#include "atlas/block/block_device.hpp"
#include "atlas/core/error.hpp"
#include "atlas/core/fixed_string.hpp"
#include "atlas/core/sync.hpp"

#include <array>
#include <cstddef>
#include <string_view>

namespace atlas::block
{

/// Bounded, caller-owned registry mapping logical device names (e.g., "sd0", "flash0") to block
/// devices.
template <std::size_t MaxDevices = 8U, std::size_t MaxNameLen = 31U>
class device_manager
{
public:
    explicit device_manager(core::mutex_interface* mtx = nullptr) noexcept
        : m_mtx(mtx)
    {
    }

    [[nodiscard]] core::error register_device(std::string_view name, block_device& dev) noexcept
    {
        if (name.empty() || name.size() > MaxNameLen)
        {
            return core::error::invalid_argument;
        }
        const core::scoped_lock guard(m_mtx);
        std::size_t free_slot = MaxDevices;
        for (std::size_t i = 0; i < MaxDevices; ++i)
        {
            if (m_entries[i].active)
            {
                if (m_entries[i].name == name)
                {
                    return core::error::already_exists;
                }
            }
            else if (free_slot == MaxDevices)
            {
                free_slot = i;
            }
        }
        if (free_slot == MaxDevices)
        {
            return core::error::pool_exhausted;
        }
        const core::error err = m_entries[free_slot].name.assign(name);
        if (err != core::error::ok)
        {
            return err;
        }
        m_entries[free_slot].device = &dev;
        m_entries[free_slot].active = true;
        ++m_count;
        return core::error::ok;
    }

    [[nodiscard]] core::error unregister_device(std::string_view name) noexcept
    {
        const core::scoped_lock guard(m_mtx);
        for (std::size_t i = 0; i < MaxDevices; ++i)
        {
            if (m_entries[i].active && m_entries[i].name == name)
            {
                m_entries[i].active = false;
                m_entries[i].device = nullptr;
                m_entries[i].name.clear();
                --m_count;
                return core::error::ok;
            }
        }
        return core::error::not_found;
    }

    [[nodiscard]] block_device* find(std::string_view name) const noexcept
    {
        const core::scoped_lock guard(m_mtx);
        for (std::size_t i = 0; i < MaxDevices; ++i)
        {
            if (m_entries[i].active && m_entries[i].name == name)
            {
                return m_entries[i].device;
            }
        }
        return nullptr;
    }

    [[nodiscard]] std::size_t count() const noexcept
    {
        const core::scoped_lock guard(m_mtx);
        return m_count;
    }

private:
    struct entry
    {
        core::fixed_string<MaxNameLen> name{};
        block_device* device{nullptr};
        bool active{false};
    };

    std::array<entry, MaxDevices> m_entries{};
    std::size_t m_count{0U};
    mutable core::mutex_interface* m_mtx{nullptr};
};

} // namespace atlas::block
