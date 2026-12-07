// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file async_op.hpp
/// @brief Zero-allocation resumable bare-metal asynchronous operation status and result types.

#pragma once

#include "atlas/core/error.hpp"

#include <cstddef>
#include <cstdint>

namespace atlas::core
{

/// Lifecycle state of a non-blocking, resumable bare-metal asynchronous operation.
enum class async_status : uint8_t
{
    /// Operation is idle / not yet started.
    idle = 0U,
    /// Hardware/controller transfer is in flight; caller should yield and poll again later.
    pending = 1U,
    /// Operation completed successfully.
    completed = 2U,
    /// Operation failed with an explicit `atlas::core::error`.
    failed = 3U,
    /// Operation was cancelled cleanly before completion.
    cancelled = 4U,
};

/// Result returned by a single non-blocking `poll()` step of a resumable async state machine.
struct async_result
{
    async_status status{async_status::idle};
    error err{error::ok};
    std::size_t bytes_transferred{0U};

    [[nodiscard]] constexpr bool is_done() const noexcept
    {
        return status == async_status::completed || status == async_status::failed ||
               status == async_status::cancelled;
    }
};

} // namespace atlas::core
