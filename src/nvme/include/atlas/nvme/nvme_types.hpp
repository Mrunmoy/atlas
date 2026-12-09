// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file nvme_types.hpp
/// @brief NVM Express Base Specification 2.0 registers, queues, opcodes, status, and Identify
/// types.

#pragma once

#include "atlas/core/byte_order.hpp"
#include "atlas/core/error.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace atlas::nvme
{

// ── Controller Register Offsets (BAR0 MMIO, NVMe Base Spec 2.0 §3.1) ─────────

namespace reg
{

inline constexpr uint32_t cap = 0x0000U;   ///< Controller Capabilities (64-bit)
inline constexpr uint32_t vs = 0x0008U;    ///< Version (32-bit)
inline constexpr uint32_t intms = 0x000CU; ///< Interrupt Mask Set (32-bit)
inline constexpr uint32_t intmc = 0x0010U; ///< Interrupt Mask Clear (32-bit)
inline constexpr uint32_t cc = 0x0014U;    ///< Controller Configuration (32-bit)
inline constexpr uint32_t csts = 0x001CU;  ///< Controller Status (32-bit)
inline constexpr uint32_t nssr = 0x0020U;  ///< NVM Subsystem Reset (32-bit, optional)
inline constexpr uint32_t aqa = 0x0024U;   ///< Admin Queue Attributes (32-bit)
inline constexpr uint32_t asq = 0x0028U;   ///< Admin Submission Queue Base Address (64-bit)
inline constexpr uint32_t acq = 0x0030U;   ///< Admin Completion Queue Base Address (64-bit)
inline constexpr uint32_t doorbell_base = 0x1000U;

/// Submission Queue y Tail Doorbell byte offset.
[[nodiscard]] constexpr uint32_t sq_tail_doorbell(uint16_t qid, uint8_t dstrd) noexcept
{
    const uint32_t stride = 4U << dstrd;
    return doorbell_base + (2U * static_cast<uint32_t>(qid)) * stride;
}

/// Completion Queue y Head Doorbell byte offset.
[[nodiscard]] constexpr uint32_t cq_head_doorbell(uint16_t qid, uint8_t dstrd) noexcept
{
    const uint32_t stride = 4U << dstrd;
    return doorbell_base + (2U * static_cast<uint32_t>(qid) + 1U) * stride;
}

} // namespace reg

// ── CC & CSTS Bitfields ──────────────────────────────────────────────────────

namespace cc_bits
{

inline constexpr uint32_t en = 1U << 0U;
inline constexpr uint32_t css_shift = 4U;
inline constexpr uint32_t css_mask = 0x7U << css_shift;
inline constexpr uint32_t mps_shift = 7U;
inline constexpr uint32_t mps_mask = 0xFU << mps_shift;
inline constexpr uint32_t ams_shift = 11U;
inline constexpr uint32_t ams_mask = 0x7U << ams_shift;
inline constexpr uint32_t shn_shift = 14U;
inline constexpr uint32_t shn_mask = 0x3U << shn_shift;
inline constexpr uint32_t iosqes_shift = 16U;
inline constexpr uint32_t iosqes_mask = 0xFU << iosqes_shift;
inline constexpr uint32_t iocqes_shift = 20U;
inline constexpr uint32_t iocqes_mask = 0xFU << iocqes_shift;

inline constexpr uint32_t shn_none = 0U << shn_shift;
inline constexpr uint32_t shn_normal = 1U << shn_shift;
inline constexpr uint32_t shn_abrupt = 2U << shn_shift;

/// Standard NVMe I/O queue entry sizes: 64B SQE (2^6) and 16B CQE (2^4).
inline constexpr uint32_t default_iosqes = 6U << iosqes_shift;
inline constexpr uint32_t default_iocqes = 4U << iocqes_shift;

} // namespace cc_bits

namespace csts_bits
{

inline constexpr uint32_t rdy = 1U << 0U;
inline constexpr uint32_t cfs = 1U << 1U;
inline constexpr uint32_t shst_shift = 2U;
inline constexpr uint32_t shst_mask = 0x3U << shst_shift;
inline constexpr uint32_t nssro = 1U << 4U;
inline constexpr uint32_t pp = 1U << 5U;

inline constexpr uint32_t shst_normal = 0U;
inline constexpr uint32_t shst_occurring = 1U;
inline constexpr uint32_t shst_complete = 2U;

[[nodiscard]] constexpr uint32_t shutdown_status(uint32_t csts) noexcept
{
    return (csts & shst_mask) >> shst_shift;
}

} // namespace csts_bits

/// Parsed Controller Capabilities (CAP) and Version (VS) register values.
struct controller_capabilities
{
    uint64_t raw_cap{0U};
    uint32_t raw_vs{0U};

    uint16_t mqes{0U};   ///< Max Queue Entries Supported (0-based)
    bool cqr{false};     ///< Contiguous Queues Required
    uint8_t ams{0U};     ///< Arbitration Mechanism Supported
    uint8_t timeout{0U}; ///< Worst-case CSTS.RDY transition timeout (500ms units)
    uint8_t dstrd{0U};   ///< Doorbell Stride (4 << dstrd bytes)
    bool nssrs{false};   ///< NVM Subsystem Reset Supported
    uint8_t css{0U};     ///< Command Sets Supported (bit 0 = NVM)
    bool bps{false};     ///< Boot Partition Support
    uint8_t mpsmin{0U};  ///< Min memory page size exponent (2^(12 + mpsmin))
    uint8_t mpsmax{0U};  ///< Max memory page size exponent (2^(12 + mpsmax))

    [[nodiscard]] static constexpr controller_capabilities decode(uint64_t cap,
                                                                  uint32_t vs) noexcept
    {
        controller_capabilities out{};
        out.raw_cap = cap;
        out.raw_vs = vs;
        out.mqes = static_cast<uint16_t>(cap & 0xFFFFULL);
        out.cqr = ((cap >> 16U) & 0x1ULL) != 0U;
        out.ams = static_cast<uint8_t>((cap >> 17U) & 0x3ULL);
        out.timeout = static_cast<uint8_t>((cap >> 24U) & 0xFFULL);
        out.dstrd = static_cast<uint8_t>((cap >> 32U) & 0xFULL);
        out.nssrs = ((cap >> 36U) & 0x1ULL) != 0U;
        out.css = static_cast<uint8_t>((cap >> 37U) & 0xFFULL);
        out.bps = ((cap >> 45U) & 0x1ULL) != 0U;
        out.mpsmin = static_cast<uint8_t>((cap >> 48U) & 0xFULL);
        out.mpsmax = static_cast<uint8_t>((cap >> 52U) & 0xFULL);
        return out;
    }

    /// Maximum queue entries supported (1-based, capped at 65536).
    [[nodiscard]] constexpr uint32_t max_queue_entries() const noexcept
    {
        return static_cast<uint32_t>(mqes) + 1U;
    }

    /// Worst-case controller ready/disable timeout in microseconds (at least 500ms).
    [[nodiscard]] constexpr uint64_t timeout_us() const noexcept
    {
        const uint64_t units = (timeout == 0U) ? 1ULL : static_cast<uint64_t>(timeout);
        return units * 500'000ULL;
    }

    [[nodiscard]] constexpr uint32_t min_page_size() const noexcept
    {
        return 1U << (12U + static_cast<uint32_t>(mpsmin));
    }

    [[nodiscard]] constexpr uint32_t max_page_size() const noexcept
    {
        return 1U << (12U + static_cast<uint32_t>(mpsmax));
    }

    [[nodiscard]] constexpr bool supports_nvm_command_set() const noexcept
    {
        return (css & 0x01U) != 0U;
    }

    [[nodiscard]] constexpr uint16_t version_major() const noexcept
    {
        return static_cast<uint16_t>((raw_vs >> 16U) & 0xFFFFU);
    }

    [[nodiscard]] constexpr uint8_t version_minor() const noexcept
    {
        return static_cast<uint8_t>((raw_vs >> 8U) & 0xFFU);
    }

    [[nodiscard]] constexpr uint8_t version_tertiary() const noexcept
    {
        return static_cast<uint8_t>(raw_vs & 0xFFU);
    }
};

// ── Admin & NVM Opcodes ──────────────────────────────────────────────────────

enum class admin_opcode : uint8_t
{
    delete_io_sq = 0x00U,
    create_io_sq = 0x01U,
    delete_io_cq = 0x04U,
    create_io_cq = 0x05U,
    identify = 0x06U,
    abort_cmd = 0x08U,
    set_features = 0x09U,
    get_features = 0x0AU,
};

enum class identify_cns : uint8_t
{
    namespace_data = 0x00U,
    controller_data = 0x01U,
    active_namespace_list = 0x02U,
};

enum class nvm_opcode : uint8_t
{
    flush = 0x00U,
    write = 0x01U,
    read = 0x02U,
};

// ── Submission Queue Entry (64 bytes) ────────────────────────────────────────

struct sq_entry
{
    uint32_t cdw0{0U}; ///< OPC[7:0], FUSE[9:8], PSDT[15:14], CID[31:16]
    uint32_t nsid{0U};
    uint32_t cdw2{0U};
    uint32_t cdw3{0U};
    uint64_t mptr{0U};
    uint64_t prp1{0U};
    uint64_t prp2{0U};
    uint32_t cdw10{0U};
    uint32_t cdw11{0U};
    uint32_t cdw12{0U};
    uint32_t cdw13{0U};
    uint32_t cdw14{0U};
    uint32_t cdw15{0U};

    [[nodiscard]] constexpr uint8_t opcode() const noexcept
    {
        return static_cast<uint8_t>(cdw0 & 0xFFU);
    }

    [[nodiscard]] constexpr uint16_t cid() const noexcept
    {
        return static_cast<uint16_t>((cdw0 >> 16U) & 0xFFFFU);
    }

    constexpr void set_opcode(uint8_t opc) noexcept
    {
        cdw0 = (cdw0 & ~0xFFU) | static_cast<uint32_t>(opc);
    }

    constexpr void set_cid(uint16_t id) noexcept
    {
        cdw0 = (cdw0 & 0x0000FFFFU) | (static_cast<uint32_t>(id) << 16U);
    }
};

static_assert(sizeof(sq_entry) == 64U, "NVMe SQE must be exactly 64 bytes");

inline constexpr std::size_t sqe_size = 64U;
inline constexpr std::size_t cqe_size = 16U;
inline constexpr std::size_t identify_data_size = 4096U;

/// Serialize a 64-byte SQE in explicit little-endian wire format.
inline void encode_sqe(const sq_entry& sqe, std::span<uint8_t, sqe_size> out) noexcept
{
    (void)core::store_le32(out, 0U, sqe.cdw0);
    (void)core::store_le32(out, 4U, sqe.nsid);
    (void)core::store_le32(out, 8U, sqe.cdw2);
    (void)core::store_le32(out, 12U, sqe.cdw3);
    (void)core::store_le64(out, 16U, sqe.mptr);
    (void)core::store_le64(out, 24U, sqe.prp1);
    (void)core::store_le64(out, 32U, sqe.prp2);
    (void)core::store_le32(out, 40U, sqe.cdw10);
    (void)core::store_le32(out, 44U, sqe.cdw11);
    (void)core::store_le32(out, 48U, sqe.cdw12);
    (void)core::store_le32(out, 52U, sqe.cdw13);
    (void)core::store_le32(out, 56U, sqe.cdw14);
    (void)core::store_le32(out, 60U, sqe.cdw15);
}

/// Deserialize a 64-byte SQE from explicit little-endian wire format.
[[nodiscard]] inline sq_entry decode_sqe(std::span<const uint8_t, sqe_size> in) noexcept
{
    sq_entry sqe{};
    sqe.cdw0 = core::read_le32_unchecked(in.data() + 0U);
    sqe.nsid = core::read_le32_unchecked(in.data() + 4U);
    sqe.cdw2 = core::read_le32_unchecked(in.data() + 8U);
    sqe.cdw3 = core::read_le32_unchecked(in.data() + 12U);
    sqe.mptr = core::read_le64_unchecked(in.data() + 16U);
    sqe.prp1 = core::read_le64_unchecked(in.data() + 24U);
    sqe.prp2 = core::read_le64_unchecked(in.data() + 32U);
    sqe.cdw10 = core::read_le32_unchecked(in.data() + 40U);
    sqe.cdw11 = core::read_le32_unchecked(in.data() + 44U);
    sqe.cdw12 = core::read_le32_unchecked(in.data() + 48U);
    sqe.cdw13 = core::read_le32_unchecked(in.data() + 52U);
    sqe.cdw14 = core::read_le32_unchecked(in.data() + 56U);
    sqe.cdw15 = core::read_le32_unchecked(in.data() + 60U);
    return sqe;
}

// ── Completion Queue Entry (16 bytes) & Status Decoding ──────────────────────

enum class status_code_type : uint8_t
{
    generic = 0x0U,
    command_specific = 0x1U,
    media_and_data_integrity = 0x2U,
    path_related = 0x3U,
};

namespace generic_status
{

inline constexpr uint8_t success = 0x00U;
inline constexpr uint8_t invalid_opcode = 0x01U;
inline constexpr uint8_t invalid_field = 0x02U;
inline constexpr uint8_t command_id_conflict = 0x03U;
inline constexpr uint8_t data_transfer_error = 0x04U;
inline constexpr uint8_t power_loss_abort = 0x05U;
inline constexpr uint8_t internal_error = 0x06U;
inline constexpr uint8_t abort_requested = 0x07U;
inline constexpr uint8_t sq_deletion_abort = 0x08U;
inline constexpr uint8_t invalid_namespace_or_format = 0x0BU;
inline constexpr uint8_t lba_out_of_range = 0x80U;
inline constexpr uint8_t capacity_exceeded = 0x81U;
inline constexpr uint8_t namespace_not_ready = 0x82U;

} // namespace generic_status

namespace media_status
{

inline constexpr uint8_t write_fault = 0x80U;
inline constexpr uint8_t unrecovered_read_error = 0x81U;
inline constexpr uint8_t e2e_guard_check_error = 0x82U;
inline constexpr uint8_t e2e_app_tag_check_error = 0x83U;
inline constexpr uint8_t e2e_ref_tag_check_error = 0x84U;
inline constexpr uint8_t compare_failure = 0x85U;
inline constexpr uint8_t access_denied = 0x86U;
inline constexpr uint8_t deallocated_or_unwritten = 0x87U;

} // namespace media_status

/// Decoded NVMe CQE Status Field (DW3[31:16]).
struct completion_status
{
    bool phase{false};
    uint8_t sc{0U};
    status_code_type sct{status_code_type::generic};
    uint8_t crd{0U};
    bool more{false};
    bool dnr{false};

    [[nodiscard]] constexpr bool is_success() const noexcept
    {
        return sct == status_code_type::generic && sc == generic_status::success;
    }

    [[nodiscard]] static constexpr completion_status decode(uint16_t raw_status_field) noexcept
    {
        completion_status out{};
        out.phase = (raw_status_field & 0x0001U) != 0U;
        out.sc = static_cast<uint8_t>((raw_status_field >> 1U) & 0xFFU);
        out.sct = static_cast<status_code_type>((raw_status_field >> 9U) & 0x07U);
        out.crd = static_cast<uint8_t>((raw_status_field >> 12U) & 0x03U);
        out.more = ((raw_status_field >> 14U) & 0x01U) != 0U;
        out.dnr = ((raw_status_field >> 15U) & 0x01U) != 0U;
        return out;
    }

    [[nodiscard]] constexpr uint16_t encode() const noexcept
    {
        return static_cast<uint16_t>((phase ? 1U : 0U) | (static_cast<uint32_t>(sc) << 1U) |
                                     ((static_cast<uint32_t>(sct) & 0x07U) << 9U) |
                                     ((static_cast<uint32_t>(crd) & 0x03U) << 12U) |
                                     (more ? (1U << 14U) : 0U) | (dnr ? (1U << 15U) : 0U));
    }
};

/// Map a decoded NVMe CQE completion status to an Atlas core::error.
[[nodiscard]] constexpr core::error to_core_error(completion_status st) noexcept
{
    if (st.is_success())
    {
        return core::error::ok;
    }
    if (st.sct == status_code_type::generic)
    {
        switch (st.sc)
        {
            case generic_status::invalid_opcode: return core::error::unsupported;
            case generic_status::invalid_field: return core::error::invalid_argument;
            case generic_status::invalid_namespace_or_format: return core::error::not_found;
            case generic_status::lba_out_of_range: return core::error::out_of_range;
            case generic_status::capacity_exceeded: return core::error::no_space;
            case generic_status::namespace_not_ready: return core::error::device_not_ready;
            case generic_status::abort_requested:
            case generic_status::sq_deletion_abort:
            case generic_status::power_loss_abort: return core::error::cancelled;
            case generic_status::internal_error: return core::error::internal_error;
            default: return core::error::io_error;
        }
    }
    if (st.sct == status_code_type::media_and_data_integrity)
    {
        switch (st.sc)
        {
            case media_status::unrecovered_read_error:
            case media_status::e2e_guard_check_error:
            case media_status::e2e_app_tag_check_error:
            case media_status::e2e_ref_tag_check_error: return core::error::corrupt_data;
            case media_status::access_denied: return core::error::permission_denied;
            default: return core::error::io_error;
        }
    }
    return core::error::io_error;
}

struct cq_entry
{
    uint32_t dw0{0U};
    uint32_t dw1{0U};
    uint16_t sq_head{0U};
    uint16_t sq_id{0U};
    uint16_t cid{0U};
    uint16_t status_field{0U};

    [[nodiscard]] constexpr bool phase() const noexcept
    {
        return (status_field & 0x0001U) != 0U;
    }

    [[nodiscard]] constexpr completion_status status() const noexcept
    {
        return completion_status::decode(status_field);
    }
};

static_assert(sizeof(cq_entry) == 16U, "NVMe CQE must be exactly 16 bytes");

/// Serialize a 16-byte CQE in explicit little-endian wire format.
inline void encode_cqe(const cq_entry& cqe, std::span<uint8_t, cqe_size> out) noexcept
{
    (void)core::store_le32(out, 0U, cqe.dw0);
    (void)core::store_le32(out, 4U, cqe.dw1);
    (void)core::store_le16(out, 8U, cqe.sq_head);
    (void)core::store_le16(out, 10U, cqe.sq_id);
    (void)core::store_le16(out, 12U, cqe.cid);
    (void)core::store_le16(out, 14U, cqe.status_field);
}

/// Deserialize a 16-byte CQE from explicit little-endian wire format.
[[nodiscard]] inline cq_entry decode_cqe(std::span<const uint8_t, cqe_size> in) noexcept
{
    cq_entry cqe{};
    cqe.dw0 = core::read_le32_unchecked(in.data() + 0U);
    cqe.dw1 = core::read_le32_unchecked(in.data() + 4U);
    cqe.sq_head = core::read_le16_unchecked(in.data() + 8U);
    cqe.sq_id = core::read_le16_unchecked(in.data() + 10U);
    cqe.cid = core::read_le16_unchecked(in.data() + 12U);
    cqe.status_field = core::read_le16_unchecked(in.data() + 14U);
    return cqe;
}

// ── Identify Controller & Identify Namespace Parsed Structures ───────────────

struct identify_controller_data
{
    uint16_t vid{0U};
    uint16_t ssvid{0U};
    char serial_number[21]{};
    char model_number[41]{};
    char firmware_rev[9]{};
    uint8_t mdts{0U};
    uint16_t cntlid{0U};
    uint32_t ver{0U};
    uint8_t acl{0U};
    uint8_t sqes{0U};
    uint8_t cqes{0U};
    uint32_t nn{0U};
    uint16_t oncs{0U};
    uint8_t vwc{0U};

    [[nodiscard]] constexpr bool has_volatile_write_cache() const noexcept
    {
        return (vwc & 0x01U) != 0U;
    }

    /// Maximum single data transfer size in bytes (0 = controller reports no MDTS limit).
    [[nodiscard]] constexpr uint64_t max_transfer_bytes(uint32_t min_page_size) const noexcept
    {
        if (mdts == 0U || mdts >= 32U)
        {
            return 0ULL;
        }
        return static_cast<uint64_t>(min_page_size) << static_cast<uint64_t>(mdts);
    }
};

struct identify_namespace_data
{
    uint32_t nsid{0U};
    uint64_t nsze{0U};
    uint64_t ncap{0U};
    uint64_t nuse{0U};
    uint8_t nsfeat{0U};
    uint8_t nlbaf{0U};
    uint8_t flbas{0U};
    uint16_t metadata_size{0U};
    uint32_t lba_data_size{0U};
    uint8_t relative_performance{0U};

    [[nodiscard]] constexpr bool valid() const noexcept
    {
        return nsid != 0U && nsze > 0U && lba_data_size >= 512U;
    }
};

namespace detail
{

inline void copy_trimmed_ascii(std::span<const uint8_t> src, std::size_t offset, std::size_t len,
                               char* dst) noexcept
{
    std::size_t end = len;
    while (end > 0U && (src[offset + end - 1U] == ' ' || src[offset + end - 1U] == '\0'))
    {
        --end;
    }
    for (std::size_t i = 0U; i < end; ++i)
    {
        dst[i] = static_cast<char>(src[offset + i]);
    }
    dst[end] = '\0';
}

} // namespace detail

/// Parse a 4096-byte Identify Controller (CNS 0x01) payload.
[[nodiscard]] inline core::error parse_identify_controller(std::span<const uint8_t> raw,
                                                           identify_controller_data& out) noexcept
{
    if (raw.size() < identify_data_size)
    {
        return core::error::invalid_argument;
    }

    out = identify_controller_data{};
    out.vid = core::read_le16_unchecked(raw.data() + 0U);
    out.ssvid = core::read_le16_unchecked(raw.data() + 2U);
    detail::copy_trimmed_ascii(raw, 4U, 20U, out.serial_number);
    detail::copy_trimmed_ascii(raw, 24U, 40U, out.model_number);
    detail::copy_trimmed_ascii(raw, 64U, 8U, out.firmware_rev);
    out.mdts = raw[77U];
    out.cntlid = core::read_le16_unchecked(raw.data() + 78U);
    out.ver = core::read_le32_unchecked(raw.data() + 80U);
    out.acl = raw[256U];
    out.sqes = raw[512U];
    out.cqes = raw[513U];
    out.nn = core::read_le32_unchecked(raw.data() + 516U);
    out.oncs = core::read_le16_unchecked(raw.data() + 520U);
    out.vwc = raw[525U];
    return core::error::ok;
}

/// Parse a 4096-byte Identify Namespace (CNS 0x00) payload.
[[nodiscard]] inline core::error parse_identify_namespace(uint32_t nsid,
                                                          std::span<const uint8_t> raw,
                                                          identify_namespace_data& out) noexcept
{
    if (raw.size() < identify_data_size || nsid == 0U)
    {
        return core::error::invalid_argument;
    }

    out = identify_namespace_data{};
    out.nsid = nsid;
    out.nsze = core::read_le64_unchecked(raw.data() + 0U);
    out.ncap = core::read_le64_unchecked(raw.data() + 8U);
    out.nuse = core::read_le64_unchecked(raw.data() + 16U);
    out.nsfeat = raw[24U];
    out.nlbaf = raw[25U];
    out.flbas = raw[26U];

    // NVMe 2.0 FLBAS: low 4 bits [3:0] + upper 2 bits [6:5] form 6-bit LBAF index (0..63).
    const uint8_t lbaf_idx =
        static_cast<uint8_t>((out.flbas & 0x0FU) | ((out.flbas & 0x60U) >> 1U));
    if (lbaf_idx < 64U)
    {
        const std::size_t lbaf_off = 128U + static_cast<std::size_t>(lbaf_idx) * 4U;
        const uint32_t lbaf = core::read_le32_unchecked(raw.data() + lbaf_off);
        out.metadata_size = static_cast<uint16_t>(lbaf & 0xFFFFU);
        const uint8_t lbads = static_cast<uint8_t>((lbaf >> 16U) & 0xFFU);
        out.relative_performance = static_cast<uint8_t>((lbaf >> 24U) & 0x03U);
        if (lbads >= 9U && lbads <= 20U)
        {
            out.lba_data_size = 1U << static_cast<uint32_t>(lbads);
        }
    }
    return core::error::ok;
}

/// Parse a 4096-byte Active Namespace ID List (CNS 0x02) payload.
[[nodiscard]] inline core::error parse_active_namespace_list(std::span<const uint8_t> raw,
                                                             std::span<uint32_t> out_nsids,
                                                             std::size_t& out_count) noexcept
{
    if (raw.size() < identify_data_size)
    {
        return core::error::invalid_argument;
    }

    out_count = 0U;
    constexpr std::size_t max_entries = identify_data_size / 4U;
    for (std::size_t i = 0U; i < max_entries; ++i)
    {
        const uint32_t nsid = core::read_le32_unchecked(raw.data() + i * 4U);
        if (nsid == 0U)
        {
            break;
        }
        if (out_count < out_nsids.size())
        {
            out_nsids[out_count] = nsid;
            ++out_count;
        }
    }
    return core::error::ok;
}

} // namespace atlas::nvme
