// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file sim_emmc_device.hpp
/// @brief Deterministic register-independent simulated eMMC device & host controller.

#pragma once

#include "atlas/core/byte_order.hpp"
#include "atlas/mmc/mmc_host_controller.hpp"
#include "atlas/mmc/mmc_types.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

namespace atlas::mmc::test
{

struct sim_emmc_profile
{
    uint32_t user_backing_sectors{512U};
    /// If non-zero, overrides EXT_CSD SEC_COUNT to simulate large capacities (e.g. 64 GiB).
    uint32_t reported_sec_count{0U};
    bool sector_addressed{true};
    uint8_t boot_size_mult{1U}; ///< 128 KiB * mult (256 sectors when mult=1)
    uint8_t rpmb_size_mult{1U}; ///< 128 KiB * mult
    uint8_t hc_erase_grp_size{1U};
    uint8_t hc_wp_grp_size{1U};
    uint32_t gp1_mult{0U};
    uint32_t ocr_busy_polls{3U};
    uint32_t prg_busy_polls{2U};
    uint8_t ext_csd_rev{8U}; ///< eMMC 5.1
    uint8_t device_type{device_type_bits::hs_26mhz | device_type_bits::hs_52mhz |
                        device_type_bits::hs_ddr_52mhz_1v8_3v |
                        device_type_bits::hs200_200mhz_1v8 | device_type_bits::hs400_200mhz_1v8};
    uint32_t cache_size_kib{1024U};
    uint8_t rel_wr_sec_c{8U};
    uint8_t sec_feature_support{sec_feature_bits::sec_er_en | sec_feature_bits::sec_gb_cl_en};
    uint8_t erased_mem_cont{0x00U};
    bool perm_write_protect{false};
    bool tmp_write_protect{false};
    mmc_host_capabilities host_caps{
        kHs400ClockMaxHz, 65535U, 4U, true, true, true, true, true, true, false};
};

struct cmd_record
{
    command_index index{command_index::go_idle_state};
    uint32_t argument{0U};
};

enum class bus_event_kind : uint8_t
{
    set_voltage = 0U,
    set_width = 1U,
    set_timing = 2U,
    set_clock = 3U,
    execute_tuning = 4U,
    cmd6_switch = 5U,
};

struct bus_event
{
    bus_event_kind kind{bus_event_kind::set_clock};
    uint32_t param1{0U};
    uint32_t param2{0U};
};

class sim_emmc_device final : public mmc_host_controller
{
public:
    explicit sim_emmc_device(const sim_emmc_profile& profile = {})
        : m_profile(profile)
    {
        init_backing_storage();
        build_registers();
    }

    ~sim_emmc_device() = default;

    // ── mmc_host_controller implementation ───────────────────────

    [[nodiscard]] mmc_host_capabilities capabilities() const noexcept override
    {
        return m_profile.host_caps;
    }

    [[nodiscard]] core::error reset() noexcept override
    {
        ++reset_count;
        m_state = card_state::idle;
        m_ocr_polls = 0U;
        m_prg_polls_remaining = 0U;
        m_pending_block_count = 0U;
        m_pending_reliable_write = false;
        m_erase_start_valid = false;
        m_erase_end_valid = false;
        m_sticky_r1_errors = 0U;
        return core::error::ok;
    }

    [[nodiscard]] core::error set_clock_hz(uint32_t hz) noexcept override
    {
        current_clock_hz = hz;
        bus_events.push_back({bus_event_kind::set_clock, hz, 0U});
        return core::error::ok;
    }

    [[nodiscard]] core::error set_bus_width(bus_width width) noexcept override
    {
        host_bus_width = width;
        bus_events.push_back({bus_event_kind::set_width, static_cast<uint32_t>(width), 0U});
        return core::error::ok;
    }

    [[nodiscard]] core::error set_timing_mode(timing_mode mode) noexcept override
    {
        host_timing = mode;
        bus_events.push_back({bus_event_kind::set_timing, static_cast<uint32_t>(mode), 0U});
        return core::error::ok;
    }

    [[nodiscard]] core::error set_signal_voltage(signal_voltage voltage) noexcept override
    {
        host_voltage = voltage;
        bus_events.push_back({bus_event_kind::set_voltage, static_cast<uint32_t>(voltage), 0U});
        return core::error::ok;
    }

