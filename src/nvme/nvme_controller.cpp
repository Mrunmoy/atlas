// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file nvme_controller.cpp
/// @brief Portable zero-allocation NVMe 2.0 controller driver implementation.

#include "atlas/nvme/nvme_controller.hpp"

#include "atlas/core/byte_order.hpp"

#include <limits>

namespace atlas::nvme
{

core::error build_prp(dma_buffer data_buf,
                      std::size_t transfer_bytes,
                      uint32_t page_size,
                      dma_buffer prp_list_buf,
                      prp_descriptor& out_prp) noexcept
{
    out_prp = prp_descriptor{};

    if (transfer_bytes == 0U || page_size < 4096U || (page_size & (page_size - 1U)) != 0U)
    {
        return core::error::invalid_argument;
    }
    if (!data_buf.valid() || data_buf.size < transfer_bytes)
    {
        return core::error::invalid_argument;
    }
    // NVMe Base Spec: PRP1 must be DWORD (4-byte) aligned.
    if (!data_buf.is_phys_aligned(4U))
    {
        return core::error::alignment_error;
    }

    const uint64_t page_mask = static_cast<uint64_t>(page_size) - 1ULL;
    const std::size_t offset_in_page = static_cast<std::size_t>(data_buf.phys & page_mask);
    const std::size_t first_page_bytes = static_cast<std::size_t>(page_size) - offset_in_page;

    out_prp.prp1 = data_buf.phys;

    if (transfer_bytes <= first_page_bytes)
    {
        out_prp.prp2 = 0U;
        out_prp.prp_list_bytes = 0U;
        return core::error::ok;
    }

    std::size_t remaining = transfer_bytes - first_page_bytes;
    uint64_t next_phys = data_buf.phys + static_cast<uint64_t>(first_page_bytes);

    if (remaining <= static_cast<std::size_t>(page_size))
    {
        out_prp.prp2 = next_phys;
        out_prp.prp_list_bytes = 0U;
        return core::error::ok;
    }

    // 3 or more pages: build a PRP list (with multi-page chaining if required).
    if (!prp_list_buf.valid() || !prp_list_buf.is_phys_aligned(page_size))
    {
        return core::error::alignment_error;
    }
    if (prp_list_buf.size < static_cast<std::size_t>(page_size))
    {
        return core::error::out_of_range;
    }

    const std::size_t entries_per_page = static_cast<std::size_t>(page_size) / 8U;
    std::size_t list_page_idx = 0U;
    std::size_t entry_idx = 0U;
    out_prp.prp2 = prp_list_buf.phys;

    while (remaining > 0U)
    {
        const bool more_than_one_page_left = remaining > static_cast<std::size_t>(page_size);
        if (entry_idx == (entries_per_page - 1U) && more_than_one_page_left)
        {
            // Last slot in current PRP list page must chain to the next PRP list page.
            const std::size_t next_list_page = list_page_idx + 1U;
            const std::size_t next_list_end =
                (next_list_page + 1U) * static_cast<std::size_t>(page_size);
            if (next_list_end > prp_list_buf.size)
            {
                return core::error::out_of_range;
            }
            const uint64_t next_list_phys =
                prp_list_buf.phys +
                static_cast<uint64_t>(next_list_page) * static_cast<uint64_t>(page_size);
            const std::size_t slot_off =
                list_page_idx * static_cast<std::size_t>(page_size) + entry_idx * 8U;
            (void)core::store_le64(
                std::span<uint8_t>(prp_list_buf.virt + slot_off, 8U), 0U, next_list_phys);

            list_page_idx = next_list_page;
            entry_idx = 0U;
        }

        const std::size_t slot_off =
            list_page_idx * static_cast<std::size_t>(page_size) + entry_idx * 8U;
        if (slot_off + 8U > prp_list_buf.size)
        {
            return core::error::out_of_range;
        }
        (void)core::store_le64(
            std::span<uint8_t>(prp_list_buf.virt + slot_off, 8U), 0U, next_phys);

        next_phys += static_cast<uint64_t>(page_size);
        remaining = (remaining > static_cast<std::size_t>(page_size))
                        ? (remaining - static_cast<std::size_t>(page_size))
                        : 0U;
        ++entry_idx;
    }

    out_prp.prp_list_bytes = (list_page_idx + 1U) * static_cast<std::size_t>(page_size);
    return core::error::ok;
}

nvme_controller::nvme_controller(nvme_transport& transport,
                                 const nvme_controller_config& config) noexcept
    : m_transport(transport)
    , m_cfg(config)
{
}

bool nvme_controller::is_fatal() const noexcept
{
    const uint32_t csts = m_transport.read32(reg::csts);
    return (csts & csts_bits::cfs) != 0U;
}

uint64_t nvme_controller::max_transfer_bytes() const noexcept
{
    const uint64_t prp_limit = max_prp_bytes(m_cfg.prp_list_buf.size, m_page_size);
    const uint64_t mdts_limit = m_ctrl_info.max_transfer_bytes(m_cap.min_page_size());
    if (mdts_limit == 0ULL)
    {
        return prp_limit;
    }
    return (prp_limit < mdts_limit) ? prp_limit : mdts_limit;
}

core::error nvme_controller::wait_for_ready(bool expected_ready, uint64_t timeout_us) noexcept
{
    const uint64_t start_us = m_transport.monotonic_us();
    for (;;)
    {
        const uint32_t csts = m_transport.read32(reg::csts);
        if ((csts & csts_bits::cfs) != 0U)
        {
            return core::error::io_error;
        }
        const bool is_ready = (csts & csts_bits::rdy) != 0U;
        if (is_ready == expected_ready)
        {
            return core::error::ok;
        }
        const uint64_t now_us = m_transport.monotonic_us();
        if (now_us >= start_us && (now_us - start_us) >= timeout_us)
        {
            return core::error::timeout;
        }
        m_transport.wait_for_event(m_cfg.poll_interval_us);
    }
}

void nvme_controller::ring_sq_tail(uint16_t qid, uint16_t sq_tail) noexcept
{
    m_transport.wmb();
    m_transport.write32(reg::sq_tail_doorbell(qid, m_cap.dstrd), static_cast<uint32_t>(sq_tail));
}

void nvme_controller::ring_cq_head(uint16_t qid, uint16_t cq_head) noexcept
{
    m_transport.wmb();
    m_transport.write32(reg::cq_head_doorbell(qid, m_cap.dstrd), static_cast<uint32_t>(cq_head));
}

core::error nvme_controller::init() noexcept
{
    m_initialized = false;
    m_last_status = completion_status{};

    // 1. Discover CAP and VS.
    const uint64_t raw_cap = m_transport.read64(reg::cap);
    const uint32_t raw_vs = m_transport.read32(reg::vs);
    m_cap = controller_capabilities::decode(raw_cap, raw_vs);

    if (!m_cap.supports_nvm_command_set())
    {
        return core::error::unsupported;
    }
    if (m_cap.mpsmin > m_cap.mpsmax || m_cap.mpsmin > 8U)
    {
        return core::error::unsupported;
    }

    m_page_size = m_cap.min_page_size();
    if (m_cfg.admin_queue_depth < 2U || m_cfg.admin_queue_depth > 4096U ||
        static_cast<uint32_t>(m_cfg.admin_queue_depth) > m_cap.max_queue_entries())
    {
        return core::error::invalid_argument;
    }
    if (!m_cfg.identify_buf.valid() || m_cfg.identify_buf.size < identify_data_size)
    {
        return core::error::invalid_argument;
    }
    if (!m_cfg.identify_buf.is_phys_aligned(m_page_size))
    {
        return core::error::alignment_error;
    }

    const uint64_t ready_timeout_us =
        (m_cfg.reset_timeout_us != 0U) ? static_cast<uint64_t>(m_cfg.reset_timeout_us)
                                       : m_cap.timeout_us();

    // 2. Disable controller (CC.EN = 0) and wait for CSTS.RDY = 0.
    const uint32_t old_cc = m_transport.read32(reg::cc);
    if ((old_cc & cc_bits::en) != 0U)
    {
        m_transport.write32(reg::cc, old_cc & ~cc_bits::en);
        m_transport.mb();
    }
    const core::error disable_err = wait_for_ready(false, ready_timeout_us);
    if (disable_err != core::error::ok)
    {
        return disable_err;
    }

    // 3. Initialize caller-owned Admin SQ/CQ rings.
    const core::error q_err = m_admin_queue.init(0U,
                                                 m_cfg.admin_queue_depth,
                                                 m_cfg.admin_sq_buf,
                                                 m_cfg.admin_cq_buf,
                                                 m_cfg.admin_slots,
                                                 m_page_size);
    if (q_err != core::error::ok)
    {
        return q_err;
    }
    m_transport.clean_dcache(m_cfg.admin_sq_buf.virt,
                             static_cast<std::size_t>(m_cfg.admin_queue_depth) * sqe_size);
    m_transport.clean_dcache(m_cfg.admin_cq_buf.virt,
                             static_cast<std::size_t>(m_cfg.admin_queue_depth) * cqe_size);

    // 4. Mask interrupts and program AQA, ASQ, ACQ.
    m_transport.write32(reg::intms, 0xFFFFFFFFU);
    const uint32_t q_minus_1 = static_cast<uint32_t>(m_cfg.admin_queue_depth - 1U);
    const uint32_t aqa_val = (q_minus_1 << 16U) | q_minus_1;
    m_transport.write32(reg::aqa, aqa_val);
    m_transport.write64(reg::asq, m_cfg.admin_sq_buf.phys);
    m_transport.write64(reg::acq, m_cfg.admin_cq_buf.phys);
    m_transport.wmb();

    // 5. Enable controller with NVM command set, selected MPS, 64B SQE, 16B CQE.
    const uint32_t cc_val = cc_bits::en |
                            (static_cast<uint32_t>(m_cap.mpsmin) << cc_bits::mps_shift) |
                            cc_bits::default_iosqes | cc_bits::default_iocqes;
    m_transport.write32(reg::cc, cc_val);
    m_transport.mb();

    const core::error enable_err = wait_for_ready(true, ready_timeout_us);
    if (enable_err != core::error::ok)
    {
        return enable_err;
    }

    // 6. Issue Admin Identify Controller (CNS 0x01).
    sq_entry id_sqe{};
    id_sqe.set_opcode(static_cast<uint8_t>(admin_opcode::identify));
    id_sqe.nsid = 0U;
    id_sqe.prp1 = m_cfg.identify_buf.phys;
    id_sqe.prp2 = 0U;
    id_sqe.cdw10 = static_cast<uint32_t>(identify_cns::controller_data);

    cq_entry cqe{};
    const core::error id_err =
        submit_and_wait_admin(id_sqe, m_cfg.identify_buf.virt, identify_data_size, cqe);
    if (id_err != core::error::ok)
    {
        return id_err;
    }

    const core::error parse_err = parse_identify_controller(
        std::span<const uint8_t>(m_cfg.identify_buf.virt, identify_data_size), m_ctrl_info);
    if (parse_err != core::error::ok)
    {
        return parse_err;
    }

    m_initialized = true;
    return core::error::ok;
}

core::error nvme_controller::reset() noexcept
{
    m_initialized = false;
    return init();
}

core::error nvme_controller::shutdown(bool abrupt) noexcept
{
    if (!m_initialized)
    {
        return core::error::ok;
    }

    const uint32_t shn_bits = abrupt ? cc_bits::shn_abrupt : cc_bits::shn_normal;
    uint32_t cc_val = m_transport.read32(reg::cc);
    cc_val = (cc_val & ~cc_bits::shn_mask) | shn_bits | cc_bits::en;
    m_transport.write32(reg::cc, cc_val);
    m_transport.mb();

    const uint64_t timeout_us =
        (m_cfg.reset_timeout_us != 0U) ? static_cast<uint64_t>(m_cfg.reset_timeout_us)
                                       : m_cap.timeout_us();
    const uint64_t start_us = m_transport.monotonic_us();
    core::error err = core::error::ok;
    for (;;)
    {
        const uint32_t csts = m_transport.read32(reg::csts);
        if ((csts & csts_bits::cfs) != 0U)
        {
            err = core::error::io_error;
            break;
        }
        if (csts_bits::shutdown_status(csts) == csts_bits::shst_complete)
        {
            break;
        }
        const uint64_t now_us = m_transport.monotonic_us();
        if (now_us >= start_us && (now_us - start_us) >= timeout_us)
        {
            err = core::error::timeout;
            break;
        }
        m_transport.wait_for_event(m_cfg.poll_interval_us);
    }

    // Disable CC.EN after shutdown completes.
    m_transport.write32(reg::cc, cc_val & ~cc_bits::en);
    m_transport.mb();
    m_initialized = false;
    return err;
}

core::error nvme_controller::submit_and_wait_admin(const sq_entry& sqe,
                                                   void* read_dma_virt,
                                                   std::size_t read_dma_size,
                                                   cq_entry& out_cqe) noexcept
{
    uint16_t cid = 0U;
    const void* sqe_virt = nullptr;
    const uint64_t submit_us = m_transport.monotonic_us();
    const core::error enq_err = m_admin_queue.enqueue(sqe,
                                                      submit_us,
                                                      m_cfg.admin_timeout_us,
                                                      nullptr,
                                                      read_dma_virt,
                                                      read_dma_size,
                                                      cid,
                                                      sqe_virt);
    if (enq_err != core::error::ok)
    {
        return enq_err;
    }

    m_transport.clean_dcache(sqe_virt, sqe_size);
    ring_sq_tail(0U, m_admin_queue.sq_tail());

    for (;;)
    {
        if (is_fatal())
        {
            return core::error::io_error;
        }

        m_transport.invalidate_dcache(m_admin_queue.current_cqe_virt(), cqe_size);
        m_transport.rmb();

        cq_entry cqe{};
        command_slot slot{};
        if (m_admin_queue.poll_completion(cqe, slot))
        {
            ring_cq_head(0U, m_admin_queue.cq_head());
            if (slot.read_dma_virt != nullptr && slot.read_dma_size > 0U)
            {
                m_transport.invalidate_dcache(slot.read_dma_virt, slot.read_dma_size);
                m_transport.rmb();
            }
            if (cqe.cid == cid)
            {
                out_cqe = cqe;
                m_last_status = cqe.status();
                return to_core_error(m_last_status);
            }
            continue;
        }

        const uint64_t now_us = m_transport.monotonic_us();
        if (now_us >= submit_us && (now_us - submit_us) >= static_cast<uint64_t>(m_cfg.admin_timeout_us))
        {
            m_admin_queue.release_slot(cid);
            return core::error::timeout;
        }
        m_transport.wait_for_event(m_cfg.poll_interval_us);
    }
}

core::error nvme_controller::enumerate_active_namespaces(std::span<uint32_t> out_nsids,
                                                         std::size_t& out_count) noexcept
{
    out_count = 0U;
    if (!m_initialized)
    {
        return core::error::device_not_ready;
    }

    sq_entry sqe{};
    sqe.set_opcode(static_cast<uint8_t>(admin_opcode::identify));
    sqe.nsid = 0U;
    sqe.prp1 = m_cfg.identify_buf.phys;
    sqe.prp2 = 0U;
    sqe.cdw10 = static_cast<uint32_t>(identify_cns::active_namespace_list);

    cq_entry cqe{};
    const core::error err =
        submit_and_wait_admin(sqe, m_cfg.identify_buf.virt, identify_data_size, cqe);
    if (err != core::error::ok)
    {
        return err;
    }

    return parse_active_namespace_list(
        std::span<const uint8_t>(m_cfg.identify_buf.virt, identify_data_size),
        out_nsids,
        out_count);
}

core::error nvme_controller::identify_namespace(uint32_t nsid,
                                                identify_namespace_data& out_ns) noexcept
{
    if (!m_initialized)
    {
        return core::error::device_not_ready;
    }
    if (nsid == 0U)
    {
        return core::error::invalid_argument;
    }

    sq_entry sqe{};
    sqe.set_opcode(static_cast<uint8_t>(admin_opcode::identify));
    sqe.nsid = nsid;
    sqe.prp1 = m_cfg.identify_buf.phys;
    sqe.prp2 = 0U;
    sqe.cdw10 = static_cast<uint32_t>(identify_cns::namespace_data);

    cq_entry cqe{};
    const core::error err =
        submit_and_wait_admin(sqe, m_cfg.identify_buf.virt, identify_data_size, cqe);
    if (err != core::error::ok)
    {
        return err;
    }

    return parse_identify_namespace(
        nsid, std::span<const uint8_t>(m_cfg.identify_buf.virt, identify_data_size), out_ns);
}

core::error nvme_controller::create_io_queue_pair(nvme_queue_pair& io_queue,
                                                  uint16_t qid,
                                                  uint16_t depth,
                                                  dma_buffer sq_buf,
                                                  dma_buffer cq_buf,
                                                  std::span<command_slot> slots) noexcept
{
    if (!m_initialized)
    {
        return core::error::device_not_ready;
    }
    if (qid == 0U || depth < 2U || static_cast<uint32_t>(depth) > m_cap.max_queue_entries())
    {
        return core::error::invalid_argument;
    }

    const core::error q_err = io_queue.init(qid, depth, sq_buf, cq_buf, slots, m_page_size);
    if (q_err != core::error::ok)
    {
        return q_err;
    }
    m_transport.clean_dcache(sq_buf.virt, static_cast<std::size_t>(depth) * sqe_size);
    m_transport.clean_dcache(cq_buf.virt, static_cast<std::size_t>(depth) * cqe_size);

    // 1. Create I/O Completion Queue (opcode 0x05).
    sq_entry cq_sqe{};
    cq_sqe.set_opcode(static_cast<uint8_t>(admin_opcode::create_io_cq));
    cq_sqe.prp1 = cq_buf.phys;
    cq_sqe.cdw10 = (static_cast<uint32_t>(depth - 1U) << 16U) | static_cast<uint32_t>(qid);
    cq_sqe.cdw11 = 0x00000001U; // PC=1 (Physically Contiguous), IEN=0 (polling mode)

    cq_entry cqe{};
    const core::error cq_err = submit_and_wait_admin(cq_sqe, nullptr, 0U, cqe);
    if (cq_err != core::error::ok)
    {
        return cq_err;
    }

    // 2. Create I/O Submission Queue (opcode 0x01) bound to CQID = qid.
    sq_entry sq_sqe{};
    sq_sqe.set_opcode(static_cast<uint8_t>(admin_opcode::create_io_sq));
    sq_sqe.prp1 = sq_buf.phys;
    sq_sqe.cdw10 = (static_cast<uint32_t>(depth - 1U) << 16U) | static_cast<uint32_t>(qid);
    sq_sqe.cdw11 = (static_cast<uint32_t>(qid) << 16U) | 0x00000001U; // CQID=qid, PC=1

    const core::error sq_err = submit_and_wait_admin(sq_sqe, nullptr, 0U, cqe);
    if (sq_err != core::error::ok)
    {
        // Roll back the created I/O CQ.
        sq_entry del_cq{};
        del_cq.set_opcode(static_cast<uint8_t>(admin_opcode::delete_io_cq));
        del_cq.cdw10 = static_cast<uint32_t>(qid);
        cq_entry del_cqe{};
        (void)submit_and_wait_admin(del_cq, nullptr, 0U, del_cqe);
        return sq_err;
    }

    return core::error::ok;
}

core::error nvme_controller::delete_io_queue_pair(nvme_queue_pair& io_queue) noexcept
{
    if (!m_initialized)
    {
        return core::error::device_not_ready;
    }
    if (!io_queue.is_initialized() || io_queue.qid() == 0U)
    {
        return core::error::invalid_argument;
    }

    const uint16_t qid = io_queue.qid();

    // NVMe spec requires deleting SQ before its associated CQ.
    sq_entry del_sq{};
    del_sq.set_opcode(static_cast<uint8_t>(admin_opcode::delete_io_sq));
    del_sq.cdw10 = static_cast<uint32_t>(qid);

    cq_entry cqe{};
    const core::error sq_err = submit_and_wait_admin(del_sq, nullptr, 0U, cqe);
    if (sq_err != core::error::ok)
    {
        return sq_err;
    }

    sq_entry del_cq{};
    del_cq.set_opcode(static_cast<uint8_t>(admin_opcode::delete_io_cq));
    del_cq.cdw10 = static_cast<uint32_t>(qid);

    const core::error cq_err = submit_and_wait_admin(del_cq, nullptr, 0U, cqe);
    io_queue.reset();
    return cq_err;
}

core::error nvme_controller::submit_io_rw(nvme_queue_pair& io_queue,
                                          nvm_opcode opcode,
                                          uint32_t nsid,
                                          uint64_t lba,
                                          uint32_t num_blocks,
                                          uint32_t block_size,
                                          dma_buffer data_buf,
                                          dma_buffer prp_list_buf,
                                          void* user_context,
                                          uint16_t& out_cid) noexcept
{
    if (!m_initialized || !io_queue.is_initialized() || io_queue.qid() == 0U)
    {
        return core::error::device_not_ready;
    }
    if (is_fatal())
    {
        return core::error::io_error;
    }
    if (nsid == 0U || num_blocks == 0U || num_blocks > 65536U || block_size < 512U)
    {
        return core::error::invalid_argument;
    }

    const uint64_t total_bytes_u64 =
        static_cast<uint64_t>(num_blocks) * static_cast<uint64_t>(block_size);
    if (total_bytes_u64 > static_cast<uint64_t>(std::numeric_limits<std::size_t>::max()))
    {
        return core::error::out_of_range;
    }
    const std::size_t transfer_bytes = static_cast<std::size_t>(total_bytes_u64);

    // Enforce controller MDTS if reported.
    const uint64_t mdts_bytes = m_ctrl_info.max_transfer_bytes(m_cap.min_page_size());
    if (mdts_bytes != 0ULL && total_bytes_u64 > mdts_bytes)
    {
        return core::error::out_of_range;
    }

    const dma_buffer effective_prp_buf =
        prp_list_buf.valid() ? prp_list_buf : m_cfg.prp_list_buf;
    prp_descriptor prp{};
    const core::error prp_err =
        build_prp(data_buf, transfer_bytes, m_page_size, effective_prp_buf, prp);
    if (prp_err != core::error::ok)
    {
        return prp_err;
    }

    if (opcode == nvm_opcode::write)
    {
        m_transport.clean_dcache(data_buf.virt, transfer_bytes);
    }
    if (prp.prp_list_bytes > 0U)
    {
        m_transport.clean_dcache(effective_prp_buf.virt, prp.prp_list_bytes);
    }

    sq_entry sqe{};
    sqe.set_opcode(static_cast<uint8_t>(opcode));
    sqe.nsid = nsid;
    sqe.prp1 = prp.prp1;
    sqe.prp2 = prp.prp2;
    sqe.cdw10 = static_cast<uint32_t>(lba & 0xFFFFFFFFULL);
    sqe.cdw11 = static_cast<uint32_t>((lba >> 32U) & 0xFFFFFFFFULL);
    sqe.cdw12 = static_cast<uint32_t>(num_blocks - 1U) & 0xFFFFU; // 0-based NLB

    void* read_virt = (opcode == nvm_opcode::read) ? static_cast<void*>(data_buf.virt) : nullptr;
    const std::size_t read_sz = (opcode == nvm_opcode::read) ? transfer_bytes : 0U;

    const void* sqe_virt = nullptr;
    const uint64_t now_us = m_transport.monotonic_us();
    const core::error enq_err = io_queue.enqueue(
        sqe, now_us, m_cfg.io_timeout_us, user_context, read_virt, read_sz, out_cid, sqe_virt);
    if (enq_err != core::error::ok)
    {
        return enq_err;
    }

    m_transport.clean_dcache(sqe_virt, sqe_size);
    ring_sq_tail(io_queue.qid(), io_queue.sq_tail());
    return core::error::ok;
}

core::error nvme_controller::submit_read(nvme_queue_pair& io_queue,
                                         uint32_t nsid,
                                         uint64_t lba,
                                         uint16_t num_blocks,
                                         uint32_t block_size,
                                         dma_buffer data_buf,
                                         dma_buffer prp_list_buf,
                                         void* user_context,
                                         uint16_t& out_cid) noexcept
{
    return submit_io_rw(io_queue,
                        nvm_opcode::read,
                        nsid,
                        lba,
                        static_cast<uint32_t>(num_blocks),
                        block_size,
                        data_buf,
                        prp_list_buf,
                        user_context,
                        out_cid);
}

core::error nvme_controller::submit_write(nvme_queue_pair& io_queue,
                                          uint32_t nsid,
                                          uint64_t lba,
                                          uint16_t num_blocks,
                                          uint32_t block_size,
                                          dma_buffer data_buf,
                                          dma_buffer prp_list_buf,
                                          void* user_context,
                                          uint16_t& out_cid) noexcept
{
    return submit_io_rw(io_queue,
                        nvm_opcode::write,
                        nsid,
                        lba,
                        static_cast<uint32_t>(num_blocks),
                        block_size,
                        data_buf,
                        prp_list_buf,
                        user_context,
                        out_cid);
}

core::error nvme_controller::submit_flush(nvme_queue_pair& io_queue,
                                          uint32_t nsid,
                                          void* user_context,
                                          uint16_t& out_cid) noexcept
{
    if (!m_initialized || !io_queue.is_initialized() || io_queue.qid() == 0U)
    {
        return core::error::device_not_ready;
    }
    if (is_fatal())
    {
        return core::error::io_error;
    }
    if (nsid == 0U)
    {
        return core::error::invalid_argument;
    }

    sq_entry sqe{};
    sqe.set_opcode(static_cast<uint8_t>(nvm_opcode::flush));
    sqe.nsid = nsid;

    const void* sqe_virt = nullptr;
    const uint64_t now_us = m_transport.monotonic_us();
    const core::error enq_err = io_queue.enqueue(
        sqe, now_us, m_cfg.io_timeout_us, user_context, nullptr, 0U, out_cid, sqe_virt);
    if (enq_err != core::error::ok)
    {
        return enq_err;
    }

    m_transport.clean_dcache(sqe_virt, sqe_size);
    ring_sq_tail(io_queue.qid(), io_queue.sq_tail());
    return core::error::ok;
}

bool nvme_controller::poll_io_completion(nvme_queue_pair& io_queue,
                                         io_completion& out_comp) noexcept
{
    if (!io_queue.is_initialized())
    {
        return false;
    }

    m_transport.invalidate_dcache(io_queue.current_cqe_virt(), cqe_size);
    m_transport.rmb();

    cq_entry cqe{};
    command_slot slot{};
    if (!io_queue.poll_completion(cqe, slot))
    {
        return false;
    }

    ring_cq_head(io_queue.qid(), io_queue.cq_head());

    if (slot.read_dma_virt != nullptr && slot.read_dma_size > 0U)
    {
        m_transport.invalidate_dcache(slot.read_dma_virt, slot.read_dma_size);
        m_transport.rmb();
    }

    const completion_status st = cqe.status();
    m_last_status = st;

    out_comp = io_completion{
        .cid = cqe.cid,
        .err = to_core_error(st),
        .status = st,
        .dw0 = cqe.dw0,
        .user_context = slot.user_context,
    };
    return true;
}

core::error nvme_controller::wait_io_completion(nvme_queue_pair& io_queue,
                                                io_completion& out_comp,
                                                uint32_t timeout_us) noexcept
{
    const uint64_t start_us = m_transport.monotonic_us();
    for (;;)
    {
        if (is_fatal())
        {
            return core::error::io_error;
        }
        if (poll_io_completion(io_queue, out_comp))
        {
            return core::error::ok;
        }
        const uint64_t now_us = m_transport.monotonic_us();
        if (now_us >= start_us && (now_us - start_us) >= static_cast<uint64_t>(timeout_us))
        {
            return core::error::timeout;
        }
        m_transport.wait_for_event(m_cfg.poll_interval_us);
    }
}

core::error nvme_controller::wait_for_specific_io(nvme_queue_pair& io_queue,
                                                  uint16_t target_cid) noexcept
{
    const uint64_t start_us = m_transport.monotonic_us();
    for (;;)
    {
        if (is_fatal())
        {
            return core::error::io_error;
        }
        io_completion comp{};
        if (poll_io_completion(io_queue, comp))
        {
            if (comp.cid == target_cid)
            {
                return comp.err;
            }
            continue;
        }
        const uint64_t now_us = m_transport.monotonic_us();
        if (now_us >= start_us &&
            (now_us - start_us) >= static_cast<uint64_t>(m_cfg.io_timeout_us))
        {
            return core::error::timeout;
        }
        m_transport.wait_for_event(m_cfg.poll_interval_us);
    }
}

core::error nvme_controller::read_blocks(nvme_queue_pair& io_queue,
                                         uint32_t nsid,
                                         uint64_t lba,
                                         uint32_t num_blocks,
                                         uint32_t block_size,
                                         dma_buffer data_buf) noexcept
{
    uint16_t cid = 0U;
    const core::error sub_err = submit_io_rw(io_queue,
                                             nvm_opcode::read,
                                             nsid,
                                             lba,
                                             num_blocks,
                                             block_size,
                                             data_buf,
                                             dma_buffer{},
                                             nullptr,
                                             cid);
    if (sub_err != core::error::ok)
    {
        return sub_err;
    }
    return wait_for_specific_io(io_queue, cid);
}

core::error nvme_controller::write_blocks(nvme_queue_pair& io_queue,
                                          uint32_t nsid,
                                          uint64_t lba,
                                          uint32_t num_blocks,
                                          uint32_t block_size,
                                          dma_buffer data_buf) noexcept
{
    uint16_t cid = 0U;
    const core::error sub_err = submit_io_rw(io_queue,
                                             nvm_opcode::write,
                                             nsid,
                                             lba,
                                             num_blocks,
                                             block_size,
                                             data_buf,
                                             dma_buffer{},
                                             nullptr,
                                             cid);
    if (sub_err != core::error::ok)
    {
        return sub_err;
    }
    return wait_for_specific_io(io_queue, cid);
}

core::error nvme_controller::flush(nvme_queue_pair& io_queue, uint32_t nsid) noexcept
{
    uint16_t cid = 0U;
    const core::error sub_err = submit_flush(io_queue, nsid, nullptr, cid);
    if (sub_err != core::error::ok)
    {
        return sub_err;
    }
    return wait_for_specific_io(io_queue, cid);
}

core::error nvme_controller::abort_command(uint16_t sqid,
                                           uint16_t cid,
                                           bool& out_aborted) noexcept
{
    out_aborted = false;
    if (!m_initialized)
    {
        return core::error::device_not_ready;
    }

    sq_entry sqe{};
    sqe.set_opcode(static_cast<uint8_t>(admin_opcode::abort_cmd));
    sqe.cdw10 = (static_cast<uint32_t>(cid) << 16U) | static_cast<uint32_t>(sqid);

    cq_entry cqe{};
    const core::error err = submit_and_wait_admin(sqe, nullptr, 0U, cqe);
    if (err != core::error::ok)
    {
        return err;
    }

    // NVMe 2.0 §5.1: CQE DW0 bit 0 == 0 indicates the command was aborted; 1 indicates not aborted.
    out_aborted = (cqe.dw0 & 0x00000001U) == 0U;
    return core::error::ok;
}

core::error nvme_controller::recover_timeout(nvme_queue_pair& io_queue,
                                             uint16_t timed_out_cid,
                                             bool& out_controller_reset) noexcept
{
    out_controller_reset = false;

    if (is_fatal())
    {
        out_controller_reset = true;
        return reset();
    }

    bool aborted = false;
    const core::error abort_err = abort_command(io_queue.qid(), timed_out_cid, aborted);
    if (abort_err == core::error::ok && aborted)
    {
        // Drain the aborted command's completion entry from the I/O CQ.
        const uint32_t drain_timeout =
            (m_cfg.io_timeout_us < 500'000U) ? m_cfg.io_timeout_us : 500'000U;
        const uint64_t start_us = m_transport.monotonic_us();
        while (io_queue.is_cid_in_flight(timed_out_cid))
        {
            if (is_fatal())
            {
                break;
            }
            io_completion comp{};
            if (poll_io_completion(io_queue, comp))
            {
                if (comp.cid == timed_out_cid)
                {
                    return core::error::ok;
                }
                continue;
            }
            const uint64_t now_us = m_transport.monotonic_us();
            if (now_us >= start_us && (now_us - start_us) >= static_cast<uint64_t>(drain_timeout))
            {
                break;
            }
            m_transport.wait_for_event(m_cfg.poll_interval_us);
        }

        if (!io_queue.is_cid_in_flight(timed_out_cid))
        {
            return core::error::ok;
        }
    }
    else if (abort_err == core::error::ok && !aborted)
    {
        // Command may have already completed just before Abort took effect.
        io_completion comp{};
        while (poll_io_completion(io_queue, comp))
        {
            if (comp.cid == timed_out_cid)
            {
                return core::error::ok;
            }
        }
        if (!io_queue.is_cid_in_flight(timed_out_cid))
        {
            return core::error::ok;
        }
    }

    // Abort did not resolve the stuck command or controller became fatal: escalate to full reset.
    io_queue.reset();
    out_controller_reset = true;
    return reset();
}

} // namespace atlas::nvme
