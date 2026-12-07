// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file main.cpp
/// @brief Bare-metal AArch64 QEMU virt test harness for Atlas NVMe controller & block device.

#include "atlas/nvme/nvme_block_device.hpp"
#include "atlas/nvme/nvme_controller.hpp"
#include "atlas/nvme/nvme_queue.hpp"
#include "atlas/nvme/nvme_transport.hpp"
#include "atlas/nvme/nvme_types.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

extern "C" [[noreturn]] void psci_system_off() noexcept;

// ── Freestanding C / C++ Runtime Primitives ──────────────────────────────────

extern "C" void* memcpy(void* dst, const void* src, std::size_t n) noexcept
{
    auto* d = static_cast<uint8_t*>(dst);
    const auto* s = static_cast<const uint8_t*>(src);
    for (std::size_t i = 0U; i < n; ++i)
    {
        d[i] = s[i];
    }
    return dst;
}

extern "C" void* memmove(void* dst, const void* src, std::size_t n) noexcept
{
    auto* d = static_cast<uint8_t*>(dst);
    const auto* s = static_cast<const uint8_t*>(src);
    if (d < s)
    {
        for (std::size_t i = 0U; i < n; ++i)
        {
            d[i] = s[i];
        }
    }
    else if (d > s)
    {
        for (std::size_t i = n; i > 0U; --i)
        {
            d[i - 1U] = s[i - 1U];
        }
    }
    return dst;
}

extern "C" void* memset(void* dst, int value, std::size_t n) noexcept
{
    auto* d = static_cast<uint8_t*>(dst);
    const auto byte = static_cast<uint8_t>(value);
    for (std::size_t i = 0U; i < n; ++i)
    {
        d[i] = byte;
    }
    return dst;
}

extern "C" int memcmp(const void* lhs, const void* rhs, std::size_t n) noexcept
{
    const auto* a = static_cast<const uint8_t*>(lhs);
    const auto* b = static_cast<const uint8_t*>(rhs);
    for (std::size_t i = 0U; i < n; ++i)
    {
        if (a[i] != b[i])
        {
            return (a[i] < b[i]) ? -1 : 1;
        }
    }
    return 0;
}