    [[nodiscard]] core::error execute_tuning(timing_mode mode) noexcept override
    {
        bus_events.push_back({bus_event_kind::execute_tuning, static_cast<uint32_t>(mode), 0U});
        ++tuning_count;
        if (m_inject_tuning_error != core::error::ok)
        {
            const core::error err = m_inject_tuning_error;
            m_inject_tuning_error = core::error::ok;
            return err;
        }
        return core::error::ok;
    }

    void delay_us(uint32_t us) noexcept override
    {
        total_delay_us += us;
    }

    [[nodiscard]] bool is_device_present() const noexcept override
    {
        return m_present;
    }

    [[nodiscard]] core::error send_command(const mmc_command& cmd,
                                           mmc_response& resp) noexcept override
    {
        cmd_history.push_back(cmd.index);
        cmd_records.push_back({cmd.index, cmd.argument});
        if (!m_present)
        {
            return core::error::device_removed;
        }
        if (m_inject_cmd_error != core::error::ok)
        {
            const core::error err = m_inject_cmd_error;
            m_inject_cmd_error = core::error::ok;
            return err;
        }

        resp = {};

        if (m_has_targeted_r1_error && cmd.index == m_targeted_r1_cmd)
        {
            m_has_targeted_r1_error = false;
            const uint32_t bits = m_targeted_r1_bits;
            m_targeted_r1_bits = 0U;
            resp.words[0] = make_r1(bits);
            return core::error::ok;
        }

        switch (cmd.index)
        {
            case command_index::go_idle_state:
                m_state = card_state::idle;
                m_ocr_polls = 0U;
                m_prg_polls_remaining = 0U;
                m_pending_block_count = 0U;
                m_pending_reliable_write = false;
                m_sticky_r1_errors = 0U;
                return core::error::ok;

            case command_index::send_op_cond:
                if (m_state != card_state::idle && m_state != card_state::ready)
                {
                    resp.words[0] = make_r1(r1_status::illegal_command);
                    return core::error::ok;
                }
                ++m_ocr_polls;
                if (m_ocr_polls >= m_profile.ocr_busy_polls)
                {
                    m_state = card_state::ready;
                    resp.words[0] = m_ocr | ocr_bits::busy_ready;
                }
                else
                {
                    resp.words[0] = m_ocr & ~ocr_bits::busy_ready;
                }
                return core::error::ok;

            case command_index::all_send_cid:
                if (m_state != card_state::ready)
                {
                    resp.words[0] = make_r1(r1_status::illegal_command);
                    return core::error::ok;
                }
                m_state = card_state::ident;
                resp.words = m_cid_words;
                return core::error::ok;

            case command_index::set_relative_addr:
                if (m_state != card_state::ident)
                {
                    resp.words[0] = make_r1(r1_status::illegal_command);
                    return core::error::ok;
                }
                m_rca = static_cast<uint16_t>(cmd.argument >> 16U);
                m_state = card_state::stby;
                resp.words[0] = make_r1(0U);
                return core::error::ok;

            case command_index::send_csd:
                if (m_state != card_state::stby ||
                    static_cast<uint16_t>(cmd.argument >> 16U) != m_rca)
                {
                    resp.words[0] = make_r1(r1_status::illegal_command);
                    return core::error::ok;
                }
                resp.words = m_csd_words;
                return core::error::ok;

            case command_index::send_cid:
                if (m_state != card_state::stby ||
                    static_cast<uint16_t>(cmd.argument >> 16U) != m_rca)
                {
                    resp.words[0] = make_r1(r1_status::illegal_command);
                    return core::error::ok;
                }
                resp.words = m_cid_words;
                return core::error::ok;

            case command_index::select_card:
            {
                const uint16_t arg_rca = static_cast<uint16_t>(cmd.argument >> 16U);
                if (arg_rca == m_rca && m_state == card_state::stby)
                {
                    m_state = card_state::tran;
                    resp.words[0] = make_r1(0U);
                    return core::error::ok;
                }
                if (arg_rca == 0U && m_state == card_state::tran)
                {
                    m_state = card_state::stby;
                    resp.words[0] = make_r1(0U);
                    return core::error::ok;
                }
                resp.words[0] = make_r1(r1_status::illegal_command);
                return core::error::ok;
            }

            case command_index::send_status:
            {
                if (m_state == card_state::prg)
                {
                    if (m_prg_polls_remaining > 0U)
                    {
                        --m_prg_polls_remaining;
                    }
                    if (m_prg_polls_remaining == 0U)
                    {
                        m_state = card_state::tran;
                    }
                }
                uint32_t extra = m_sticky_r1_errors;
                m_sticky_r1_errors = 0U;
                if (m_inject_r1_error != 0U)
                {
                    extra |= m_inject_r1_error;
                    m_inject_r1_error = 0U;
                }
                resp.words[0] = make_r1(extra);
                return core::error::ok;
            }

            case command_index::stop_transmission:
                ++cmd12_count;
                if (m_state == card_state::data || m_state == card_state::rcv ||
                    m_state == card_state::prg)
                {
                    m_state = card_state::tran;
                    m_prg_polls_remaining = 0U;
                    m_pending_block_count = 0U;
                    m_pending_reliable_write = false;
                    resp.words[0] = make_r1(0U);
                    return core::error::ok;
                }
                resp.words[0] = make_r1(r1_status::illegal_command);
                return core::error::ok;

            case command_index::set_blocklen:
                if (m_state != card_state::tran)
                {
                    resp.words[0] = make_r1(r1_status::illegal_command);
                    return core::error::ok;
                }
                if (cmd.argument != kSectorSize)
                {
                    resp.words[0] = make_r1(r1_status::block_len_error);
                    return core::error::ok;
                }
                resp.words[0] = make_r1(0U);
                return core::error::ok;

            case command_index::set_block_count:
                if (m_state != card_state::tran)
                {
                    resp.words[0] = make_r1(r1_status::illegal_command);
                    return core::error::ok;
                }
                m_pending_block_count = cmd.argument & cmd23_flags::block_count_mask;
                m_pending_reliable_write = (cmd.argument & cmd23_flags::reliable_write) != 0U;
                resp.words[0] = make_r1(0U);
                return core::error::ok;

            case command_index::switch_cmd:
                return handle_switch(cmd.argument, resp);

            case command_index::erase_group_start:
                if (m_state != card_state::tran)
                {
                    resp.words[0] = make_r1(r1_status::illegal_command);
                    return core::error::ok;
                }
                m_erase_start = decode_address(cmd.argument);
                m_erase_start_valid = true;
                m_erase_end_valid = false;
                resp.words[0] = make_r1(0U);
                return core::error::ok;

            case command_index::erase_group_end:
                if (m_state != card_state::tran || !m_erase_start_valid)
                {
                    resp.words[0] = make_r1(r1_status::erase_seq_error);
                    return core::error::ok;
                }
                m_erase_end = decode_address(cmd.argument);
                m_erase_end_valid = true;
                resp.words[0] = make_r1(0U);
                return core::error::ok;

            case command_index::erase:
                return handle_erase(cmd.argument, resp);

            default:
                resp.words[0] = make_r1(r1_status::illegal_command);
                return core::error::ok;
        }
    }

