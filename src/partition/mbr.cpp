// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/partition/mbr.hpp"

#include "atlas/core/byte_order.hpp"

#include <array>
#include <cstring>

namespace atlas::partition
{

namespace
{

constexpr uint32_t k_sector_size = 512U;
constexpr std::size_t k_mbr_table_offset = 446U;
constexpr std::size_t k_mbr_entry_size = 16U;

[[nodiscard]] bool looks_like_fat_bpb(std::span<const uint8_t> sec) noexcept
{
    if (sec.size() < k_sector_size)
    {
        return false;
    }
    if (sec[510] != 0x55U || sec[511] != 0xAAU)
    {
        return false;
    }
    const uint8_t jmp0 = sec[0];
    if (jmp0 != 0xEBU && jmp0 != 0xE9U)
    {
        return false;
    }
    const uint16_t bps = core::read_le16_unchecked(sec.data() + 11U);
    const uint8_t spc = sec[13];
    const uint16_t rsvd = core::read_le16_unchecked(sec.data() + 14U);
    const uint8_t nfats = sec[16];
    if (bps != 512U || spc == 0U || (spc & (spc - 1U)) != 0U || rsvd == 0U || nfats == 0U ||
        nfats > 2U)
    {
        return false;
    }
    const uint16_t tot16 = core::read_le16_unchecked(sec.data() + 19U);
    const uint32_t tot32 = core::read_le32_unchecked(sec.data() + 32U);
    return (tot16 != 0U) || (tot32 != 0U);
}

} // namespace

core::result<mbr_table> read_mbr(block::block_device& dev) noexcept
{
    const block::block_device_info bi = dev.info();
    if (bi.sector_size != k_sector_size || bi.sector_count == 0U)
    {
        return core::error::invalid_argument;
    }

    std::array<uint8_t, k_sector_size> sec{};
    const core::error err = dev.read_sectors(0U, 1U, sec);
    if (err != core::error::ok)
    {
        return err;
    }
    if (sec[510] != 0x55U || sec[511] != 0xAAU)
    {
        return core::error::corrupt_metadata;
    }

    mbr_table table{};
    if (looks_like_fat_bpb(sec))
    {
        table.is_superfloppy_fat = true;
        return table;
    }

    for (std::size_t i = 0; i < 4U; ++i)
    {
        const uint8_t* p = sec.data() + k_mbr_table_offset + (i * k_mbr_entry_size);
        table.entries[i].boot_indicator = p[0];
        table.entries[i].type = p[4];
        table.entries[i].first_lba = core::read_le32_unchecked(p + 8U);
        table.entries[i].sector_count = core::read_le32_unchecked(p + 12U);
    }
    return table;
}

core::result<partition_extent> find_first_fat_partition(block::block_device& dev) noexcept
{
    const block::block_device_info bi = dev.info();
    auto tbl = read_mbr(dev);
    if (!tbl.has_value())
    {
        return tbl.err();
    }
    if (tbl.value().is_superfloppy_fat)
    {
        return partition_extent{.first_lba = 0U, .sector_count = bi.sector_count};
    }

    for (const mbr_entry& entry : tbl.value().entries)
    {
        if (entry.active() && entry.is_fat_type())
        {
            const uint64_t end =
                static_cast<uint64_t>(entry.first_lba) + static_cast<uint64_t>(entry.sector_count);
            if (entry.first_lba == 0U || end > bi.sector_count)
            {
                return core::error::corrupt_metadata;
            }
            return partition_extent{
                .first_lba = entry.first_lba,
                .sector_count = entry.sector_count,
            };
        }
    }
    return core::error::not_found;
}

core::error write_protective_mbr(block::block_device& dev, destructive_authorization auth) noexcept
{
    if (!auth.confirmed)
    {
        return core::error::authorization_required;
    }
    const block::block_device_info bi = dev.info();
    if (bi.sector_size != k_sector_size || bi.sector_count < 2U)
    {
        return core::error::invalid_argument;
    }

    // UEFI-GPT §5.2.3: Protective MBR with single 0xEE partition covering LBA 1..min(last,
    // 0xFFFFFFFF)
    std::array<uint8_t, k_sector_size> mbr{};
    uint8_t* p = mbr.data() + k_mbr_table_offset;
    p[0] = 0x00U;
    p[1] = 0x00U;
    p[2] = 0x02U;
    p[3] = 0x00U;
    p[4] = 0xEEU;
    p[5] = 0xFFU;
    p[6] = 0xFFU;
    p[7] = 0xFFU;
    const uint64_t span = bi.sector_count - 1U;
    const uint32_t clamped = (span > 0xFFFFFFFFULL) ? 0xFFFFFFFFU : static_cast<uint32_t>(span);
    const core::error e1 = core::store_le32(mbr, k_mbr_table_offset + 8U, 1U);
    const core::error e2 = core::store_le32(mbr, k_mbr_table_offset + 12U, clamped);
    if (e1 != core::error::ok || e2 != core::error::ok)
    {
        return core::error::internal_error;
    }
    mbr[510] = 0x55U;
    mbr[511] = 0xAAU;

    const core::error werr = dev.write_sectors(0U, 1U, mbr);
    if (werr != core::error::ok)
    {
        return werr;
    }
    return dev.sync();
}

} // namespace atlas::partition
