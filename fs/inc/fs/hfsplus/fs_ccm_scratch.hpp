// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#pragma once
/// @file fs_ccm_scratch.hpp
/// @brief Scratch memory for HFS+ compression.

#include "fs/hfsplus/on_disk.hpp"

#include <array>
#include <cstdint>

namespace elysium
{
namespace fs
{
namespace hfsplus
{
// Shared FS scratch arena (.fatfs_buf on STM32F4 CCM; SRAM elsewhere).
// B-tree split uses the first k_max_node_size bytes; LZFSE decode needs
// ~47 KiB and is only practical on targets with CCM (F407); the
// partial-block read-modify-write helper below also uses the first
// k_max_allocation_block_size bytes. None of these three uses are ever
// active at the same time (each is a tight, non-reentrant checkout:
// populate, use, done, with no call into another consumer while
// "checked out"), so sharing one arena is safe and avoids paying for
// three separate multi-KiB buffers.
#ifndef MSOS_FS_CCM_SCRATCH_SIZE
#define MSOS_FS_CCM_SCRATCH_SIZE 48000
#endif
/// @brief Fs ccm scratch size.
// ── arena ────────────────────────────────────────────────────
static constexpr std::uint32_t k_fs_ccm_scratch_size =
    static_cast<std::uint32_t>(MSOS_FS_CCM_SCRATCH_SIZE);
extern std::uint8_t g_fs_ccm_scratch[k_fs_ccm_scratch_size];

/// @brief A partial-block read-modify-write needs one block of scratch.
/// The largest legal HFS+ block is k_max_allocation_block_size. A local
/// array of that size is 8 KiB, half of the 16 KiB fs-cli
/// thread stack -- now borrow it from this shared arena instead (SRAM has no room left for a second
/// dedicated 8 KiB buffer; see the fs_ccm_scratch.cpp linker-overflow history). Safe for the
/// fork-DATA callers (Journal's block I/O, Attributes fork I/O,
/// extent_map::read_fork_data/write_fork_data): none run while a split has the arena's
/// first k_max_node_size bytes checked out as g_split_source, and each checkout here is a tight
/// populate-use-done window with no call back into another consumer. NOT safe for
/// extent_map::read_fork/write_fork (B-tree node I/O): when a
/// B-tree's node_size is smaller than the volume's block_size (never true for this project's own
/// on-target format, but true for some small-node_size synthetic host-test fixtures), node I/O is
/// not block-aligned and would recurse into this same helper *while* g_split_source is still live
/// for the same arena -- those two call sites keep their own local stack array instead.
/// @return The scratch buffer for one allocation block.
inline std::array<std::uint8_t, k_max_allocation_block_size>& fs_io_scratch()
{
    static_assert(k_max_allocation_block_size <= k_fs_ccm_scratch_size,
                  "shared scratch arena too small for one I/O block");
    return *reinterpret_cast<std::array<std::uint8_t, k_max_allocation_block_size>*>(
        g_fs_ccm_scratch);
}
} // namespace hfsplus
} // namespace fs
} // namespace elysium