    [[nodiscard]] core::error send_data_command(const mmc_command& cmd,
                                                const mmc_data& data,
                                                mmc_response& resp) noexcept override
    {
        cmd_history.push_back(cmd.index);
        cmd_records.push_back({cmd.index, cmd.argument});
        if (!m_present)
        {
            return core::error::device_removed;
        }
        if (m_inject_cmd_error != core::error::ok)
        {
            const core::error err = m_inject_cmd_error;
            m_inject_cmd_error = core::error::ok;
            return err;
        }
        if (m_inject_stuck_error != core::error::ok)
        {
            m_state = m_inject_stuck_state;
            const core::error err = m_inject_stuck_error;
            m_inject_stuck_error = core::error::ok;
            return err;
        }

        resp = {};

        if (m_has_targeted_r1_error && cmd.index == m_targeted_r1_cmd)
        {
            m_has_targeted_r1_error = false;
            const uint32_t bits = m_targeted_r1_bits;
            m_targeted_r1_bits = 0U;
            resp.words[0] = make_r1(bits);
            return core::error::ok;
        }

        if (m_inject_r1_error != 0U)
        {
            const uint32_t bits = m_inject_r1_error;
            m_inject_r1_error = 0U;
            resp.words[0] = make_r1(bits);
            return core::error::ok;
        }

        if (m_state != card_state::tran)
        {
            resp.words[0] = make_r1(r1_status::illegal_command);
            return core::error::ok;
        }

        if (cmd.index == command_index::send_ext_csd)
        {
            if (data.is_write || data.read_buffer.size() < kExtCsdSize)
            {
                return core::error::invalid_argument;
            }
            std::memcpy(data.read_buffer.data(), m_ext_csd.data(), kExtCsdSize);
            resp.words[0] = make_r1(0U);
            return core::error::ok;
        }

        const uint64_t lba = decode_address(cmd.argument);
        auto& part = m_storage[static_cast<std::size_t>(m_active_partition)];

        if (cmd.index == command_index::read_single_block ||
            cmd.index == command_index::read_multiple_block)
        {
            if (data.is_write)
            {
                return core::error::invalid_argument;
            }
            if (cmd.index == command_index::read_multiple_block && m_pending_block_count > 0U &&
                m_pending_block_count != data.block_count)
            {
                return core::error::invalid_argument;
            }
            if (lba + data.block_count > part.sector_count())
            {
                resp.words[0] = make_r1(r1_status::address_out_of_range);
                return core::error::ok;
            }

            for (uint32_t i = 0U; i < data.block_count; ++i)
            {
                const uint64_t sec = lba + i;
                const std::size_t src_off = static_cast<std::size_t>(sec) * kSectorSize;
                const std::size_t dst_off = static_cast<std::size_t>(i) * kSectorSize;
                const auto& src = part.dirty[sec] ? part.volatile_buf : part.persistent;
                std::memcpy(data.read_buffer.data() + dst_off, src.data() + src_off, kSectorSize);
            }
            m_pending_block_count = 0U;
            m_pending_reliable_write = false;
            resp.words[0] = make_r1(0U);
            return core::error::ok;
        }

        if (cmd.index == command_index::write_block ||
            cmd.index == command_index::write_multiple_block)
        {
            if (!data.is_write)
            {
                return core::error::invalid_argument;
            }
            if (m_profile.perm_write_protect || m_profile.tmp_write_protect)
            {
                resp.words[0] = make_r1(r1_status::wp_violation);
                return core::error::ok;
            }
            if (cmd.index == command_index::write_multiple_block && m_pending_block_count > 0U &&
                m_pending_block_count != data.block_count)
            {
                return core::error::invalid_argument;
            }
            if (lba + data.block_count > part.sector_count())
            {
                resp.words[0] = make_r1(r1_status::address_out_of_range);
                return core::error::ok;
            }

            const bool reliable =
                (cmd.index == command_index::write_multiple_block) && m_pending_reliable_write;
            if (reliable)
            {
                ++reliable_write_count;
            }

            const bool cache_on = (m_ext_csd[ext_csd_offset::cache_ctrl] & 0x01U) != 0U;
            for (uint32_t i = 0U; i < data.block_count; ++i)
            {
                const uint64_t sec = lba + i;
                const std::size_t dst_off = static_cast<std::size_t>(sec) * kSectorSize;
                const std::size_t src_off = static_cast<std::size_t>(i) * kSectorSize;
                if (cache_on && !reliable)
                {
                    std::memcpy(part.volatile_buf.data() + dst_off,
                                data.write_buffer.data() + src_off,
                                kSectorSize);
                    part.dirty[sec] = 1U;
                }
                else
                {
                    std::memcpy(part.persistent.data() + dst_off,
                                data.write_buffer.data() + src_off,
                                kSectorSize);
                    part.dirty[sec] = 0U;
                }
            }

            m_pending_block_count = 0U;
            m_pending_reliable_write = false;
            enter_prg();
            resp.words[0] = make_r1(0U);
            return core::error::ok;
        }

        resp.words[0] = make_r1(r1_status::illegal_command);
        return core::error::ok;
    }

