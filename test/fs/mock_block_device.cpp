// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "mock_block_device.hpp"

#include <cstring>

// ── mocks ────────────────────────────────────────────────────
namespace elysium
{
namespace test
{
mock_block_device_state g_mock_disk;

void init_mock_disk(std::uint32_t sectors)
{
    g_mock_disk.storage.assign(sectors * ::elysium::fs::k_sector_size, 0);
    g_mock_disk.sector_count = sectors;
    g_mock_disk.read_error_at = -1;
    g_mock_disk.write_error_at = -1;
    g_mock_disk.fail_all_writes = false;
    g_mock_disk.read_count = 0;
    g_mock_disk.write_count = 0;
}

std::int32_t mock_read(std::uint32_t sector, std::uint8_t* buf, std::uint32_t count)
{
    ++g_mock_disk.read_count;
    if (buf == nullptr && count > 0)
    {
        return -1;
    }

    for (std::uint32_t i = 0; i < count; ++i)
    {
        if (static_cast<std::int32_t>(sector + i) == g_mock_disk.read_error_at)
        {
            return -1;
        }
        if (sector + i >= g_mock_disk.sector_count)
        {
            return -1;
        }
        std::memcpy(buf + i * ::elysium::fs::k_sector_size,
                    g_mock_disk.storage.data() + (sector + i) * ::elysium::fs::k_sector_size,
                    ::elysium::fs::k_sector_size);
    }
    return 0;
}

std::int32_t mock_write(std::uint32_t sector, const std::uint8_t* buf, std::uint32_t count)
{
    ++g_mock_disk.write_count;
    if (g_mock_disk.fail_all_writes)
    {
        return -1;
    }
    if (buf == nullptr && count > 0)
    {
        return -1;
    }

    for (std::uint32_t i = 0; i < count; ++i)
    {
        if (static_cast<std::int32_t>(sector + i) == g_mock_disk.write_error_at)
        {
            return -1;
        }
        if (sector + i >= g_mock_disk.sector_count)
        {
            return -1;
        }
        std::memcpy(g_mock_disk.storage.data() + (sector + i) * ::elysium::fs::k_sector_size,
                    buf + i * ::elysium::fs::k_sector_size, ::elysium::fs::k_sector_size);
    }
    return 0;
}

std::uint32_t mock_sector_count()
{
    return g_mock_disk.sector_count;
}

::elysium::fs::block_device g_mock_block_dev = {mock_read, mock_write, mock_sector_count, nullptr};

} // namespace test
} // namespace elysium