namespace
{

// ── PL011 UART (QEMU AArch64 virt: 0x09000000) ───────────────────────────────

constexpr uintptr_t kPl011Base = 0x09000000ULL;
constexpr uintptr_t kPl011Dr = kPl011Base + 0x00ULL;
constexpr uintptr_t kPl011Fr = kPl011Base + 0x18ULL;
constexpr uint32_t kPl011FrTxff = 1U << 5U;

void uart_putc(char c) noexcept
{
    auto* const fr = reinterpret_cast<volatile uint32_t*>(kPl011Fr);
    auto* const dr = reinterpret_cast<volatile uint32_t*>(kPl011Dr);
    while ((*fr & kPl011FrTxff) != 0U)
    {
    }
    *dr = static_cast<uint32_t>(static_cast<uint8_t>(c));
}

void uart_puts(const char* s) noexcept
{
    while (*s != '\0')
    {
        if (*s == '\n')
        {
            uart_putc('\r');
        }
        uart_putc(*s++);
    }
}

void uart_put_hex(uint64_t val, int digits) noexcept
{
    static constexpr char kHex[] = "0123456789abcdef";
    uart_puts("0x");
    for (int i = digits - 1; i >= 0; --i)
    {
        const unsigned shift = static_cast<unsigned>(i) * 4U;
        uart_putc(kHex[(val >> shift) & 0xFU]);
    }
}

void uart_put_dec(uint64_t val) noexcept
{
    char buf[24];
    std::size_t len = 0U;
    if (val == 0ULL)
    {
        uart_putc('0');
        return;
    }
    while (val > 0ULL)
    {
        buf[len++] = static_cast<char>('0' + (val % 10ULL));
        val /= 10ULL;
    }
    while (len > 0U)
    {
        uart_putc(buf[--len]);
    }
}

[[noreturn]] void fail_and_halt(const char* msg) noexcept
{
    uart_puts("[QEMU-NVME] FAIL: ");
    uart_puts(msg);
    uart_puts("\n");
    psci_system_off();
}

bool str_equals(const char* a, const char* b) noexcept
{
    while (*a != '\0' && *b != '\0')
    {
        if (*a != *b)
        {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == *b;
}

// ── PCIe ECAM Enumeration (QEMU AArch64 virt) ────────────────────────────────

constexpr uint64_t kPcieEcamBase = 0x4010000000ULL;
constexpr uint64_t kPcieMmio32Base = 0x10000000ULL;

uintptr_t ecam_addr(uint8_t bus, uint8_t dev, uint8_t fn, uint16_t reg) noexcept
{
    const uint64_t offset = (static_cast<uint64_t>(bus) << 20U) |
                            (static_cast<uint64_t>(dev) << 15U) |
                            (static_cast<uint64_t>(fn) << 12U) |
                            static_cast<uint64_t>(reg & 0x0FFCU);
    return static_cast<uintptr_t>(kPcieEcamBase + offset);
}

uint32_t pci_cfg_read32(uint8_t bus, uint8_t dev, uint8_t fn, uint16_t reg) noexcept
{
    return *reinterpret_cast<volatile uint32_t*>(ecam_addr(bus, dev, fn, reg));
}

void pci_cfg_write32(uint8_t bus, uint8_t dev, uint8_t fn, uint16_t reg, uint32_t val) noexcept
{
    *reinterpret_cast<volatile uint32_t*>(ecam_addr(bus, dev, fn, reg)) = val;
    asm volatile("dsb sy" ::: "memory");
}

struct pci_nvme_device
{
    bool found{false};
    uint8_t bus{0U};
    uint8_t dev{0U};
    uint8_t fn{0U};
    uint16_t vendor_id{0U};
    uint16_t device_id{0U};
    uint64_t bar0_phys{0ULL};
};

pci_nvme_device discover_and_enable_nvme() noexcept
{
    pci_nvme_device out{};
    for (uint8_t dev = 0U; dev < 32U; ++dev)
    {
        for (uint8_t fn = 0U; fn < 8U; ++fn)
        {
            const uint32_t id = pci_cfg_read32(0U, dev, fn, 0x00U);
            const uint16_t vid = static_cast<uint16_t>(id & 0xFFFFU);
            if (vid == 0xFFFFU)
            {
                if (fn == 0U)
                {
                    break;
                }
                continue;
            }

            const uint32_t class_reg = pci_cfg_read32(0U, dev, fn, 0x08U);
            const uint32_t class_code = class_reg >> 8U;
            // NVMe PCIe class: 0x01 (Mass Storage), subclass 0x08 (NVM), prog-if 0x02 (NVMe)
            if (class_code == 0x010802U)
            {
                out.found = true;
                out.bus = 0U;
                out.dev = dev;
                out.fn = fn;
                out.vendor_id = vid;
                out.device_id = static_cast<uint16_t>((id >> 16U) & 0xFFFFU);

                // Temporarily disable decoding while probing/assigning BAR0.
                const uint32_t orig_cmd = pci_cfg_read32(0U, dev, fn, 0x04U);
                pci_cfg_write32(0U, dev, fn, 0x04U, orig_cmd & ~0x07U);

                const uint32_t bar0_orig = pci_cfg_read32(0U, dev, fn, 0x10U);
                const bool is_64bit = ((bar0_orig & 0x06U) == 0x04U);

                // Assign BAR0 inside QEMU virt 32-bit PCIe MMIO window (0x10000000).
                const uint32_t assigned_lo = static_cast<uint32_t>(kPcieMmio32Base);
                pci_cfg_write32(0U, dev, fn, 0x10U, assigned_lo);
                if (is_64bit)
                {
                    pci_cfg_write32(0U, dev, fn, 0x14U, 0U);
                }

                // Enable Memory Space (bit 1), Bus Master (bit 2), and disable INTx (bit 10).
                const uint32_t new_cmd = (orig_cmd & 0xFFFF0000U) | 0x0406U;
                pci_cfg_write32(0U, dev, fn, 0x04U, new_cmd);

                const uint32_t bar0_readback = pci_cfg_read32(0U, dev, fn, 0x10U);
                const uint32_t bar1_readback = is_64bit ? pci_cfg_read32(0U, dev, fn, 0x14U) : 0U;
                out.bar0_phys = (static_cast<uint64_t>(bar1_readback) << 32U) |
                                static_cast<uint64_t>(bar0_readback & ~0x0FU);
                return out;
            }
        }
    }
    return out;
}

// ── Real AArch64 MMIO + Barrier + CNTVCT NVMe Transport ──────────────────────

class qemu_nvme_transport final : public atlas::nvme::nvme_transport
{
public:
    explicit qemu_nvme_transport(uint64_t bar0_base) noexcept
        : m_bar0(static_cast<uintptr_t>(bar0_base))
    {
        uint64_t freq = 0ULL;
        asm volatile("mrs %0, cntfrq_el0" : "=r"(freq));
        m_cntfrq = (freq > 0ULL) ? freq : 62'500'000ULL;
    }

    [[nodiscard]] uint32_t read32(uint32_t offset) noexcept override
    {
        const uint32_t v = *reinterpret_cast<volatile uint32_t*>(m_bar0 + offset);
        asm volatile("dmb ld" ::: "memory");
        return v;
    }

    void write32(uint32_t offset, uint32_t value) noexcept override
    {
        asm volatile("dmb st" ::: "memory");
        *reinterpret_cast<volatile uint32_t*>(m_bar0 + offset) = value;
        asm volatile("dsb sy" ::: "memory");
    }

    [[nodiscard]] uint64_t read64(uint32_t offset) noexcept override
    {
        const uint64_t v = *reinterpret_cast<volatile uint64_t*>(m_bar0 + offset);
        asm volatile("dmb ld" ::: "memory");
        return v;
    }

    void write64(uint32_t offset, uint64_t value) noexcept override
    {
        asm volatile("dmb st" ::: "memory");
        *reinterpret_cast<volatile uint64_t*>(m_bar0 + offset) = value;
        asm volatile("dsb sy" ::: "memory");
    }

    void clean_dcache(const void* /*virt*/, std::size_t /*size*/) noexcept override
    {
        asm volatile("dsb sy" ::: "memory");
    }

    void invalidate_dcache(void* /*virt*/, std::size_t /*size*/) noexcept override
    {
        asm volatile("dsb sy" ::: "memory");
    }

    void wmb() noexcept override
    {
        asm volatile("dmb st" ::: "memory");
    }

    void rmb() noexcept override
    {
        asm volatile("dmb ld" ::: "memory");
    }

    void mb() noexcept override
    {
        asm volatile("dmb sy" ::: "memory");
    }

    void wait_for_event(uint32_t timeout_us) noexcept override
    {
        const uint64_t start = monotonic_us();
        const uint64_t wait_us = (timeout_us > 100U) ? 100ULL : static_cast<uint64_t>(timeout_us);
        while ((monotonic_us() - start) < wait_us)
        {
            asm volatile("yield" ::: "memory");
        }
    }

    [[nodiscard]] uint64_t monotonic_us() noexcept override
    {
        uint64_t cnt = 0ULL;
        asm volatile("isb; mrs %0, cntvct_el0" : "=r"(cnt));
        const uint64_t secs = cnt / m_cntfrq;
        const uint64_t rem = cnt % m_cntfrq;
        return secs * 1'000'000ULL + (rem * 1'000'000ULL) / m_cntfrq;
    }

private:
    uintptr_t m_bar0{0U};
    uint64_t m_cntfrq{62'500'000ULL};
};

// ── Static Identity-Mapped Page-Aligned DMA Buffers (Zero Heap) ──────────────

alignas(4096) uint8_t g_admin_sq_mem[4096];
alignas(4096) uint8_t g_admin_cq_mem[4096];
alignas(4096) uint8_t g_identify_mem[4096];
alignas(4096) uint8_t g_prp_list_mem[4096];
alignas(4096) uint8_t g_io_sq_mem[4096];
alignas(4096) uint8_t g_io_cq_mem[4096];
alignas(4096) uint8_t g_bounce_mem[32768];

constexpr uint16_t kQueueDepth = 16U;
atlas::nvme::command_slot g_admin_slots[kQueueDepth];
atlas::nvme::command_slot g_io_slots[kQueueDepth];

constexpr std::size_t kMultiPageSectors = 24U; // 24 * 512 = 12,288 bytes (3 pages -> PRP list)
constexpr std::size_t kMultiPageBytes = kMultiPageSectors * 512U;
alignas(64) uint8_t g_write_buf[kMultiPageBytes];
alignas(64) uint8_t g_read_buf[kMultiPageBytes];

atlas::nvme::dma_buffer make_dma(uint8_t* ptr, std::size_t size) noexcept
{
    return atlas::nvme::dma_buffer{
        .virt = ptr,
        .phys = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ptr)),
        .size = size,
    };
}

void write_ascii(uint8_t* dst, const char* tag) noexcept
{
    std::size_t i = 0U;
    while (tag[i] != '\0')
    {
        dst[i] = static_cast<uint8_t>(tag[i]);
        ++i;
    }
}

} // namespace

