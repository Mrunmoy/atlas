// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once

// Hot Files B-tree helpers (TN1150 / Apple HotFileKey + HotFilesInfo).

#include "fs/hfsplus/on_disk.hpp"
#include "fs/types.hpp"

#include <cstdint>

namespace fs
{
namespace hfsplus
{
// Encode HotFileKey bytes after the B-tree keyLength field.
void encode_hot_file_key(std::uint8_t fork_type, std::uint32_t temperature, std::uint32_t file_id,
                      std::uint8_t* out10);

int hot_file_key_compare(const std::uint8_t* a, std::uint16_t a_len, const std::uint8_t* b,
                      std::uint16_t b_len, void* ctx);

void encode_hot_files_info(const hot_files_info& info, std::uint8_t* out32);
void decode_hot_files_info(const std::uint8_t* in32, hot_files_info& out);

} // namespace hfsplus
} // namespace fs
