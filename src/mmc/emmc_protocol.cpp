// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file emmc_protocol.cpp
/// @brief Portable JEDEC JESD84-B51 MMC/eMMC protocol engine implementation.

#include "atlas/mmc/emmc_protocol.hpp"

#include <cstdint>

namespace atlas::mmc
{

namespace
{

[[nodiscard]] constexpr uint32_t min_u32(uint32_t a, uint32_t b) noexcept
{
    return (a < b) ? a : b;
}

[[nodiscard]] bool is_pointer_aligned(const void* ptr, uint32_t alignment) noexcept
{
    if (alignment <= 1U)
    {
        return true;
    }
    return (reinterpret_cast<std::uintptr_t>(ptr) % static_cast<std::uintptr_t>(alignment)) == 0U;
}

[[nodiscard]] bool supports_hs200_voltage(const mmc_host_capabilities& caps,
                                          uint8_t device_type,
                                          signal_voltage& out_voltage) noexcept
{
    if (caps.supports_1v8 && (device_type & device_type_bits::hs200_200mhz_1v8) != 0U)
    {
        out_voltage = signal_voltage::v1_8;
        return true;
    }
    if (caps.supports_1v2 && (device_type & device_type_bits::hs200_200mhz_1v2) != 0U)
    {
        out_voltage = signal_voltage::v1_2;
        return true;
    }
    return false;
}

[[nodiscard]] bool supports_hs400_voltage(const mmc_host_capabilities& caps,
                                          uint8_t device_type,
                                          signal_voltage& out_voltage) noexcept
{
    if (caps.supports_1v8 && (device_type & device_type_bits::hs400_200mhz_1v8) != 0U)
    {
        out_voltage = signal_voltage::v1_8;
        return true;
    }
    if (caps.supports_1v2 && (device_type & device_type_bits::hs400_200mhz_1v2) != 0U)
    {
        out_voltage = signal_voltage::v1_2;
        return true;
    }
    return false;
}

[[nodiscard]] uint8_t width_rank(bus_width width) noexcept
{
    switch (width)
    {
        case bus_width::bits_1: return 1U;
        case bus_width::bits_4_sdr:
        case bus_width::bits_4_ddr: return 4U;
        case bus_width::bits_8_sdr:
        case bus_width::bits_8_ddr: return 8U;
    }
    return 1U;
}

} // namespace

emmc_protocol::emmc_protocol(mmc_host_controller& host, const emmc_config& cfg) noexcept
    : m_host(host)
    , m_config(cfg)
    , m_allow_protected_partition_writes(cfg.allow_protected_partition_writes)
{
}

core::error emmc_protocol::init() noexcept
{
    m_initialized = false;
    m_sector_addressed = false;
    m_cache_enabled = false;
    m_ocr = 0U;
    m_cid = {};
    m_csd = {};
    m_ext_csd = {};
    m_bus_width = bus_width::bits_1;
    m_timing_mode = timing_mode::legacy;
    m_voltage = signal_voltage::v3_3;
    m_active_partition = partition_access::user_area;
    m_partitions = {};

    if (!m_host.is_device_present())
    {
        return core::error::device_removed;
    }

    const mmc_host_capabilities caps = m_host.capabilities();

    core::error err = m_host.reset();
    if (err != core::error::ok)
    {
        return err;
    }

    err = m_host.set_bus_width(bus_width::bits_1);
    if (err != core::error::ok)
    {
        return err;
    }

    err = m_host.set_timing_mode(timing_mode::legacy);
    if (err != core::error::ok)
    {
        return err;
    }

    err = m_host.set_signal_voltage(signal_voltage::v3_3);
    if (err != core::error::ok)
    {
        return err;
    }

    err = m_host.set_clock_hz(min_u32(kInitClockMaxHz, caps.max_clock_hz));
    if (err != core::error::ok)
    {
        return err;
    }

    // 1. CMD0: GO_IDLE_STATE
    mmc_response resp{};
    {
        const mmc_command cmd0{
            command_index::go_idle_state, 0U, response_type::none, m_config.cmd_timeout_ms};
        err = m_host.send_command(cmd0, resp);
        if (err != core::error::ok)
        {
            return err;
        }
    }

    // 2. CMD1: SEND_OP_COND polling until OCR bit 31 (busy_ready) is set.
    {
        const uint32_t max_attempts =
            (m_config.ocr_poll_max_attempts == 0U) ? 1U : m_config.ocr_poll_max_attempts;
        bool ready = false;
        for (uint32_t attempt = 0U; attempt < max_attempts; ++attempt)
        {
            const mmc_command cmd1{command_index::send_op_cond,
                                   ocr_bits::default_host_ocr,
                                   response_type::r3,
                                   m_config.cmd_timeout_ms};
            resp = {};
            err = m_host.send_command(cmd1, resp);
            if (err != core::error::ok)
            {
                return err;
            }
            if ((resp.words[0] & ocr_bits::busy_ready) != 0U)
            {
                m_ocr = resp.words[0];
                m_sector_addressed =
                    (m_ocr & ocr_bits::access_mode_mask) == ocr_bits::access_mode_sector;
                ready = true;
                break;
            }
            m_host.delay_us(1000U);
        }
        if (!ready)
        {
            return core::error::timeout;
        }
    }

    // 3. CMD2: ALL_SEND_CID (READY -> IDENT)
    {
        const mmc_command cmd2{
            command_index::all_send_cid, 0U, response_type::r2, m_config.cmd_timeout_ms};
        resp = {};
        err = m_host.send_command(cmd2, resp);
        if (err != core::error::ok)
        {
            return err;
        }
        m_cid = parse_cid(resp.words);
    }

    // 4. CMD3: SET_RELATIVE_ADDR (IDENT -> STBY)
    const uint32_t rca_arg = static_cast<uint32_t>(m_config.rca) << 16U;
    {
        const mmc_command cmd3{
            command_index::set_relative_addr, rca_arg, response_type::r1, m_config.cmd_timeout_ms};
        err = send_cmd_checked(cmd3, resp);
        if (err != core::error::ok)
        {
            return err;
        }
    }

    // 5. CMD9: SEND_CSD (in STBY)
    {
        const mmc_command cmd9{
            command_index::send_csd, rca_arg, response_type::r2, m_config.cmd_timeout_ms};
        resp = {};
        err = m_host.send_command(cmd9, resp);
        if (err != core::error::ok)
        {
            return err;
        }
        m_csd = parse_csd(resp.words);
    }

    // 6. CMD7: SELECT_CARD (STBY -> TRAN)
    {
        const mmc_command cmd7{
            command_index::select_card, rca_arg, response_type::r1b, m_config.cmd_timeout_ms};
        err = send_cmd_checked(cmd7, resp);
        if (err != core::error::ok)
        {
            return err;
        }
    }

    // 7. CMD8: SEND_EXT_CSD (512-byte read in TRAN)
    {
        alignas(16) std::array<uint8_t, kExtCsdSize> raw_ext_csd{};
        const mmc_command cmd8{
            command_index::send_ext_csd, 0U, response_type::r1, m_config.cmd_timeout_ms};
        mmc_data data{};
        data.read_buffer = raw_ext_csd;
        data.block_size = static_cast<uint32_t>(kExtCsdSize);
        data.block_count = 1U;
        data.is_write = false;
        resp = {};
        err = m_host.send_data_command(cmd8, data, resp);
        if (err != core::error::ok)
        {
            return err;
        }
        const core::error r1_err = r1_status::to_atlas_error(resp.words[0]);
        if (r1_err != core::error::ok)
        {
            return r1_err;
        }
        m_ext_csd = parse_ext_csd(raw_ext_csd);
        m_cache_enabled = m_ext_csd.cache_enabled;
        m_active_partition = m_ext_csd.active_partition();
    }

    populate_partitions();

    // For byte-addressed (<= 2 GiB) devices, explicitly set 512-byte block length.
    if (!m_sector_addressed)
    {
        const mmc_command cmd16{
            command_index::set_blocklen, kSectorSize, response_type::r1, m_config.cmd_timeout_ms};
        err = send_cmd_checked(cmd16, resp);
        if (err != core::error::ok)
        {
            return err;
        }
    }

    m_initialized = true;

    // 8. Negotiate bus width and timing mode.
    err = negotiate_bus_and_timing(m_config.preferred_bus_width, m_config.preferred_timing);
    if (err != core::error::ok)
    {
        m_initialized = false;
        return err;
    }

    // 9. Optional write cache enable.
    if (m_config.enable_write_cache && m_ext_csd.supports_cache() && !m_cache_enabled)
    {
        err = set_cache_enabled(true);
        if (err != core::error::ok)
        {
            m_initialized = false;
            return err;
        }
    }

    return core::error::ok;
}

core::error emmc_protocol::negotiate_bus_and_timing(bus_width target_width,
                                                    timing_mode target_timing) noexcept
{
    if (!m_initialized)
    {
        return core::error::device_not_ready;
    }

    const mmc_host_capabilities caps = m_host.capabilities();
    const uint8_t dev_type = m_ext_csd.device_type;
    const uint8_t req_rank = width_rank(target_width);

    // Determine best mutually supported timing mode <= target_timing.
    timing_mode chosen_timing = timing_mode::legacy;
    signal_voltage chosen_voltage = signal_voltage::v3_3;

    if (target_timing == timing_mode::hs400 && caps.supports_hs400 && caps.supports_8bit &&
        caps.supports_ddr && req_rank >= 8U && m_ext_csd.supports_hs200() &&
        supports_hs400_voltage(caps, dev_type, chosen_voltage))
    {
        chosen_timing = timing_mode::hs400;
    }
    else if (target_timing >= timing_mode::hs200 && caps.supports_hs200 &&
             (caps.supports_4bit || caps.supports_8bit) && req_rank >= 4U &&
             supports_hs200_voltage(caps, dev_type, chosen_voltage))
    {
        chosen_timing = timing_mode::hs200;
    }
    else if (target_timing >= timing_mode::high_speed && m_ext_csd.supports_hs52())
    {
        chosen_timing = timing_mode::high_speed;
    }
    else
    {
        chosen_timing = timing_mode::legacy;
    }

    core::error err = core::error::ok;

    if (chosen_timing == timing_mode::hs400)
    {
        // JESD84-B51 §6.6.2.3 HS400 transition sequence:
        // Voltage -> 8-bit SDR -> HS200 + tuning -> HS -> 8-bit DDR -> HS400.
        err = m_host.set_signal_voltage(chosen_voltage);
        if (err != core::error::ok)
        {
            return err;
        }
        m_voltage = chosen_voltage;

        err = switch_ext_csd(ext_csd_offset::bus_width,
                             static_cast<uint8_t>(bus_width::bits_8_sdr));
        if (err != core::error::ok)
        {
            return err;
        }
        err = m_host.set_bus_width(bus_width::bits_8_sdr);
        if (err != core::error::ok)
        {
            return err;
        }
        m_bus_width = bus_width::bits_8_sdr;

        err = switch_ext_csd(ext_csd_offset::hs_timing,
                             static_cast<uint8_t>(timing_mode::hs200));
        if (err != core::error::ok)
        {
            return err;
        }
        err = m_host.set_timing_mode(timing_mode::hs200);
        if (err != core::error::ok)
        {
            return err;
        }
        err = m_host.set_clock_hz(min_u32(kHs200ClockMaxHz, caps.max_clock_hz));
        if (err != core::error::ok)
        {
            return err;
        }
        err = m_host.execute_tuning(timing_mode::hs200);
        if (err != core::error::ok)
        {
            return err;
        }

        // Step down to High Speed before enabling 8-bit DDR.
        err = switch_ext_csd(ext_csd_offset::hs_timing,
                             static_cast<uint8_t>(timing_mode::high_speed));
        if (err != core::error::ok)
        {
            return err;
        }
        err = m_host.set_clock_hz(min_u32(kHighSpeedClockMaxHz, caps.max_clock_hz));
        if (err != core::error::ok)
        {
            return err;
        }
        err = m_host.set_timing_mode(timing_mode::high_speed);
        if (err != core::error::ok)
        {
            return err;
        }

        err = switch_ext_csd(ext_csd_offset::bus_width,
                             static_cast<uint8_t>(bus_width::bits_8_ddr));
        if (err != core::error::ok)
        {
            return err;
        }
        err = m_host.set_bus_width(bus_width::bits_8_ddr);
        if (err != core::error::ok)
        {
            return err;
        }
        m_bus_width = bus_width::bits_8_ddr;

        err = switch_ext_csd(ext_csd_offset::hs_timing,
                             static_cast<uint8_t>(timing_mode::hs400));
        if (err != core::error::ok)
        {
            return err;
        }
        err = m_host.set_timing_mode(timing_mode::hs400);
        if (err != core::error::ok)
        {
            return err;
        }
        err = m_host.set_clock_hz(min_u32(kHs400ClockMaxHz, caps.max_clock_hz));
        if (err != core::error::ok)
        {
            return err;
        }
        m_timing_mode = timing_mode::hs400;
        return core::error::ok;
    }

    if (chosen_timing == timing_mode::hs200)
    {
        const bus_width chosen_width =
            (req_rank >= 8U && caps.supports_8bit) ? bus_width::bits_8_sdr : bus_width::bits_4_sdr;

        err = m_host.set_signal_voltage(chosen_voltage);
        if (err != core::error::ok)
        {
            return err;
        }
        m_voltage = chosen_voltage;

        err = switch_ext_csd(ext_csd_offset::bus_width, static_cast<uint8_t>(chosen_width));
        if (err != core::error::ok)
        {
            return err;
        }
        err = m_host.set_bus_width(chosen_width);
        if (err != core::error::ok)
        {
            return err;
        }
        m_bus_width = chosen_width;

        err = switch_ext_csd(ext_csd_offset::hs_timing,
                             static_cast<uint8_t>(timing_mode::hs200));
        if (err != core::error::ok)
        {
            return err;
        }
        err = m_host.set_timing_mode(timing_mode::hs200);
        if (err != core::error::ok)
        {
            return err;
        }
        err = m_host.set_clock_hz(min_u32(kHs200ClockMaxHz, caps.max_clock_hz));
        if (err != core::error::ok)
        {
            return err;
        }
        err = m_host.execute_tuning(timing_mode::hs200);
        if (err != core::error::ok)
        {
            return err;
        }
        m_timing_mode = timing_mode::hs200;
        return core::error::ok;
    }

    if (chosen_timing == timing_mode::high_speed)
    {
        err = switch_ext_csd(ext_csd_offset::hs_timing,
                             static_cast<uint8_t>(timing_mode::high_speed));
        if (err != core::error::ok)
        {
            return err;
        }
        err = m_host.set_timing_mode(timing_mode::high_speed);
        if (err != core::error::ok)
        {
            return err;
        }
        err = m_host.set_clock_hz(min_u32(kHighSpeedClockMaxHz, caps.max_clock_hz));
        if (err != core::error::ok)
        {
            return err;
        }
        m_timing_mode = timing_mode::high_speed;

        const bool want_ddr = is_ddr_bus_width(target_width) && caps.supports_ddr &&
                              m_ext_csd.supports_ddr52();
        bus_width chosen_width = bus_width::bits_1;
        if (req_rank >= 8U && caps.supports_8bit)
        {
            chosen_width = want_ddr ? bus_width::bits_8_ddr : bus_width::bits_8_sdr;
        }
        else if (req_rank >= 4U && caps.supports_4bit)
        {
            chosen_width = want_ddr ? bus_width::bits_4_ddr : bus_width::bits_4_sdr;
        }

        if (chosen_width != bus_width::bits_1)
        {
            err = switch_ext_csd(ext_csd_offset::bus_width, static_cast<uint8_t>(chosen_width));
            if (err != core::error::ok)
            {
                return err;
            }
            err = m_host.set_bus_width(chosen_width);
            if (err != core::error::ok)
            {
                return err;
            }
            m_bus_width = chosen_width;
        }
        return core::error::ok;
    }

    // Legacy mode (<= 26 MHz SDR).
    err = m_host.set_timing_mode(timing_mode::legacy);
    if (err != core::error::ok)
    {
        return err;
    }
    err = m_host.set_clock_hz(min_u32(kLegacyClockMaxHz, caps.max_clock_hz));
    if (err != core::error::ok)
    {
        return err;
    }
    m_timing_mode = timing_mode::legacy;

    bus_width chosen_width = bus_width::bits_1;
    if (req_rank >= 8U && caps.supports_8bit)
    {
        chosen_width = bus_width::bits_8_sdr;
    }
    else if (req_rank >= 4U && caps.supports_4bit)
    {
        chosen_width = bus_width::bits_4_sdr;
    }

    if (chosen_width != bus_width::bits_1)
    {
        err = switch_ext_csd(ext_csd_offset::bus_width, static_cast<uint8_t>(chosen_width));
        if (err != core::error::ok)
        {
            return err;
        }
        err = m_host.set_bus_width(chosen_width);
        if (err != core::error::ok)
        {
            return err;
        }
        m_bus_width = chosen_width;
    }

    return core::error::ok;
}

core::error emmc_protocol::switch_ext_csd(uint8_t index,
                                          uint8_t value,
                                          switch_access access) noexcept
{
    const uint32_t arg = make_switch_arg(access, index, value);
    const mmc_command cmd6{
        command_index::switch_cmd, arg, response_type::r1b, m_config.cmd_timeout_ms};
    mmc_response resp{};
    core::error err = send_cmd_checked(cmd6, resp);
    if (err != core::error::ok)
    {
        return err;
    }

    uint32_t r1 = 0U;
    err = poll_status_until_tran(&r1);
    if (err != core::error::ok)
    {
        return err;
    }
    return r1_status::to_atlas_error(r1);
}

core::error emmc_protocol::send_status(uint32_t& out_r1) noexcept
{
    const uint32_t rca_arg = static_cast<uint32_t>(m_config.rca) << 16U;
    const mmc_command cmd13{
        command_index::send_status, rca_arg, response_type::r1, m_config.cmd_timeout_ms};
    mmc_response resp{};
    const core::error err = m_host.send_command(cmd13, resp);
    if (err != core::error::ok)
    {
        return err;
    }
    out_r1 = resp.words[0];
    return core::error::ok;
}

core::error emmc_protocol::poll_status_until_tran(uint32_t* out_r1) noexcept
{
    const uint32_t max_attempts =
        (m_config.status_poll_max_attempts == 0U) ? 1U : m_config.status_poll_max_attempts;
    for (uint32_t attempt = 0U; attempt < max_attempts; ++attempt)
    {
        uint32_t r1 = 0U;
        const core::error err = send_status(r1);
        if (err != core::error::ok)
        {
            return err;
        }
        if (out_r1 != nullptr)
        {
            *out_r1 = r1;
        }
        const core::error r1_err = r1_status::to_atlas_error(r1);
        if (r1_err != core::error::ok)
        {
            return r1_err;
        }
        if (r1_status::extract_state(r1) == card_state::tran &&
            r1_status::is_ready_for_data(r1))
        {
            return core::error::ok;
        }
        m_host.delay_us(100U);
    }
    return core::error::timeout;
}

core::error emmc_protocol::recover_from_error() noexcept
{
    uint32_t r1 = 0U;
    core::error err = send_status(r1);
    if (err != core::error::ok)
    {
        return err;
    }

    const card_state state = r1_status::extract_state(r1);
    if (state == card_state::data || state == card_state::rcv || state == card_state::prg)
    {
        const mmc_command cmd12{
            command_index::stop_transmission, 0U, response_type::r1b, m_config.cmd_timeout_ms};
        mmc_response resp{};
        err = m_host.send_command(cmd12, resp);
        if (err != core::error::ok)
        {
            return err;
        }
    }

    return poll_status_until_tran();
}

core::error emmc_protocol::read_blocks(uint64_t lba,
                                       uint32_t count,
                                       std::span<uint8_t> out) noexcept
{
    if (!m_initialized)
    {
        return core::error::device_not_ready;
    }
    if (!m_host.is_device_present())
    {
        return core::error::device_removed;
    }
    if (count == 0U)
    {
        return core::error::ok;
    }

    const core::error range_err = check_range(lba, count);
    if (range_err != core::error::ok)
    {
        return range_err;
    }

    const std::size_t required_bytes =
        static_cast<std::size_t>(count) * static_cast<std::size_t>(kSectorSize);
    if (out.size() < required_bytes)
    {
        return core::error::invalid_argument;
    }

    const uint32_t dma_align = m_host.capabilities().dma_alignment_bytes;
    if (!is_pointer_aligned(out.data(), dma_align))
    {
        return core::error::alignment_error;
    }

    const uint32_t max_chunk = effective_max_blocks();
    uint32_t remaining = count;
    uint64_t cur_lba = lba;
    std::size_t offset = 0U;

    while (remaining > 0U)
    {
        const uint32_t chunk = min_u32(remaining, max_chunk);
        uint32_t addr = 0U;
        core::error err = encode_block_address(cur_lba, addr);
        if (err != core::error::ok)
        {
            return err;
        }

        const std::size_t chunk_bytes =
            static_cast<std::size_t>(chunk) * static_cast<std::size_t>(kSectorSize);
        mmc_data data{};
        data.read_buffer = out.subspan(offset, chunk_bytes);
        data.block_size = kSectorSize;
        data.block_count = chunk;
        data.is_write = false;

        mmc_response resp{};
        if (chunk == 1U)
        {
            const mmc_command cmd17{
                command_index::read_single_block, addr, response_type::r1, m_config.cmd_timeout_ms};
            err = m_host.send_data_command(cmd17, data, resp);
        }
        else
        {
            const mmc_command cmd23{command_index::set_block_count,
                                    cmd23_flags::make_arg(static_cast<uint16_t>(chunk), false),
                                    response_type::r1,
                                    m_config.cmd_timeout_ms};
            err = send_cmd_checked(cmd23, resp);
            if (err != core::error::ok)
            {
                return err;
            }

            const mmc_command cmd18{command_index::read_multiple_block,
                                    addr,
                                    response_type::r1,
                                    m_config.cmd_timeout_ms};
            resp = {};
            err = m_host.send_data_command(cmd18, data, resp);
        }

        if (err != core::error::ok)
        {
            (void)recover_from_error();
            return err;
        }

        const core::error r1_err = r1_status::to_atlas_error(resp.words[0]);
        if (r1_err != core::error::ok)
        {
            (void)recover_from_error();
            return r1_err;
        }

        cur_lba += chunk;
        offset += chunk_bytes;
        remaining -= chunk;
    }

    return core::error::ok;
}

core::error emmc_protocol::write_blocks(uint64_t lba,
                                        uint32_t count,
                                        std::span<const uint8_t> data,
                                        bool reliable_write) noexcept
{
    if (!m_initialized)
    {
        return core::error::device_not_ready;
    }
    if (!m_host.is_device_present())
    {
        return core::error::device_removed;
    }

    const core::error perm_err = check_write_allowed();
    if (perm_err != core::error::ok)
    {
        return perm_err;
    }

    if (reliable_write && !m_ext_csd.supports_reliable_write())
    {
        return core::error::unsupported;
    }

    if (count == 0U)
    {
        return core::error::ok;
    }

    const core::error range_err = check_range(lba, count);
    if (range_err != core::error::ok)
    {
        return range_err;
    }

    const std::size_t required_bytes =
        static_cast<std::size_t>(count) * static_cast<std::size_t>(kSectorSize);
    if (data.size() < required_bytes)
    {
        return core::error::invalid_argument;
    }

    const uint32_t dma_align = m_host.capabilities().dma_alignment_bytes;
    if (!is_pointer_aligned(data.data(), dma_align))
    {
        return core::error::alignment_error;
    }

    uint32_t max_chunk = effective_max_blocks();
    if (reliable_write)
    {
        max_chunk = min_u32(max_chunk, static_cast<uint32_t>(m_ext_csd.rel_wr_sec_c));
    }

    uint32_t remaining = count;
    uint64_t cur_lba = lba;
    std::size_t offset = 0U;

    while (remaining > 0U)
    {
        const uint32_t chunk = min_u32(remaining, max_chunk);
        uint32_t addr = 0U;
        core::error err = encode_block_address(cur_lba, addr);
        if (err != core::error::ok)
        {
            return err;
        }

        const std::size_t chunk_bytes =
            static_cast<std::size_t>(chunk) * static_cast<std::size_t>(kSectorSize);
        mmc_data xfer{};
        xfer.write_buffer = data.subspan(offset, chunk_bytes);
        xfer.block_size = kSectorSize;
        xfer.block_count = chunk;
        xfer.is_write = true;

        mmc_response resp{};
        if (chunk == 1U && !reliable_write)
        {
            const mmc_command cmd24{
                command_index::write_block, addr, response_type::r1, m_config.cmd_timeout_ms};
            err = m_host.send_data_command(cmd24, xfer, resp);
        }
        else
        {
            const mmc_command cmd23{command_index::set_block_count,
                                    cmd23_flags::make_arg(static_cast<uint16_t>(chunk), reliable_write),
                                    response_type::r1,
                                    m_config.cmd_timeout_ms};
            err = send_cmd_checked(cmd23, resp);
            if (err != core::error::ok)
            {
                return err;
            }

            const mmc_command cmd25{command_index::write_multiple_block,
                                    addr,
                                    response_type::r1,
                                    m_config.cmd_timeout_ms};
            resp = {};
            err = m_host.send_data_command(cmd25, xfer, resp);
        }

        if (err != core::error::ok)
        {
            (void)recover_from_error();
            return err;
        }

        const core::error r1_err = r1_status::to_atlas_error(resp.words[0]);
        if (r1_err != core::error::ok)
        {
            (void)recover_from_error();
            return r1_err;
        }

        err = poll_status_until_tran();
        if (err != core::error::ok)
        {
            (void)recover_from_error();
            return err;
        }

        cur_lba += chunk;
        offset += chunk_bytes;
        remaining -= chunk;
    }

    return core::error::ok;
}

core::error emmc_protocol::set_cache_enabled(bool enable) noexcept
{
    if (!m_initialized)
    {
        return core::error::device_not_ready;
    }
    if (!m_ext_csd.supports_cache())
    {
        return core::error::unsupported;
    }
    if (m_cache_enabled == enable)
    {
        return core::error::ok;
    }

    // Flush before disabling cache so dirty volatile data is not lost.
    if (!enable && m_cache_enabled)
    {
        const core::error flush_err = flush_cache();
        if (flush_err != core::error::ok)
        {
            return flush_err;
        }
    }

    const core::error err =
        switch_ext_csd(ext_csd_offset::cache_ctrl, enable ? 0x01U : 0x00U);
    if (err != core::error::ok)
    {
        return err;
    }

    m_cache_enabled = enable;
    m_ext_csd.cache_enabled = enable;
    return core::error::ok;
}

core::error emmc_protocol::flush_cache() noexcept
{
    if (!m_initialized)
    {
        return core::error::device_not_ready;
    }
    if (!m_host.is_device_present())
    {
        return core::error::device_removed;
    }
    if (!m_cache_enabled)
    {
        return poll_status_until_tran();
    }

    return switch_ext_csd(ext_csd_offset::flush_cache, 0x01U);
}

core::error emmc_protocol::select_partition(partition_access part) noexcept
{
    if (!m_initialized)
    {
        return core::error::device_not_ready;
    }
    const auto idx = static_cast<std::size_t>(part);
    if (idx >= m_partitions.size() || !m_partitions[idx].present)
    {
        return core::error::not_found;
    }
    if (m_active_partition == part)
    {
        return core::error::ok;
    }

    const uint8_t new_cfg =
        static_cast<uint8_t>((m_ext_csd.partition_config & 0xF8U) | static_cast<uint8_t>(part));
    const core::error err = switch_ext_csd(ext_csd_offset::partition_config, new_cfg);
    if (err != core::error::ok)
    {
        return err;
    }

    m_ext_csd.partition_config = new_cfg;
    m_active_partition = part;
    return core::error::ok;
}

core::error emmc_protocol::erase(uint64_t lba, uint32_t count, erase_mode mode) noexcept
{
    if (!m_initialized)
    {
        return core::error::device_not_ready;
    }
    if (!m_host.is_device_present())
    {
        return core::error::device_removed;
    }

    const core::error perm_err = check_write_allowed();
    if (perm_err != core::error::ok)
    {
        return perm_err;
    }

    if ((mode == erase_mode::trim || mode == erase_mode::discard) && !m_ext_csd.supports_trim())
    {
        return core::error::unsupported;
    }
    if (mode == erase_mode::discard && !m_ext_csd.supports_discard())
    {
        return core::error::unsupported;
    }

    if (count == 0U)
    {
        return core::error::ok;
    }

    const core::error range_err = check_range(lba, count);
    if (range_err != core::error::ok)
    {
        return range_err;
    }

    uint32_t start_addr = 0U;
    uint32_t end_addr = 0U;
    core::error err = encode_block_address(lba, start_addr);
    if (err != core::error::ok)
    {
        return err;
    }
    err = encode_block_address(lba + static_cast<uint64_t>(count) - 1ULL, end_addr);
    if (err != core::error::ok)
    {
        return err;
    }

    mmc_response resp{};
    const mmc_command cmd35{command_index::erase_group_start,
                            start_addr,
                            response_type::r1,
                            m_config.cmd_timeout_ms};
    err = send_cmd_checked(cmd35, resp);
    if (err != core::error::ok)
    {
        return err;
    }

    const mmc_command cmd36{
        command_index::erase_group_end, end_addr, response_type::r1, m_config.cmd_timeout_ms};
    err = send_cmd_checked(cmd36, resp);
    if (err != core::error::ok)
    {
        return err;
    }

    const mmc_command cmd38{command_index::erase,
                            static_cast<uint32_t>(mode),
                            response_type::r1b,
                            m_config.cmd_timeout_ms};
    err = send_cmd_checked(cmd38, resp);
    if (err != core::error::ok)
    {
        (void)recover_from_error();
        return err;
    }

    return poll_status_until_tran();
}

bool emmc_protocol::is_read_only() const noexcept
{
    if (m_csd.perm_write_protect || m_csd.tmp_write_protect)
    {
        return true;
    }
    if (is_protected_partition(m_active_partition) && !m_allow_protected_partition_writes)
    {
        return true;
    }
    return false;
}

uint64_t emmc_protocol::active_sector_count() const noexcept
{
    return m_partitions[static_cast<std::size_t>(m_active_partition)].sector_count;
}

uint64_t emmc_protocol::active_capacity_bytes() const noexcept
{
    return m_partitions[static_cast<std::size_t>(m_active_partition)].size_bytes;
}

partition_descriptor emmc_protocol::partition_info(partition_access part) const noexcept
{
    const auto idx = static_cast<std::size_t>(part);
    if (idx >= m_partitions.size())
    {
        return partition_descriptor{};
    }
    return m_partitions[idx];
}

uint32_t emmc_protocol::effective_max_blocks() const noexcept
{
    const mmc_host_capabilities caps = m_host.capabilities();
    uint32_t limit = (caps.max_blocks_per_transfer == 0U) ? 65535U : caps.max_blocks_per_transfer;
    limit = min_u32(limit, 65535U);
    if (m_config.max_transfer_blocks > 0U)
    {
        limit = min_u32(limit, m_config.max_transfer_blocks);
    }
    return (limit == 0U) ? 1U : limit;
}

core::error emmc_protocol::send_cmd_checked(const mmc_command& cmd, mmc_response& resp) noexcept
{
    resp = {};
    const core::error err = m_host.send_command(cmd, resp);
    if (err != core::error::ok)
    {
        return err;
    }
    if (cmd.resp_type == response_type::r1 || cmd.resp_type == response_type::r1b)
    {
        return r1_status::to_atlas_error(resp.words[0]);
    }
    return core::error::ok;
}

core::error emmc_protocol::encode_block_address(uint64_t lba, uint32_t& out_addr) const noexcept
{
    if (m_sector_addressed)
    {
        if (lba > 0xFFFFFFFFULL)
        {
            return core::error::out_of_range;
        }
        out_addr = static_cast<uint32_t>(lba);
        return core::error::ok;
    }

    const uint64_t byte_addr = lba * static_cast<uint64_t>(kSectorSize);
    if (byte_addr > 0xFFFFFFFFULL)
    {
        return core::error::out_of_range;
    }
    out_addr = static_cast<uint32_t>(byte_addr);
    return core::error::ok;
}

core::error emmc_protocol::check_write_allowed() const noexcept
{
    if (m_csd.perm_write_protect || m_csd.tmp_write_protect)
    {
        return core::error::read_only;
    }
    if (is_protected_partition(m_active_partition) && !m_allow_protected_partition_writes)
    {
        return core::error::permission_denied;
    }
    return core::error::ok;
}

core::error emmc_protocol::check_range(uint64_t lba, uint32_t count) const noexcept
{
    const uint64_t total_sectors = active_sector_count();
    if (lba > total_sectors || static_cast<uint64_t>(count) > (total_sectors - lba))
    {
        return core::error::out_of_range;
    }
    return core::error::ok;
}

void emmc_protocol::populate_partitions() noexcept
{
    uint64_t user_sectors = 0ULL;
    if (m_sector_addressed && m_ext_csd.sec_count > 0U)
    {
        user_sectors = static_cast<uint64_t>(m_ext_csd.sec_count);
    }
    else
    {
        user_sectors = m_csd.legacy_capacity_bytes / static_cast<uint64_t>(kSectorSize);
    }

    auto set_part = [this](partition_access id, uint64_t size_bytes) noexcept {
        auto& desc = m_partitions[static_cast<std::size_t>(id)];
        desc.id = id;
        desc.size_bytes = size_bytes;
        desc.sector_count = size_bytes / static_cast<uint64_t>(kSectorSize);
        desc.present = (desc.sector_count > 0ULL);
    };

    set_part(partition_access::user_area, user_sectors * static_cast<uint64_t>(kSectorSize));
    set_part(partition_access::boot1, m_ext_csd.boot_size_bytes);
    set_part(partition_access::boot2, m_ext_csd.boot_size_bytes);
    set_part(partition_access::rpmb, m_ext_csd.rpmb_size_bytes);
    set_part(partition_access::gp1, m_ext_csd.gp_size_bytes[0]);
    set_part(partition_access::gp2, m_ext_csd.gp_size_bytes[1]);
    set_part(partition_access::gp3, m_ext_csd.gp_size_bytes[2]);
    set_part(partition_access::gp4, m_ext_csd.gp_size_bytes[3]);
}

} // namespace atlas::mmc
