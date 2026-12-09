// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
//
// SD, MMC/eMMC, and NVMe protocol integration example using Atlas's public protocol APIs
// and deterministic in-memory host/controller simulators.
//
// Validation tier: DETERMINISTIC SIMULATED PROTOCOL VALIDATION (host-only).
// This exercises Atlas's production SD, eMMC, and NVMe protocol engines over in-memory
// register/command simulators and is distinct from QEMU device emulation and physical hardware.

#include "atlas/core/byte_order.hpp"
#include "atlas/sd/card.hpp"
#include "atlas/sd/host_controller.hpp"
#include "atlas/sd/sd_block_device.hpp"

#if defined(ATLAS_EXAMPLE_HAS_MMC)
#include "atlas/mmc/emmc_block_device.hpp"
#include "atlas/mmc/emmc_protocol.hpp"
#endif

#if defined(ATLAS_EXAMPLE_HAS_NVME)
#include "atlas/nvme/nvme_block_device.hpp"
#include "atlas/nvme/nvme_controller.hpp"
#endif

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <vector>

namespace
{

constexpr void put_le16(uint8_t* p, uint16_t v) noexcept
{
    p[0] = static_cast<uint8_t>(v & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 8U) & 0xFFU);
}

constexpr void put_le32(uint8_t* p, uint32_t v) noexcept
{
    put_le16(p, static_cast<uint16_t>(v & 0xFFFFU));
    put_le16(p + 2U, static_cast<uint16_t>((v >> 16U) & 0xFFFFU));
}

