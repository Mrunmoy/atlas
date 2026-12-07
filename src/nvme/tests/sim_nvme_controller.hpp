// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file sim_nvme_controller.hpp
/// @brief Deterministic simulated NVMe 2.0 controller for host-side protocol testing.

#pragma once

#include "atlas/core/byte_order.hpp"
#include "atlas/nvme/nvme_transport.hpp"
#include "atlas/nvme/nvme_types.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <vector>

namespace atlas::nvme::test
{

/// Simulated NVMe 2.0 controller implementing nvme_transport with real MMIO registers,
/// DMA address translation, 64-byte SQE fetch, PRP1/PRP2/PRP-list traversal, 16-byte
/// CQE posting with phase inversion, multi-namespace backing storage, and fault injection.
class sim_nvme_controller final : public nvme_transport
{
public:
    struct dma_region
    {
        uint8_t* virt{nullptr};
        uint64_t phys{0U};
        std::size_t size{0U};
    };

    struct sim_namespace
    {
        uint32_t nsid{0U};
        uint64_t sector_count{0U};
        uint32_t sector_size{512U};
        std::vector<uint8_t> storage{};
    };

    struct pending_io
    {
        uint16_t sqid{0U};
        uint16_t cqid{0U};
        uint16_t sq_head{0U};
        uint16_t cid{0U};
        completion_status status{};
        uint32_t dw0{0U};
    };

    sim_nvme_controller()
    {
        // Default CAP: MQES=63 (64 entries), CQR=1, TO=4 (2s), DSTRD=0 (4B stride),
        // CSS=0x01 (NVM), MPSMIN=0 (4KB), MPSMAX=4 (64KB).
        m_cap = (63ULL) | (1ULL << 16U) | (4ULL << 24U) | (0ULL << 32U) | (1ULL << 37U) |
                (0ULL << 48U) | (4ULL << 52U);
        m_vs = 0x00020000U; // NVMe 2.0.0
    }

    // ── Test Configuration & DMA Mapping ─────────────────────────────────────

    void register_dma_region(dma_buffer buf)
    {
        m_dma_regions.push_back(dma_region{
            .virt = buf.virt,
            .phys = buf.phys,
            .size = buf.size,
        });
    }

    void add_namespace(uint32_t nsid, uint64_t sector_count, uint32_t sector_size)
    {
        sim_namespace ns{};
        ns.nsid = nsid;
        ns.sector_count = sector_count;
        ns.sector_size = sector_size;
        ns.storage.assign(static_cast<std::size_t>(sector_count * sector_size), 0U);
        m_namespaces[nsid] = std::move(ns);
    }

    sim_namespace* get_namespace(uint32_t nsid)
    {
        auto it = m_namespaces.find(nsid);
        return (it == m_namespaces.end()) ? nullptr : &it->second;
    }

    void set_mdts(uint8_t mdts)
    {
        m_mdts = mdts;
    }

    void set_volatile_write_cache(bool present)
    {
        m_vwc_present = present;
    }

    void set_dstrd(uint8_t dstrd)
    {
        m_cap = (m_cap & ~(0xFULL << 32U)) | (static_cast<uint64_t>(dstrd & 0xFU) << 32U);
    }

    // ── Fault & Behavior Injection ───────────────────────────────────────────

    void set_defer_io_completions(bool defer)
    {
        m_defer_io = defer;
    }

    std::size_t deferred_io_count() const
    {
        return m_deferred_ios.size();
    }

    /// Release a specific deferred I/O completion by index into its CQ (allows out-of-order).
    bool release_deferred_io(std::size_t index)
    {
        if (index >= m_deferred_ios.size())
        {
            return false;
        }
        const pending_io p = m_deferred_ios[index];
        m_deferred_ios.erase(m_deferred_ios.begin() + static_cast<std::ptrdiff_t>(index));
        post_cqe(p.cqid, p.sqid, p.sq_head, p.cid, p.dw0, p.status);
        return true;
    }

    void set_hang_next_io_count(uint32_t count)
    {
        m_hang_next_io_count = count;
    }