    // ── Simulation & Fault Injection Controls ────────────────────

    /// Simulate sudden power loss: discards all unflushed volatile cache sectors and resets state.
    void simulate_power_loss() noexcept
    {
        for (auto& part : m_storage)
        {
            std::fill(part.dirty.begin(), part.dirty.end(), 0U);
            part.volatile_buf = part.persistent;
        }
        m_ext_csd[ext_csd_offset::cache_ctrl] = 0U;
        m_ext_csd[ext_csd_offset::bus_width] = 0U;
        m_ext_csd[ext_csd_offset::hs_timing] = 0U;
        m_ext_csd[ext_csd_offset::partition_config] &= 0xF8U;
        m_active_partition = partition_access::user_area;
        m_state = card_state::idle;
        m_ocr_polls = 0U;
        m_prg_polls_remaining = 0U;
    }

    void set_present(bool present) noexcept { m_present = present; }
    void inject_next_cmd_error(core::error err) noexcept { m_inject_cmd_error = err; }
    void inject_next_r1_error(uint32_t r1_bits) noexcept { m_inject_r1_error = r1_bits; }
    void inject_targeted_r1_error(command_index cmd, uint32_t r1_bits) noexcept
    {
        m_has_targeted_r1_error = true;
        m_targeted_r1_cmd = cmd;
        m_targeted_r1_bits = r1_bits;
    }
    void inject_next_tuning_error(core::error err) noexcept { m_inject_tuning_error = err; }
    void inject_mid_transfer_stuck(card_state stuck_state, core::error err) noexcept
    {
        m_inject_stuck_state = stuck_state;
        m_inject_stuck_error = err;
    }