extern "C" void __cxa_pure_virtual() noexcept
{
    fail_and_halt("pure virtual call");
}

extern "C" void kmain() noexcept
{
    uart_puts("[QEMU-NVME] Atlas bare-metal AArch64 NVMe interoperability test starting\n");

    const pci_nvme_device dev = discover_and_enable_nvme();
    if (!dev.found)
    {
        fail_and_halt("No PCIe NVMe controller (class 0x010802) found on ECAM bus 0");
    }

    uart_puts("[QEMU-NVME] PCIe NVMe found at 00:");
    uart_put_dec(dev.dev);
    uart_puts(".");
    uart_put_dec(dev.fn);
    uart_puts(" VID=");
    uart_put_hex(dev.vendor_id, 4);
    uart_puts(" DID=");
    uart_put_hex(dev.device_id, 4);
    uart_puts(" BAR0=");
    uart_put_hex(dev.bar0_phys, 8);
    uart_puts("\n");

    qemu_nvme_transport transport(dev.bar0_phys);

    atlas::nvme::nvme_controller_config cfg{};
    cfg.admin_sq_buf = make_dma(g_admin_sq_mem, sizeof(g_admin_sq_mem));
    cfg.admin_cq_buf = make_dma(g_admin_cq_mem, sizeof(g_admin_cq_mem));
    cfg.admin_slots = std::span<atlas::nvme::command_slot>(g_admin_slots, kQueueDepth);
    cfg.admin_queue_depth = kQueueDepth;
    cfg.identify_buf = make_dma(g_identify_mem, sizeof(g_identify_mem));
    cfg.prp_list_buf = make_dma(g_prp_list_mem, sizeof(g_prp_list_mem));
    cfg.admin_timeout_us = 5'000'000U;
    cfg.io_timeout_us = 5'000'000U;
    cfg.poll_interval_us = 50U;

    atlas::nvme::nvme_controller ctrl(transport, cfg);

    // 1. Controller Init (CAP/VS, CC.EN/CSTS.RDY, Admin SQ/CQ, Identify Controller)
    atlas::core::error err = ctrl.init();
    if (err != atlas::core::error::ok)
    {
        uart_puts("[QEMU-NVME] init() error code=");
        uart_put_dec(static_cast<uint64_t>(err));
        uart_puts("\n");
        fail_and_halt("nvme_controller::init() failed");
    }

    const auto& cap = ctrl.capabilities();
    const auto& info = ctrl.controller_info();
    uart_puts("[QEMU-NVME] Controller initialized: NVMe v");
    uart_put_dec(cap.version_major());
    uart_puts(".");
    uart_put_dec(cap.version_minor());
    uart_puts(".");
    uart_put_dec(cap.version_tertiary());
    uart_puts(" MQES=");
    uart_put_dec(cap.mqes);
    uart_puts(" DSTRD=");
    uart_put_dec(cap.dstrd);
    uart_puts(" MDTS=");
    uart_put_dec(info.mdts);
    uart_puts("\n");

    uart_puts("[QEMU-NVME] Identify Controller: SN=\"");
    uart_puts(info.serial_number);
    uart_puts("\" MN=\"");
    uart_puts(info.model_number);
    uart_puts("\" FR=\"");
    uart_puts(info.firmware_rev);
    uart_puts("\" NN=");
    uart_put_dec(info.nn);
    uart_puts("\n");

    if (!str_equals(info.serial_number, "ATLASNVME01"))
    {
        fail_and_halt("Identify Controller serial number mismatch (expected ATLASNVME01)");
    }

    // 2. Discover Active Namespaces & Identify Namespace 1
    uint32_t nsids[16]{};
    std::size_t ns_count = 0U;
    err = ctrl.enumerate_active_namespaces(nsids, ns_count);
    if (err != atlas::core::error::ok || ns_count == 0U || nsids[0] != 1U)
    {
        fail_and_halt("enumerate_active_namespaces() did not find NSID 1");
    }

    atlas::nvme::identify_namespace_data ns_data{};
    err = ctrl.identify_namespace(1U, ns_data);
    if (err != atlas::core::error::ok || !ns_data.valid())
    {
        fail_and_halt("identify_namespace(1) failed");
    }

    uart_puts("[QEMU-NVME] Namespace 1: NSZE=");
    uart_put_dec(ns_data.nsze);
    uart_puts(" sectors, LBA_SIZE=");
    uart_put_dec(ns_data.lba_data_size);
    uart_puts(" bytes\n");

    if (ns_data.lba_data_size != 512U || ns_data.nsze != 4096ULL)
    {
        fail_and_halt("Unexpected namespace geometry (expected 4096 sectors x 512 bytes)");
    }

    // 3. Create I/O Queue Pair (QID 1)
    atlas::nvme::nvme_queue_pair io_queue{};
    err = ctrl.create_io_queue_pair(
        io_queue,
        1U,
        kQueueDepth,
        make_dma(g_io_sq_mem, sizeof(g_io_sq_mem)),
        make_dma(g_io_cq_mem, sizeof(g_io_cq_mem)),
        std::span<atlas::nvme::command_slot>(g_io_slots, kQueueDepth));
    if (err != atlas::core::error::ok)
    {
        fail_and_halt("create_io_queue_pair(1) failed");
    }

    // 4. Construct atlas::nvme::nvme_block_device
    atlas::nvme::nvme_block_device bdev(
        ctrl, io_queue, ns_data, make_dma(g_bounce_mem, sizeof(g_bounce_mem)));
    const auto binfo = bdev.info();
    if (binfo.sector_count != 4096ULL || binfo.sector_size != 512U)
    {
        fail_and_halt("nvme_block_device::info() geometry mismatch");
    }

    // 5. Test A: Single-sector write + flush + readback at LBA 0 (PRP1-only)
    for (std::size_t i = 0U; i < 512U; ++i)
    {
        g_write_buf[i] = static_cast<uint8_t>((i ^ 0xA5U) & 0xFFU);
    }
    write_ascii(g_write_buf, "ATLAS-QEMU-NVME-LBA0");

    err = bdev.write_sectors(0ULL, 1U, std::span<const uint8_t>(g_write_buf, 512U));
    if (err != atlas::core::error::ok)
    {
        fail_and_halt("write_sectors(LBA 0, 1) failed");
    }
    err = bdev.sync();
    if (err != atlas::core::error::ok)
    {
        fail_and_halt("sync() after LBA 0 write failed");
    }

    memset(g_read_buf, 0, 512U);
    err = bdev.read_sectors(0ULL, 1U, std::span<uint8_t>(g_read_buf, 512U));
    if (err != atlas::core::error::ok)
    {
        fail_and_halt("read_sectors(LBA 0, 1) failed");
    }
    if (memcmp(g_write_buf, g_read_buf, 512U) != 0)
    {
        fail_and_halt("LBA 0 readback verification mismatch");
    }
    uart_puts("[QEMU-NVME] Test A (LBA 0 single-sector write/sync/read) OK\n");

    // 6. Test B1: 2-page PRP1+PRP2 transfer (16 sectors = 8,192 bytes = 2 pages) at LBA 40
    constexpr std::size_t kTwoPageSectors = 16U;
    constexpr std::size_t kTwoPageBytes = kTwoPageSectors * 512U;
    for (std::size_t i = 0U; i < kTwoPageBytes; ++i)
    {
        g_write_buf[i] = static_cast<uint8_t>((i * 29U + 0x17U) & 0xFFU);
    }
    write_ascii(g_write_buf, "ATLAS-PRP1-PRP2-2PG!");

    err = bdev.write_sectors(40ULL,
                             static_cast<uint32_t>(kTwoPageSectors),
                             std::span<const uint8_t>(g_write_buf, kTwoPageBytes));
    if (err != atlas::core::error::ok)
    {
        fail_and_halt("write_sectors(LBA 40, 16) 2-page PRP1+PRP2 write failed");
    }
    err = bdev.sync();
    if (err != atlas::core::error::ok)
    {
        fail_and_halt("sync() after 2-page PRP1+PRP2 write failed");
    }

    memset(g_read_buf, 0, kTwoPageBytes);
    err = bdev.read_sectors(40ULL,
                            static_cast<uint32_t>(kTwoPageSectors),
                            std::span<uint8_t>(g_read_buf, kTwoPageBytes));
    if (err != atlas::core::error::ok)
    {
        fail_and_halt("read_sectors(LBA 40, 16) 2-page PRP1+PRP2 read failed");
    }
    if (memcmp(g_write_buf, g_read_buf, kTwoPageBytes) != 0)
    {
        fail_and_halt("2-page PRP1+PRP2 readback verification mismatch");
    }
    uart_puts("[QEMU-NVME] Test B1 (LBA 40, 16 sectors / 8192B 2-page PRP1+PRP2 write/sync/read) OK\n");

    // 7. Test B2: Multi-page PRP list transfer (24 sectors = 12,288 bytes = 3 pages) at LBA 16
    for (std::size_t i = 0U; i < kMultiPageBytes; ++i)
    {
        g_write_buf[i] = static_cast<uint8_t>((i * 37U + 0x5AU) & 0xFFU);
    }
    write_ascii(g_write_buf, "ATLAS-PRP-MULTI-PAGE");
    write_ascii(g_write_buf + (kMultiPageBytes - 20U), "ATLAS-PRP-END-MARKER");

    err = bdev.write_sectors(16ULL,
                             static_cast<uint32_t>(kMultiPageSectors),
                             std::span<const uint8_t>(g_write_buf, kMultiPageBytes));
    if (err != atlas::core::error::ok)
    {
        fail_and_halt("write_sectors(LBA 16, 24) multi-page PRP write failed");
    }
    err = bdev.sync();
    if (err != atlas::core::error::ok)
    {
        fail_and_halt("sync() after multi-page PRP write failed");
    }

    memset(g_read_buf, 0, kMultiPageBytes);
    err = bdev.read_sectors(16ULL,
                            static_cast<uint32_t>(kMultiPageSectors),
                            std::span<uint8_t>(g_read_buf, kMultiPageBytes));
    if (err != atlas::core::error::ok)
    {
        fail_and_halt("read_sectors(LBA 16, 24) multi-page PRP read failed");
    }
    if (memcmp(g_write_buf, g_read_buf, kMultiPageBytes) != 0)
    {
        fail_and_halt("Multi-page PRP readback verification mismatch");
    }
    uart_puts("[QEMU-NVME] Test B2 (LBA 16, 24 sectors / 12288B 3-page PRP list write/sync/read) OK\n");

    // 7. Test C: High-LBA transfer near end of 2 MiB namespace (LBA 4090, 6 sectors = 3072B)
    constexpr std::size_t kHighBytes = 6U * 512U;
    for (std::size_t i = 0U; i < kHighBytes; ++i)
    {
        g_write_buf[i] = static_cast<uint8_t>((i * 13U + 0x3CU) & 0xFFU);
    }
    write_ascii(g_write_buf, "ATLAS-HIGH-LBA-4090!");

    err = bdev.write_sectors(4090ULL, 6U, std::span<const uint8_t>(g_write_buf, kHighBytes));
    if (err != atlas::core::error::ok)
    {
        fail_and_halt("write_sectors(LBA 4090, 6) failed");
    }
    err = bdev.sync();
    if (err != atlas::core::error::ok)
    {
        fail_and_halt("sync() after LBA 4090 write failed");
    }

    memset(g_read_buf, 0, kHighBytes);
    err = bdev.read_sectors(4090ULL, 6U, std::span<uint8_t>(g_read_buf, kHighBytes));
    if (err != atlas::core::error::ok)
    {
        fail_and_halt("read_sectors(LBA 4090, 6) failed");
    }
    if (memcmp(g_write_buf, g_read_buf, kHighBytes) != 0)
    {
        fail_and_halt("High-LBA readback verification mismatch");
    }
    uart_puts("[QEMU-NVME] Test C (LBA 4090, 6 sectors / 3072B write/sync/read) OK\n");

    // 8. Clean I/O Queue Teardown & Normal Controller Shutdown (CC.SHN -> CSTS.SHST)
    err = ctrl.delete_io_queue_pair(io_queue);
    if (err != atlas::core::error::ok)
    {
        fail_and_halt("delete_io_queue_pair(1) failed");
    }
    err = ctrl.shutdown(false);
    if (err != atlas::core::error::ok)
    {
        fail_and_halt("nvme_controller::shutdown() failed");
    }
    uart_puts("[QEMU-NVME] Clean I/O queue delete & controller shutdown OK\n");
    uart_puts("[QEMU-NVME] PASS\n");
}