    void set_fail_next_abort(bool fail)
    {
        m_fail_next_abort = fail;
    }

    void inject_next_io_error(status_code_type sct, uint8_t sc)
    {
        completion_status st{};
        st.sct = sct;
        st.sc = sc;
        m_injected_io_error = st;
    }

    void inject_fatal_status()
    {
        m_csts |= csts_bits::cfs;
    }

    // ── Telemetry Observers ──────────────────────────────────────────────────

    uint64_t clean_dcache_calls{0U};
    uint64_t invalidate_dcache_calls{0U};
    uint64_t wmb_calls{0U};
    uint64_t rmb_calls{0U};
    uint64_t mb_calls{0U};
    uint64_t flush_calls{0U};
    uint64_t reset_count{0U};
    uint64_t normal_shutdown_count{0U};
    uint64_t abrupt_shutdown_count{0U};
    uint64_t total_io_commands{0U};

    // ── nvme_transport Implementation ────────────────────────────────────────

    uint32_t read32(uint32_t offset) noexcept override
    {
        switch (offset)
        {
            case reg::cap: return static_cast<uint32_t>(m_cap & 0xFFFFFFFFULL);
            case reg::cap + 4U: return static_cast<uint32_t>(m_cap >> 32U);
            case reg::vs: return m_vs;
            case reg::intms: return m_int_mask;
            case reg::intmc: return m_int_mask;
            case reg::cc: return m_cc;
            case reg::csts: return m_csts;
            case reg::aqa: return m_aqa;
            default: return 0U;
        }
    }

    void write32(uint32_t offset, uint32_t value) noexcept override
    {
        switch (offset)
        {
            case reg::intms:
                m_int_mask |= value;
                return;
            case reg::intmc:
                m_int_mask &= ~value;
                return;
            case reg::cc:
                handle_cc_write(value);
                return;
            case reg::aqa:
                m_aqa = value;
                return;
            default:
                break;
        }

        if (offset >= reg::doorbell_base)
        {
            handle_doorbell_write(offset, value);
        }
    }

    uint64_t read64(uint32_t offset) noexcept override
    {
        switch (offset)
        {
            case reg::cap: return m_cap;
            case reg::asq: return m_asq;
            case reg::acq: return m_acq;
            default: return 0U;
        }
    }

    void write64(uint32_t offset, uint64_t value) noexcept override
    {
        switch (offset)
        {
            case reg::asq:
                m_asq = value;
                break;
            case reg::acq:
                m_acq = value;
                break;
            default:
                break;
        }
    }

    void clean_dcache(const void* virt, std::size_t size) noexcept override
    {
        (void)virt;
        (void)size;
        ++clean_dcache_calls;
    }

    void invalidate_dcache(void* virt, std::size_t size) noexcept override
    {
        (void)virt;
        (void)size;
        ++invalidate_dcache_calls;
    }

    void wmb() noexcept override
    {
        ++wmb_calls;
    }

    void rmb() noexcept override
    {
        ++rmb_calls;
    }

    void mb() noexcept override
    {
        ++mb_calls;
    }

    void wait_for_event(uint32_t timeout_us) noexcept override
    {
        m_clock_us += static_cast<uint64_t>(timeout_us);
    }

    uint64_t monotonic_us() noexcept override
    {
        return m_clock_us;
    }

private:
    struct sim_sq
    {
        bool active{false};
        uint16_t qid{0U};
        uint16_t cqid{0U};
        uint16_t depth{0U};
        uint16_t head{0U};
        uint16_t tail{0U};
        uint64_t base_phys{0U};
    };

    struct sim_cq
    {
        bool active{false};
        uint16_t qid{0U};
        uint16_t depth{0U};
        uint16_t head{0U};
        uint16_t tail{0U};
        bool phase{true};
        uint64_t base_phys{0U};
    };

    uint8_t* dma_to_virt(uint64_t phys, std::size_t len) const noexcept
    {
        for (const auto& r : m_dma_regions)
        {
            if (phys >= r.phys && (phys - r.phys) <= r.size &&
                len <= (r.size - static_cast<std::size_t>(phys - r.phys)))
            {
                return r.virt + static_cast<std::size_t>(phys - r.phys);
            }
        }
        return nullptr;
    }