    void load_golden_descriptors(const std::array<uint32_t, 4U>& cid_words,
                                 const std::array<uint32_t, 4U>& csd_words,
                                 const std::array<uint8_t, kExtCsdSize>& ext_csd) noexcept
    {
        m_cid_words = cid_words;
        m_csd_words = csd_words;
        m_ext_csd = ext_csd;
    }

    [[nodiscard]] card_state current_state() const noexcept { return m_state; }
    [[nodiscard]] partition_access current_partition() const noexcept { return m_active_partition; }
    [[nodiscard]] const std::array<uint8_t, kExtCsdSize>& raw_ext_csd() const noexcept
    {
        return m_ext_csd;
    }

    // Observable telemetry
    std::vector<command_index> cmd_history{};
    std::vector<cmd_record> cmd_records{};
    std::vector<bus_event> bus_events{};
    uint32_t reset_count{0U};
    uint32_t current_clock_hz{0U};
    bus_width host_bus_width{bus_width::bits_1};
    timing_mode host_timing{timing_mode::legacy};
    signal_voltage host_voltage{signal_voltage::v3_3};
    uint32_t tuning_count{0U};
    uint32_t cmd12_count{0U};
    uint32_t reliable_write_count{0U};
    uint32_t flush_count{0U};
    uint32_t erase_count{0U};
    uint32_t trim_count{0U};
    uint32_t discard_count{0U};
    uint64_t total_delay_us{0U};

private:
    struct partition_storage
    {
        std::vector<uint8_t> persistent{};
        std::vector<uint8_t> volatile_buf{};
        std::vector<uint8_t> dirty{};

        [[nodiscard]] uint64_t sector_count() const noexcept
        {
            return persistent.size() / kSectorSize;
        }

        void resize_sectors(uint32_t sectors, uint8_t fill_byte)
        {
            persistent.assign(static_cast<std::size_t>(sectors) * kSectorSize, fill_byte);
            volatile_buf = persistent;
            dirty.assign(sectors, 0U);
        }
    };

