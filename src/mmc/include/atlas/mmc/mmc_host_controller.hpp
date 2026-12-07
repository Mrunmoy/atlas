// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file mmc_host_controller.hpp
/// @brief Register-independent abstract host controller interface for MMC/eMMC protocol layer.

#pragma once

#include "atlas/core/error.hpp"
#include "atlas/mmc/mmc_types.hpp"

#include <array>
#include <cstdint>
#include <span>

namespace atlas::mmc
{

/// Command frame passed to the injected MMC host controller.
struct mmc_command
{
    command_index index{command_index::go_idle_state};
    uint32_t argument{0U};
    response_type resp_type{response_type::none};
    uint32_t timeout_ms{1000U};
};

/// Data phase descriptor for commands that transfer blocks over DAT lines.
struct mmc_data
{
    std::span<uint8_t> read_buffer{};
    std::span<const uint8_t> write_buffer{};
    uint32_t block_size{kSectorSize};
    uint32_t block_count{0U};
    bool is_write{false};
};

/// Command response payload returned by the host controller.
struct mmc_response
{
    /// For R1/R1b/R3, words[0] holds the 32-bit response.
    /// For R2 (CID/CSD), words[0..3] hold bits [127:96]..[31:0].
    std::array<uint32_t, 4U> words{};
};

/// Static host controller capabilities advertised to the protocol layer.
struct mmc_host_capabilities
{
    uint32_t max_clock_hz{kHighSpeedClockMaxHz};
    uint32_t max_blocks_per_transfer{65535U};
    uint32_t dma_alignment_bytes{4U};
    bool supports_4bit{true};
    bool supports_8bit{true};
    bool supports_ddr{false};
    bool supports_hs200{false};
    bool supports_hs400{false};
    bool supports_1v8{false};
    bool supports_1v2{false};
};

/// Register-independent abstract MMC/eMMC host controller interface.
///
/// Destructor is intentionally protected and non-virtual so Strict zero-allocation
/// builds never emit deleting destructors (`_ZdlPvm`).
class mmc_host_controller
{
public:
    /// Query static capabilities of the underlying host controller.
    [[nodiscard]] virtual mmc_host_capabilities capabilities() const noexcept = 0;

    /// Reset the host controller hardware state machine and FIFOs.
    [[nodiscard]] virtual core::error reset() noexcept = 0;

    /// Configure the MMC bus clock frequency in Hz.
    [[nodiscard]] virtual core::error set_clock_hz(uint32_t hz) noexcept = 0;

    /// Configure the host controller bus width and SDR/DDR sampling mode.
    [[nodiscard]] virtual core::error set_bus_width(bus_width width) noexcept = 0;

    /// Configure the host controller bus timing mode (Legacy/HS/HS200/HS400).
    [[nodiscard]] virtual core::error set_timing_mode(timing_mode mode) noexcept = 0;

    /// Configure the bus I/O signaling voltage (3.3V / 1.8V / 1.2V).
    [[nodiscard]] virtual core::error set_signal_voltage(signal_voltage voltage) noexcept = 0;

    /// Send a command with no data phase.
    [[nodiscard]] virtual core::error send_command(const mmc_command& cmd,
                                                   mmc_response& resp) noexcept = 0;

    /// Send a command with an associated block data transfer phase.
    [[nodiscard]] virtual core::error send_data_command(const mmc_command& cmd,
                                                        const mmc_data& data,
                                                        mmc_response& resp) noexcept = 0;

    /// Deterministic delay hook used during polling/power-up intervals.
    virtual void delay_us(uint32_t us) noexcept = 0;

    /// Check whether the MMC/eMMC device is currently present/powered.
    [[nodiscard]] virtual bool is_device_present() const noexcept
    {
        return true;
    }

    /// Optional HS200/HS400 sampling-point tuning hook (CMD21 sequence on real silicon).
    [[nodiscard]] virtual core::error execute_tuning(timing_mode mode) noexcept
    {
        (void)mode;
        return core::error::ok;
    }

protected:
    ~mmc_host_controller() = default;
};

} // namespace atlas::mmc