    void handle_cc_write(uint32_t value) noexcept
    {
        const bool was_enabled = (m_cc & cc_bits::en) != 0U;
        const bool now_enabled = (value & cc_bits::en) != 0U;
        m_cc = value;

        const uint32_t shn = (value & cc_bits::shn_mask);
        if (now_enabled && shn != cc_bits::shn_none)
        {
            if (shn == cc_bits::shn_normal)
            {
                ++normal_shutdown_count;
            }
            else if (shn == cc_bits::shn_abrupt)
            {
                ++abrupt_shutdown_count;
            }
            m_csts = (m_csts & ~csts_bits::shst_mask) |
                     (csts_bits::shst_complete << csts_bits::shst_shift);
        }

        if (!was_enabled && now_enabled)
        {
            const uint8_t mps = static_cast<uint8_t>((value & cc_bits::mps_mask) >> cc_bits::mps_shift);
            m_page_size = 1U << (12U + static_cast<uint32_t>(mps));

            // Set up Admin SQ/CQ from AQA/ASQ/ACQ.
            const uint16_t asqs = static_cast<uint16_t>((m_aqa & 0x0FFFU) + 1U);
            const uint16_t acqs = static_cast<uint16_t>(((m_aqa >> 16U) & 0x0FFFU) + 1U);
            m_sqs.clear();
            m_cqs.clear();
            m_deferred_ios.clear();
            m_hung_ios.clear();

            m_cqs[0U] = sim_cq{
                .active = true,
                .qid = 0U,
                .depth = acqs,
                .head = 0U,
                .tail = 0U,
                .phase = true,
                .base_phys = m_acq,
            };
            m_sqs[0U] = sim_sq{
                .active = true,
                .qid = 0U,
                .cqid = 0U,
                .depth = asqs,
                .head = 0U,
                .tail = 0U,
                .base_phys = m_asq,
            };

            m_csts = csts_bits::rdy;
        }
        else if (was_enabled && !now_enabled)
        {
            ++reset_count;
            m_sqs.clear();
            m_cqs.clear();
            m_deferred_ios.clear();
            m_hung_ios.clear();
            m_csts = 0U;
        }
    }

    void handle_doorbell_write(uint32_t offset, uint32_t value) noexcept
    {
        const uint8_t dstrd = static_cast<uint8_t>((m_cap >> 32U) & 0xFULL);
        const uint32_t stride = 4U << dstrd;
        const uint32_t db_index = (offset - reg::doorbell_base) / stride;
        const uint16_t qid = static_cast<uint16_t>(db_index / 2U);
        const bool is_cq_head = (db_index % 2U) == 1U;

        if (is_cq_head)
        {
            auto it = m_cqs.find(qid);
            if (it != m_cqs.end() && it->second.active)
            {
                it->second.head = static_cast<uint16_t>(value & 0xFFFFU);
            }
            return;
        }

        // SQ tail doorbell
        auto it = m_sqs.find(qid);
        if (it == m_sqs.end() || !it->second.active)
        {
            return;
        }
        sim_sq& sq = it->second;
        sq.tail = static_cast<uint16_t>(value & 0xFFFFU);

        while (sq.head != sq.tail)
        {
            const uint64_t sqe_phys =
                sq.base_phys + static_cast<uint64_t>(sq.head) * static_cast<uint64_t>(sqe_size);
            const uint8_t* sqe_virt = dma_to_virt(sqe_phys, sqe_size);
            sq.head = static_cast<uint16_t>((sq.head + 1U) % sq.depth);
            if (sqe_virt == nullptr)
            {
                m_csts |= csts_bits::cfs;
                return;
            }
            const sq_entry sqe = decode_sqe(std::span<const uint8_t, sqe_size>(sqe_virt, sqe_size));
            if (qid == 0U)
            {
                process_admin_command(sqe, sq.head);
            }
            else
            {
                process_io_command(sq, sqe);
            }
        }
    }

