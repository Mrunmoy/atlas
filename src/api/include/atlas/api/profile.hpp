// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
/// @file profile.hpp
/// @brief Compile-time Atlas deployment profile selection (STRICT, STANDARD, HYBRID)
///        and ergonomic API-switching facade.

#pragma once

#include <cstdint>

namespace atlas
{

/// Deployment profile selected via CMake `-DATLAS_PROFILE=STRICT|STANDARD|HYBRID`.
///
/// Source compatibility vs. runtime compatibility:
/// - STRICT:   Allocation-free, exception-free, RTTI-free native `atlas::filesystem` API.
///             Zero dependency on heap, libc stdio, or `std::filesystem`.
/// - STANDARD: Enables libc/Newlib filesystem syscall bridge (`atlas::compat::newlib_syscalls`),
///             bounded heap integration (`atlas::compat::bounded_heap`), and on Linux (when
///             `ATLAS_ENABLE_FUSE=ON`) the FUSE3 mount adapter so standard `std::filesystem`,
///             `std::fstream`, and `FILE*` operate directly on Atlas-managed storage.
/// - HYBRID:   Enables both native `atlas::filesystem` and Standard runtime bridges concurrently
///             against the exact same `atlas::vfs::vfs_instance` (same lock/sharing domain).
enum class profile_kind : uint8_t
{
    strict = 0U,
    standard = 1U,
    hybrid = 2U,
};

#if defined(ATLAS_PROFILE_HYBRID)
inline constexpr profile_kind k_active_profile = profile_kind::hybrid;
inline constexpr bool k_profile_has_native_api = true;
inline constexpr bool k_profile_has_standard_bridge = true;
inline constexpr bool k_profile_allows_heap = true;
#elif defined(ATLAS_PROFILE_STANDARD)
inline constexpr profile_kind k_active_profile = profile_kind::standard;
inline constexpr bool k_profile_has_native_api = true;
inline constexpr bool k_profile_has_standard_bridge = true;
inline constexpr bool k_profile_allows_heap = true;
#else
inline constexpr profile_kind k_active_profile = profile_kind::strict;
inline constexpr bool k_profile_has_native_api = true;
inline constexpr bool k_profile_has_standard_bridge = false;
inline constexpr bool k_profile_allows_heap = false;
#endif

[[nodiscard]] constexpr const char* active_profile_name() noexcept
{
    switch (k_active_profile)
    {
        case profile_kind::strict: return "STRICT";
        case profile_kind::standard: return "STANDARD";
        case profile_kind::hybrid: return "HYBRID";
    }
    return "STRICT";
}

} // namespace atlas