    void init_backing_storage()
    {
        m_storage[static_cast<std::size_t>(partition_access::user_area)].resize_sectors(
            m_profile.user_backing_sectors, m_profile.erased_mem_cont);

        const uint32_t boot_sectors =
            static_cast<uint32_t>(m_profile.boot_size_mult) * 256U; // 128 KiB / 512B
        m_storage[static_cast<std::size_t>(partition_access::boot1)].resize_sectors(
            boot_sectors, m_profile.erased_mem_cont);
        m_storage[static_cast<std::size_t>(partition_access::boot2)].resize_sectors(
            boot_sectors, m_profile.erased_mem_cont);

        const uint32_t rpmb_sectors = static_cast<uint32_t>(m_profile.rpmb_size_mult) * 256U;
        m_storage[static_cast<std::size_t>(partition_access::rpmb)].resize_sectors(
            rpmb_sectors, m_profile.erased_mem_cont);

        const uint32_t gp1_sectors =
            m_profile.gp1_mult * static_cast<uint32_t>(m_profile.hc_erase_grp_size) *
            static_cast<uint32_t>(m_profile.hc_wp_grp_size) * 1024U; // 512 KiB / 512B = 1024
        m_storage[static_cast<std::size_t>(partition_access::gp1)].resize_sectors(
            gp1_sectors, m_profile.erased_mem_cont);
    }

    void build_registers()
    {
        m_ocr = ocr_bits::voltage_2v7_3v6 | ocr_bits::voltage_1v7_1v95 |
                (m_profile.sector_addressed ? ocr_bits::access_mode_sector
                                            : ocr_bits::access_mode_byte);

        // CID: MID=0x15, CBX=1 (BGA), OEM=0x01, PNM="ATLAS5", PRV=0x10, PSN=0xA1B2C3D4, MDT=0x39 (Mar, 2006)
        m_cid_words = {
            0x15010141U, // MID=0x15, CBX=1, OEM=0x01, 'A'
            0x544C4153U, // "TLAS"
            0x3510A1B2U, // '5', PRV=0x10, PSN[31:16]=0xA1B2
            0xC3D43901U, // PSN[15:0]=0xC3D4, MDT=0x39, CRC+stop
        };

        // CSD: CSD_STRUCTURE=3 (EXT_CSD), SPEC_VERS=4 (v4.x/5.x), READ_BL_LEN=9 (512B),
        // C_SIZE / C_SIZE_MULT for legacy capacity when not sector-addressed.
        uint32_t w0 = (3U << 30U) | (4U << 26U);
        uint32_t w1 = (9U << 16U); // READ_BL_LEN = 9 (bits [83:80] -> word1 [19:16])
        uint32_t w2 = 0U;
        uint32_t w3 = 0x00000001U;

        if (!m_profile.sector_addressed)
        {
            // Encode exact user_backing_sectors using C_SIZE_MULT=0 (mult=4) so block_nr = (c_size+1)*4.
            const uint32_t c_size =
                (m_profile.user_backing_sectors >= 4U) ? (m_profile.user_backing_sectors / 4U - 1U) : 0U;
            // C_SIZE is bits [73:62]: bits [73:64] in w1[9:0], bits [63:62] in w2[31:30].
            w1 |= (c_size >> 2U) & 0x3FFU;
            w2 |= (c_size & 0x03U) << 30U;
        }
        else
        {
            // C_SIZE = 0xFFF (indicates >2GiB, capacity in EXT_CSD).
            w1 |= 0x3FFU;
            w2 |= (0x03U << 30U);
        }

        if (m_profile.perm_write_protect)
        {
            w3 |= (1U << 13U);
        }
        if (m_profile.tmp_write_protect)
        {
            w3 |= (1U << 12U);
        }
        m_csd_words = {w0, w1, w2, w3};

        // EXT_CSD
        m_ext_csd.fill(0U);
        m_ext_csd[ext_csd_offset::ext_csd_rev] = m_profile.ext_csd_rev;
        m_ext_csd[ext_csd_offset::csd_structure] = 2U;
        m_ext_csd[ext_csd_offset::device_type] = m_profile.device_type;
        m_ext_csd[ext_csd_offset::strobe_support] = 1U;
        m_ext_csd[ext_csd_offset::erased_mem_cont] = m_profile.erased_mem_cont;
        m_ext_csd[ext_csd_offset::rel_wr_sec_c] = m_profile.rel_wr_sec_c;
        m_ext_csd[ext_csd_offset::sec_feature_support] = m_profile.sec_feature_support;
        m_ext_csd[ext_csd_offset::boot_size_mult] = m_profile.boot_size_mult;
        m_ext_csd[ext_csd_offset::rpmb_size_mult] = m_profile.rpmb_size_mult;
        m_ext_csd[ext_csd_offset::hc_erase_grp_size] = m_profile.hc_erase_grp_size;
        m_ext_csd[ext_csd_offset::hc_wp_grp_size] = m_profile.hc_wp_grp_size;
        m_ext_csd[ext_csd_offset::generic_cmd6_time] = 5U; // 50ms
        m_ext_csd[ext_csd_offset::partitioning_support] = 0x01U;
        m_ext_csd[ext_csd_offset::pre_eol_info] = 0x01U; // Normal
        m_ext_csd[ext_csd_offset::device_life_time_est_typ_a] = 0x01U;
        m_ext_csd[ext_csd_offset::device_life_time_est_typ_b] = 0x01U;

        const uint32_t sec_cnt = (m_profile.reported_sec_count > 0U)
                                     ? m_profile.reported_sec_count
                                     : (m_profile.sector_addressed ? m_profile.user_backing_sectors : 0U);
        (void)core::store_le32(m_ext_csd, ext_csd_offset::sec_count, sec_cnt);
        (void)core::store_le32(m_ext_csd, ext_csd_offset::cache_size, m_profile.cache_size_kib);

        // GP1 size mult (3 bytes LE)
        m_ext_csd[ext_csd_offset::gp_size_mult_1] = static_cast<uint8_t>(m_profile.gp1_mult & 0xFFU);
        m_ext_csd[ext_csd_offset::gp_size_mult_1 + 1U] =
            static_cast<uint8_t>((m_profile.gp1_mult >> 8U) & 0xFFU);
        m_ext_csd[ext_csd_offset::gp_size_mult_1 + 2U] =
            static_cast<uint8_t>((m_profile.gp1_mult >> 16U) & 0xFFU);
    }