    void post_cqe(uint16_t cqid,
                  uint16_t sqid,
                  uint16_t sq_head,
                  uint16_t cid,
                  uint32_t dw0,
                  completion_status status) noexcept
    {
        auto it = m_cqs.find(cqid);
        if (it == m_cqs.end() || !it->second.active)
        {
            return;
        }
        sim_cq& cq = it->second;
        const uint64_t cqe_phys =
            cq.base_phys + static_cast<uint64_t>(cq.tail) * static_cast<uint64_t>(cqe_size);
        uint8_t* cqe_virt = dma_to_virt(cqe_phys, cqe_size);
        if (cqe_virt == nullptr)
        {
            m_csts |= csts_bits::cfs;
            return;
        }

        status.phase = cq.phase;
        cq_entry cqe{};
        cqe.dw0 = dw0;
        cqe.dw1 = 0U;
        cqe.sq_head = sq_head;
        cqe.sq_id = sqid;
        cqe.cid = cid;
        cqe.status_field = status.encode();
        encode_cqe(cqe, std::span<uint8_t, cqe_size>(cqe_virt, cqe_size));

        cq.tail = static_cast<uint16_t>(cq.tail + 1U);
        if (cq.tail >= cq.depth)
        {
            cq.tail = 0U;
            cq.phase = !cq.phase;
        }
    }

    void process_admin_command(const sq_entry& sqe, uint16_t sq_head) noexcept
    {
        completion_status st{};
        uint32_t dw0 = 0U;

        switch (static_cast<admin_opcode>(sqe.opcode()))
        {
            case admin_opcode::identify:
                st = handle_identify(sqe);
                break;

            case admin_opcode::create_io_cq:
            {
                const uint16_t qid = static_cast<uint16_t>(sqe.cdw10 & 0xFFFFU);
                const uint16_t depth = static_cast<uint16_t>(((sqe.cdw10 >> 16U) & 0xFFFFU) + 1U);
                if (qid == 0U || depth < 2U || m_cqs.count(qid) > 0U ||
                    (sqe.prp1 % m_page_size) != 0U)
                {
                    st.sc = generic_status::invalid_field;
                }
                else
                {
                    m_cqs[qid] = sim_cq{
                        .active = true,
                        .qid = qid,
                        .depth = depth,
                        .head = 0U,
                        .tail = 0U,
                        .phase = true,
                        .base_phys = sqe.prp1,
                    };
                }
                break;
            }

            case admin_opcode::create_io_sq:
            {
                const uint16_t qid = static_cast<uint16_t>(sqe.cdw10 & 0xFFFFU);
                const uint16_t depth = static_cast<uint16_t>(((sqe.cdw10 >> 16U) & 0xFFFFU) + 1U);
                const uint16_t cqid = static_cast<uint16_t>((sqe.cdw11 >> 16U) & 0xFFFFU);
                if (qid == 0U || depth < 2U || m_sqs.count(qid) > 0U || m_cqs.count(cqid) == 0U ||
                    (sqe.prp1 % m_page_size) != 0U)
                {
                    st.sc = generic_status::invalid_field;
                }
                else
                {
                    m_sqs[qid] = sim_sq{
                        .active = true,
                        .qid = qid,
                        .cqid = cqid,
                        .depth = depth,
                        .head = 0U,
                        .tail = 0U,
                        .base_phys = sqe.prp1,
                    };
                }
                break;
            }

            case admin_opcode::delete_io_sq:
            {
                const uint16_t qid = static_cast<uint16_t>(sqe.cdw10 & 0xFFFFU);
                auto it = m_sqs.find(qid);
                if (qid == 0U || it == m_sqs.end())
                {
                    st.sc = generic_status::invalid_field;
                }
                else
                {
                    m_sqs.erase(it);
                }
                break;
            }

            case admin_opcode::delete_io_cq:
            {
                const uint16_t qid = static_cast<uint16_t>(sqe.cdw10 & 0xFFFFU);
                auto it = m_cqs.find(qid);
                bool has_sq = false;
                for (const auto& kv : m_sqs)
                {
                    if (kv.second.cqid == qid)
                    {
                        has_sq = true;
                        break;
                    }
                }
                if (qid == 0U || it == m_cqs.end() || has_sq)
                {
                    st.sc = generic_status::invalid_field;
                }
                else
                {
                    m_cqs.erase(it);
                }
                break;
            }

            case admin_opcode::abort_cmd:
            {
                const uint16_t target_sqid = static_cast<uint16_t>(sqe.cdw10 & 0xFFFFU);
                const uint16_t target_cid = static_cast<uint16_t>((sqe.cdw10 >> 16U) & 0xFFFFU);
                dw0 = 1U; // Default: not aborted

                if (!m_fail_next_abort)
                {
                    for (auto it = m_hung_ios.begin(); it != m_hung_ios.end(); ++it)
                    {
                        if (it->sqid == target_sqid && it->cid == target_cid)
                        {
                            completion_status abort_st{};
                            abort_st.sct = status_code_type::generic;
                            abort_st.sc = generic_status::abort_requested;
                            post_cqe(it->cqid, it->sqid, it->sq_head, it->cid, 0U, abort_st);
                            m_hung_ios.erase(it);
                            dw0 = 0U; // Aborted!
                            break;
                        }
                    }
                }
                else
                {
                    m_fail_next_abort = false;
                }
                break;
            }

            default:
                st.sc = generic_status::invalid_opcode;
                break;
        }

        post_cqe(0U, 0U, sq_head, sqe.cid(), dw0, st);
    }

