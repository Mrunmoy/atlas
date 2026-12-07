// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file mmc_types.hpp
/// @brief JEDEC JESD84-B51 (eMMC 5.1) protocol constants, registers, and parsed descriptors.

#pragma once

#include "atlas/core/byte_order.hpp"
#include "atlas/core/error.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace atlas::mmc
{

inline constexpr uint32_t kSectorSize = 512U;
inline constexpr std::size_t kExtCsdSize = 512U;
inline constexpr uint16_t kDefaultRca = 0x0001U;
inline constexpr uint32_t kInitClockMaxHz = 400000U;
inline constexpr uint32_t kLegacyClockMaxHz = 26000000U;
inline constexpr uint32_t kHighSpeedClockMaxHz = 52000000U;
inline constexpr uint32_t kHs200ClockMaxHz = 200000000U;
inline constexpr uint32_t kHs400ClockMaxHz = 200000000U;

/// OCR register bit definitions (JESD84-B51 §7.1).
namespace ocr_bits
{
inline constexpr uint32_t busy_ready = 1U << 31U;
inline constexpr uint32_t access_mode_mask = 0x60000000U;
inline constexpr uint32_t access_mode_byte = 0x00000000U;
inline constexpr uint32_t access_mode_sector = 0x40000000U;
inline constexpr uint32_t voltage_2v7_3v6 = 0x00FF8000U;
inline constexpr uint32_t voltage_1v7_1v95 = 0x00000080U;
inline constexpr uint32_t default_host_ocr = access_mode_sector | voltage_2v7_3v6 | voltage_1v7_1v95;
} // namespace ocr_bits

/// JEDEC JESD84-B51 command indices.
enum class command_index : uint8_t
{
    go_idle_state = 0U,        ///< CMD0
    send_op_cond = 1U,         ///< CMD1
    all_send_cid = 2U,         ///< CMD2
    set_relative_addr = 3U,    ///< CMD3
    switch_cmd = 6U,           ///< CMD6
    select_card = 7U,          ///< CMD7
    send_ext_csd = 8U,         ///< CMD8
    send_csd = 9U,             ///< CMD9
    send_cid = 10U,            ///< CMD10
    stop_transmission = 12U,   ///< CMD12
    send_status = 13U,         ///< CMD13
    set_blocklen = 16U,        ///< CMD16
    read_single_block = 17U,   ///< CMD17
    read_multiple_block = 18U, ///< CMD18
    send_tuning_block = 21U,   ///< CMD21 (HS200 tuning)
    set_block_count = 23U,     ///< CMD23
    write_block = 24U,         ///< CMD24
    write_multiple_block = 25U,///< CMD25
    erase_group_start = 35U,   ///< CMD35
    erase_group_end = 36U,     ///< CMD36
    erase = 38U,               ///< CMD38
};

/// Expected response format for an MMC command.
enum class response_type : uint8_t
{
    none = 0U,
    r1 = 1U,
    r1b = 2U,
    r2 = 3U,
    r3 = 4U,
};

/// Device state encoded in R1[12:9] (JESD84-B51 §6.13).
enum class card_state : uint8_t
{
    idle = 0U,
    ready = 1U,
    ident = 2U,
    stby = 3U,
    tran = 4U,
    data = 5U,
    rcv = 6U,
    prg = 7U,
    dis = 8U,
    btst = 9U,
    slp = 10U,
};

/// R1 card status bit definitions (JESD84-B51 §6.13).
namespace r1_status
{
inline constexpr uint32_t address_out_of_range = 1U << 31U;
inline constexpr uint32_t address_misalign = 1U << 30U;
inline constexpr uint32_t block_len_error = 1U << 29U;
inline constexpr uint32_t erase_seq_error = 1U << 28U;
inline constexpr uint32_t erase_param = 1U << 27U;
inline constexpr uint32_t wp_violation = 1U << 26U;
inline constexpr uint32_t device_is_locked = 1U << 25U;
inline constexpr uint32_t lock_unlock_failed = 1U << 24U;
inline constexpr uint32_t com_crc_error = 1U << 23U;
inline constexpr uint32_t illegal_command = 1U << 22U;
inline constexpr uint32_t device_ecc_failed = 1U << 21U;
inline constexpr uint32_t cc_error = 1U << 20U;
inline constexpr uint32_t generic_error = 1U << 19U;
inline constexpr uint32_t cid_csd_overwrite = 1U << 16U;
inline constexpr uint32_t wp_erase_skip = 1U << 15U;
inline constexpr uint32_t erase_reset = 1U << 13U;
inline constexpr uint32_t current_state_mask = 0x00001E00U;
inline constexpr uint32_t current_state_shift = 9U;
inline constexpr uint32_t ready_for_data = 1U << 8U;
inline constexpr uint32_t switch_error = 1U << 7U;
inline constexpr uint32_t exception_event = 1U << 6U;
inline constexpr uint32_t app_cmd = 1U << 5U;

inline constexpr uint32_t error_mask =
    address_out_of_range | address_misalign | block_len_error | erase_seq_error | erase_param |
    wp_violation | lock_unlock_failed | com_crc_error | illegal_command | device_ecc_failed |
    cc_error | generic_error | cid_csd_overwrite | wp_erase_skip | switch_error;

[[nodiscard]] constexpr card_state extract_state(uint32_t r1) noexcept
{
    return static_cast<card_state>((r1 & current_state_mask) >> current_state_shift);
}

[[nodiscard]] constexpr uint32_t encode_state(card_state state) noexcept
{
    return (static_cast<uint32_t>(state) << current_state_shift) & current_state_mask;
}

[[nodiscard]] constexpr bool has_error(uint32_t r1) noexcept
{
    return (r1 & error_mask) != 0U;
}

[[nodiscard]] constexpr bool is_ready_for_data(uint32_t r1) noexcept
{
    return (r1 & ready_for_data) != 0U;
}

[[nodiscard]] constexpr core::error to_atlas_error(uint32_t r1) noexcept
{
    if ((r1 & error_mask) == 0U)
    {
        return core::error::ok;
    }
    if ((r1 & address_out_of_range) != 0U)
    {
        return core::error::out_of_range;
    }
    if ((r1 & (address_misalign | block_len_error)) != 0U)
    {
        return core::error::alignment_error;
    }
    if ((r1 & (wp_violation | wp_erase_skip)) != 0U)
    {
        return core::error::read_only;
    }
    if ((r1 & (com_crc_error | device_ecc_failed)) != 0U)
    {
        return core::error::corrupt_data;
    }
    if ((r1 & (illegal_command | switch_error)) != 0U)
    {
        return core::error::unsupported;
    }
    if ((r1 & (erase_seq_error | erase_param)) != 0U)
    {
        return core::error::invalid_argument;
    }
    return core::error::io_error;
}
} // namespace r1_status

/// Bus width encoding matching EXT_CSD[183] BUS_WIDTH (JESD84-B51 §7.4.65).
enum class bus_width : uint8_t
{
    bits_1 = 0U,
    bits_4_sdr = 1U,
    bits_8_sdr = 2U,
    bits_4_ddr = 5U,
    bits_8_ddr = 6U,
};

[[nodiscard]] constexpr bool is_ddr_bus_width(bus_width width) noexcept
{
    return width == bus_width::bits_4_ddr || width == bus_width::bits_8_ddr;
}

/// Bus timing mode matching EXT_CSD[185] HS_TIMING[3:0] (JESD84-B51 §7.4.63).
enum class timing_mode : uint8_t
{
    legacy = 0U,     ///< Backwards compatibility (<= 26 MHz)
    high_speed = 1U, ///< High Speed SDR/DDR (<= 52 MHz)
    hs200 = 2U,      ///< HS200 SDR (<= 200 MHz, 4/8-bit, 1.8V/1.2V)
    hs400 = 3U,      ///< HS400 DDR (<= 200 MHz, 8-bit DDR, 1.8V/1.2V)
};

/// Bus I/O signaling voltage level.
enum class signal_voltage : uint8_t
{
    v3_3 = 0U,
    v1_8 = 1U,
    v1_2 = 2U,
};

/// Hardware partition selection matching EXT_CSD[179] PARTITION_CONFIG[2:0].
enum class partition_access : uint8_t
{
    user_area = 0U,
    boot1 = 1U,
    boot2 = 2U,
    rpmb = 3U,
    gp1 = 4U,
    gp2 = 5U,
    gp3 = 6U,
    gp4 = 7U,
};

[[nodiscard]] constexpr bool is_protected_partition(partition_access part) noexcept
{
    return part == partition_access::boot1 || part == partition_access::boot2 ||
           part == partition_access::rpmb;
}

/// CMD6 SWITCH access mode (JESD84-B51 §6.6.1).
enum class switch_access : uint8_t
{
    command_set = 0U,
    set_bits = 1U,
    clear_bits = 2U,
    write_byte = 3U,
};

[[nodiscard]] constexpr uint32_t make_switch_arg(switch_access access,
                                                 uint8_t index,
                                                 uint8_t value,
                                                 uint8_t cmd_set = 0U) noexcept
{
    return (static_cast<uint32_t>(access) << 24U) | (static_cast<uint32_t>(index) << 16U) |
           (static_cast<uint32_t>(value) << 8U) | static_cast<uint32_t>(cmd_set & 0x07U);
}

/// CMD23 SET_BLOCK_COUNT flags (JESD84-B51 §6.10.4).
namespace cmd23_flags
{
inline constexpr uint32_t reliable_write = 1U << 31U;
inline constexpr uint32_t data_tag = 1U << 29U;
inline constexpr uint32_t forced_programming = 1U << 24U;
inline constexpr uint32_t block_count_mask = 0x0000FFFFU;

[[nodiscard]] constexpr uint32_t make_arg(uint16_t block_count,
                                          bool reliable = false) noexcept
{
    return static_cast<uint32_t>(block_count) | (reliable ? reliable_write : 0U);
}
} // namespace cmd23_flags

/// CMD38 ERASE argument modes (JESD84-B51 §6.6.9).
enum class erase_mode : uint32_t
{
    erase = 0x00000000U,
    trim = 0x00000001U,
    discard = 0x00000003U,
    secure_erase = 0x80000000U,
    secure_trim_step1 = 0x80000001U,
    secure_trim_step2 = 0x80008000U,
};

/// EXT_CSD byte offsets (JESD84-B51 §7.4).
namespace ext_csd_offset
{
inline constexpr uint8_t flush_cache = 32U;
inline constexpr uint8_t cache_ctrl = 33U;
inline constexpr uint8_t power_off_notification = 34U;
inline constexpr uint8_t gp_size_mult_1 = 143U;
inline constexpr uint8_t gp_size_mult_2 = 146U;
inline constexpr uint8_t gp_size_mult_3 = 149U;
inline constexpr uint8_t gp_size_mult_4 = 152U;
inline constexpr uint8_t partitioning_support = 160U;
inline constexpr uint8_t rpmb_size_mult = 168U;
inline constexpr uint8_t user_wp = 171U;
inline constexpr uint8_t boot_wp = 173U;
inline constexpr uint8_t erase_group_def = 175U;
inline constexpr uint8_t boot_bus_conditions = 177U;
inline constexpr uint8_t partition_config = 179U;
inline constexpr uint8_t erased_mem_cont = 181U;
inline constexpr uint8_t bus_width = 183U;
inline constexpr uint8_t strobe_support = 184U;
inline constexpr uint8_t hs_timing = 185U;
inline constexpr uint8_t ext_csd_rev = 192U;
inline constexpr uint8_t csd_structure = 194U;
inline constexpr uint8_t device_type = 196U;
inline constexpr uint8_t sec_count = 212U;
inline constexpr uint8_t hc_wp_grp_size = 221U;
inline constexpr uint8_t rel_wr_sec_c = 222U;
inline constexpr uint8_t hc_erase_grp_size = 224U;
inline constexpr uint8_t boot_size_mult = 226U;
inline constexpr uint8_t sec_feature_support = 231U;
inline constexpr uint8_t generic_cmd6_time = 248U;
inline constexpr uint8_t cache_size = 249U;
inline constexpr uint16_t pre_eol_info = 267U;
inline constexpr uint16_t device_life_time_est_typ_a = 268U;
inline constexpr uint16_t device_life_time_est_typ_b = 269U;
inline constexpr uint16_t s_cmd_set = 504U;
} // namespace ext_csd_offset

/// EXT_CSD[196] DEVICE_TYPE bitmask (JESD84-B51 §7.4.55).
namespace device_type_bits
{
inline constexpr uint8_t hs_26mhz = 0x01U;
inline constexpr uint8_t hs_52mhz = 0x02U;
inline constexpr uint8_t hs_ddr_52mhz_1v8_3v = 0x04U;
inline constexpr uint8_t hs_ddr_52mhz_1v2 = 0x08U;
inline constexpr uint8_t hs200_200mhz_1v8 = 0x10U;
inline constexpr uint8_t hs200_200mhz_1v2 = 0x20U;
inline constexpr uint8_t hs400_200mhz_1v8 = 0x40U;
inline constexpr uint8_t hs400_200mhz_1v2 = 0x80U;
} // namespace device_type_bits

/// EXT_CSD[231] SEC_FEATURE_SUPPORT bitmask (JESD84-B51 §7.4.35).
namespace sec_feature_bits
{
inline constexpr uint8_t sec_er_en = 0x01U;
inline constexpr uint8_t sec_bd_blk_en = 0x04U;
inline constexpr uint8_t sec_gb_cl_en = 0x10U; ///< TRIM / DISCARD support
inline constexpr uint8_t sec_san_en = 0x40U;
} // namespace sec_feature_bits

/// Parsed 128-bit CID register (JESD84-B51 §7.2).
struct cid_info
{
    uint8_t manufacturer_id{0U};
    uint8_t cbx{0U}; ///< Device/BGA type (0=removable, 1=BGA, 2=POP)
    uint8_t oem_id{0U};
    std::array<char, 7U> product_name{}; ///< 6 ASCII bytes + NUL
    uint8_t product_revision{0U};
    uint32_t serial_number{0U};
    uint8_t mfg_month{0U};
    uint16_t mfg_year{0U};
};

/// Parsed 128-bit CSD register (JESD84-B51 §7.3).
struct csd_info
{
    uint8_t csd_structure{0U};
    uint8_t spec_vers{0U};
    uint8_t read_bl_len{0U};
    uint16_t c_size{0U};
    uint8_t c_size_mult{0U};
    uint8_t erase_grp_size{0U};
    uint8_t erase_grp_mult{0U};
    uint8_t wp_grp_size{0U};
    bool perm_write_protect{false};
    bool tmp_write_protect{false};
    uint64_t legacy_capacity_bytes{0U};
};

/// Parsed 512-byte EXT_CSD descriptor (JESD84-B51 §7.4).
struct ext_csd_info
{
    uint8_t ext_csd_rev{0U};
    uint8_t device_type{0U};
    uint8_t strobe_support{0U};
    uint8_t partition_config{0U};
    uint8_t partitioning_support{0U};
    uint8_t erased_mem_cont{0U};
    uint8_t rel_wr_sec_c{0U};
    uint8_t sec_feature_support{0U};
    uint8_t pre_eol_info{0U};
    uint8_t life_time_est_a{0U};
    uint8_t life_time_est_b{0U};
    bool cache_enabled{false};
    uint32_t sec_count{0U};
    uint32_t cache_size_kib{0U};
    uint32_t generic_cmd6_time_ms{0U};
    uint64_t hc_erase_grp_size_bytes{0U};
    uint64_t hc_wp_grp_size_bytes{0U};
    uint64_t boot_size_bytes{0U};
    uint64_t rpmb_size_bytes{0U};
    std::array<uint64_t, 4U> gp_size_bytes{};

    [[nodiscard]] constexpr bool supports_trim() const noexcept
    {
        return (sec_feature_support & sec_feature_bits::sec_gb_cl_en) != 0U;
    }

    [[nodiscard]] constexpr bool supports_discard() const noexcept
    {
        return ext_csd_rev >= 6U && supports_trim();
    }

    [[nodiscard]] constexpr bool supports_cache() const noexcept
    {
        return cache_size_kib > 0U;
    }

    [[nodiscard]] constexpr bool supports_reliable_write() const noexcept
    {
        return rel_wr_sec_c > 0U;
    }

    [[nodiscard]] constexpr bool supports_hs52() const noexcept
    {
        return (device_type & device_type_bits::hs_52mhz) != 0U;
    }

    [[nodiscard]] constexpr bool supports_ddr52() const noexcept
    {
        return (device_type &
                (device_type_bits::hs_ddr_52mhz_1v8_3v | device_type_bits::hs_ddr_52mhz_1v2)) != 0U;
    }

    [[nodiscard]] constexpr bool supports_hs200() const noexcept
    {
        return (device_type &
                (device_type_bits::hs200_200mhz_1v8 | device_type_bits::hs200_200mhz_1v2)) != 0U;
    }

    [[nodiscard]] constexpr bool supports_hs400() const noexcept
    {
        return (device_type &
                (device_type_bits::hs400_200mhz_1v8 | device_type_bits::hs400_200mhz_1v2)) != 0U;
    }

    [[nodiscard]] constexpr partition_access active_partition() const noexcept
    {
        return static_cast<partition_access>(partition_config & 0x07U);
    }
};

/// Descriptor for a single eMMC hardware partition.
struct partition_descriptor
{
    partition_access id{partition_access::user_area};
    uint64_t size_bytes{0U};
    uint64_t sector_count{0U};
    bool present{false};
};

/// Extract bitfield [msb:lsb] from a 128-bit big-endian R2 response (words[0]=bits[127:96]..words[3]=bits[31:0]).
[[nodiscard]] constexpr uint32_t extract_r2_bits(const std::array<uint32_t, 4U>& words,
                                                 uint32_t msb,
                                                 uint32_t lsb) noexcept
{
    const uint32_t width = msb - lsb + 1U;
    const uint32_t word_idx = 3U - (lsb / 32U);
    const uint32_t bit_offset = lsb % 32U;
    uint32_t val = words[word_idx] >> bit_offset;
    if (bit_offset + width > 32U && word_idx > 0U)
    {
        val |= words[word_idx - 1U] << (32U - bit_offset);
    }
    if (width >= 32U)
    {
        return val;
    }
    return val & ((1U << width) - 1U);
}

/// Parse 128-bit MMC CID register from R2 response words.
[[nodiscard]] constexpr cid_info parse_cid(const std::array<uint32_t, 4U>& raw) noexcept
{
    cid_info out{};
    out.manufacturer_id = static_cast<uint8_t>(extract_r2_bits(raw, 127U, 120U));
    out.cbx = static_cast<uint8_t>(extract_r2_bits(raw, 113U, 112U));
    out.oem_id = static_cast<uint8_t>(extract_r2_bits(raw, 111U, 104U));
    out.product_name[0] = static_cast<char>(extract_r2_bits(raw, 103U, 96U));
    out.product_name[1] = static_cast<char>(extract_r2_bits(raw, 95U, 88U));
    out.product_name[2] = static_cast<char>(extract_r2_bits(raw, 87U, 80U));
    out.product_name[3] = static_cast<char>(extract_r2_bits(raw, 79U, 72U));
    out.product_name[4] = static_cast<char>(extract_r2_bits(raw, 71U, 64U));
    out.product_name[5] = static_cast<char>(extract_r2_bits(raw, 63U, 56U));
    out.product_name[6] = '\0';
    out.product_revision = static_cast<uint8_t>(extract_r2_bits(raw, 55U, 48U));
    out.serial_number = extract_r2_bits(raw, 47U, 16U);
    out.mfg_month = static_cast<uint8_t>(extract_r2_bits(raw, 15U, 12U));
    const uint16_t year_code = static_cast<uint16_t>(extract_r2_bits(raw, 11U, 8U));
    out.mfg_year = static_cast<uint16_t>(1997U + year_code);
    return out;
}

/// Parse 128-bit MMC CSD register from R2 response words.
[[nodiscard]] constexpr csd_info parse_csd(const std::array<uint32_t, 4U>& raw) noexcept
{
    csd_info out{};
    out.csd_structure = static_cast<uint8_t>(extract_r2_bits(raw, 127U, 126U));
    out.spec_vers = static_cast<uint8_t>(extract_r2_bits(raw, 125U, 122U));
    out.read_bl_len = static_cast<uint8_t>(extract_r2_bits(raw, 83U, 80U));
    out.c_size = static_cast<uint16_t>(extract_r2_bits(raw, 73U, 62U));
    out.c_size_mult = static_cast<uint8_t>(extract_r2_bits(raw, 49U, 47U));
    out.erase_grp_size = static_cast<uint8_t>(extract_r2_bits(raw, 46U, 42U));
    out.erase_grp_mult = static_cast<uint8_t>(extract_r2_bits(raw, 41U, 37U));
    out.wp_grp_size = static_cast<uint8_t>(extract_r2_bits(raw, 36U, 32U));
    out.perm_write_protect = extract_r2_bits(raw, 13U, 13U) != 0U;
    out.tmp_write_protect = extract_r2_bits(raw, 12U, 12U) != 0U;

    if (out.read_bl_len <= 11U && out.c_size_mult <= 7U)
    {
        const uint64_t mult = 1ULL << (static_cast<uint64_t>(out.c_size_mult) + 2ULL);
        const uint64_t block_nr = (static_cast<uint64_t>(out.c_size) + 1ULL) * mult;
        const uint64_t block_len = 1ULL << static_cast<uint64_t>(out.read_bl_len);
        out.legacy_capacity_bytes = block_nr * block_len;
    }
    return out;
}

/// Parse 512-byte EXT_CSD buffer into ext_csd_info (JESD84-B51 §7.4).
[[nodiscard]] inline ext_csd_info parse_ext_csd(std::span<const uint8_t, kExtCsdSize> raw) noexcept
{
    ext_csd_info out{};
    out.ext_csd_rev = raw[ext_csd_offset::ext_csd_rev];
    out.device_type = raw[ext_csd_offset::device_type];
    out.strobe_support = raw[ext_csd_offset::strobe_support];
    out.partition_config = raw[ext_csd_offset::partition_config];
    out.partitioning_support = raw[ext_csd_offset::partitioning_support];
    out.erased_mem_cont = raw[ext_csd_offset::erased_mem_cont];
    out.rel_wr_sec_c = raw[ext_csd_offset::rel_wr_sec_c];
    out.sec_feature_support = raw[ext_csd_offset::sec_feature_support];
    out.pre_eol_info = raw[ext_csd_offset::pre_eol_info];
    out.life_time_est_a = raw[ext_csd_offset::device_life_time_est_typ_a];
    out.life_time_est_b = raw[ext_csd_offset::device_life_time_est_typ_b];
    out.cache_enabled = (raw[ext_csd_offset::cache_ctrl] & 0x01U) != 0U;
    out.sec_count = core::read_le32_unchecked(raw.data() + ext_csd_offset::sec_count);
    out.cache_size_kib = core::read_le32_unchecked(raw.data() + ext_csd_offset::cache_size);
    out.generic_cmd6_time_ms = static_cast<uint32_t>(raw[ext_csd_offset::generic_cmd6_time]) * 10U;

    const uint64_t hc_erase_mult = raw[ext_csd_offset::hc_erase_grp_size];
    out.hc_erase_grp_size_bytes = hc_erase_mult * 512ULL * 1024ULL;

    const uint64_t hc_wp_mult = raw[ext_csd_offset::hc_wp_grp_size];
    out.hc_wp_grp_size_bytes = hc_wp_mult * out.hc_erase_grp_size_bytes;

    const uint64_t boot_mult = raw[ext_csd_offset::boot_size_mult];
    out.boot_size_bytes = boot_mult * 128ULL * 1024ULL;

    const uint64_t rpmb_mult = raw[ext_csd_offset::rpmb_size_mult];
    out.rpmb_size_bytes = rpmb_mult * 128ULL * 1024ULL;

    const std::array<uint8_t, 4U> gp_offsets = {
        ext_csd_offset::gp_size_mult_1,
        ext_csd_offset::gp_size_mult_2,
        ext_csd_offset::gp_size_mult_3,
        ext_csd_offset::gp_size_mult_4,
    };
    for (std::size_t i = 0U; i < 4U; ++i)
    {
        const uint8_t off = gp_offsets[i];
        const uint64_t mult = static_cast<uint64_t>(raw[off]) |
                              (static_cast<uint64_t>(raw[off + 1U]) << 8U) |
                              (static_cast<uint64_t>(raw[off + 2U]) << 16U);
        out.gp_size_bytes[i] = mult * out.hc_wp_grp_size_bytes;
    }

    return out;
}

} // namespace atlas::mmc
