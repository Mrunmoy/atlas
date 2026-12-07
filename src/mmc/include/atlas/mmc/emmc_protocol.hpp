// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file emmc_protocol.hpp
/// @brief Portable, zero-allocation JEDEC JESD84-B51 MMC/eMMC protocol engine.

#pragma once

#include "atlas/core/error.hpp"
#include "atlas/mmc/mmc_host_controller.hpp"
#include "atlas/mmc/mmc_types.hpp"

#include <array>
#include <cstdint>
#include <span>

namespace atlas::mmc
{

/// Configuration parameters for emmc_protocol initialization and operation.
struct emmc_config
{
    uint16_t rca{kDefaultRca};
    uint32_t ocr_poll_max_attempts{1000U};
    uint32_t status_poll_max_attempts{1000U};
    uint32_t cmd_timeout_ms{1000U};
    bus_width preferred_bus_width{bus_width::bits_8_sdr};
    timing_mode preferred_timing{timing_mode::high_speed};
    bool enable_write_cache{false};
    /// Safety guard: must be explicitly enabled before writing/erasing Boot1, Boot2, or RPMB.
    bool allow_protected_partition_writes{false};
    /// Maximum blocks per transfer (0 = derived from host capability, capped at 65535).
    uint32_t max_transfer_blocks{0U};
};

/// Portable JEDEC JESD84-B51 eMMC protocol state machine and command engine.
class emmc_protocol
{
public:
    explicit emmc_protocol(mmc_host_controller& host, const emmc_config& cfg = {}) noexcept;

    emmc_protocol(const emmc_protocol&) = delete;
    emmc_protocol& operator=(const emmc_protocol&) = delete;
    emmc_protocol(emmc_protocol&&) = delete;
    emmc_protocol& operator=(emmc_protocol&&) = delete;
    ~emmc_protocol() = default;

    /// Execute full JEDEC initialization sequence (CMD0->CMD1->CMD2->CMD3->CMD9->CMD7->CMD8)
    /// followed by bus-width/timing negotiation and optional write-cache enable.
    [[nodiscard]] core::error init() noexcept;

    /// Read `count` 512-byte sectors starting at `lba` from the currently active partition.
    [[nodiscard]] core::error read_blocks(uint64_t lba,
                                          uint32_t count,
                                          std::span<uint8_t> out) noexcept;

    /// Write `count` 512-byte sectors starting at `lba` to the currently active partition.
    /// When `reliable_write` is true, issues CMD23 with bit 31 set + CMD25.
    [[nodiscard]] core::error write_blocks(uint64_t lba,
                                           uint32_t count,
                                           std::span<const uint8_t> data,
                                           bool reliable_write = false) noexcept;

    /// Enable or disable the device internal volatile write cache via EXT_CSD[33] (CACHE_CTRL).
    [[nodiscard]] core::error set_cache_enabled(bool enable) noexcept;

    /// Flush volatile write cache to persistent media via EXT_CSD[32] (FLUSH_CACHE).
    [[nodiscard]] core::error flush_cache() noexcept;

    /// Select active hardware partition via EXT_CSD[179] (PARTITION_CONFIG[2:0]).
    [[nodiscard]] core::error select_partition(partition_access part) noexcept;

    /// Erase, trim, or discard sectors [lba, lba + count) via CMD35/CMD36/CMD38.
    [[nodiscard]] core::error erase(uint64_t lba,
                                    uint32_t count,
                                    erase_mode mode = erase_mode::trim) noexcept;

    /// Negotiate bus width and timing mode via CMD6 SWITCH + status polling.
    [[nodiscard]] core::error negotiate_bus_and_timing(bus_width target_width,
                                                       timing_mode target_timing) noexcept;

    /// Issue CMD6 SWITCH to modify an EXT_CSD byte and poll CMD13 until TRAN.
    [[nodiscard]] core::error switch_ext_csd(uint8_t index,
                                             uint8_t value,
                                             switch_access access = switch_access::write_byte) noexcept;

    /// Issue CMD13 SEND_STATUS and return raw 32-bit R1 card status.
    [[nodiscard]] core::error send_status(uint32_t& out_r1) noexcept;

    /// Poll CMD13 until card reaches TRAN state or error/timeout occurs.
    [[nodiscard]] core::error poll_status_until_tran(uint32_t* out_r1 = nullptr) noexcept;

    /// Attempt to recover from a mid-transfer or bus error (CMD12 if needed + CMD13 poll).
    [[nodiscard]] core::error recover_from_error() noexcept;

    /// Toggle safety guard allowing or denying writes/erases to Boot1, Boot2, and RPMB.
    void set_protected_partition_writes_allowed(bool allow) noexcept
    {
        m_allow_protected_partition_writes = allow;
    }

    [[nodiscard]] bool protected_partition_writes_allowed() const noexcept
    {
        return m_allow_protected_partition_writes;
    }

    // ── Observers ────────────────────────────────────────────────

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] bool is_present() const noexcept { return m_host.is_device_present(); }
    [[nodiscard]] bool is_sector_addressed() const noexcept { return m_sector_addressed; }
    [[nodiscard]] bool is_cache_enabled() const noexcept { return m_cache_enabled; }
    [[nodiscard]] bool is_read_only() const noexcept;

    [[nodiscard]] uint32_t ocr() const noexcept { return m_ocr; }
    [[nodiscard]] const cid_info& cid() const noexcept { return m_cid; }
    [[nodiscard]] const csd_info& csd() const noexcept { return m_csd; }
    [[nodiscard]] const ext_csd_info& ext_csd() const noexcept { return m_ext_csd; }
    [[nodiscard]] bus_width active_bus_width() const noexcept { return m_bus_width; }
    [[nodiscard]] timing_mode active_timing_mode() const noexcept { return m_timing_mode; }
    [[nodiscard]] signal_voltage active_voltage() const noexcept { return m_voltage; }
    [[nodiscard]] partition_access active_partition() const noexcept { return m_active_partition; }
    [[nodiscard]] uint64_t active_sector_count() const noexcept;
    [[nodiscard]] uint64_t active_capacity_bytes() const noexcept;
    [[nodiscard]] partition_descriptor partition_info(partition_access part) const noexcept;
    [[nodiscard]] mmc_host_capabilities host_capabilities() const noexcept
    {
        return m_host.capabilities();
    }
    [[nodiscard]] uint32_t effective_max_blocks() const noexcept;

private:
    [[nodiscard]] core::error send_cmd_checked(const mmc_command& cmd,
                                               mmc_response& resp) noexcept;
    [[nodiscard]] core::error encode_block_address(uint64_t lba, uint32_t& out_addr) const noexcept;
    [[nodiscard]] core::error check_write_allowed() const noexcept;
    [[nodiscard]] core::error check_range(uint64_t lba, uint32_t count) const noexcept;
    void populate_partitions() noexcept;

    mmc_host_controller& m_host;
    emmc_config m_config{};
    bool m_initialized{false};
    bool m_sector_addressed{false};
    bool m_cache_enabled{false};
    bool m_allow_protected_partition_writes{false};
    uint32_t m_ocr{0U};
    cid_info m_cid{};
    csd_info m_csd{};
    ext_csd_info m_ext_csd{};
    bus_width m_bus_width{bus_width::bits_1};
    timing_mode m_timing_mode{timing_mode::legacy};
    signal_voltage m_voltage{signal_voltage::v3_3};
    partition_access m_active_partition{partition_access::user_area};
    std::array<partition_descriptor, 8U> m_partitions{};
};

} // namespace atlas::mmc