    completion_status handle_identify(const sq_entry& sqe) noexcept
    {
        completion_status st{};
        uint8_t* dst = dma_to_virt(sqe.prp1, identify_data_size);
        if (dst == nullptr)
        {
            st.sc = generic_status::data_transfer_error;
            return st;
        }
        std::memset(dst, 0, identify_data_size);

        const auto cns = static_cast<identify_cns>(sqe.cdw10 & 0xFFU);
        if (cns == identify_cns::controller_data)
        {
            std::span<uint8_t> buf(dst, identify_data_size);
            (void)core::store_le16(buf, 0U, 0x1B36U);  // VID
            (void)core::store_le16(buf, 2U, 0x1AF4U);  // SSVID
            write_padded_ascii(dst + 4U, 20U, "ATLAS-SIM-NVME-001");
            write_padded_ascii(dst + 24U, 40U, "Atlas Simulated NVMe 2.0 Controller");
            write_padded_ascii(dst + 64U, 8U, "2.0.0");
            dst[77U] = m_mdts;
            (void)core::store_le16(buf, 78U, 1U);      // CNTLID
            (void)core::store_le32(buf, 80U, m_vs);    // VER
            dst[256U] = 3U;                            // ACL (4 concurrent aborts)
            dst[512U] = 0x66U;                         // SQES min=64B, max=64B
            dst[513U] = 0x44U;                         // CQES min=16B, max=16B
            (void)core::store_le32(buf, 516U, static_cast<uint32_t>(m_namespaces.size()));
            (void)core::store_le16(buf, 520U, 0x0000U); // ONCS
            dst[525U] = m_vwc_present ? 0x01U : 0x00U; // VWC
            return st;
        }

        if (cns == identify_cns::active_namespace_list)
        {
            std::span<uint8_t> buf(dst, identify_data_size);
            std::size_t idx = 0U;
            for (const auto& kv : m_namespaces)
            {
                if (kv.first > sqe.nsid && idx < 1024U)
                {
                    (void)core::store_le32(buf, idx * 4U, kv.first);
                    ++idx;
                }
            }
            return st;
        }

        if (cns == identify_cns::namespace_data)
        {
            auto it = m_namespaces.find(sqe.nsid);
            if (it == m_namespaces.end())
            {
                st.sc = generic_status::invalid_namespace_or_format;
                return st;
            }
            const sim_namespace& ns = it->second;
            std::span<uint8_t> buf(dst, identify_data_size);
            (void)core::store_le64(buf, 0U, ns.sector_count);  // NSZE
            (void)core::store_le64(buf, 8U, ns.sector_count);  // NCAP
            (void)core::store_le64(buf, 16U, ns.sector_count); // NUSE
            dst[24U] = 0U;                                     // NSFEAT
            dst[25U] = 0U;                                     // NLBAF (1 format)
            dst[26U] = 0U;                                     // FLBAS (index 0)

            uint8_t lbads = 9U;
            uint32_t sz = ns.sector_size;
            while (sz > 512U && lbads < 20U)
            {
                sz >>= 1U;
                ++lbads;
            }
            const uint32_t lbaf0 = static_cast<uint32_t>(lbads) << 16U;
            (void)core::store_le32(buf, 128U, lbaf0);
            return st;
        }

        st.sc = generic_status::invalid_field;
        return st;
    }

