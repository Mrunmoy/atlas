// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file async_block_device.hpp
/// @brief Non-blocking, resumable bare-metal asynchronous block-device HAL interface.

#pragma once

#include "atlas/block/block_device.hpp"
#include "atlas/core/async_op.hpp"
#include "atlas/core/error.hpp"

#include <cstdint>
#include <span>

namespace atlas::block
{

/// Opaque hardware/DMA transfer token returned by `async_block_device::submit_*()`.
struct async_io_token
{
    uint32_t id{UINT32_MAX};

    [[nodiscard]] constexpr bool valid() const noexcept
    {
        return id != UINT32_MAX;
    }
};

/// Non-blocking, resumable asynchronous block-device interface for single-threaded bare-metal
/// superloops and DMA/interrupt-driven storage controllers.
///
/// Contract:
/// - `submit_read()`, `submit_write()`, and `submit_sync()` MUST NOT block waiting for media I/O;
///   they program the controller/DMA descriptor and return immediately with an `async_io_token`
///   (or `core::error::busy` / `core::error::queue_full` when hardware queues are saturated).
/// - Caller retains ownership of `out`/`data` buffers and MUST keep them valid and untouched until
///   `poll(token).is_done()` returns `true` (or `cancel(token)` returns `core::error::ok`).
/// - `poll(token)` MUST NOT block or spin; it inspects hardware/ISR completion flags and returns
///   `async_status::pending` immediately if the transfer is still in flight.
class async_block_device
{
public:
    [[nodiscard]] virtual block_device_info info() const noexcept = 0;

    [[nodiscard]] virtual bool is_present() const noexcept
    {
        return true;
    }

    [[nodiscard]] virtual core::error submit_read(uint64_t lba,
                                                  uint32_t count,
                                                  std::span<uint8_t> out,
                                                  async_io_token& out_token) noexcept = 0;

    [[nodiscard]] virtual core::error submit_write(uint64_t lba,
                                                   uint32_t count,
                                                   std::span<const uint8_t> data,
                                                   async_io_token& out_token) noexcept = 0;

    [[nodiscard]] virtual core::error submit_sync(async_io_token& out_token) noexcept = 0;

    [[nodiscard]] virtual core::async_result poll(async_io_token token) noexcept = 0;

    /// Attempt to cancel an in-flight or queued transfer.
    /// Returns `core::error::ok` if cancelled cleanly (buffer is safe to reuse immediately),
    /// or `core::error::busy` if DMA is active on the bus and caller must keep polling until done.
    [[nodiscard]] virtual core::error cancel(async_io_token token) noexcept
    {
        (void)token;
        return core::error::unsupported;
    }

protected:
    ~async_block_device() = default;
};

} // namespace atlas::block
