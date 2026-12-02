// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "elysium/sd/csd.hpp"

#include <gtest/gtest.h>

using elysium::sd::parse_csd_capacity;

TEST(sd_csd, sdhc_v2_capacity)
{
    // CSD_STRUCTURE=1, C_SIZE=1 → (1+1)*1024 = 2048 blocks.
    std::uint32_t csd[4] = {0x40000000u, 0x00000000u, 0x00010000u, 0u};
    // C_SIZE bits: low 6 of RESP2 and high 16 of RESP3 → put 1 in RESP3[31:16]
    csd[1] = 0x00000000u;
    csd[2] = 0x00010000u;
    std::uint32_t blocks = 0;
    ASSERT_TRUE(parse_csd_capacity(csd, true, &blocks));
    EXPECT_EQ(blocks, 2048u);
}

TEST(sd_csd, sdhc_rejects_structure_v1)
{
    std::uint32_t csd[4] = {0u, 0u, 0u, 0u};
    std::uint32_t blocks = 0;
    EXPECT_FALSE(parse_csd_capacity(csd, true, &blocks));
}

TEST(sd_csd, sdsc_v1_capacity)
{
    // READ_BL_LEN=9 (512), C_SIZE=0, C_SIZE_MULT=0 → 1 * 4 * 1 = 4 blocks.
    // RESP2: READ_BL_LEN in [19:16] of CSD → in RESP2 word layout from driver:
    // read_block_len = (csd[1] >> 16) & 0xF
    std::uint32_t csd[4] = {0u, 0x00090000u, 0u, 0u};
    std::uint32_t blocks = 0;
    ASSERT_TRUE(parse_csd_capacity(csd, false, &blocks));
    EXPECT_EQ(blocks, 4u);
}
