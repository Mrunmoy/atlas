// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file test_nvme.cpp
/// @brief Unit and simulated-controller integration tests for the portable NVMe 2.0 stack.

#include "atlas/nvme/nvme_block_device.hpp"
#include "atlas/nvme/nvme_controller.hpp"
#include "atlas/nvme/nvme_queue.hpp"
#include "atlas/nvme/nvme_transport.hpp"
#include "atlas/nvme/nvme_types.hpp"
#include "sim_nvme_controller.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <vector>

namespace atlas::nvme::test
{
namespace
{

/// Helper managing page-aligned DMA buffers registered with synthetic physical addresses
/// (distinct from host virtual addresses) inside sim_nvme_controller.
class dma_pool
{
public:
    explicit dma_pool(sim_nvme_controller& sim, uint64_t phys_base = 0x4000'0000ULL)
        : m_sim(sim)
        , m_next_phys(phys_base)
    {
    }

    dma_buffer alloc(std::size_t size, std::size_t align = 4096U)
    {
        const std::size_t padded = (size + align - 1U) & ~(align - 1U);
        auto storage = std::make_unique<uint8_t[]>(padded);
        std::memset(storage.get(), 0, padded);

        const uint64_t phys = (m_next_phys + align - 1U) & ~(static_cast<uint64_t>(align) - 1U);
        m_next_phys = phys + static_cast<uint64_t>(padded);

        dma_buffer buf{
            .virt = storage.get(),
            .phys = phys,
            .size = size,
        };
        m_sim.register_dma_region(buf);
        m_allocs.push_back(std::move(storage));
        return buf;
    }

private:
    sim_nvme_controller& m_sim;
    uint64_t m_next_phys;
    std::vector<std::unique_ptr<uint8_t[]>> m_allocs{};
};

struct nvme_fixture
{
    sim_nvme_controller sim{};
    dma_pool pool{sim};
    queue_slot_storage<16U> admin_slots{};
    queue_slot_storage<16U> io_slots{};
    nvme_controller_config cfg{};
    std::unique_ptr<nvme_controller> ctrl{};
    nvme_queue_pair io_queue{};