    void process_io_command(const sim_sq& sq, const sq_entry& sqe) noexcept
    {
        ++total_io_commands;

        if (m_hang_next_io_count > 0U)
        {
            --m_hang_next_io_count;
            m_hung_ios.push_back(pending_io{
                .sqid = sq.qid,
                .cqid = sq.cqid,
                .sq_head = sq.head,
                .cid = sqe.cid(),
                .status = completion_status{},
                .dw0 = 0U,
            });
            return;
        }

        completion_status st{};
        if (m_injected_io_error.has_value())
        {
            st = *m_injected_io_error;
            m_injected_io_error.reset();
        }
        else
        {
            auto ns_it = m_namespaces.find(sqe.nsid);
            if (ns_it == m_namespaces.end())
            {
                st.sc = generic_status::invalid_namespace_or_format;
            }
            else
            {
                sim_namespace& ns = ns_it->second;
                const auto opc = static_cast<nvm_opcode>(sqe.opcode());
                if (opc == nvm_opcode::flush)
                {
                    ++flush_calls;
                }
                else if (opc == nvm_opcode::read || opc == nvm_opcode::write)
                {
                    const uint64_t lba = static_cast<uint64_t>(sqe.cdw10) |
                                         (static_cast<uint64_t>(sqe.cdw11) << 32U);
                    const uint32_t nlb = (sqe.cdw12 & 0xFFFFU) + 1U;
                    if (lba > ns.sector_count || static_cast<uint64_t>(nlb) > (ns.sector_count - lba))
                    {
                        st.sc = generic_status::lba_out_of_range;
                    }
                    else
                    {
                        const std::size_t byte_off =
                            static_cast<std::size_t>(lba * static_cast<uint64_t>(ns.sector_size));
                        const std::size_t total_bytes =
                            static_cast<std::size_t>(nlb) * static_cast<std::size_t>(ns.sector_size);
                        const bool is_read = (opc == nvm_opcode::read);
                        if (!dma_transfer_prp(
                                sqe.prp1, sqe.prp2, ns.storage.data() + byte_off, total_bytes, is_read))
                        {
                            st.sc = generic_status::data_transfer_error;
                        }
                    }
                }
                else
                {
                    st.sc = generic_status::invalid_opcode;
                }
            }
        }

        if (m_defer_io)
        {
            m_deferred_ios.push_back(pending_io{
                .sqid = sq.qid,
                .cqid = sq.cqid,
                .sq_head = sq.head,
                .cid = sqe.cid(),
                .status = st,
                .dw0 = 0U,
            });
            return;
        }

        post_cqe(sq.cqid, sq.qid, sq.head, sqe.cid(), 0U, st);
    }

