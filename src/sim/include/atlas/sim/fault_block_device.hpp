// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file fault_block_device.hpp
/// @brief Composable fault-injection, latency, removal, corruption, and power-cut block decorator.

#pragma once

#include "atlas/block/block_device.hpp"
#include "atlas/core/error.hpp"
#include "atlas/core/time.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace atlas::sim
{

/// Fault injection profile applied to a wrapped block_device.
struct fault_config
{
    bool removed{false};
    uint64_t read_latency_us{0U};
    uint64_t write_latency_us{0U};
    uint64_t sync_latency_us{0U};

    /// If > 0, fail writes once total_writes reaches this threshold (simulates sudden media
    /// failure).
    uint64_t fail_write_after_ops{0U};
    /// If > 0, fail reads once total_reads reaches this threshold.
    uint64_t fail_read_after_ops{0U};
    /// If > 0, fail the next N read calls immediately.
    uint32_t fail_next_reads{0U};
    /// If > 0, fail the next N write calls immediately.
    uint32_t fail_next_writes{0U};
    /// If > 0, next write writes only this many bytes before returning error::partial_transfer.
    uint32_t partial_write_bytes{0U};

    /// Optional LBA to corrupt with a single-bit flip on read (UINT64_MAX = disabled).
    uint64_t corrupt_read_lba{UINT64_MAX};
    uint32_t corrupt_byte_offset{0U};
    uint8_t corrupt_xor_mask{0x01U};

    /// When true, writes are buffered in a volatile staging log until sync() or power cut.
    bool volatile_write_cache{false};
};

/// Zero-allocation fault-injecting block_device decorator with volatile-cache power-cut staging.
template <std::size_t MaxStagedSectors = 64U, uint32_t SectorSize = 512U>
class fault_block_device final : public block::block_device
{
public:
    explicit fault_block_device(block::block_device& backend,
                                core::steady_stub_clock* sim_clock = nullptr) noexcept
        : m_backend(backend)
        , m_clock(sim_clock)
    {
    }

    [[nodiscard]] fault_config& config() noexcept
    {
        return m_cfg;
    }

    [[nodiscard]] const fault_config& config() const noexcept
    {
        return m_cfg;
    }

    void set_removed(bool removed) noexcept
    {
        m_cfg.removed = removed;
    }

    [[nodiscard]] block::block_device_info info() const noexcept override
    {
        block::block_device_info bi = m_backend.info();
        bi.has_volatile_write_cache = bi.has_volatile_write_cache || m_cfg.volatile_write_cache;
        bi.removable = true;
        return bi;
    }

    [[nodiscard]] bool is_present() const noexcept override
    {
        return !m_cfg.removed && m_backend.is_present();
    }

    [[nodiscard]] core::error read_sectors(uint64_t lba, uint32_t count,
                                           std::span<uint8_t> out) noexcept override
    {
        if (m_clock != nullptr && m_cfg.read_latency_us > 0U)
        {
            m_clock->advance_us(m_cfg.read_latency_us);
        }
        if (!is_present())
        {
            return core::error::device_removed;
        }
        ++m_read_ops;
        if (m_cfg.fail_next_reads > 0U)
        {
            --m_cfg.fail_next_reads;
            return core::error::io_error;
        }
        if (m_cfg.fail_read_after_ops > 0U && m_read_ops >= m_cfg.fail_read_after_ops)
        {
            return core::error::io_error;
        }

        const uint32_t sec_sz = m_backend.info().sector_size;
        if (out.size() < static_cast<std::size_t>(count) * static_cast<std::size_t>(sec_sz))
        {
            return core::error::invalid_argument;
        }

        const core::error err = m_backend.read_sectors(lba, count, out);
        if (err != core::error::ok)
        {
            return err;
        }

        // Overlay any volatile staged writes (newest wins)
        if (m_cfg.volatile_write_cache && sec_sz == SectorSize)
        {
            for (std::size_t s = 0; s < m_staged_count; ++s)
            {
                const uint64_t slba = m_staged[s].lba;
                if (slba >= lba && slba < lba + count)
                {
                    const std::size_t off =
                        static_cast<std::size_t>(slba - lba) * static_cast<std::size_t>(SectorSize);
                    std::memcpy(out.data() + off, m_staged[s].data.data(), SectorSize);
                }
            }
        }

        // Optional deterministic sector corruption
        if (m_cfg.corrupt_read_lba != UINT64_MAX && m_cfg.corrupt_read_lba >= lba &&
            m_cfg.corrupt_read_lba < lba + count && m_cfg.corrupt_byte_offset < sec_sz)
        {
            const std::size_t off = static_cast<std::size_t>(m_cfg.corrupt_read_lba - lba) *
                                        static_cast<std::size_t>(sec_sz) +
                                    m_cfg.corrupt_byte_offset;
            out[off] ^= m_cfg.corrupt_xor_mask;
        }

        return core::error::ok;
    }

    [[nodiscard]] core::error write_sectors(uint64_t lba, uint32_t count,
                                            std::span<const uint8_t> data) noexcept override
    {
        if (m_clock != nullptr && m_cfg.write_latency_us > 0U)
        {
            m_clock->advance_us(m_cfg.write_latency_us);
        }
        if (!is_present())
        {
            return core::error::device_removed;
        }
        ++m_write_ops;
        if (m_cfg.fail_next_writes > 0U)
        {
            --m_cfg.fail_next_writes;
            return core::error::io_error;
        }
        if (m_cfg.fail_write_after_ops > 0U && m_write_ops >= m_cfg.fail_write_after_ops)
        {
            return core::error::io_error;
        }

        const uint32_t sec_sz = m_backend.info().sector_size;
        if (data.size() < static_cast<std::size_t>(count) * static_cast<std::size_t>(sec_sz))
        {
            return core::error::invalid_argument;
        }

        // Partial transfer injection (torn sector write)
        if (m_cfg.partial_write_bytes > 0U && count > 0U && sec_sz == SectorSize)
        {
            std::array<uint8_t, SectorSize> existing{};
            const core::error rerr = m_backend.read_sectors(lba, 1U, existing);
            if (rerr == core::error::ok)
            {
                const uint32_t copy_len = (m_cfg.partial_write_bytes < SectorSize)
                                              ? m_cfg.partial_write_bytes
                                              : SectorSize;
                std::memcpy(existing.data(), data.data(), copy_len);
                const core::error werr = m_backend.write_sectors(lba, 1U, existing);
                (void)werr;
            }
            m_cfg.partial_write_bytes = 0U;
            return core::error::partial_transfer;
        }

        if (m_cfg.volatile_write_cache && sec_sz == SectorSize)
        {
            for (uint32_t i = 0; i < count; ++i)
            {
                if (m_staged_count >= MaxStagedSectors)
                {
                    // Flush oldest half to make room (still volatile until sync)
                    const core::error ferr = flush_staged_prefix(MaxStagedSectors / 2U);
                    if (ferr != core::error::ok)
                    {
                        return ferr;
                    }
                }
                m_staged[m_staged_count].lba = lba + i;
                std::memcpy(m_staged[m_staged_count].data.data(),
                            data.data() + (static_cast<std::size_t>(i) * SectorSize), SectorSize);
                ++m_staged_count;
            }
            return core::error::ok;
        }

        return m_backend.write_sectors(lba, count, data);
    }

    [[nodiscard]] core::error sync() noexcept override
    {
        if (m_clock != nullptr && m_cfg.sync_latency_us > 0U)
        {
            m_clock->advance_us(m_cfg.sync_latency_us);
        }
        if (!is_present())
        {
            return core::error::device_removed;
        }
        if (m_staged_count > 0U)
        {
            const core::error ferr = flush_staged_prefix(m_staged_count);
            if (ferr != core::error::ok)
            {
                return ferr;
            }
        }
        return m_backend.sync();
    }

    /// Simulate sudden power loss: optionally commit only `keep_count` staged writes
    /// (in forward or reversed order to simulate write reordering), then discard the rest.
    void trigger_power_cut(std::size_t keep_count = 0U, bool reverse_order = false) noexcept
    {
        const std::size_t to_commit = (keep_count < m_staged_count) ? keep_count : m_staged_count;
        if (reverse_order)
        {
            for (std::size_t i = 0; i < to_commit; ++i)
            {
                const std::size_t idx = m_staged_count - 1U - i;
                const core::error err =
                    m_backend.write_sectors(m_staged[idx].lba, 1U, m_staged[idx].data);
                (void)err;
            }
        }
        else
        {
            for (std::size_t i = 0; i < to_commit; ++i)
            {
                const core::error err =
                    m_backend.write_sectors(m_staged[i].lba, 1U, m_staged[i].data);
                (void)err;
            }
        }
        m_staged_count = 0U;
    }

    [[nodiscard]] std::size_t staged_write_count() const noexcept
    {
        return m_staged_count;
    }

    [[nodiscard]] uint64_t read_ops() const noexcept
    {
        return m_read_ops;
    }
    [[nodiscard]] uint64_t write_ops() const noexcept
    {
        return m_write_ops;
    }

private:
    struct staged_sector
    {
        uint64_t lba{0U};
        std::array<uint8_t, SectorSize> data{};
    };

    [[nodiscard]] core::error flush_staged_prefix(std::size_t n) noexcept
    {
        for (std::size_t i = 0; i < n; ++i)
        {
            const core::error err = m_backend.write_sectors(m_staged[i].lba, 1U, m_staged[i].data);
            if (err != core::error::ok)
            {
                return err;
            }
        }
        const std::size_t remaining = m_staged_count - n;
        for (std::size_t i = 0; i < remaining; ++i)
        {
            m_staged[i] = m_staged[n + i];
        }
        m_staged_count = remaining;
        return core::error::ok;
    }

    block::block_device& m_backend;
    core::steady_stub_clock* m_clock;
    fault_config m_cfg{};
    std::array<staged_sector, MaxStagedSectors> m_staged{};
    std::size_t m_staged_count{0U};
    uint64_t m_read_ops{0U};
    uint64_t m_write_ops{0U};
};

} // namespace atlas::sim