    [[nodiscard]] uint64_t decode_address(uint32_t arg) const noexcept
    {
        return m_profile.sector_addressed ? static_cast<uint64_t>(arg)
                                          : (static_cast<uint64_t>(arg) / kSectorSize);
    }

    [[nodiscard]] uint32_t make_r1(uint32_t error_bits) const noexcept
    {
        uint32_t r1 = r1_status::encode_state(m_state) | error_bits;
        if (m_state == card_state::tran || m_state == card_state::stby)
        {
            r1 |= r1_status::ready_for_data;
        }
        return r1;
    }

    void enter_prg() noexcept
    {
        if (m_profile.prg_busy_polls > 0U)
        {
            m_state = card_state::prg;
            m_prg_polls_remaining = m_profile.prg_busy_polls;
        }
        else
        {
            m_state = card_state::tran;
            m_prg_polls_remaining = 0U;
        }
    }

    [[nodiscard]] core::error handle_switch(uint32_t arg, mmc_response& resp) noexcept
    {
        if (m_state != card_state::tran)
        {
            resp.words[0] = make_r1(r1_status::illegal_command);
            return core::error::ok;
        }

        const auto access = static_cast<switch_access>((arg >> 24U) & 0x03U);
        const auto index = static_cast<uint8_t>((arg >> 16U) & 0xFFU);
        const auto value = static_cast<uint8_t>((arg >> 8U) & 0xFFU);
        bus_events.push_back(
            {bus_event_kind::cmd6_switch, static_cast<uint32_t>(index), static_cast<uint32_t>(value)});

        if (access != switch_access::write_byte)
        {
            m_sticky_r1_errors |= r1_status::switch_error;
            resp.words[0] = make_r1(0U);
            return core::error::ok;
        }

        switch (index)
        {
            case ext_csd_offset::bus_width:
                if (value != 0U && value != 1U && value != 2U && value != 5U && value != 6U)
                {
                    m_sticky_r1_errors |= r1_status::switch_error;
                }
                else
                {
                    m_ext_csd[index] = value;
                }
                break;

            case ext_csd_offset::hs_timing:
                if (value > 3U)
                {
                    m_sticky_r1_errors |= r1_status::switch_error;
                }
                else
                {
                    m_ext_csd[index] = value;
                }
                break;

            case ext_csd_offset::cache_ctrl:
                if (m_profile.cache_size_kib == 0U || value > 1U)
                {
                    m_sticky_r1_errors |= r1_status::switch_error;
                }
                else
                {
                    m_ext_csd[index] = value;
                }
                break;

            case ext_csd_offset::flush_cache:
                if (value == 1U)
                {
                    ++flush_count;
                    for (auto& part : m_storage)
                    {
                        for (std::size_t s = 0U; s < part.dirty.size(); ++s)
                        {
                            if (part.dirty[s] != 0U)
                            {
                                const std::size_t off = s * kSectorSize;
                                std::memcpy(part.persistent.data() + off,
                                            part.volatile_buf.data() + off,
                                            kSectorSize);
                                part.dirty[s] = 0U;
                            }
                        }
                    }
                }
                break;

            case ext_csd_offset::partition_config:
            {
                const auto part_id = static_cast<partition_access>(value & 0x07U);
                if (m_storage[static_cast<std::size_t>(part_id)].sector_count() == 0ULL)
                {
                    m_sticky_r1_errors |= r1_status::switch_error;
                }
                else
                {
                    m_ext_csd[index] = value;
                    m_active_partition = part_id;
                }
                break;
            }

            default:
                m_sticky_r1_errors |= r1_status::switch_error;
                break;
        }

        enter_prg();
        resp.words[0] = make_r1(0U);
        return core::error::ok;
    }

