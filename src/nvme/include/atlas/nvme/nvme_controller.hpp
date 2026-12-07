// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file nvme_controller.hpp
/// @brief Portable zero-allocation NVMe 2.0 controller driver with PRP builder and recovery.

#pragma once

#include "atlas/core/error.hpp"
#include "atlas/nvme/nvme_queue.hpp"
#include "atlas/nvme/nvme_transport.hpp"
#include "atlas/nvme/nvme_types.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace atlas::nvme
{

/// Result of building PRP1, PRP2, and optional PRP list for a DMA transfer.
struct prp_descriptor
{
    uint64_t prp1{0U};
    uint64_t prp2{0U};
    std::size_t prp_list_bytes{0U}; ///< Bytes populated in prp_list_buf (0 if unused)
};

/// Build PRP1 / PRP2 / chained PRP list for a contiguous physical DMA transfer.
/// Supports 1-page (PRP1 only), 2-page (PRP1 + PRP2), and 3+ page transfers (PRP1 + PRP list,
/// including multi-page chained PRP lists when prp_list_buf spans multiple pages).
[[nodiscard]] core::error build_prp(dma_buffer data_buf,
                                    std::size_t transfer_bytes,
                                    uint32_t page_size,
                                    dma_buffer prp_list_buf,
                                    prp_descriptor& out_prp) noexcept;

/// Compute maximum transfer bytes supported by a PRP list buffer of size prp_list_bytes.
[[nodiscard]] constexpr uint64_t max_prp_bytes(std::size_t prp_list_bytes,
                                               uint32_t page_size) noexcept
{
    if (page_size < 4096U)
    {
        return 0ULL;
    }
    const std::size_t list_pages = prp_list_bytes / static_cast<std::size_t>(page_size);
    if (list_pages == 0U)
    {
        // PRP1 + PRP2 without PRP list: up to 2 pages (worst-case 1 page if unaligned, 2 if aligned).
        return 2ULL * static_cast<uint64_t>(page_size);
    }
    const uint64_t entries_per_page = static_cast<uint64_t>(page_size) / 8ULL;
    // Each non-final list page holds (entries_per_page - 1) data pointers + 1 chain pointer;
    // the final list page holds entries_per_page data pointers; plus 1 page for PRP1.
    const uint64_t data_pages =
        1ULL + static_cast<uint64_t>(list_pages - 1U) * (entries_per_page - 1ULL) +
        entries_per_page;
    return data_pages * static_cast<uint64_t>(page_size);
}

/// Caller-owned configuration and DMA memory for nvme_controller.
struct nvme_controller_config
{
    dma_buffer admin_sq_buf{};          ///< Page-aligned, >= admin_queue_depth * 64 bytes
    dma_buffer admin_cq_buf{};          ///< Page-aligned, >= admin_queue_depth * 16 bytes
    std::span<command_slot> admin_slots{}; ///< >= admin_queue_depth entries
    uint16_t admin_queue_depth{16U};    ///< [2, 4096]
    dma_buffer identify_buf{};          ///< Page-aligned, >= 4096 bytes for Identify payloads
    dma_buffer prp_list_buf{};          ///< Optional page-aligned PRP list buffer for multi-page I/O
    uint32_t admin_timeout_us{5'000'000U};
    uint32_t io_timeout_us{5'000'000U};
    uint32_t reset_timeout_us{0U};      ///< 0 = derive from CAP.TO * 500ms
    uint32_t poll_interval_us{100U};
};

/// Decoded I/O completion returned by poll_io_completion / wait_io_completion.
struct io_completion
{
    uint16_t cid{0U};
    core::error err{core::error::ok};
    completion_status status{};
    uint32_t dw0{0U};
    void* user_context{nullptr};
};

/// Portable zero-allocation NVMe 2.0 controller driver.
class nvme_controller
{
public:
    nvme_controller(nvme_transport& transport, const nvme_controller_config& config) noexcept;

    /// Discover CAP/VS, reset & enable controller, configure Admin queues, and Identify Controller.
    [[nodiscard]] core::error init() noexcept;

    /// Cleanly shut down the controller via CC.SHN -> CSTS.SHST handshake, then disable CC.EN.
    [[nodiscard]] core::error shutdown(bool abrupt = false) noexcept;

    /// Perform a full controller reset (CC.EN=0 -> CSTS.RDY=0) and re-initialize Admin queues.
    /// Caller must recreate any I/O queues after reset().
    [[nodiscard]] core::error reset() noexcept;

    /// Enumerate active namespace IDs via Identify CNS 0x02.
    [[nodiscard]] core::error enumerate_active_namespaces(std::span<uint32_t> out_nsids,
                                                          std::size_t& out_count) noexcept;

    /// Query Identify Namespace (CNS 0x00) for a specific namespace ID.
    [[nodiscard]] core::error identify_namespace(uint32_t nsid,
                                                 identify_namespace_data& out_ns) noexcept;

    /// Create an I/O Completion Queue and I/O Submission Queue pair (qid >= 1).
    [[nodiscard]] core::error create_io_queue_pair(nvme_queue_pair& io_queue,
                                                   uint16_t qid,
                                                   uint16_t depth,
                                                   dma_buffer sq_buf,
                                                   dma_buffer cq_buf,
                                                   std::span<command_slot> slots) noexcept;

    /// Delete an I/O Submission Queue and I/O Completion Queue pair.
    [[nodiscard]] core::error delete_io_queue_pair(nvme_queue_pair& io_queue) noexcept;

    // ── Asynchronous / Pipelined NVM I/O ─────────────────────────────────────

    /// Submit an asynchronous NVM Read command. If prp_list_buf is invalid, uses config's prp_list_buf.
    [[nodiscard]] core::error submit_read(nvme_queue_pair& io_queue,
                                          uint32_t nsid,
                                          uint64_t lba,
                                          uint16_t num_blocks,
                                          uint32_t block_size,
                                          dma_buffer data_buf,
                                          dma_buffer prp_list_buf,
                                          void* user_context,
                                          uint16_t& out_cid) noexcept;

    /// Submit an asynchronous NVM Write command. If prp_list_buf is invalid, uses config's prp_list_buf.
    [[nodiscard]] core::error submit_write(nvme_queue_pair& io_queue,
                                           uint32_t nsid,
                                           uint64_t lba,
                                           uint16_t num_blocks,
                                           uint32_t block_size,
                                           dma_buffer data_buf,
                                           dma_buffer prp_list_buf,
                                           void* user_context,
                                           uint16_t& out_cid) noexcept;

    /// Submit an asynchronous NVM Flush command.
    [[nodiscard]] core::error submit_flush(nvme_queue_pair& io_queue,
                                           uint32_t nsid,
                                           void* user_context,
                                           uint16_t& out_cid) noexcept;

    /// Poll for a single completed I/O command on io_queue. Returns true if a completion was dequeued.
    [[nodiscard]] bool poll_io_completion(nvme_queue_pair& io_queue,
                                          io_completion& out_comp) noexcept;

    /// Wait until any single I/O completion arrives on io_queue or timeout_us elapses.
    [[nodiscard]] core::error wait_io_completion(nvme_queue_pair& io_queue,
                                                 io_completion& out_comp,
                                                 uint32_t timeout_us) noexcept;

    // ── Synchronous Convenience NVM I/O ──────────────────────────────────────

    /// Synchronous NVM Read of num_blocks sectors (1..65536, note 0 is invalid).
    [[nodiscard]] core::error read_blocks(nvme_queue_pair& io_queue,
                                          uint32_t nsid,
                                          uint64_t lba,
                                          uint32_t num_blocks,
                                          uint32_t block_size,
                                          dma_buffer data_buf) noexcept;

    /// Synchronous NVM Write of num_blocks sectors (1..65536, note 0 is invalid).
    [[nodiscard]] core::error write_blocks(nvme_queue_pair& io_queue,
                                           uint32_t nsid,
                                           uint64_t lba,
                                           uint32_t num_blocks,
                                           uint32_t block_size,
                                           dma_buffer data_buf) noexcept;

    /// Synchronous NVM Flush on namespace nsid.
    [[nodiscard]] core::error flush(nvme_queue_pair& io_queue, uint32_t nsid) noexcept;

    // ── Error Recovery ───────────────────────────────────────────────────────

    /// Issue Admin Abort command for (sqid, cid). out_aborted is true if CQE DW0[0] == 0.
    [[nodiscard]] core::error abort_command(uint16_t sqid,
                                            uint16_t cid,
                                            bool& out_aborted) noexcept;

    /// Recover from a timed-out I/O command: tries Admin Abort first, then escalates to reset()
    /// if Abort fails or Controller Fatal Status (CSTS.CFS) is set.
    [[nodiscard]] core::error recover_timeout(nvme_queue_pair& io_queue,
                                              uint16_t timed_out_cid,
                                              bool& out_controller_reset) noexcept;

    // ── Observers ────────────────────────────────────────────────────────────

    [[nodiscard]] bool is_initialized() const noexcept
    {
        return m_initialized;
    }

    [[nodiscard]] bool is_fatal() const noexcept;

    [[nodiscard]] const controller_capabilities& capabilities() const noexcept
    {
        return m_cap;
    }

    [[nodiscard]] const identify_controller_data& controller_info() const noexcept
    {
        return m_ctrl_info;
    }

    [[nodiscard]] uint32_t page_size() const noexcept
    {
        return m_page_size;
    }

    [[nodiscard]] completion_status last_status() const noexcept
    {
        return m_last_status;
    }

    [[nodiscard]] uint64_t max_transfer_bytes() const noexcept;

private:
    [[nodiscard]] core::error wait_for_ready(bool expected_ready, uint64_t timeout_us) noexcept;
    [[nodiscard]] core::error submit_and_wait_admin(const sq_entry& sqe,
                                                    void* read_dma_virt,
                                                    std::size_t read_dma_size,
                                                    cq_entry& out_cqe) noexcept;
    [[nodiscard]] core::error submit_io_rw(nvme_queue_pair& io_queue,
                                           nvm_opcode opcode,
                                           uint32_t nsid,
                                           uint64_t lba,
                                           uint32_t num_blocks,
                                           uint32_t block_size,
                                           dma_buffer data_buf,
                                           dma_buffer prp_list_buf,
                                           void* user_context,
                                           uint16_t& out_cid) noexcept;
    [[nodiscard]] core::error wait_for_specific_io(nvme_queue_pair& io_queue,
                                                   uint16_t target_cid) noexcept;
    void ring_sq_tail(uint16_t qid, uint16_t sq_tail) noexcept;
    void ring_cq_head(uint16_t qid, uint16_t cq_head) noexcept;

    nvme_transport& m_transport;
    nvme_controller_config m_cfg;
    controller_capabilities m_cap{};
    identify_controller_data m_ctrl_info{};
    nvme_queue_pair m_admin_queue{};
    uint32_t m_page_size{4096U};
    completion_status m_last_status{};
    bool m_initialized{false};
};

} // namespace atlas::nvme
