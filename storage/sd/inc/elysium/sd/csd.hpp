// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file csd.hpp
/// @brief CSD capacity parsing (SD Physical Layer Simplified Spec v2.0).

#include <cstdint>

namespace elysium::sd
{

/// @brief Parse card capacity from a long CSD response.
/// @param csd RESP1..RESP4 as captured by the host controller.
/// @param high_capacity CCS from OCR (ACMD41); selects CSD structure rules.
/// @param[out] block_count Number of 512-byte blocks on success.
/// @return true when @p block_count is valid.
/// @note SDSC (CSD v1.0): C_SIZE / C_SIZE_MULT / READ_BL_LEN → logical 512 B blocks.
///       SDHC/SDXC (CSD v2.0): C_SIZE → (C_SIZE+1)*1024 blocks of 512 B.
[[nodiscard]] bool parse_csd_capacity(const std::uint32_t csd[4], bool high_capacity,
                                      std::uint32_t* block_count) noexcept;

} // namespace elysium::sd
