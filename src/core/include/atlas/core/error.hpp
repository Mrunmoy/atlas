// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file error.hpp
/// @brief Explicit storage error codes and human-readable stringification.

#pragma once

#include <cstdint>
#include <string_view>

namespace atlas::core
{

/// Explicit error contract for all Atlas layers.
enum class error : uint8_t
{
    ok = 0,
    invalid_argument,
    not_found,
    already_exists,
    not_a_directory,
    is_a_directory,
    directory_not_empty,
    name_too_long,
    path_too_long,
    permission_denied,
    read_only,
    sharing_violation,
    busy,
    not_mounted,
    already_mounted,
    no_space,
    io_error,
    partial_transfer,
    device_removed,
    device_not_ready,
    corrupt_data,
    corrupt_metadata,
    out_of_range,
    alignment_error,
    unsupported,
    timeout,
    cancelled,
    indeterminate_write,
    not_durable,
    handle_exhausted,
    queue_full,
    cache_full,
    pool_exhausted,
    heap_exhausted,
    authorization_required,
    internal_error,
};

/// Convert an Atlas error code to a static human-readable string.
[[nodiscard]] constexpr std::string_view to_string(error err) noexcept
{
    switch (err)
    {
        case error::ok: return "ok";
        case error::invalid_argument: return "invalid_argument";
        case error::not_found: return "not_found";
        case error::already_exists: return "already_exists";
        case error::not_a_directory: return "not_a_directory";
        case error::is_a_directory: return "is_a_directory";
        case error::directory_not_empty: return "directory_not_empty";
        case error::name_too_long: return "name_too_long";
        case error::path_too_long: return "path_too_long";
        case error::permission_denied: return "permission_denied";
        case error::read_only: return "read_only";
        case error::sharing_violation: return "sharing_violation";
        case error::busy: return "busy";
        case error::not_mounted: return "not_mounted";
        case error::already_mounted: return "already_mounted";
        case error::no_space: return "no_space";
        case error::io_error: return "io_error";
        case error::partial_transfer: return "partial_transfer";
        case error::device_removed: return "device_removed";
        case error::device_not_ready: return "device_not_ready";
        case error::corrupt_data: return "corrupt_data";
        case error::corrupt_metadata: return "corrupt_metadata";
        case error::out_of_range: return "out_of_range";
        case error::alignment_error: return "alignment_error";
        case error::unsupported: return "unsupported";
        case error::timeout: return "timeout";
        case error::cancelled: return "cancelled";
        case error::indeterminate_write: return "indeterminate_write";
        case error::not_durable: return "not_durable";
        case error::handle_exhausted: return "handle_exhausted";
        case error::queue_full: return "queue_full";
        case error::cache_full: return "cache_full";
        case error::pool_exhausted: return "pool_exhausted";
        case error::heap_exhausted: return "heap_exhausted";
        case error::authorization_required: return "authorization_required";
        case error::internal_error: return "internal_error";
    }
    return "unknown";
}

} // namespace atlas::core
