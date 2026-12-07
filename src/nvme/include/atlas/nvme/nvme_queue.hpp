// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file nvme_queue.hpp
/// @brief Caller-owned bounded NVMe Submission/Completion queue pair with CID ownership tracking.

#pragma once

#include "atlas/core/error.hpp"
#include "atlas/nvme/nvme_transport.hpp"
#include "atlas/nvme/nvme_types.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace atlas::nvme
{

/// Per-command outstanding ownership record (stored in caller-owned fixed-capacity array).
struct command_slot
{
    bool in_use{false};
    uint8_t generation{0U};
    uint16_t cid{0U};
    uint64_t submit_time_us{0U};
    uint32_t timeout_us{0U};
    void* user_context{nullptr};
    /// Optional DMA buffer pointer/size for post-completion cache invalidation on reads.
    void* read_dma_virt{nullptr};
    std::size_t read_dma_size{0U};
};

/// Convenience fixed-capacity storage for a queue pair's command ownership table.
template <uint16_t Depth>
struct queue_slot_storage
{
    static_assert(Depth >= 2U && Depth <= 4096U, "NVMe queue depth must be in [2, 4096]");
    command_slot slots[Depth]{};

    [[nodiscard]] std::span<command_slot> span() noexcept
    {
        return std::span<command_slot>(slots, Depth);
    }
};

/// Caller-owned bounded NVMe Submission Queue (SQ) + Completion Queue (CQ) pair.
/// Zero dynamic allocation; supports arbitrary depth in [2, 4096], wraparound, phase-tag
/// tracking, and ABA-safe CID allocation.
class nvme_queue_pair
{
public:
    nvme_queue_pair() noexcept = default;

    /// Initialize queue pair metadata and zero caller-owned SQ/CQ DMA memory.
    [[nodiscard]] core::error init(uint16_t qid,
                                   uint16_t depth,
                                   dma_buffer sq_buf,
                                   dma_buffer cq_buf,
                                   std::span<command_slot> slots,
                                   uint32_t page_size = 4096U) noexcept
    {
        if (depth < 2U || depth > 4096U || page_size < 4096U)
        {
            return core::error::invalid_argument;
        }
        const std::size_t req_sq = static_cast<std::size_t>(depth) * sqe_size;
        const std::size_t req_cq = static_cast<std::size_t>(depth) * cqe_size;
        if (!sq_buf.valid() || !cq_buf.valid() || sq_buf.size < req_sq || cq_buf.size < req_cq)
        {
            return core::error::invalid_argument;
        }
        if (!sq_buf.is_phys_aligned(page_size) || !cq_buf.is_phys_aligned(page_size))
        {
            return core::error::alignment_error;
        }
        if (slots.size() < static_cast<std::size_t>(depth))
        {
            return core::error::invalid_argument;
        }

        m_qid = qid;
        m_depth = depth;
        m_sq_buf = sq_buf;
        m_cq_buf = cq_buf;
        m_slots = slots.first(depth);
        m_initialized = true;

        reset();
        return core::error::ok;
    }

    /// Reset ring indices, phase tag, slot table, and zero SQ/CQ DMA buffers.
    void reset() noexcept
    {
        if (!m_initialized)
        {
            return;
        }
        const std::size_t sq_bytes = static_cast<std::size_t>(m_depth) * sqe_size;
        const std::size_t cq_bytes = static_cast<std::size_t>(m_depth) * cqe_size;
        std::memset(m_sq_buf.virt, 0, sq_bytes);
        std::memset(m_cq_buf.virt, 0, cq_bytes);

        m_sq_tail = 0U;
        m_sq_head = 0U;
        m_cq_head = 0U;
        m_cq_phase = true;
        m_in_flight = 0U;
        m_next_slot_hint = 0U;

        for (std::size_t i = 0U; i < m_slots.size(); ++i)
        {
            const uint8_t next_gen = static_cast<uint8_t>((m_slots[i].generation + 1U) & 0x0FU);
            m_slots[i] = command_slot{};
            m_slots[i].generation = next_gen;
        }
    }

    [[nodiscard]] bool is_initialized() const noexcept
    {
        return m_initialized;
    }

    [[nodiscard]] uint16_t qid() const noexcept
    {
        return m_qid;
    }

    [[nodiscard]] uint16_t depth() const noexcept
    {
        return m_depth;
    }

    [[nodiscard]] uint16_t sq_tail() const noexcept
    {
        return m_sq_tail;
    }

    [[nodiscard]] uint16_t sq_head() const noexcept
    {
        return m_sq_head;
    }

    [[nodiscard]] uint16_t cq_head() const noexcept
    {
        return m_cq_head;
    }

    [[nodiscard]] bool cq_phase() const noexcept
    {
        return m_cq_phase;
    }

    [[nodiscard]] uint16_t in_flight() const noexcept
    {
        return m_in_flight;
    }

    [[nodiscard]] const dma_buffer& sq_buffer() const noexcept
    {
        return m_sq_buf;
    }

    [[nodiscard]] const dma_buffer& cq_buffer() const noexcept
    {
        return m_cq_buf;
    }

    /// Maximum simultaneously in-flight commands in an NVMe circular queue is (depth - 1).
    [[nodiscard]] bool is_full() const noexcept
    {
        if (!m_initialized || m_depth < 2U)
        {
            return true;
        }
        const uint16_t next_tail = static_cast<uint16_t>((m_sq_tail + 1U) % m_depth);
        return next_tail == m_sq_head || m_in_flight >= static_cast<uint16_t>(m_depth - 1U);
    }

    /// Virtual pointer to the CQE slot currently at cq_head (for cache invalidation before poll).
    [[nodiscard]] void* current_cqe_virt() const noexcept
    {
        if (!m_initialized)
        {
            return nullptr;
        }
        return m_cq_buf.virt + static_cast<std::size_t>(m_cq_head) * cqe_size;
    }

    /// Enqueue a command into the SQ ring, allocating an ABA-safe CID.
    /// Outputs the allocated CID and virtual pointer to the written 64-byte SQE for dcache clean.
    [[nodiscard]] core::error enqueue(sq_entry sqe,
                                      uint64_t now_us,
                                      uint32_t timeout_us,
                                      void* user_context,
                                      void* read_dma_virt,
                                      std::size_t read_dma_size,
                                      uint16_t& out_cid,
                                      const void*& out_sqe_virt) noexcept
    {
        if (!m_initialized)
        {
            return core::error::device_not_ready;
        }
        if (is_full())
        {
            return core::error::queue_full;
        }

        // Find a free command slot starting from hint.
        uint16_t slot_idx = m_depth;
        for (uint16_t offset = 0U; offset < m_depth; ++offset)
        {
            const uint16_t idx = static_cast<uint16_t>((m_next_slot_hint + offset) % m_depth);
            if (!m_slots[idx].in_use)
            {
                slot_idx = idx;
                m_next_slot_hint = static_cast<uint16_t>((idx + 1U) % m_depth);
                break;
            }
        }
        if (slot_idx >= m_depth)
        {
            return core::error::queue_full;
        }

        command_slot& slot = m_slots[slot_idx];
        slot.generation = static_cast<uint8_t>((slot.generation + 1U) & 0x0FU);
        const uint16_t cid = static_cast<uint16_t>(
            (static_cast<uint32_t>(slot.generation) << 12U) | static_cast<uint32_t>(slot_idx));

        slot.in_use = true;
        slot.cid = cid;
        slot.submit_time_us = now_us;
        slot.timeout_us = timeout_us;
        slot.user_context = user_context;
        slot.read_dma_virt = read_dma_virt;
        slot.read_dma_size = read_dma_size;

        sqe.set_cid(cid);
        uint8_t* sqe_dst = m_sq_buf.virt + static_cast<std::size_t>(m_sq_tail) * sqe_size;
        encode_sqe(sqe, std::span<uint8_t, sqe_size>(sqe_dst, sqe_size));

        m_sq_tail = static_cast<uint16_t>((m_sq_tail + 1U) % m_depth);
        ++m_in_flight;

        out_cid = cid;
        out_sqe_virt = sqe_dst;
        return core::error::ok;
    }

    /// Poll the CQ head for a completed entry matching the expected phase tag.
    /// Caller must invalidate dcache for current_cqe_virt() and issue rmb() before calling.
    /// Returns true if a valid completion was consumed (caller must ring CQ head doorbell).
    [[nodiscard]] bool poll_completion(cq_entry& out_cqe, command_slot& out_slot) noexcept
    {
        if (!m_initialized)
        {
            return false;
        }

        const uint8_t* cqe_src = m_cq_buf.virt + static_cast<std::size_t>(m_cq_head) * cqe_size;
        const cq_entry cqe = decode_cqe(std::span<const uint8_t, cqe_size>(cqe_src, cqe_size));
        if (cqe.phase() != m_cq_phase)
        {
            return false;
        }

        // Advance CQ head and invert phase tag on wraparound.
        m_cq_head = static_cast<uint16_t>(m_cq_head + 1U);
        if (m_cq_head >= m_depth)
        {
            m_cq_head = 0U;
            m_cq_phase = !m_cq_phase;
        }

        // Update SQ head from controller's reported SQHD.
        if (cqe.sq_head < m_depth)
        {
            m_sq_head = cqe.sq_head;
        }

        out_cqe = cqe;
        out_slot = command_slot{};

        const uint16_t slot_idx = static_cast<uint16_t>(cqe.cid & 0x0FFFU);
        if (slot_idx < m_depth)
        {
            command_slot& slot = m_slots[slot_idx];
            if (slot.in_use && slot.cid == cqe.cid)
            {
                out_slot = slot;
                slot.in_use = false;
                slot.user_context = nullptr;
                slot.read_dma_virt = nullptr;
                slot.read_dma_size = 0U;
                if (m_in_flight > 0U)
                {
                    --m_in_flight;
                }
            }
        }
        return true;
    }

    /// Check if a specific CID is still outstanding in this queue.
    [[nodiscard]] bool is_cid_in_flight(uint16_t cid) const noexcept
    {
        if (!m_initialized)
        {
            return false;
        }
        const uint16_t slot_idx = static_cast<uint16_t>(cid & 0x0FFFU);
        return slot_idx < m_depth && m_slots[slot_idx].in_use && m_slots[slot_idx].cid == cid;
    }

    /// Release an outstanding slot explicitly (e.g., after aborted command or recovery).
    void release_slot(uint16_t cid) noexcept
    {
        if (!m_initialized)
        {
            return;
        }
        const uint16_t slot_idx = static_cast<uint16_t>(cid & 0x0FFFU);
        if (slot_idx < m_depth && m_slots[slot_idx].in_use && m_slots[slot_idx].cid == cid)
        {
            m_slots[slot_idx].in_use = false;
            m_slots[slot_idx].user_context = nullptr;
            m_slots[slot_idx].read_dma_virt = nullptr;
            m_slots[slot_idx].read_dma_size = 0U;
            if (m_in_flight > 0U)
            {
                --m_in_flight;
            }
        }
    }

    /// Scan outstanding commands for the first command whose timeout has elapsed.
    [[nodiscard]] bool find_timed_out(uint64_t now_us, uint16_t& out_cid) const noexcept
    {
        if (!m_initialized)
        {
            return false;
        }
        for (std::size_t i = 0U; i < m_slots.size(); ++i)
        {
            const command_slot& slot = m_slots[i];
            if (slot.in_use && slot.timeout_us > 0U && now_us >= slot.submit_time_us &&
                (now_us - slot.submit_time_us) >= static_cast<uint64_t>(slot.timeout_us))
            {
                out_cid = slot.cid;
                return true;
            }
        }
        return false;
    }

private:
    uint16_t m_qid{0U};
    uint16_t m_depth{0U};
    dma_buffer m_sq_buf{};
    dma_buffer m_cq_buf{};
    std::span<command_slot> m_slots{};

    uint16_t m_sq_tail{0U};
    uint16_t m_sq_head{0U};
    uint16_t m_cq_head{0U};
    bool m_cq_phase{true};
    uint16_t m_in_flight{0U};
    uint16_t m_next_slot_hint{0U};
    bool m_initialized{false};
};

} // namespace atlas::nvme