    void setup(uint16_t io_depth = 16U,
               std::size_t prp_list_pages = 2U,
               uint64_t ns1_sectors = 1024U,
               uint64_t ns2_sectors = 256U)
    {
        sim.add_namespace(1U, ns1_sectors, 512U);
        sim.add_namespace(2U, ns2_sectors, 4096U);

        cfg.admin_sq_buf = pool.alloc(16U * sqe_size);
        cfg.admin_cq_buf = pool.alloc(16U * cqe_size);
        cfg.admin_slots = admin_slots.span();
        cfg.admin_queue_depth = 16U;
        cfg.identify_buf = pool.alloc(identify_data_size);
        cfg.prp_list_buf = pool.alloc(prp_list_pages * 4096U);
        cfg.admin_timeout_us = 100'000U;
        cfg.io_timeout_us = 100'000U;
        cfg.reset_timeout_us = 100'000U;
        cfg.poll_interval_us = 100U;

        ctrl = std::make_unique<nvme_controller>(sim, cfg);
        ASSERT_EQ(ctrl->init(), core::error::ok);

        const dma_buffer io_sq = pool.alloc(static_cast<std::size_t>(io_depth) * sqe_size);
        const dma_buffer io_cq = pool.alloc(static_cast<std::size_t>(io_depth) * cqe_size);
        ASSERT_EQ(ctrl->create_io_queue_pair(
                      io_queue, 1U, io_depth, io_sq, io_cq, io_slots.span()),
                  core::error::ok);
    }
};

} // namespace

TEST(NvmeTypes, WireFormatsAndRegisters)
{
    // SQE encode/decode round-trip
    sq_entry in_sqe{};
    in_sqe.set_opcode(static_cast<uint8_t>(nvm_opcode::write));
    in_sqe.set_cid(0x1234U);
    in_sqe.nsid = 2U;
    in_sqe.prp1 = 0x1122'3344'5566'7000ULL;
    in_sqe.prp2 = 0x8899'AABB'CCDD'E000ULL;
    in_sqe.cdw10 = 0xDEAD'BEEFU;
    in_sqe.cdw11 = 0x0000'0001U;
    in_sqe.cdw12 = 0x0000'000FU;

    std::array<uint8_t, sqe_size> sqe_raw{};
    encode_sqe(in_sqe, sqe_raw);
    const sq_entry out_sqe = decode_sqe(sqe_raw);
    EXPECT_EQ(out_sqe.opcode(), static_cast<uint8_t>(nvm_opcode::write));
    EXPECT_EQ(out_sqe.cid(), 0x1234U);
    EXPECT_EQ(out_sqe.nsid, 2U);
    EXPECT_EQ(out_sqe.prp1, in_sqe.prp1);
    EXPECT_EQ(out_sqe.prp2, in_sqe.prp2);
    EXPECT_EQ(out_sqe.cdw10, in_sqe.cdw10);
    EXPECT_EQ(out_sqe.cdw11, in_sqe.cdw11);
    EXPECT_EQ(out_sqe.cdw12, in_sqe.cdw12);

    // CQE encode/decode and status decoding
    completion_status st{};
    st.phase = true;
    st.sct = status_code_type::media_and_data_integrity;
    st.sc = media_status::unrecovered_read_error;
    st.dnr = true;

    cq_entry in_cqe{};
    in_cqe.dw0 = 0xCAFE'BABEU;
    in_cqe.sq_head = 7U;
    in_cqe.sq_id = 1U;
    in_cqe.cid = 0x4321U;
    in_cqe.status_field = st.encode();

    std::array<uint8_t, cqe_size> cqe_raw{};
    encode_cqe(in_cqe, cqe_raw);
    const cq_entry out_cqe = decode_cqe(cqe_raw);
    EXPECT_EQ(out_cqe.dw0, 0xCAFE'BABEU);
    EXPECT_EQ(out_cqe.sq_head, 7U);
    EXPECT_EQ(out_cqe.sq_id, 1U);
    EXPECT_EQ(out_cqe.cid, 0x4321U);
    EXPECT_TRUE(out_cqe.phase());
    EXPECT_FALSE(out_cqe.status().is_success());
    EXPECT_EQ(out_cqe.status().sct, status_code_type::media_and_data_integrity);
    EXPECT_EQ(out_cqe.status().sc, media_status::unrecovered_read_error);
    EXPECT_TRUE(out_cqe.status().dnr);
    EXPECT_EQ(to_core_error(out_cqe.status()), core::error::corrupt_data);

    // Doorbell stride calculations
    EXPECT_EQ(reg::sq_tail_doorbell(0U, 0U), 0x1000U);
    EXPECT_EQ(reg::cq_head_doorbell(0U, 0U), 0x1004U);
    EXPECT_EQ(reg::sq_tail_doorbell(1U, 0U), 0x1008U);
    EXPECT_EQ(reg::cq_head_doorbell(1U, 0U), 0x100CU);
    EXPECT_EQ(reg::sq_tail_doorbell(1U, 2U), 0x1020U);
    EXPECT_EQ(reg::cq_head_doorbell(1U, 2U), 0x1030U);
}

TEST(NvmePrp, SingleTwoMultiPageAndChained)
{
    std::vector<uint8_t> data_mem(600U * 4096U, 0U);
    std::vector<uint8_t> prp_mem(2U * 4096U, 0U);
    dma_buffer data_buf{.virt = data_mem.data(), .phys = 0x1000'0000ULL, .size = data_mem.size()};
    dma_buffer prp_buf{.virt = prp_mem.data(), .phys = 0x2000'0000ULL, .size = prp_mem.size()};

    // 1-page transfer
    prp_descriptor prp{};
    ASSERT_EQ(build_prp(data_buf, 4096U, 4096U, prp_buf, prp), core::error::ok);
    EXPECT_EQ(prp.prp1, 0x1000'0000ULL);
    EXPECT_EQ(prp.prp2, 0ULL);
    EXPECT_EQ(prp.prp_list_bytes, 0U);

    // 2-page transfer
    ASSERT_EQ(build_prp(data_buf, 8192U, 4096U, prp_buf, prp), core::error::ok);
    EXPECT_EQ(prp.prp1, 0x1000'0000ULL);
    EXPECT_EQ(prp.prp2, 0x1000'1000ULL);
    EXPECT_EQ(prp.prp_list_bytes, 0U);

    // 4-page transfer with non-page-aligned (but DWORD-aligned) PRP1 offset
    dma_buffer unaligned = data_buf.subbuffer(512U, 16384U);
    ASSERT_EQ(build_prp(unaligned, 16384U, 4096U, prp_buf, prp), core::error::ok);
    EXPECT_EQ(prp.prp1, 0x1000'0200ULL);
    EXPECT_EQ(prp.prp2, prp_buf.phys);
    EXPECT_EQ(prp.prp_list_bytes, 4096U);
    EXPECT_EQ(core::read_le64_unchecked(prp_mem.data() + 0U), 0x1000'1000ULL);
    EXPECT_EQ(core::read_le64_unchecked(prp_mem.data() + 8U), 0x1000'2000ULL);
    EXPECT_EQ(core::read_le64_unchecked(prp_mem.data() + 16U), 0x1000'3000ULL);
    EXPECT_EQ(core::read_le64_unchecked(prp_mem.data() + 24U), 0x1000'4000ULL);

    // Chained 2-page PRP list (520 data pages > 513 single-page limit)
    ASSERT_EQ(build_prp(data_buf, 520U * 4096U, 4096U, prp_buf, prp), core::error::ok);
    EXPECT_EQ(prp.prp1, 0x1000'0000ULL);
    EXPECT_EQ(prp.prp2, prp_buf.phys);
    EXPECT_EQ(prp.prp_list_bytes, 8192U);
    // Entry 511 of page 0 must chain to page 1 of PRP list.
    EXPECT_EQ(core::read_le64_unchecked(prp_mem.data() + 511U * 8U), prp_buf.phys + 4096ULL);
    // Entry 0 of page 1 must be data page 512.
    EXPECT_EQ(core::read_le64_unchecked(prp_mem.data() + 4096U), 0x1000'0000ULL + 512ULL * 4096ULL);

    // Reject non-DWORD-aligned PRP1
    dma_buffer bad_align = data_buf.subbuffer(2U, 512U);
    EXPECT_EQ(build_prp(bad_align, 512U, 4096U, prp_buf, prp), core::error::alignment_error);

    // Reject transfer exceeding PRP list capacity
    dma_buffer small_prp = prp_buf.subbuffer(0U, 4096U);
    EXPECT_EQ(build_prp(data_buf, 520U * 4096U, 4096U, small_prp, prp), core::error::out_of_range);
}

TEST(NvmeController, InitAndMultiNamespaceIdentify)
{
    nvme_fixture fx{};
    fx.sim.set_mdts(7U); // 2^7 * 4KB = 512KB
    fx.sim.set_volatile_write_cache(true);
    fx.setup();

    EXPECT_TRUE(fx.ctrl->is_initialized());
    EXPECT_EQ(fx.ctrl->capabilities().version_major(), 2U);
    EXPECT_EQ(fx.ctrl->capabilities().version_minor(), 0U);
    EXPECT_EQ(fx.ctrl->page_size(), 4096U);

    const auto& ci = fx.ctrl->controller_info();
    EXPECT_EQ(ci.vid, 0x1B36U);
    EXPECT_EQ(std::string_view(ci.serial_number), "ATLAS-SIM-NVME-001");
    EXPECT_EQ(std::string_view(ci.model_number), "Atlas Simulated NVMe 2.0 Controller");
    EXPECT_EQ(std::string_view(ci.firmware_rev), "2.0.0");
    EXPECT_EQ(ci.mdts, 7U);
    EXPECT_EQ(ci.nn, 2U);
    EXPECT_TRUE(ci.has_volatile_write_cache());

    // Enumerate Active Namespace List (CNS 0x02)
    std::array<uint32_t, 8U> nsids{};
    std::size_t count = 0U;
    ASSERT_EQ(fx.ctrl->enumerate_active_namespaces(nsids, count), core::error::ok);
    ASSERT_EQ(count, 2U);
    EXPECT_EQ(nsids[0U], 1U);
    EXPECT_EQ(nsids[1U], 2U);

    // Identify Namespace 1 (512B) & Namespace 2 (4096B)
    identify_namespace_data ns1{};
    ASSERT_EQ(fx.ctrl->identify_namespace(1U, ns1), core::error::ok);
    EXPECT_TRUE(ns1.valid());
    EXPECT_EQ(ns1.nsze, 1024U);
    EXPECT_EQ(ns1.lba_data_size, 512U);

    identify_namespace_data ns2{};
    ASSERT_EQ(fx.ctrl->identify_namespace(2U, ns2), core::error::ok);
    EXPECT_TRUE(ns2.valid());
    EXPECT_EQ(ns2.nsze, 256U);
    EXPECT_EQ(ns2.lba_data_size, 4096U);

    // Non-existent namespace
    identify_namespace_data ns99{};
    EXPECT_EQ(fx.ctrl->identify_namespace(99U, ns99), core::error::not_found);
}

TEST(NvmeController, IoQueueLifecycleAndValidation)
{
    nvme_fixture fx{};
    fx.setup();

    // Delete and recreate I/O queue pair
    ASSERT_EQ(fx.ctrl->delete_io_queue_pair(fx.io_queue), core::error::ok);

    queue_slot_storage<8U> slots2{};
    const dma_buffer sq2 = fx.pool.alloc(8U * sqe_size);
    const dma_buffer cq2 = fx.pool.alloc(8U * cqe_size);
    nvme_queue_pair ioq2{};

    // Reject QID 0
    EXPECT_EQ(fx.ctrl->create_io_queue_pair(ioq2, 0U, 8U, sq2, cq2, slots2.span()),
              core::error::invalid_argument);
    // Reject depth exceeding CAP.MQES + 1 (64)
    EXPECT_EQ(fx.ctrl->create_io_queue_pair(ioq2, 2U, 128U, sq2, cq2, slots2.span()),
              core::error::invalid_argument);
    // Reject unaligned SQ buffer
    const dma_buffer bad_sq = sq2.subbuffer(64U, 7U * sqe_size);
    EXPECT_EQ(fx.ctrl->create_io_queue_pair(ioq2, 2U, 4U, bad_sq, cq2, slots2.span()),
              core::error::alignment_error);

    // Valid recreate on QID 2
    ASSERT_EQ(fx.ctrl->create_io_queue_pair(ioq2, 2U, 8U, sq2, cq2, slots2.span()),
              core::error::ok);
    ASSERT_EQ(fx.ctrl->delete_io_queue_pair(ioq2), core::error::ok);
}

TEST(NvmeController, ReadWriteFlushPrp1Prp2AndPrpList)
{
    nvme_fixture fx{};
    fx.setup();

    // Allocate 64KB DMA buffers for write and readback
    const dma_buffer tx = fx.pool.alloc(64U * 1024U);
    const dma_buffer rx = fx.pool.alloc(64U * 1024U);

    // 1. Single sector (512B -> PRP1 only)
    for (std::size_t i = 0U; i < 512U; ++i)
    {
        tx.virt[i] = static_cast<uint8_t>((i * 7U + 3U) & 0xFFU);
    }
    ASSERT_EQ(fx.ctrl->write_blocks(fx.io_queue, 1U, 10U, 1U, 512U, tx.subbuffer(0U, 512U)),
              core::error::ok);
    ASSERT_EQ(fx.ctrl->read_blocks(fx.io_queue, 1U, 10U, 1U, 512U, rx.subbuffer(0U, 512U)),
              core::error::ok);
    EXPECT_EQ(std::memcmp(tx.virt, rx.virt, 512U), 0);

    // 2. Two pages (8KB = 16 sectors -> PRP1 + PRP2)
    for (std::size_t i = 0U; i < 8192U; ++i)
    {
        tx.virt[i] = static_cast<uint8_t>((i * 13U + 5U) & 0xFFU);
    }
    ASSERT_EQ(fx.ctrl->write_blocks(fx.io_queue, 1U, 20U, 16U, 512U, tx.subbuffer(0U, 8192U)),
              core::error::ok);
    ASSERT_EQ(fx.ctrl->read_blocks(fx.io_queue, 1U, 20U, 16U, 512U, rx.subbuffer(0U, 8192U)),
              core::error::ok);
    EXPECT_EQ(std::memcmp(tx.virt, rx.virt, 8192U), 0);

    // 3. Multi-page PRP list (24KB = 48 sectors -> PRP1 + PRP list)
    for (std::size_t i = 0U; i < 24576U; ++i)
    {
        tx.virt[i] = static_cast<uint8_t>((i ^ 0xA5U) & 0xFFU);
    }
    ASSERT_EQ(fx.ctrl->write_blocks(fx.io_queue, 1U, 100U, 48U, 512U, tx.subbuffer(0U, 24576U)),
              core::error::ok);
    ASSERT_EQ(fx.ctrl->read_blocks(fx.io_queue, 1U, 100U, 48U, 512U, rx.subbuffer(0U, 24576U)),
              core::error::ok);
    EXPECT_EQ(std::memcmp(tx.virt, rx.virt, 24576U), 0);

    // 4. Non-page-aligned PRP1 (+512B offset) spanning 4 pages (12KB = 24 sectors)
    const dma_buffer tx_off = tx.subbuffer(512U, 12288U);
    const dma_buffer rx_off = rx.subbuffer(512U, 12288U);
    for (std::size_t i = 0U; i < 12288U; ++i)
    {
        tx_off.virt[i] = static_cast<uint8_t>((i * 3U + 19U) & 0xFFU);
    }
    ASSERT_EQ(fx.ctrl->write_blocks(fx.io_queue, 1U, 200U, 24U, 512U, tx_off), core::error::ok);
    ASSERT_EQ(fx.ctrl->read_blocks(fx.io_queue, 1U, 200U, 24U, 512U, rx_off), core::error::ok);
    EXPECT_EQ(std::memcmp(tx_off.virt, rx_off.virt, 12288U), 0);

    // 5. Flush command
    const uint64_t flushes_before = fx.sim.flush_calls;
    ASSERT_EQ(fx.ctrl->flush(fx.io_queue, 1U), core::error::ok);
    EXPECT_EQ(fx.sim.flush_calls, flushes_before + 1U);
}

TEST(NvmeController, ChainedMultiPagePrpTransfer)
{
    nvme_fixture fx{};
    // 520 pages = 2,129,920 bytes = 4160 x 512B sectors (forces 2-page chained PRP list!)
    fx.setup(16U, 2U, 5000U, 64U);

    constexpr uint32_t sectors = 4160U;
    constexpr std::size_t bytes = static_cast<std::size_t>(sectors) * 512U;
    const dma_buffer tx = fx.pool.alloc(bytes);
    const dma_buffer rx = fx.pool.alloc(bytes);

    for (std::size_t i = 0U; i < bytes; ++i)
    {
        tx.virt[i] = static_cast<uint8_t>((i * 29U + (i >> 12U)) & 0xFFU);
    }

    ASSERT_EQ(fx.ctrl->write_blocks(fx.io_queue, 1U, 16U, sectors, 512U, tx), core::error::ok);
    ASSERT_EQ(fx.ctrl->read_blocks(fx.io_queue, 1U, 16U, sectors, 512U, rx), core::error::ok);
    EXPECT_EQ(std::memcmp(tx.virt, rx.virt, bytes), 0);
}

TEST(NvmeController, QueueWraparoundAcrossMoreThan3xDepth)
{
    nvme_fixture fx{};
    // Small depth=8 queue so 40 write+read pairs (80 commands) wrap around 10 full times!
    fx.setup(8U);

    const dma_buffer tx = fx.pool.alloc(512U);
    const dma_buffer rx = fx.pool.alloc(512U);

    bool saw_phase_false = false;
    bool saw_phase_true_after_false = false;

    for (uint32_t iter = 0U; iter < 40U; ++iter)
    {
        std::memset(tx.virt, static_cast<int>(iter + 1U), 512U);
        ASSERT_EQ(fx.ctrl->write_blocks(fx.io_queue, 1U, iter, 1U, 512U, tx), core::error::ok);
        ASSERT_EQ(fx.ctrl->read_blocks(fx.io_queue, 1U, iter, 1U, 512U, rx), core::error::ok);
        ASSERT_EQ(std::memcmp(tx.virt, rx.virt, 512U), 0) << "Mismatch at iter " << iter;

        if (!fx.io_queue.cq_phase())
        {
            saw_phase_false = true;
        }
        else if (saw_phase_false)
        {
            saw_phase_true_after_false = true;
        }
    }

    EXPECT_TRUE(saw_phase_false);
    EXPECT_TRUE(saw_phase_true_after_false);
    EXPECT_EQ(fx.io_queue.in_flight(), 0U);
}

TEST(NvmeController, MultipleOutstandingOutOfOrderCompletions)
{
    nvme_fixture fx{};
    fx.setup(16U);

    constexpr std::size_t kCount = 6U;
    std::array<dma_buffer, kCount> tx_bufs{};
    std::array<dma_buffer, kCount> rx_bufs{};
    std::array<uint16_t, kCount> cids{};
    std::array<std::size_t, kCount> tags{};

    // First write distinct patterns to 6 LBAs synchronously
    for (std::size_t i = 0U; i < kCount; ++i)
    {
        tx_bufs[i] = fx.pool.alloc(512U);
        rx_bufs[i] = fx.pool.alloc(512U);
        tags[i] = i;
        std::memset(tx_bufs[i].virt, static_cast<int>(0x30U + i), 512U);
        ASSERT_EQ(fx.ctrl->write_blocks(fx.io_queue, 1U, 50U + i, 1U, 512U, tx_bufs[i]),
                  core::error::ok);
    }

    // Enable deferred completions and submit 6 concurrent reads
    fx.sim.set_defer_io_completions(true);
    for (std::size_t i = 0U; i < kCount; ++i)
    {
        ASSERT_EQ(fx.ctrl->submit_read(fx.io_queue,
                                       1U,
                                       50U + i,
                                       1U,
                                       512U,
                                       rx_bufs[i],
                                       dma_buffer{},
                                       &tags[i],
                                       cids[i]),
                  core::error::ok);
    }
    EXPECT_EQ(fx.io_queue.in_flight(), kCount);
    EXPECT_EQ(fx.sim.deferred_io_count(), kCount);

    // Release completions in reverse (out-of-order!) and verify each CID & user_context
    for (std::size_t step = 0U; step < kCount; ++step)
    {
        const std::size_t release_idx = fx.sim.deferred_io_count() - 1U;
        ASSERT_TRUE(fx.sim.release_deferred_io(release_idx));

        io_completion comp{};
        ASSERT_TRUE(fx.ctrl->poll_io_completion(fx.io_queue, comp));
        EXPECT_EQ(comp.err, core::error::ok);
        ASSERT_NE(comp.user_context, nullptr);
        const std::size_t idx = *static_cast<const std::size_t*>(comp.user_context);
        EXPECT_EQ(idx, kCount - 1U - step);
        EXPECT_EQ(comp.cid, cids[idx]);
        EXPECT_EQ(std::memcmp(rx_bufs[idx].virt, tx_bufs[idx].virt, 512U), 0);
    }

    EXPECT_EQ(fx.io_queue.in_flight(), 0U);
    fx.sim.set_defer_io_completions(false);
}

TEST(NvmeController, MultiNamespaceIsolation)
{
    nvme_fixture fx{};
    fx.setup();

    const dma_buffer buf512 = fx.pool.alloc(512U);
    const dma_buffer buf4k = fx.pool.alloc(4096U);
    const dma_buffer rx512 = fx.pool.alloc(512U);
    const dma_buffer rx4k = fx.pool.alloc(4096U);

    std::memset(buf512.virt, 0x11, 512U);
    std::memset(buf4k.virt, 0x22, 4096U);

    ASSERT_EQ(fx.ctrl->write_blocks(fx.io_queue, 1U, 0U, 1U, 512U, buf512), core::error::ok);
    ASSERT_EQ(fx.ctrl->write_blocks(fx.io_queue, 2U, 0U, 1U, 4096U, buf4k), core::error::ok);

    ASSERT_EQ(fx.ctrl->read_blocks(fx.io_queue, 1U, 0U, 1U, 512U, rx512), core::error::ok);
    ASSERT_EQ(fx.ctrl->read_blocks(fx.io_queue, 2U, 0U, 1U, 4096U, rx4k), core::error::ok);

    EXPECT_EQ(std::memcmp(buf512.virt, rx512.virt, 512U), 0);
    EXPECT_EQ(std::memcmp(buf4k.virt, rx4k.virt, 4096U), 0);
}

TEST(NvmeController, ErrorStatusInjectionAndDecoding)
{
    nvme_fixture fx{};
    fx.setup();

    const dma_buffer buf = fx.pool.alloc(512U);

    // Out-of-range LBA on NS1 (1024 sectors)
    EXPECT_EQ(fx.ctrl->read_blocks(fx.io_queue, 1U, 2000U, 1U, 512U, buf),
              core::error::out_of_range);
    EXPECT_EQ(fx.ctrl->last_status().sct, status_code_type::generic);
    EXPECT_EQ(fx.ctrl->last_status().sc, generic_status::lba_out_of_range);

    // Injected media unrecovered read error
    fx.sim.inject_next_io_error(status_code_type::media_and_data_integrity,
                                media_status::unrecovered_read_error);
    EXPECT_EQ(fx.ctrl->read_blocks(fx.io_queue, 1U, 0U, 1U, 512U, buf),
              core::error::corrupt_data);

    // Injected write fault
    fx.sim.inject_next_io_error(status_code_type::media_and_data_integrity,
                                media_status::write_fault);
    EXPECT_EQ(fx.ctrl->write_blocks(fx.io_queue, 1U, 0U, 1U, 512U, buf), core::error::io_error);

    // Injected invalid opcode
    fx.sim.inject_next_io_error(status_code_type::generic, generic_status::invalid_opcode);
    EXPECT_EQ(fx.ctrl->flush(fx.io_queue, 1U), core::error::unsupported);
}

TEST(NvmeController, TimeoutAndAdminAbortRecovery)
{
    nvme_fixture fx{};
    fx.setup();

    const dma_buffer buf = fx.pool.alloc(512U);

    // Hang the next I/O command so it times out
    fx.sim.set_hang_next_io_count(1U);
    uint16_t hung_cid = 0U;
    ASSERT_EQ(fx.ctrl->submit_read(
                  fx.io_queue, 1U, 0U, 1U, 512U, buf, dma_buffer{}, nullptr, hung_cid),
              core::error::ok);

    io_completion comp{};
    EXPECT_EQ(fx.ctrl->wait_io_completion(fx.io_queue, comp, 10'000U), core::error::timeout);
    EXPECT_TRUE(fx.io_queue.is_cid_in_flight(hung_cid));

    // Recover via Admin Abort (no controller reset needed!)
    bool did_reset = true;
    ASSERT_EQ(fx.ctrl->recover_timeout(fx.io_queue, hung_cid, did_reset), core::error::ok);
    EXPECT_FALSE(did_reset);
    EXPECT_FALSE(fx.io_queue.is_cid_in_flight(hung_cid));
    EXPECT_EQ(fx.io_queue.in_flight(), 0U);

    // Subsequent I/O works cleanly without resetting the controller
    std::memset(buf.virt, 0x5A, 512U);
    ASSERT_EQ(fx.ctrl->write_blocks(fx.io_queue, 1U, 5U, 1U, 512U, buf), core::error::ok);
    const dma_buffer rx = fx.pool.alloc(512U);
    ASSERT_EQ(fx.ctrl->read_blocks(fx.io_queue, 1U, 5U, 1U, 512U, rx), core::error::ok);
    EXPECT_EQ(std::memcmp(buf.virt, rx.virt, 512U), 0);
}

TEST(NvmeController, UnabortableTimeoutAndFatalResetRecovery)
{
    nvme_fixture fx{};
    fx.setup();

    const dma_buffer buf = fx.pool.alloc(512U);

    // Hang an I/O command AND make Admin Abort fail so recovery escalates to full controller reset
    fx.sim.set_hang_next_io_count(1U);
    fx.sim.set_fail_next_abort(true);

    uint16_t hung_cid = 0U;
    ASSERT_EQ(fx.ctrl->submit_read(
                  fx.io_queue, 1U, 0U, 1U, 512U, buf, dma_buffer{}, nullptr, hung_cid),
              core::error::ok);

    io_completion comp{};
    EXPECT_EQ(fx.ctrl->wait_io_completion(fx.io_queue, comp, 10'000U), core::error::timeout);

    const uint64_t resets_before = fx.sim.reset_count;
    bool did_reset = false;
    ASSERT_EQ(fx.ctrl->recover_timeout(fx.io_queue, hung_cid, did_reset), core::error::ok);
    EXPECT_TRUE(did_reset);
    EXPECT_GT(fx.sim.reset_count, resets_before);
    EXPECT_TRUE(fx.ctrl->is_initialized());

    // Recreate I/O queue after reset and verify I/O works
    const dma_buffer sq2 = fx.pool.alloc(16U * sqe_size);
    const dma_buffer cq2 = fx.pool.alloc(16U * cqe_size);
    ASSERT_EQ(fx.ctrl->create_io_queue_pair(fx.io_queue, 1U, 16U, sq2, cq2, fx.io_slots.span()),
              core::error::ok);

    std::memset(buf.virt, 0x77, 512U);
    ASSERT_EQ(fx.ctrl->write_blocks(fx.io_queue, 1U, 12U, 1U, 512U, buf), core::error::ok);

    // Also verify fatal status (CSTS.CFS = 1) is detected and recovered via reset
    fx.sim.inject_fatal_status();
    EXPECT_TRUE(fx.ctrl->is_fatal());
    EXPECT_EQ(fx.ctrl->read_blocks(fx.io_queue, 1U, 12U, 1U, 512U, buf), core::error::io_error);

    did_reset = false;
    ASSERT_EQ(fx.ctrl->recover_timeout(fx.io_queue, 0U, did_reset), core::error::ok);
    EXPECT_TRUE(did_reset);
    EXPECT_FALSE(fx.ctrl->is_fatal());
}

TEST(NvmeController, CleanAndAbruptShutdown)
{
    nvme_fixture fx{};
    fx.setup();

    ASSERT_EQ(fx.ctrl->shutdown(false), core::error::ok);
    EXPECT_FALSE(fx.ctrl->is_initialized());
    EXPECT_EQ(fx.sim.normal_shutdown_count, 1U);

    // Re-init and test abrupt shutdown
    ASSERT_EQ(fx.ctrl->init(), core::error::ok);
    ASSERT_EQ(fx.ctrl->shutdown(true), core::error::ok);
    EXPECT_FALSE(fx.ctrl->is_initialized());
    EXPECT_EQ(fx.sim.abrupt_shutdown_count, 1U);
}

TEST(NvmeController, NonZeroDoorbellStride)
{
    nvme_fixture fx{};
    fx.sim.set_dstrd(2U); // 16-byte doorbell stride
    fx.setup();

    const dma_buffer tx = fx.pool.alloc(512U);
    const dma_buffer rx = fx.pool.alloc(512U);
    std::memset(tx.virt, 0xC3, 512U);

    ASSERT_EQ(fx.ctrl->write_blocks(fx.io_queue, 1U, 3U, 1U, 512U, tx), core::error::ok);
    ASSERT_EQ(fx.ctrl->read_blocks(fx.io_queue, 1U, 3U, 1U, 512U, rx), core::error::ok);
    EXPECT_EQ(std::memcmp(tx.virt, rx.virt, 512U), 0);
}

TEST(NvmeBlockDevice, AdapterInfoChunkingAndRoundTrip)
{
    nvme_fixture fx{};
    fx.sim.set_volatile_write_cache(true);
    fx.setup();

    identify_namespace_data ns1{};
    ASSERT_EQ(fx.ctrl->identify_namespace(1U, ns1), core::error::ok);

    // 16KB bounce buffer -> max_transfer_sectors = 32 for 512B sectors
    const dma_buffer bounce = fx.pool.alloc(16U * 1024U);
    nvme_block_device bdev(*fx.ctrl, fx.io_queue, ns1, bounce);

    const block::block_device_info bi = bdev.info();
    EXPECT_EQ(bi.sector_count, 1024U);
    EXPECT_EQ(bi.sector_size, 512U);
    EXPECT_EQ(bi.physical_sector_size, 512U);
    EXPECT_EQ(bi.dma_alignment_bytes, 4U);
    EXPECT_EQ(bi.max_transfer_sectors, 32U);
    EXPECT_TRUE(bi.has_volatile_write_cache);
    EXPECT_TRUE(bdev.is_present());

    // Bounds & argument validation
    std::array<uint8_t, 512U> small_buf{};
    EXPECT_EQ(bdev.read_sectors(1024U, 1U, small_buf), core::error::out_of_range);
    EXPECT_EQ(bdev.read_sectors(1020U, 10U, small_buf), core::error::out_of_range);
    EXPECT_EQ(bdev.read_sectors(0U, 2U, small_buf), core::error::invalid_argument);
    EXPECT_EQ(bdev.read_sectors(0U, 0U, small_buf), core::error::ok);

    // Multi-chunk transfer (96 sectors = 48KB > 16KB bounce buffer -> 3 chunks)
    // Intentionally offset by +1 byte inside vector to prove arbitrary CPU alignment works!
    constexpr uint32_t kSectors = 96U;
    constexpr std::size_t kBytes = static_cast<std::size_t>(kSectors) * 512U;
    std::vector<uint8_t> raw_tx(kBytes + 1U, 0U);
    std::vector<uint8_t> raw_rx(kBytes + 1U, 0U);
    std::span<uint8_t> tx_span(raw_tx.data() + 1U, kBytes);
    std::span<uint8_t> rx_span(raw_rx.data() + 1U, kBytes);

    for (std::size_t i = 0U; i < kBytes; ++i)
    {
        tx_span[i] = static_cast<uint8_t>((i * 17U + 11U) & 0xFFU);
    }

    ASSERT_EQ(bdev.write_sectors(64U, kSectors, tx_span), core::error::ok);
    ASSERT_EQ(bdev.read_sectors(64U, kSectors, rx_span), core::error::ok);
    EXPECT_EQ(std::memcmp(tx_span.data(), rx_span.data(), kBytes), 0);

    // sync() issues NVMe Flush
    const uint64_t flushes_before = fx.sim.flush_calls;
    ASSERT_EQ(bdev.sync(), core::error::ok);
    EXPECT_EQ(fx.sim.flush_calls, flushes_before + 1U);

    // 4096B namespace through nvme_block_device
    identify_namespace_data ns2{};
    ASSERT_EQ(fx.ctrl->identify_namespace(2U, ns2), core::error::ok);
    nvme_block_device bdev4k(*fx.ctrl, fx.io_queue, ns2, bounce);
    EXPECT_EQ(bdev4k.info().sector_size, 4096U);
    EXPECT_EQ(bdev4k.info().physical_sector_size, 4096U);
    EXPECT_EQ(bdev4k.info().max_transfer_sectors, 4U);

    std::vector<uint8_t> tx4k(24576U, 0xE7U);
    std::vector<uint8_t> rx4k(24576U, 0x00U);
    ASSERT_EQ(bdev4k.write_sectors(2U, 6U, tx4k), core::error::ok);
    ASSERT_EQ(bdev4k.read_sectors(2U, 6U, rx4k), core::error::ok);
    EXPECT_EQ(tx4k, rx4k);
}

TEST(NvmeController, CacheMaintenanceAndBarrierDiscipline)
{
    nvme_fixture fx{};
    fx.setup();

    const dma_buffer tx = fx.pool.alloc(4096U);
    const dma_buffer rx = fx.pool.alloc(4096U);
    ASSERT_EQ(fx.ctrl->write_blocks(fx.io_queue, 1U, 0U, 8U, 512U, tx), core::error::ok);
    ASSERT_EQ(fx.ctrl->read_blocks(fx.io_queue, 1U, 0U, 8U, 512U, rx), core::error::ok);

    EXPECT_GT(fx.sim.clean_dcache_calls, 0U);
    EXPECT_GT(fx.sim.invalidate_dcache_calls, 0U);
    EXPECT_GT(fx.sim.wmb_calls, 0U);
    EXPECT_GT(fx.sim.rmb_calls, 0U);
    EXPECT_GT(fx.sim.mb_calls, 0U);
}

} // namespace atlas::nvme::test
