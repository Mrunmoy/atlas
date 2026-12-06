// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/partition/gpt.hpp"
#include "atlas/partition/mbr.hpp"
#include "atlas/sim/ram_block_device.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    if (size < 512U || size > 65536U)
    {
        return 0;
    }
    const size_t sectors = (size + 511U) / 512U;
    std::vector<uint8_t> disk(sectors * 512U, 0U);
    std::memcpy(disk.data(), data, size);
    atlas::sim::span_ram_block_device dev(disk);

    (void)atlas::partition::read_mbr(dev);
    (void)atlas::partition::find_first_fat_partition(dev);

    std::array<atlas::partition::gpt_partition_entry, 8> gpt_out{};
    bool used_backup = false;
    (void)atlas::partition::read_gpt_partitions(dev, gpt_out, &used_backup);
    return 0;
}
