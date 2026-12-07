// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file emmc_block_device.hpp
/// @brief Caller-owned atlas::block::block_device adapter over emmc_protocol.

#pragma once

#include "atlas/block/block_device.hpp"
#include "atlas/mmc/emmc_protocol.hpp"

namespace atlas::mmc
{

/// Zero-allocation atlas::block::block_device adapter backed by an emmc_protocol instance.
class emmc_block_device final : public block::block_device
{
public:
    /// Construct adapter referencing caller-owned `protocol`.
    /// When `default_reliable_write` is true, all `write_sectors` calls use CMD23 reliable write.
    explicit emmc_block_device(emmc_protocol& protocol,
                               bool default_reliable_write = false) noexcept
        : m_protocol(protocol)
        , m_default_reliable_write(default_reliable_write)
    {
    }

    emmc_block_device(const emmc_block_device&) = delete;
    emmc_block_device& operator=(const emmc_block_device&) = delete;
    emmc_block_device(emmc_block_device&&) = delete;
    emmc_block_device& operator=(emmc_block_device&&) = delete;
    ~emmc_block_device() = default;

    [[nodiscard]] block::block_device_info info() const noexcept override
    {
        block::block_device_info out{};
        if (!m_protocol.is_initialized())
        {
            return out;
        }
        const mmc_host_capabilities caps = m_protocol.host_capabilities();
        out.sector_count = m_protocol.active_sector_count();
        out.sector_size = kSectorSize;
        out.physical_sector_size = kSectorSize;
        out.dma_alignment_bytes = (caps.dma_alignment_bytes == 0U) ? 1U : caps.dma_alignment_bytes;
        out.max_transfer_sectors = m_protocol.effective_max_blocks();
        out.read_only = m_protocol.is_read_only();
        out.supports_trim = m_protocol.ext_csd().supports_trim();
        out.has_volatile_write_cache = m_protocol.is_cache_enabled();
        out.removable = false;
        out.supports_scatter_gather = false;
        out.supports_fua = m_protocol.ext_csd().supports_reliable_write();
        return out;
    }

    [[nodiscard]] bool is_present() const noexcept override
    {
        return m_protocol.is_present();
    }

    [[nodiscard]] core::error read_sectors(uint64_t lba,
                                           uint32_t count,
                                           std::span<uint8_t> out) noexcept override
    {
        return m_protocol.read_blocks(lba, count, out);
    }

    [[nodiscard]] core::error write_sectors(uint64_t lba,
                                            uint32_t count,
                                            std::span<const uint8_t> data) noexcept override
    {
        return m_protocol.write_blocks(lba, count, data, m_default_reliable_write);
    }

    /// Force-Unit-Access write using JEDEC eMMC Reliable Write (CMD23 bit 31 + CMD25).
    [[nodiscard]] core::error write_sectors_fua(uint64_t lba,
                                                uint32_t count,
                                                std::span<const uint8_t> data) noexcept
    {
        return m_protocol.write_blocks(lba, count, data, true);
    }

    [[nodiscard]] core::error sync() noexcept override
    {
        return m_protocol.flush_cache();
    }

    [[nodiscard]] core::error trim(uint64_t lba, uint32_t count) noexcept override
    {
        return m_protocol.erase(lba, count, erase_mode::trim);
    }

    [[nodiscard]] emmc_protocol& protocol() noexcept { return m_protocol; }
    [[nodiscard]] const emmc_protocol& protocol() const noexcept { return m_protocol; }

private:
    emmc_protocol& m_protocol;
    bool m_default_reliable_write{false};
};

} // namespace atlas::mmc