    /// Real PRP1 / PRP2 / chained PRP-list DMA transfer engine.
    bool dma_transfer_prp(uint64_t prp1,
                          uint64_t prp2,
                          uint8_t* media_ptr,
                          std::size_t total_bytes,
                          bool controller_to_host) const noexcept
    {
        if (total_bytes == 0U || (prp1 & 0x3ULL) != 0U)
        {
            return false;
        }

        const uint64_t page_mask = static_cast<uint64_t>(m_page_size) - 1ULL;
        const std::size_t first_off = static_cast<std::size_t>(prp1 & page_mask);
        const std::size_t first_len =
            std::min(total_bytes, static_cast<std::size_t>(m_page_size) - first_off);

        uint8_t* host_ptr = dma_to_virt(prp1, first_len);
        if (host_ptr == nullptr)
        {
            return false;
        }
        if (controller_to_host)
        {
            std::memcpy(host_ptr, media_ptr, first_len);
        }
        else
        {
            std::memcpy(media_ptr, host_ptr, first_len);
        }

        std::size_t copied = first_len;
        std::size_t remaining = total_bytes - copied;
        if (remaining == 0U)
        {
            return true;
        }

        // 2-page transfer: PRP2 is the direct second data page.
        if (remaining <= static_cast<std::size_t>(m_page_size))
        {
            if ((prp2 & page_mask) != 0U)
            {
                return false;
            }
            uint8_t* p2_virt = dma_to_virt(prp2, remaining);
            if (p2_virt == nullptr)
            {
                return false;
            }
            if (controller_to_host)
            {
                std::memcpy(p2_virt, media_ptr + copied, remaining);
            }
            else
            {
                std::memcpy(media_ptr + copied, p2_virt, remaining);
            }
            return true;
        }

        // 3+ page transfer: PRP2 points to a PRP list (possibly chained across multiple pages).
        if ((prp2 & page_mask) != 0U)
        {
            return false;
        }
        uint64_t list_phys = prp2;
        const std::size_t entries_per_page = static_cast<std::size_t>(m_page_size) / 8U;
        std::size_t entry_idx = 0U;

        while (remaining > 0U)
        {
            const uint8_t* list_virt = dma_to_virt(list_phys, m_page_size);
            if (list_virt == nullptr)
            {
                return false;
            }

            if (entry_idx == (entries_per_page - 1U) &&
                remaining > static_cast<std::size_t>(m_page_size))
            {
                // Chain to next PRP list page.
                list_phys = core::read_le64_unchecked(list_virt + entry_idx * 8U);
                if ((list_phys & page_mask) != 0U)
                {
                    return false;
                }
                entry_idx = 0U;
                continue;
            }

            const uint64_t data_phys = core::read_le64_unchecked(list_virt + entry_idx * 8U);
            if ((data_phys & page_mask) != 0U)
            {
                return false;
            }
            const std::size_t chunk =
                std::min(remaining, static_cast<std::size_t>(m_page_size));
            uint8_t* data_virt = dma_to_virt(data_phys, chunk);
            if (data_virt == nullptr)
            {
                return false;
            }
            if (controller_to_host)
            {
                std::memcpy(data_virt, media_ptr + copied, chunk);
            }
            else
            {
                std::memcpy(media_ptr + copied, data_virt, chunk);
            }
            copied += chunk;
            remaining -= chunk;
            ++entry_idx;
        }

        return true;
    }

    static void write_padded_ascii(uint8_t* dst, std::size_t len, const char* str) noexcept
    {
        std::memset(dst, ' ', len);
        const std::size_t slen = std::strlen(str);
        std::memcpy(dst, str, std::min(len, slen));
    }

    uint64_t m_cap{0U};
    uint32_t m_vs{0U};
    uint32_t m_int_mask{0U};
    uint32_t m_cc{0U};
    uint32_t m_csts{0U};
    uint32_t m_aqa{0U};
    uint64_t m_asq{0U};
    uint64_t m_acq{0U};
    uint32_t m_page_size{4096U};
    uint8_t m_mdts{0U};
    bool m_vwc_present{true};
    uint64_t m_clock_us{1000U};

    std::vector<dma_region> m_dma_regions{};
    std::map<uint32_t, sim_namespace> m_namespaces{};
    std::map<uint16_t, sim_sq> m_sqs{};
    std::map<uint16_t, sim_cq> m_cqs{};

    bool m_defer_io{false};
    std::vector<pending_io> m_deferred_ios{};
    uint32_t m_hang_next_io_count{0U};
    std::vector<pending_io> m_hung_ios{};
    bool m_fail_next_abort{false};
    std::optional<completion_status> m_injected_io_error{};
};

} // namespace atlas::nvme::test