constexpr void put_le64(uint8_t* p, uint64_t v) noexcept
{
    put_le32(p, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
    put_le32(p + 4U, static_cast<uint32_t>((v >> 32U) & 0xFFFFFFFFULL));
}

// ── 1. Minimal deterministic SD host_controller simulator ────────────────────
class sim_sd_host final : public atlas::sd::host_controller
{
public:
    static constexpr uint32_t k_sector_count = 2048U;

    sim_sd_host()
        : m_storage(static_cast<std::size_t>(k_sector_count) * 512U, 0U)
    {
    }

    [[nodiscard]] atlas::sd::error send_command(std::uint8_t index, std::uint32_t arg,
                                                atlas::sd::response_type resp) noexcept override
    {
        (void)resp;
        m_resp = {};
        switch (index)
        {
            case 8U: m_resp[0] = 0x000001AAU; break;  // CMD8 R7 echo
            case 41U: m_resp[0] = 0xC0FF8000U; break; // ACMD41 ready + SDHC CCS
            case 3U: m_resp[0] = 0x00010000U; break;  // CMD3 RCA=1
            case 9U:                                  // CSD v2: C_SIZE=1 -> 2048 sectors
                m_resp = {0x40000000U, 0x00000000U, 0x00010000U, 0U};
                break;
            case 13U: m_resp[0] = 0x00000900U; break; // TRAN + ready_for_data
            case 17U:
            case 18U:
            case 24U:
            case 25U:
                m_active_lba = arg;
                m_resp[0] = 0x00000900U;
                break;
            default: m_resp[0] = 0x00000900U; break;
        }
        return atlas::sd::error::ok;
    }

    [[nodiscard]] std::uint32_t response(std::uint8_t word_index) const noexcept override
    {
        return (word_index < 4U) ? m_resp[word_index] : 0U;
    }

    [[nodiscard]] atlas::sd::error set_data_clock() noexcept override
    {
        return atlas::sd::error::ok;
    }

    [[nodiscard]] atlas::sd::error begin_read_transfer(std::uint32_t) noexcept override
    {
        return atlas::sd::error::ok;
    }

    [[nodiscard]] atlas::sd::error
    complete_read_transfer(std::uint8_t* buf, std::uint32_t block_count) noexcept override
    {
        const std::size_t off = static_cast<std::size_t>(m_active_lba) * 512U;
        const std::size_t len = static_cast<std::size_t>(block_count) * 512U;
        if (off + len > m_storage.size())
        {
            return atlas::sd::error::read_error;
        }
        std::memcpy(buf, m_storage.data() + off, len);
        return atlas::sd::error::ok;
    }

    [[nodiscard]] atlas::sd::error begin_write_transfer(std::uint32_t) noexcept override
    {
        return atlas::sd::error::ok;
    }

    [[nodiscard]] atlas::sd::error
    complete_write_transfer(const std::uint8_t* buf, std::uint32_t block_count) noexcept override
    {
        const std::size_t off = static_cast<std::size_t>(m_active_lba) * 512U;
        const std::size_t len = static_cast<std::size_t>(block_count) * 512U;
        if (off + len > m_storage.size())
        {
            return atlas::sd::error::write_error;
        }
        std::memcpy(m_storage.data() + off, buf, len);
        return atlas::sd::error::ok;
    }

    void finish_transfer() noexcept override {}
    void abort_transfer() noexcept override {}

private:
    std::vector<uint8_t> m_storage;
    std::array<uint32_t, 4U> m_resp{};
    uint32_t m_active_lba{0U};
};

// ── 2. Minimal deterministic eMMC host_controller simulator ──────────────────
#if defined(ATLAS_EXAMPLE_HAS_MMC)
class sim_emmc_host final : public atlas::mmc::mmc_host_controller
{
public:
    static constexpr uint32_t k_sector_count = 1024U;

    sim_emmc_host()
        : m_storage(static_cast<std::size_t>(k_sector_count) * 512U, 0U)
    {
        m_ext_csd[192] = 8U; // EXT_CSD_REV = eMMC 5.1
        m_ext_csd[196] =
            atlas::mmc::device_type_bits::hs_26mhz | atlas::mmc::device_type_bits::hs_52mhz;
        put_le32(m_ext_csd.data() + 212, k_sector_count);
        put_le32(m_ext_csd.data() + 249, 256U); // cache size
        m_ext_csd[222] = 4U;                    // REL_WR_SEC_C
    }

    [[nodiscard]] atlas::mmc::mmc_host_capabilities capabilities() const noexcept override
    {
        return atlas::mmc::mmc_host_capabilities{};
    }

    [[nodiscard]] atlas::core::error reset() noexcept override
    {
        return atlas::core::error::ok;
    }
    [[nodiscard]] atlas::core::error set_clock_hz(uint32_t) noexcept override
    {
        return atlas::core::error::ok;
    }
    [[nodiscard]] atlas::core::error set_bus_width(atlas::mmc::bus_width) noexcept override
    {
        return atlas::core::error::ok;
    }
    [[nodiscard]] atlas::core::error set_timing_mode(atlas::mmc::timing_mode) noexcept override
    {
        return atlas::core::error::ok;
    }
    [[nodiscard]] atlas::core::error
    set_signal_voltage(atlas::mmc::signal_voltage) noexcept override
    {
        return atlas::core::error::ok;
    }
    void delay_us(uint32_t) noexcept override {}

    [[nodiscard]] atlas::core::error send_command(const atlas::mmc::mmc_command& cmd,
                                                  atlas::mmc::mmc_response& resp) noexcept override
    {
        resp = {};
        const uint32_t tran_r1 = (static_cast<uint32_t>(atlas::mmc::card_state::tran)
                                  << atlas::mmc::r1_status::current_state_shift) |
                                 atlas::mmc::r1_status::ready_for_data;

        switch (cmd.index)
        {
            case atlas::mmc::command_index::send_op_cond:
                resp.words[0] = atlas::mmc::ocr_bits::busy_ready |
                                atlas::mmc::ocr_bits::access_mode_sector |
                                atlas::mmc::ocr_bits::voltage_2v7_3v6;
                break;
            case atlas::mmc::command_index::send_csd:
                resp.words[0] = 0xD00F0032U; // SPEC_VERS=4 (eMMC 4.x+)
                break;
            case atlas::mmc::command_index::switch_cmd:
            {
                const uint8_t idx = static_cast<uint8_t>((cmd.argument >> 16U) & 0xFFU);
                const uint8_t val = static_cast<uint8_t>((cmd.argument >> 8U) & 0xFFU);
                if (idx < m_ext_csd.size())
                {
                    m_ext_csd[idx] = val;
                }
                resp.words[0] = tran_r1;
                break;
            }
            default: resp.words[0] = tran_r1; break;
        }
        return atlas::core::error::ok;
    }

    [[nodiscard]] atlas::core::error
    send_data_command(const atlas::mmc::mmc_command& cmd, const atlas::mmc::mmc_data& data,
                      atlas::mmc::mmc_response& resp) noexcept override
    {
        resp = {};
        resp.words[0] = (static_cast<uint32_t>(atlas::mmc::card_state::tran)
                         << atlas::mmc::r1_status::current_state_shift) |
                        atlas::mmc::r1_status::ready_for_data;

        if (cmd.index == atlas::mmc::command_index::send_ext_csd)
        {
            std::memcpy(data.read_buffer.data(), m_ext_csd.data(), m_ext_csd.size());
            return atlas::core::error::ok;
        }

        const std::size_t off = static_cast<std::size_t>(cmd.argument) * 512U;
        const std::size_t len = static_cast<std::size_t>(data.block_count) * 512U;
        if (off + len > m_storage.size())
        {
            return atlas::core::error::out_of_range;
        }
        if (data.is_write)
        {
            std::memcpy(m_storage.data() + off, data.write_buffer.data(), len);
        }
        else
        {
            std::memcpy(data.read_buffer.data(), m_storage.data() + off, len);
        }
        return atlas::core::error::ok;
    }

private:
    std::array<uint8_t, 512U> m_ext_csd{};
    std::vector<uint8_t> m_storage;
};
#endif

// ── 3. Minimal deterministic NVMe 2.0 transport simulator ────────────────────
#if defined(ATLAS_EXAMPLE_HAS_NVME)
class sim_nvme_transport final : public atlas::nvme::nvme_transport
{
public:
    static constexpr uint64_t k_sector_count = 512U;
    static constexpr uint32_t k_sector_size = 512U;

    sim_nvme_transport()
        : m_storage(static_cast<std::size_t>(k_sector_count * k_sector_size), 0U)
    {
        // CAP: MQES=63, CQR=1, TO=4, DSTRD=0, CSS=NVM, MPSMIN=0 (4K), MPSMAX=4
        m_cap = 63ULL | (1ULL << 16U) | (4ULL << 24U) | (1ULL << 37U) | (4ULL << 52U);
    }

    void register_dma(atlas::nvme::dma_buffer buf)
    {
        m_regions.push_back(buf);
    }

    [[nodiscard]] uint32_t read32(uint32_t offset) noexcept override
    {
        switch (offset)
        {
            case atlas::nvme::reg::vs: return 0x00020000U;
            case atlas::nvme::reg::cc: return m_cc;
            case atlas::nvme::reg::csts: return m_csts;
            case atlas::nvme::reg::aqa: return m_aqa;
            default: return 0U;
        }
    }

    void write32(uint32_t offset, uint32_t value) noexcept override
    {
        if (offset == atlas::nvme::reg::cc)
        {
            m_cc = value;
            if ((value & atlas::nvme::cc_bits::shn_mask) != 0U)
            {
                m_csts =
                    (m_csts & ~atlas::nvme::csts_bits::shst_mask) |
                    (atlas::nvme::csts_bits::shst_complete << atlas::nvme::csts_bits::shst_shift);
            }
            if ((value & atlas::nvme::cc_bits::en) != 0U)
            {
                m_csts |= atlas::nvme::csts_bits::rdy;
            }
            else
            {
                m_csts &= ~atlas::nvme::csts_bits::rdy;
            }
        }
        else if (offset == atlas::nvme::reg::aqa)
        {
            m_aqa = value;
            m_admin_q.depth = static_cast<uint16_t>((value & 0xFFFU) + 1U);
        }
        else if (offset >= atlas::nvme::reg::doorbell_base)
        {
            const uint32_t idx = (offset - atlas::nvme::reg::doorbell_base) / 4U;
            const uint16_t qid = static_cast<uint16_t>(idx / 2U);
            const bool is_sq_tail = (idx % 2U) == 0U;
            if (is_sq_tail)
            {
                process_sq_doorbell(qid, static_cast<uint16_t>(value));
            }
        }
    }

    [[nodiscard]] uint64_t read64(uint32_t offset) noexcept override
    {
        if (offset == atlas::nvme::reg::cap)
        {
            return m_cap;
        }
        if (offset == atlas::nvme::reg::asq)
        {
            return m_admin_q.sq_phys;
        }
        if (offset == atlas::nvme::reg::acq)
        {
            return m_admin_q.cq_phys;
        }
        return 0U;
    }

    void write64(uint32_t offset, uint64_t value) noexcept override
    {
        if (offset == atlas::nvme::reg::asq)
        {
            m_admin_q.sq_phys = value;
        }
        else if (offset == atlas::nvme::reg::acq)
        {
            m_admin_q.cq_phys = value;
        }
    }

    void clean_dcache(const void*, std::size_t) noexcept override {}
    void invalidate_dcache(void*, std::size_t) noexcept override {}
    void wmb() noexcept override {}
    void rmb() noexcept override {}
    void mb() noexcept override {}
    void wait_for_event(uint32_t us) noexcept override
    {
        m_clock_us += us;
    }
    [[nodiscard]] uint64_t monotonic_us() noexcept override
    {
        return m_clock_us++;
    }

private:
    struct q_state
    {
        uint64_t sq_phys{0U};
        uint64_t cq_phys{0U};
        uint16_t depth{0U};
        uint16_t sq_head{0U};
        uint16_t cq_tail{0U};
        uint8_t cq_phase{1U};
    };

    [[nodiscard]] uint8_t* phys_to_virt(uint64_t phys) const noexcept
    {
        for (const auto& r : m_regions)
        {
            if (phys >= r.phys && phys < r.phys + r.size)
            {
                return r.virt + static_cast<std::size_t>(phys - r.phys);
            }
        }
        return nullptr;
    }

    void post_cqe(q_state& q, uint16_t sqid, uint16_t cid, uint16_t status_field = 0U) noexcept
    {
        uint8_t* cq_base = phys_to_virt(q.cq_phys);
        if (cq_base == nullptr || q.depth == 0U)
        {
            return;
        }
        uint8_t* cqe = cq_base + static_cast<std::size_t>(q.cq_tail) * 16U;
        std::memset(cqe, 0, 16U);
        put_le16(cqe + 8U, q.sq_head);
        put_le16(cqe + 10U, sqid);
        put_le16(cqe + 12U, cid);
        const uint16_t sf = static_cast<uint16_t>((status_field & 0xFFFEU) | (q.cq_phase & 1U));
        put_le16(cqe + 14U, sf);
        q.cq_tail = static_cast<uint16_t>((q.cq_tail + 1U) % q.depth);
        if (q.cq_tail == 0U)
        {
            q.cq_phase ^= 1U;
        }
    }

    void process_sq_doorbell(uint16_t qid, uint16_t new_tail) noexcept
    {
        q_state& q = (qid == 0U) ? m_admin_q : m_io_q;
        uint8_t* sq_base = phys_to_virt(q.sq_phys);
        if (sq_base == nullptr || q.depth == 0U)
        {
            return;
        }
        while (q.sq_head != new_tail)
        {
            const uint8_t* sqe = sq_base + static_cast<std::size_t>(q.sq_head) * 64U;
            const uint8_t opcode = sqe[0];
            const uint16_t cid = atlas::core::read_le16_unchecked(sqe + 2U);
            const uint64_t prp1 = atlas::core::read_le64_unchecked(sqe + 24U);
            const uint32_t cdw10 = atlas::core::read_le32_unchecked(sqe + 40U);
            const uint32_t cdw11 = atlas::core::read_le32_unchecked(sqe + 44U);
            const uint32_t cdw12 = atlas::core::read_le32_unchecked(sqe + 48U);

            q.sq_head = static_cast<uint16_t>((q.sq_head + 1U) % q.depth);

            if (qid == 0U)
            {
                handle_admin_cmd(opcode, cid, prp1, cdw10, cdw11);
            }
            else
            {
                handle_io_cmd(opcode, cid, prp1, cdw10, cdw11, cdw12);
            }
        }
    }

    void handle_admin_cmd(uint8_t opcode, uint16_t cid, uint64_t prp1, uint32_t cdw10,
                          uint32_t) noexcept
    {
        if (opcode == 0x06U) // Identify
        {
            uint8_t* dst = phys_to_virt(prp1);
            const uint8_t cns = static_cast<uint8_t>(cdw10 & 0xFFU);
            if (dst != nullptr)
            {
                std::memset(dst, 0, 4096U);
                if (cns == 0x01U) // Identify Controller
                {
                    std::memcpy(dst + 4U, "ATLAS-SIM-0001      ", 20U);
                    std::memcpy(dst + 24U, "Atlas Simulated NVMe 2.0                ", 40U);
                    dst[77] = 4U;             // MDTS = 2^4 * 4KiB = 64KiB
                    put_le32(dst + 516U, 1U); // NN = 1
                    dst[525] = 1U;            // VWC present
                }
                else if (cns == 0x00U) // Identify Namespace
                {
                    put_le64(dst + 0U, k_sector_count);  // NSZE
                    put_le64(dst + 8U, k_sector_count);  // NCAP
                    put_le64(dst + 16U, k_sector_count); // NUSE
                    dst[25] = 0U;                        // NLBAF = 0 (1 format)
                    dst[26] = 0U;                        // FLBAS = 0
                    dst[130] = 9U;                       // LBAF0 LBADS = 9 (512B)
                }
            }
        }
        else if (opcode == 0x05U) // Create I/O CQ
        {
            m_io_q.cq_phys = prp1;
            m_io_q.depth = static_cast<uint16_t>(((cdw10 >> 16U) & 0xFFFFU) + 1U);
            m_io_q.cq_tail = 0U;
            m_io_q.cq_phase = 1U;
        }
        else if (opcode == 0x01U) // Create I/O SQ
        {
            m_io_q.sq_phys = prp1;
            m_io_q.sq_head = 0U;
        }
        post_cqe(m_admin_q, 0U, cid);
    }

    void handle_io_cmd(uint8_t opcode, uint16_t cid, uint64_t prp1, uint32_t cdw10, uint32_t cdw11,
                       uint32_t cdw12) noexcept
    {
        const uint64_t slba = static_cast<uint64_t>(cdw10) | (static_cast<uint64_t>(cdw11) << 32U);
        const uint32_t nlb = (cdw12 & 0xFFFFU) + 1U;
        uint8_t* data_ptr = phys_to_virt(prp1);
        const std::size_t off = static_cast<std::size_t>(slba) * k_sector_size;
        const std::size_t len = static_cast<std::size_t>(nlb) * k_sector_size;

        if (opcode == 0x01U && data_ptr != nullptr && off + len <= m_storage.size()) // Write
        {
            std::memcpy(m_storage.data() + off, data_ptr, len);
        }
        else if (opcode == 0x02U && data_ptr != nullptr && off + len <= m_storage.size()) // Read
        {
            std::memcpy(data_ptr, m_storage.data() + off, len);
        }
        post_cqe(m_io_q, 1U, cid);
    }

    uint64_t m_cap{0U};
    uint32_t m_cc{0U};
    uint32_t m_csts{0U};
    uint32_t m_aqa{0U};
    uint64_t m_clock_us{1000U};
    q_state m_admin_q{};
    q_state m_io_q{};
    std::vector<atlas::nvme::dma_buffer> m_regions{};
    std::vector<uint8_t> m_storage;
};
#endif

bool verify_block_roundtrip(const char* name, atlas::block::block_device& dev)
{
    std::array<uint8_t, 512U> tx{};
    std::array<uint8_t, 512U> rx{};
    for (std::size_t i = 0U; i < tx.size(); ++i)
    {
        tx[i] = static_cast<uint8_t>((i * 5U + 0x21U) & 0xFFU);
    }
    if (dev.write_sectors(4U, 1U, tx) != atlas::core::error::ok ||
        dev.sync() != atlas::core::error::ok ||
        dev.read_sectors(4U, 1U, rx) != atlas::core::error::ok ||
        std::memcmp(tx.data(), rx.data(), tx.size()) != 0)
    {
        std::fprintf(stderr, "FAIL [%s]: block round-trip verification failed\n", name);
        return false;
    }
    const auto info = dev.info();
    std::printf("  [PASS] %-8s sectors=%llu sector_size=%uB (simulated protocol controller)\n",
                name, static_cast<unsigned long long>(info.sector_count), info.sector_size);
    return true;
}

} // namespace

