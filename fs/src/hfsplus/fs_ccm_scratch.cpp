// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/hfsplus/fs_ccm_scratch.hpp"

namespace elysium
{
namespace fs
{
namespace hfsplus
{
// ── arena ────────────────────────────────────────────────────
alignas(8) std::uint8_t g_fs_ccm_scratch[k_fs_ccm_scratch_size]
    __attribute__((section(".fatfs_buf"), used));
} // namespace hfsplus
} // namespace fs
} // namespace elysium
