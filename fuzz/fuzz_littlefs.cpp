// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/littlefs/littlefs_volume.hpp"
#include "atlas/sim/ram_block_device.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    if (size < 2048U || size > 65536U)
    {
        return 0;
    }
    const size_t sectors = (size + 511U) / 512U;
    std::vector<uint8_t> disk(sectors * 512U, 0U);
    std::memcpy(disk.data(), data, size);
    atlas::sim::span_ram_block_device dev(disk);

    atlas::littlefs::littlefs_volume vol(dev);
    if (vol.mount(true) == atlas::core::error::ok)
    {
        (void)vol.statvfs();
        auto dh = vol.opendir("/");
        if (dh.has_value())
        {
            atlas::fs::dir_entry ent{};
            for (int i = 0; i < 32; ++i)
            {
                auto r = vol.readdir(dh.value(), ent);
                if (!r.has_value() || !r.value())
                {
                    break;
                }
            }
            (void)vol.closedir(dh.value());
        }
        (void)vol.unmount();
    }
    return 0;
}
