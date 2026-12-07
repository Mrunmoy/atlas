// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file nvme_transport.hpp
/// @brief OS-independent platform transport abstraction for portable NVMe controllers.

#pragma once

#include <cstddef>
#include <cstdint>

namespace atlas::nvme
{

/// Caller-owned DMA-visible memory buffer descriptor (virtual + physical/IOVA address).
struct dma_buffer
{
    uint8_t* virt{nullptr};
    uint64_t phys{0U};
    std::size_t size{0U};

    [[nodiscard]] constexpr bool valid() const noexcept
    {
        return virt != nullptr && size > 0U;
    }

    [[nodiscard]] constexpr bool is_phys_aligned(std::size_t alignment) const noexcept
    {
        return alignment > 0U && (phys % static_cast<uint64_t>(alignment)) == 0U;
    }

    [[nodiscard]] constexpr dma_buffer subbuffer(std::size_t offset,
                                                 std::size_t length) const noexcept
    {
        if (virt == nullptr || offset > size || length > (size - offset))
        {
            return dma_buffer{};
        }
        return dma_buffer{
            .virt = virt + offset,
            .phys = phys + static_cast<uint64_t>(offset),
            .size = length,
        };
    }
};

/// Abstract platform-injected NVMe transport (MMIO, cache maintenance, barriers, wait, clock).
/// Destructor is protected and non-virtual so Strict zero-alloc builds never emit deleting dtors.
class nvme_transport
{
public:
    /// Read a 32-bit little-endian controller register at byte offset from BAR0.
    [[nodiscard]] virtual uint32_t read32(uint32_t offset) noexcept = 0;

    /// Write a 32-bit little-endian controller register at byte offset from BAR0.
    virtual void write32(uint32_t offset, uint32_t value) noexcept = 0;

    /// Read a 64-bit little-endian controller register at byte offset from BAR0.
    [[nodiscard]] virtual uint64_t read64(uint32_t offset) noexcept = 0;

    /// Write a 64-bit little-endian controller register at byte offset from BAR0.
    virtual void write64(uint32_t offset, uint64_t value) noexcept = 0;

    /// Clean (write-back) CPU data cache lines covering [virt, virt + size) before device DMA read.
    virtual void clean_dcache(const void* virt, std::size_t size) noexcept = 0;

    /// Invalidate CPU data cache lines covering [virt, virt + size) before CPU reads DMA data.
    virtual void invalidate_dcache(void* virt, std::size_t size) noexcept = 0;

    /// Write memory barrier: order prior DMA memory stores before subsequent MMIO doorbell writes.
    virtual void wmb() noexcept = 0;

    /// Read memory barrier: order CQE phase-tag load before reading remaining CQE fields/data.
    virtual void rmb() noexcept = 0;

    /// Full memory barrier.
    virtual void mb() noexcept = 0;

    /// Platform interrupt or poll wait hook (may sleep on IRQ/MSI-X, yield, or poll-delay).
    virtual void wait_for_event(uint32_t timeout_us) noexcept = 0;

    /// Monotonic microsecond clock for timeout enforcement.
    [[nodiscard]] virtual uint64_t monotonic_us() noexcept = 0;

protected:
    ~nvme_transport() = default;
};

} // namespace atlas::nvme
