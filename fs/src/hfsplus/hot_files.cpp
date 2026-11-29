// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/hfsplus/hot_files.hpp"

#include "fs/hfsplus/endian.hpp"

#include <cstring>

namespace elysium
{
namespace fs
{
namespace hfsplus
{
// ── keys ─────────────────────────────────────────────────────
void encode_hot_file_key(std::uint8_t fork_type, std::uint32_t temperature, std::uint32_t file_id,
                         std::uint8_t* out10)
{
    out10[0] = fork_type;
    out10[1] = 0;
    store_be32(out10 + 2, temperature);
    store_be32(out10 + 6, file_id);
}

int hot_file_key_compare(const std::uint8_t* a, std::uint16_t a_len, const std::uint8_t* b,
                         std::uint16_t b_len, void* /*ctx*/)
{
    if (a_len < k_hot_file_key_length || b_len < k_hot_file_key_length)
    {
        if (a_len < b_len)
        {
            return -1;
        }
        if (a_len > b_len)
        {
            return 1;
        }
        return std::memcmp(a, b, a_len);
    }
    // Order: temperature, file_id, fork_type (Apple hfc_comparekeys).
    const std::uint32_t at = load_be32(a + 2);
    const std::uint32_t bt = load_be32(b + 2);
    if (at < bt)
    {
        return -1;
    }
    if (at > bt)
    {
        return 1;
    }
    const std::uint32_t af = load_be32(a + 6);
    const std::uint32_t bf = load_be32(b + 6);
    if (af < bf)
    {
        return -1;
    }
    if (af > bf)
    {
        return 1;
    }
    if (a[0] < b[0])
    {
        return -1;
    }
    if (a[0] > b[0])
    {
        return 1;
    }
    return 0;
}

// ── info ─────────────────────────────────────────────────────
void encode_hot_files_info(const hot_files_info& info, std::uint8_t* out32)
{
    store_be32(out32 + 0, info.magic);
    store_be32(out32 + 4, info.version);
    store_be32(out32 + 8, info.duration);
    store_be32(out32 + 12, info.timebase);
    store_be32(out32 + 16, info.timeleft);
    store_be32(out32 + 20, info.threshold);
    store_be32(out32 + 24, info.max_file_count);
    store_be32(out32 + 28, info.reserved);
}

void decode_hot_files_info(const std::uint8_t* in32, hot_files_info& out)
{
    out.magic = load_be32(in32 + 0);
    out.version = load_be32(in32 + 4);
    out.duration = load_be32(in32 + 8);
    out.timebase = load_be32(in32 + 12);
    out.timeleft = load_be32(in32 + 16);
    out.threshold = load_be32(in32 + 20);
    out.max_file_count = load_be32(in32 + 24);
    out.reserved = load_be32(in32 + 28);
}

} // namespace hfsplus
} // namespace fs
} // namespace elysium