    [[nodiscard]] core::error handle_erase(uint32_t arg, mmc_response& resp) noexcept
    {
        if (m_state != card_state::tran || !m_erase_start_valid || !m_erase_end_valid)
        {
            resp.words[0] = make_r1(r1_status::erase_seq_error);
            return core::error::ok;
        }

        m_erase_start_valid = false;
        m_erase_end_valid = false;

        auto& part = m_storage[static_cast<std::size_t>(m_active_partition)];
        if (m_erase_end < m_erase_start || m_erase_end >= part.sector_count())
        {
            resp.words[0] = make_r1(r1_status::erase_param);
            return core::error::ok;
        }

        const auto mode = static_cast<erase_mode>(arg);
        if (mode == erase_mode::trim)
        {
            ++trim_count;
        }
        else if (mode == erase_mode::discard)
        {
            ++discard_count;
        }
        else
        {
            ++erase_count;
        }

        for (uint64_t sec = m_erase_start; sec <= m_erase_end; ++sec)
        {
            const std::size_t off = static_cast<std::size_t>(sec) * kSectorSize;
            std::memset(part.persistent.data() + off, m_profile.erased_mem_cont, kSectorSize);
            std::memset(part.volatile_buf.data() + off, m_profile.erased_mem_cont, kSectorSize);
            part.dirty[sec] = 0U;
        }

        enter_prg();
        resp.words[0] = make_r1(0U);
        return core::error::ok;
    }

    sim_emmc_profile m_profile{};
    card_state m_state{card_state::idle};
    uint16_t m_rca{0U};
    uint32_t m_ocr{0U};
    uint32_t m_ocr_polls{0U};
    uint32_t m_prg_polls_remaining{0U};
    uint32_t m_pending_block_count{0U};
    bool m_pending_reliable_write{false};
    uint64_t m_erase_start{0ULL};
    uint64_t m_erase_end{0ULL};
    bool m_erase_start_valid{false};
    bool m_erase_end_valid{false};
    uint32_t m_sticky_r1_errors{0U};
    bool m_present{true};
    partition_access m_active_partition{partition_access::user_area};
    std::array<uint32_t, 4U> m_cid_words{};
    std::array<uint32_t, 4U> m_csd_words{};
    std::array<uint8_t, kExtCsdSize> m_ext_csd{};
    std::array<partition_storage, 8U> m_storage{};

    core::error m_inject_cmd_error{core::error::ok};
    uint32_t m_inject_r1_error{0U};
    bool m_has_targeted_r1_error{false};
    command_index m_targeted_r1_cmd{command_index::go_idle_state};
    uint32_t m_targeted_r1_bits{0U};
    core::error m_inject_tuning_error{core::error::ok};
    card_state m_inject_stuck_state{card_state::tran};
    core::error m_inject_stuck_error{core::error::ok};
};

} // namespace atlas::mmc::test
