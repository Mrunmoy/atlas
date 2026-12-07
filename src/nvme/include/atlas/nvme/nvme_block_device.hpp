// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file nvme_block_device.hpp
/// @brief Caller-owned atlas::block::block_device adapter over an NVMe namespace.

#pragma once

#include "atlas/block/block_device.hpp"
#include "atlas/core/error.hpp"
#include "atlas/nvme/nvme_controller.hpp"
#include "atlas/nvme/nvme_queue.hpp"
#include "atlas/nvme/nvme_transport.hpp"
#include "atlas/nvme/nvme_types.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace atlas::nvme
{

/// Caller-owned atlas::block::block_device adapter over an NVMe namespace.
/// Uses a caller-provided DMA-visible bounce buffer so arbitrary CPU spans can be
/// transferred with zero dynamic allocation while respecting MDTS, PRP capacity, and
/// NVMe 16-bit NLB limits.
class nvme_block_device final : public block::block_device
{
public:
    nvme_block_device(nvme_controller& controller,
                      nvme_queue_pair& io_queue,
                      const identify_namespace_data& ns_data,
                      dma_buffer bounce_buf) noexcept
        : m_controller(controller)
        , m_io_queue(io_queue)
        , m_ns(ns_data)
        , m_bounce_buf(bounce_buf)
    {
    }

    [[nodiscard]] block::block_device_info info() const noexcept override
    {
        const uint32_t sec_sz = (m_ns.lba_data_size >= 512U) ? m_ns.lba_data_size : 512U;
        return block::block_device_info{
            .sector_count = m_ns.nsze,
            .sector_size = sec_sz,
            .physical_sector_size = sec_sz,
            .dma_alignment_bytes = 4U,
            .max_transfer_sectors = compute_max_transfer_sectors(sec_sz),
            .read_only = false,
            .supports_trim = false,
            .has_volatile_write_cache = m_controller.controller_info().has_volatile_write_cache(),
            .removable = false,
            .supports_scatter_gather = false,
            .supports_fua = false,
        };
    }

    [[nodiscard]] bool is_present() const noexcept override
    {
        return m_controller.is_initialized() && !m_controller.is_fatal() &&
               m_io_queue.is_initialized() && m_ns.valid();
    }

    [[nodiscard]] core::error read_sectors(uint64_t lba,
                                           uint32_t count,
                                           std::span<uint8_t> out) noexcept override
    {
        if (!is_present())
        {
            return core::error::device_not_ready;
        }
        if (count == 0U)
        {
            return core::error::ok;
        }
        if (lba > m_ns.nsze || static_cast<uint64_t>(count) > (m_ns.nsze - lba))
        {
            return core::error::out_of_range;
        }

        const uint32_t sec_sz = m_ns.lba_data_size;
        const uint64_t total_bytes = static_cast<uint64_t>(count) * static_cast<uint64_t>(sec_sz);
        if (out.size() < total_bytes)
        {
            return core::error::invalid_argument;
        }

        const uint32_t max_chunk = compute_max_transfer_sectors(sec_sz);
        if (max_chunk == 0U || !m_bounce_buf.valid() || !m_bounce_buf.is_phys_aligned(4U))
        {
            return core::error::alignment_error;
        }

        uint32_t remaining = count;
        uint64_t cur_lba = lba;
        std::size_t out_offset = 0U;

        while (remaining > 0U)
        {
            const uint32_t chunk = (remaining < max_chunk) ? remaining : max_chunk;
            const std::size_t chunk_bytes =
                static_cast<std::size_t>(chunk) * static_cast<std::size_t>(sec_sz);
            const dma_buffer chunk_dma = m_bounce_buf.subbuffer(0U, chunk_bytes);

            const core::error err = m_controller.read_blocks(
                m_io_queue, m_ns.nsid, cur_lba, chunk, sec_sz, chunk_dma);
            if (err != core::error::ok)
            {
                return err;
            }

            std::memcpy(out.data() + out_offset, m_bounce_buf.virt, chunk_bytes);
            remaining -= chunk;
            cur_lba += static_cast<uint64_t>(chunk);
            out_offset += chunk_bytes;
        }

        return core::error::ok;
    }

    [[nodiscard]] core::error write_sectors(uint64_t lba,
                                            uint32_t count,
                                            std::span<const uint8_t> data) noexcept override
    {
        if (!is_present())
        {
            return core::error::device_not_ready;
        }
        if (count == 0U)
        {
            return core::error::ok;
        }
        if (lba > m_ns.nsze || static_cast<uint64_t>(count) > (m_ns.nsze - lba))
        {
            return core::error::out_of_range;
        }

        const uint32_t sec_sz = m_ns.lba_data_size;
        const uint64_t total_bytes = static_cast<uint64_t>(count) * static_cast<uint64_t>(sec_sz);
        if (data.size() < total_bytes)
        {
            return core::error::invalid_argument;
        }

        const uint32_t max_chunk = compute_max_transfer_sectors(sec_sz);
        if (max_chunk == 0U || !m_bounce_buf.valid() || !m_bounce_buf.is_phys_aligned(4U))
        {
            return core::error::alignment_error;
        }

        uint32_t remaining = count;
        uint64_t cur_lba = lba;
        std::size_t in_offset = 0U;

        while (remaining > 0U)
        {
            const uint32_t chunk = (remaining < max_chunk) ? remaining : max_chunk;
            const std::size_t chunk_bytes =
                static_cast<std::size_t>(chunk) * static_cast<std::size_t>(sec_sz);
            const dma_buffer chunk_dma = m_bounce_buf.subbuffer(0U, chunk_bytes);

            std::memcpy(m_bounce_buf.virt, data.data() + in_offset, chunk_bytes);

            const core::error err = m_controller.write_blocks(
                m_io_queue, m_ns.nsid, cur_lba, chunk, sec_sz, chunk_dma);
            if (err != core::error::ok)
            {
                return err;
            }

            remaining -= chunk;
            cur_lba += static_cast<uint64_t>(chunk);
            in_offset += chunk_bytes;
        }

        return core::error::ok;
    }

    [[nodiscard]] core::error sync() noexcept override
    {
        if (!is_present())
        {
            return core::error::device_not_ready;
        }
        return m_controller.flush(m_io_queue, m_ns.nsid);
    }

    [[nodiscard]] uint32_t nsid() const noexcept
    {
        return m_ns.nsid;
    }

private:
    [[nodiscard]] uint32_t compute_max_transfer_sectors(uint32_t sec_sz) const noexcept
    {
        if (sec_sz == 0U || !m_bounce_buf.valid())
        {
            return 0U;
        }
        uint64_t max_bytes = static_cast<uint64_t>(m_bounce_buf.size);
        const uint64_t ctrl_max = m_controller.max_transfer_bytes();
        if (ctrl_max > 0ULL && ctrl_max < max_bytes)
        {
            max_bytes = ctrl_max;
        }
        uint64_t max_sectors = max_bytes / static_cast<uint64_t>(sec_sz);
        if (max_sectors > 65536ULL)
        {
            max_sectors = 65536ULL;
        }
        return static_cast<uint32_t>(max_sectors);
    }

    nvme_controller& m_controller;
    nvme_queue_pair& m_io_queue;
    identify_namespace_data m_ns;
    dma_buffer m_bounce_buf;
};

} // namespace atlas::nvme
