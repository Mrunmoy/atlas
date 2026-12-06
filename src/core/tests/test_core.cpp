// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "atlas/core/byte_order.hpp"
#include "atlas/core/crc.hpp"
#include "atlas/core/error.hpp"
#include "atlas/core/fixed_string.hpp"
#include "atlas/core/fixed_vector.hpp"
#include "atlas/core/result.hpp"
#include "atlas/core/ring_buffer.hpp"
#include "atlas/core/sync.hpp"
#include "atlas/core/time.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <string_view>

namespace atlas::core
{

namespace
{

TEST(CoreError, ToStringCoversVariants)
{
    EXPECT_EQ(to_string(error::ok), "ok");
    EXPECT_EQ(to_string(error::timeout), "timeout");
    EXPECT_EQ(to_string(error::indeterminate_write), "indeterminate_write");
    EXPECT_EQ(to_string(error::authorization_required), "authorization_required");
}

TEST(CoreResult, ValueAndErrorSemantics)
{
    const result<uint32_t> ok_res{42U};
    ASSERT_TRUE(ok_res.has_value());
    EXPECT_EQ(ok_res.err(), error::ok);
    EXPECT_EQ(ok_res.value(), 42U);
    EXPECT_EQ(ok_res.value_or(0U), 42U);

    const result<uint32_t> err_res{error::no_space};
    ASSERT_FALSE(err_res.has_value());
    EXPECT_EQ(err_res.err(), error::no_space);
    EXPECT_EQ(err_res.value_or(99U), 99U);
}

TEST(CoreByteOrder, LittleAndBigEndianRoundTrip)
{
    std::array<uint8_t, 8> buf{};
    ASSERT_EQ(store_le64(buf, 0U, 0x0102030405060708ULL), error::ok);
    const auto le64 = load_le64(buf, 0U);
    ASSERT_TRUE(le64.has_value());
    EXPECT_EQ(le64.value(), 0x0102030405060708ULL);

    ASSERT_EQ(store_be64(buf, 0U, 0x1122334455667788ULL), error::ok);
    const auto be64 = load_be64(buf, 0U);
    ASSERT_TRUE(be64.has_value());
    EXPECT_EQ(be64.value(), 0x1122334455667788ULL);

    EXPECT_FALSE(load_le32(buf, 6U).has_value());
    EXPECT_EQ(store_be16(buf, 7U, 0x1234U), error::out_of_range);
}

TEST(CoreCrc, StandardTestVectors)
{
    // Standard ASCII "123456789" check values
    constexpr std::array<uint8_t, 9> k_check{'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    EXPECT_EQ(crc32_ieee(k_check), 0xCBF43926U);
    EXPECT_EQ(crc32c(k_check), 0xE3069283U);

    // SD CMD0 (0x40, 0x00, 0x00, 0x00, 0x00) -> 0x95 per SD-PHYS §4.5
    constexpr std::array<uint8_t, 5> k_cmd0{0x40U, 0x00U, 0x00U, 0x00U, 0x00U};
    EXPECT_EQ(crc7_sd(k_cmd0), 0x95U);

    // SD CMD8 (0x48, 0x00, 0x00, 0x01, 0xAA) -> 0x87 per SD-PHYS §4.5
    constexpr std::array<uint8_t, 5> k_cmd8{0x48U, 0x00U, 0x00U, 0x01U, 0xAAU};
    EXPECT_EQ(crc7_sd(k_cmd8), 0x87U);

    // CRC16-CCITT (init 0) over 512 bytes of 0xFF = 0x7FA1 (SD-PHYS §4.5)
    std::array<uint8_t, 512> all_ff{};
    all_ff.fill(0xFFU);
    EXPECT_EQ(crc16_ccitt(all_ff), 0x7FA1U);
}

TEST(CoreFixedString, BoundedAssignAndAppend)
{
    fixed_string<8> s;
    EXPECT_EQ(s.assign("hello"), error::ok);
    EXPECT_EQ(s.view(), "hello");
    EXPECT_EQ(s.append("123"), error::ok);
    EXPECT_EQ(s.view(), "hello123");
    EXPECT_EQ(s.push_back('!'), error::name_too_long);
}

TEST(CoreFixedVector, CapacityAndEraseSwap)
{
    fixed_vector<uint32_t, 3> vec;
    EXPECT_EQ(vec.push_back(10U), error::ok);
    EXPECT_EQ(vec.push_back(20U), error::ok);
    EXPECT_EQ(vec.push_back(30U), error::ok);
    EXPECT_EQ(vec.push_back(40U), error::pool_exhausted);
    vec.erase_swap(0U);
    ASSERT_EQ(vec.size(), 2U);
    EXPECT_EQ(vec[0U], 30U);
    EXPECT_EQ(vec[1U], 20U);
}

TEST(CoreRingBuffer, FifoAndFullCondition)
{
    ring_buffer<uint32_t, 4> rb;
    for (uint32_t i = 0; i < 4U; ++i)
    {
        EXPECT_EQ(rb.push(i + 1U), error::ok);
    }
    EXPECT_EQ(rb.push(99U), error::queue_full);

    uint32_t out = 0U;
    ASSERT_TRUE(rb.pop(out));
    EXPECT_EQ(out, 1U);
    EXPECT_EQ(rb.push(5U), error::ok);
    EXPECT_EQ(rb.size(), 4U);
}

TEST(CoreTimeAndSync, DeterministicClocksAndNullMutex)
{
    steady_stub_clock clk{100U};
    clk.advance_us(50U);
    EXPECT_EQ(clk.now_us(), 150U);

    fixed_wall_clock wall{1700000000U};
    EXPECT_EQ(wall.unix_time_s(), 1700000000U);

    null_mutex mtx;
    {
        const scoped_lock guard(&mtx);
        EXPECT_TRUE(mtx.try_lock());
    }
}

} // namespace

} // namespace atlas::core