int main()
{
    std::printf("[protocols_sd_mmc_nvme] Deterministic simulated protocol validation "
                "(host-only; distinct from QEMU and physical hardware):\n");

    // 1. Native SD protocol -> native_sd_block_device
    {
        sim_sd_host host;
        atlas::sd::card_state state{};
        atlas::sd::native_sd_block_device sd_dev(host, state);
        if (sd_dev.init() != atlas::core::error::ok || !verify_block_roundtrip("SD", sd_dev))
        {
            return 1;
        }
    }

    // 2. JEDEC eMMC 5.1 protocol -> emmc_block_device
#if defined(ATLAS_EXAMPLE_HAS_MMC)
    {
        sim_emmc_host host;
        atlas::mmc::emmc_protocol proto(host);
        if (proto.init() != atlas::core::error::ok)
        {
            std::fprintf(stderr, "FAIL [eMMC]: emmc_protocol::init failed\n");
            return 1;
        }
        atlas::mmc::emmc_block_device emmc_dev(proto);
        if (!verify_block_roundtrip("eMMC", emmc_dev))
        {
            return 1;
        }
    }
#endif

    // 3. NVMe 2.0 protocol -> nvme_block_device
#if defined(ATLAS_EXAMPLE_HAS_NVME)
    {
        sim_nvme_transport xport;
        alignas(4096) std::array<uint8_t, 4096U> admin_sq{};
        alignas(4096) std::array<uint8_t, 4096U> admin_cq{};
        alignas(4096) std::array<uint8_t, 4096U> identify_mem{};
        alignas(4096) std::array<uint8_t, 4096U> io_sq{};
        alignas(4096) std::array<uint8_t, 4096U> io_cq{};
        alignas(4096) std::array<uint8_t, 4096U> bounce_mem{};
        std::array<atlas::nvme::command_slot, 16U> admin_slots{};
        std::array<atlas::nvme::command_slot, 16U> io_slots{};

        auto make_dma = [&](auto& arr, uint64_t phys)
        {
            atlas::nvme::dma_buffer b{arr.data(), phys, arr.size()};
            xport.register_dma(b);
            return b;
        };

        atlas::nvme::nvme_controller_config cfg{};
        cfg.admin_sq_buf = make_dma(admin_sq, 0x10000ULL);
        cfg.admin_cq_buf = make_dma(admin_cq, 0x20000ULL);
        cfg.admin_slots = admin_slots;
        cfg.admin_queue_depth = 16U;
        cfg.identify_buf = make_dma(identify_mem, 0x30000ULL);

        atlas::nvme::nvme_controller ctrl(xport, cfg);
        atlas::nvme::nvme_queue_pair io_q;
        atlas::nvme::identify_namespace_data ns{};

        if (ctrl.init() != atlas::core::error::ok ||
            ctrl.create_io_queue_pair(io_q, 1U, 16U, make_dma(io_sq, 0x40000ULL),
                                      make_dma(io_cq, 0x50000ULL),
                                      io_slots) != atlas::core::error::ok ||
            ctrl.identify_namespace(1U, ns) != atlas::core::error::ok)
        {
            std::fprintf(stderr, "FAIL [NVMe]: controller bring-up failed\n");
            return 1;
        }

        atlas::nvme::nvme_block_device nvme_dev(ctrl, io_q, ns, make_dma(bounce_mem, 0x60000ULL));
        if (!verify_block_roundtrip("NVMe", nvme_dev) || ctrl.shutdown() != atlas::core::error::ok)
        {
            return 1;
        }
    }
#endif

    std::printf("[protocols_sd_mmc_nvme] All simulated protocol checks passed.\n");
    return 0;
}
