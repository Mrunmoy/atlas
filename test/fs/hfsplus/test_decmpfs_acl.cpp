// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/hfsplus/decmpfs.hpp"
#include "fs/hfsplus/hfs_plus_volume.hpp"
#include "mock_block_device.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstring>

// ── file-local ───────────────────────────────────────────────
namespace
{
void store_le32(std::uint8_t* p, std::uint32_t v)
{
    p[0] = static_cast<std::uint8_t>(v);
    p[1] = static_cast<std::uint8_t>(v >> 8);
    p[2] = static_cast<std::uint8_t>(v >> 16);
    p[3] = static_cast<std::uint8_t>(v >> 24);
}

void store_be32(std::uint8_t* p, std::uint32_t v)
{
    p[0] = static_cast<std::uint8_t>(v >> 24);
    p[1] = static_cast<std::uint8_t>(v >> 16);
    p[2] = static_cast<std::uint8_t>(v >> 8);
    p[3] = static_cast<std::uint8_t>(v);
}

// A minimal, hand-built (not really zlib-compressed) type-4 resource
// buffer using the "stored" marker (0xFF + raw bytes) for its one block,
// so decode_zlib_resource's bounds checks can be exercised precisely
// without needing a real zlib bitstream. Valid as constructed; each test
// below corrupts exactly one field.
std::array<std::uint8_t, 40> make_valid_zlib_resource_buf()
{
    std::array<std::uint8_t, 40> rsrc{};
    store_be32(rsrc.data() + 0, 12);                          // header_size (big-endian)
    store_le32(rsrc.data() + 16, 1);                          // num_blocks (table = 16)
    store_le32(rsrc.data() + 20, 12);                         // entry0.off (relative to table)
    store_le32(rsrc.data() + 24, 5);                          // entry0.sz (1 marker + 4 payload)
    rsrc[28] = elysium::fs::hfsplus::k_decmpfs_stored_marker; // block at table(16)+off(12) = 28
    rsrc[29] = 'A';
    rsrc[30] = 'B';
    rsrc[31] = 'C';
    rsrc[32] = 'D';
    return rsrc;
}

// ── fixture ──────────────────────────────────────────────────
class decmpfs_acl_test : public ::testing::Test
{
protected:
    void SetUp() override
    {
        elysium::test::init_mock_disk(2048);
        ASSERT_EQ(m_vol.bind(&elysium::test::g_mock_block_dev), elysium::fs::k_fs_ok);
        ASSERT_EQ(m_vol.format(), elysium::fs::k_fs_ok);
        ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    }

    void TearDown() override
    {
        if (m_vol.is_mounted())
        {
            const std::int32_t unmounted = m_vol.unmount();
            EXPECT_TRUE(unmounted == elysium::fs::k_fs_ok ||
                        unmounted == elysium::fs::k_fs_err_not_mounted);
        }
    }

    elysium::fs::hfsplus::hfs_plus_volume m_vol;
};
} // namespace

// ── cases ────────────────────────────────────────────────────
TEST(decmpfs_unit, encode_decode_type1)
{
    const char payload[] = "hello-decmpfs";
    std::array<std::uint8_t, 64> attr{};
    std::uint32_t attr_len = 0;
    ASSERT_EQ(elysium::fs::hfsplus::encode_decmpfs_type1(
                  reinterpret_cast<const std::uint8_t*>(payload),
                  static_cast<std::uint32_t>(sizeof(payload) - 1), attr.data(),
                  static_cast<std::uint32_t>(attr.size()), attr_len),
              elysium::fs::k_fs_ok);

    std::array<std::uint8_t, 64> out{};
    const std::int32_t n = elysium::fs::hfsplus::decompress_decmpfs_inline(
        attr.data(), attr_len, out.data(), static_cast<std::uint32_t>(out.size()));
    ASSERT_EQ(n, static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(std::memcmp(out.data(), payload, sizeof(payload) - 1), 0);
}

TEST(decmpfs_unit, type1_near_eight_ki_b_cache_cap)
{
    constexpr std::uint32_t k_len = 6000;
    std::array<std::uint8_t, k_len> payload{};
    for (std::uint32_t i = 0; i < k_len; ++i)
    {
        payload[i] = static_cast<std::uint8_t>((i * 17u) & 0xffu);
    }
    std::array<std::uint8_t, k_len + 32> attr{};
    std::uint32_t attr_len = 0;
    ASSERT_EQ(elysium::fs::hfsplus::encode_decmpfs_type1(payload.data(), k_len, attr.data(),
                                                         static_cast<std::uint32_t>(attr.size()),
                                                         attr_len),
              elysium::fs::k_fs_ok);
    std::array<std::uint8_t, elysium::fs::hfsplus::k_decmpfs_max_uncompressed> out{};
    const std::int32_t n = elysium::fs::hfsplus::decompress_decmpfs_inline(
        attr.data(), attr_len, out.data(), static_cast<std::uint32_t>(out.size()));
    ASSERT_EQ(n, static_cast<std::int32_t>(k_len));
    EXPECT_EQ(std::memcmp(out.data(), payload.data(), k_len), 0);
}

TEST(decmpfs_unit, encode_decode_type3_stored_marker)
{
    const char payload[] = "stored-not-zlib";
    std::array<std::uint8_t, 64> attr{};
    std::uint32_t attr_len = 0;
    ASSERT_EQ(elysium::fs::hfsplus::encode_decmpfs_type3_stored(
                  reinterpret_cast<const std::uint8_t*>(payload),
                  static_cast<std::uint32_t>(sizeof(payload) - 1), attr.data(),
                  static_cast<std::uint32_t>(attr.size()), attr_len),
              elysium::fs::k_fs_ok);

    std::array<std::uint8_t, 64> out{};
    const std::int32_t n = elysium::fs::hfsplus::decompress_decmpfs_inline(
        attr.data(), attr_len, out.data(), static_cast<std::uint32_t>(out.size()));
    ASSERT_EQ(n, static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(std::memcmp(out.data(), payload, sizeof(payload) - 1), 0);
}

TEST(decmpfs_unit, encode_decode_type3_zlib)
{
    const char payload[] = "hello-zlib-decmpfs";
    const std::uint8_t zbytes[] = {120, 218, 203, 72,  205, 201, 201, 215, 173, 202, 201, 76, 210,
                                   77,  73,  77,  206, 45,  72,  43,  6,   0,   66,  34,  7,  2};
    std::array<std::uint8_t, 64> attr{};
    attr[0] = 'f';
    attr[1] = 'p';
    attr[2] = 'm';
    attr[3] = 'c';
    attr[4] = 3;
    attr[8] = static_cast<std::uint8_t>(sizeof(payload) - 1);
    std::memcpy(attr.data() + 16, zbytes, sizeof(zbytes));
    const std::uint32_t attr_len = 16u + static_cast<std::uint32_t>(sizeof(zbytes));

    std::array<std::uint8_t, 64> out{};
    const std::int32_t n = elysium::fs::hfsplus::decompress_decmpfs_inline(
        attr.data(), attr_len, out.data(), static_cast<std::uint32_t>(out.size()));
    ASSERT_EQ(n, static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(std::memcmp(out.data(), payload, sizeof(payload) - 1), 0);
}

TEST(decmpfs_unit, corrupt_zlib_type3_rejected)
{
    std::uint8_t attr[24] = {};
    attr[0] = 'f';
    attr[1] = 'p';
    attr[2] = 'm';
    attr[3] = 'c';
    attr[4] = 3;
    attr[8] = 4;
    attr[16] = 0x78;
    attr[17] = 0x9c;
    std::array<std::uint8_t, 16> out{};
    EXPECT_EQ(elysium::fs::hfsplus::decompress_decmpfs_inline(
                  attr, 24, out.data(), static_cast<std::uint32_t>(out.size())),
              elysium::fs::k_fs_err_corrupt);
}

TEST(decmpfs_unit, encode_decode_type7_lzvn)
{
    const char payload[] = "hello-lzvn-decmpfs";
    const std::uint8_t lzvn[] = {224, 2,  104, 101, 108, 108, 111, 45, 108, 122, 118, 110, 45, 100,
                                 101, 99, 109, 112, 102, 115, 6,   0,  0,   0,   0,   0,   0,  0};
    std::array<std::uint8_t, 64> attr{};
    attr[0] = 'f';
    attr[1] = 'p';
    attr[2] = 'm';
    attr[3] = 'c';
    attr[4] = 7;
    attr[8] = static_cast<std::uint8_t>(sizeof(payload) - 1);
    std::memcpy(attr.data() + 16, lzvn, sizeof(lzvn));
    const std::uint32_t attr_len = 16u + static_cast<std::uint32_t>(sizeof(lzvn));

    std::array<std::uint8_t, 64> out{};
    const std::int32_t n = elysium::fs::hfsplus::decompress_decmpfs_inline(
        attr.data(), attr_len, out.data(), static_cast<std::uint32_t>(out.size()));
    ASSERT_EQ(n, static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(std::memcmp(out.data(), payload, sizeof(payload) - 1), 0);
}

TEST(decmpfs_unit, encode_decode_type7_lzvn_stored_marker)
{
    const char payload[] = "lzvn-stored";
    std::array<std::uint8_t, 64> attr{};
    attr[0] = 'f';
    attr[1] = 'p';
    attr[2] = 'm';
    attr[3] = 'c';
    attr[4] = 7;
    attr[8] = static_cast<std::uint8_t>(sizeof(payload) - 1);
    attr[16] = elysium::fs::hfsplus::k_decmpfs_lzvn_stored_marker;
    std::memcpy(attr.data() + 17, payload, sizeof(payload) - 1);
    const std::uint32_t attr_len = 17u + static_cast<std::uint32_t>(sizeof(payload) - 1);

    std::array<std::uint8_t, 64> out{};
    const std::int32_t n = elysium::fs::hfsplus::decompress_decmpfs_inline(
        attr.data(), attr_len, out.data(), static_cast<std::uint32_t>(out.size()));
    ASSERT_EQ(n, static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(std::memcmp(out.data(), payload, sizeof(payload) - 1), 0);
}

TEST(decmpfs_unit, encode_decode_type11_lzfse)
{
    const char payload[] = "hello-lzvn-decmpfs";
    const std::uint8_t lzfse[] = {98,  118, 120, 45,  18,  0,   0,   0,   104, 101,
                                  108, 108, 111, 45,  108, 122, 118, 110, 45,  100,
                                  101, 99,  109, 112, 102, 115, 98,  118, 120, 36};
    std::array<std::uint8_t, 64> attr{};
    attr[0] = 'f';
    attr[1] = 'p';
    attr[2] = 'm';
    attr[3] = 'c';
    attr[4] = 11;
    attr[8] = static_cast<std::uint8_t>(sizeof(payload) - 1);
    std::memcpy(attr.data() + 16, lzfse, sizeof(lzfse));
    const std::uint32_t attr_len = 16u + static_cast<std::uint32_t>(sizeof(lzfse));

    std::array<std::uint8_t, 64> out{};
    const std::int32_t n = elysium::fs::hfsplus::decompress_decmpfs_inline(
        attr.data(), attr_len, out.data(), static_cast<std::uint32_t>(out.size()));
    ASSERT_EQ(n, static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(std::memcmp(out.data(), payload, sizeof(payload) - 1), 0);
}

TEST(decmpfs_unit, decode_type4_zlib_resource)
{
    const char payload[] = "hello-zlib-rsrc-type4";
    const std::uint8_t rsrc[] = {
        0,  0,  1,  0,  0,   0,  1,   45,  0,   0,  0,   45,  0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   41,  1,   0,   0,   0,   12, 0,
        0,  0,  29, 0,  0,   0,  120, 218, 203, 72, 205, 201, 201, 215, 173, 202, 201, 76, 210,
        45, 42, 46, 74, 214, 45, 169, 44,  72,  53, 1,   0,   89,  126, 7,   253};

    std::array<std::uint8_t, 64> out{};
    const std::int32_t n = elysium::fs::hfsplus::decompress_decmpfs_resource(
        elysium::fs::hfsplus::k_decmpfs_type_zlib_resource, sizeof(payload) - 1, rsrc,
        static_cast<std::uint32_t>(sizeof(rsrc)), out.data(),
        static_cast<std::uint32_t>(out.size()));
    ASSERT_EQ(n, static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(std::memcmp(out.data(), payload, sizeof(payload) - 1), 0);
}

TEST(decmpfs_unit, decode_type8_lzvn_resource)
{
    const char payload[] = "hello-lzvn-decmpfs";
    const std::uint8_t rsrc[] = {8,   0,   0,   0,   36,  0,   0,   0,   224, 2,   104, 101,
                                 108, 108, 111, 45,  108, 122, 118, 110, 45,  100, 101, 99,
                                 109, 112, 102, 115, 6,   0,   0,   0,   0,   0,   0,   0};
    std::array<std::uint8_t, 64> out{};
    const std::int32_t n = elysium::fs::hfsplus::decompress_decmpfs_resource(
        elysium::fs::hfsplus::k_decmpfs_type_lzvn_resource, sizeof(payload) - 1, rsrc,
        static_cast<std::uint32_t>(sizeof(rsrc)), out.data(),
        static_cast<std::uint32_t>(out.size()));
    ASSERT_EQ(n, static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(std::memcmp(out.data(), payload, sizeof(payload) - 1), 0);
}

TEST(decmpfs_unit, decode_type12_lzfse_resource)
{
    const char payload[] = "hello-lzvn-decmpfs";
    const std::uint8_t rsrc[] = {8,  0,   0,   0,   38,  0,   0,   0,   98, 118, 120, 45,  18,
                                 0,  0,   0,   104, 101, 108, 108, 111, 45, 108, 122, 118, 110,
                                 45, 100, 101, 99,  109, 112, 102, 115, 98, 118, 120, 36};
    std::array<std::uint8_t, 64> out{};
    const std::int32_t n = elysium::fs::hfsplus::decompress_decmpfs_resource(
        elysium::fs::hfsplus::k_decmpfs_type_lzfse_resource, sizeof(payload) - 1, rsrc,
        static_cast<std::uint32_t>(sizeof(rsrc)), out.data(),
        static_cast<std::uint32_t>(out.size()));
    ASSERT_EQ(n, static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(std::memcmp(out.data(), payload, sizeof(payload) - 1), 0);
}

TEST(decmpfs_unit, decode_zlib_resource_round_trips_hand_built_stored_buffer)
{
    // Sanity check for make_valid_zlib_resource_buf() itself before the
    // corrupted variants below trust it as a known-good baseline.
    std::array<std::uint8_t, 40> rsrc = make_valid_zlib_resource_buf();
    std::array<std::uint8_t, 8> out{};
    const std::int32_t n = elysium::fs::hfsplus::decompress_decmpfs_resource(
        elysium::fs::hfsplus::k_decmpfs_type_zlib_resource, 4, rsrc.data(),
        static_cast<std::uint32_t>(rsrc.size()), out.data(),
        static_cast<std::uint32_t>(out.size()));
    ASSERT_EQ(n, 4);
    EXPECT_EQ(std::memcmp(out.data(), "ABCD", 4), 0);
}

TEST(decmpfs_unit, decode_zlib_resource_rejects_oversized_header_size)
{
    // P3-2: header_size declared larger than the buffer itself.
    std::array<std::uint8_t, 40> rsrc = make_valid_zlib_resource_buf();
    store_be32(rsrc.data() + 0, 999);
    std::array<std::uint8_t, 8> out{};
    EXPECT_LT(elysium::fs::hfsplus::decompress_decmpfs_resource(
                  elysium::fs::hfsplus::k_decmpfs_type_zlib_resource, 4, rsrc.data(),
                  static_cast<std::uint32_t>(rsrc.size()), out.data(),
                  static_cast<std::uint32_t>(out.size())),
              0);
}

TEST(decmpfs_unit, decode_zlib_resource_rejects_num_blocks_above_maximum)
{
    // P3-2: num_blocks > 256 (the codec's own cap).
    std::array<std::uint8_t, 40> rsrc = make_valid_zlib_resource_buf();
    store_le32(rsrc.data() + 16, 300);
    std::array<std::uint8_t, 8> out{};
    EXPECT_LT(elysium::fs::hfsplus::decompress_decmpfs_resource(
                  elysium::fs::hfsplus::k_decmpfs_type_zlib_resource, 4, rsrc.data(),
                  static_cast<std::uint32_t>(rsrc.size()), out.data(),
                  static_cast<std::uint32_t>(out.size())),
              0);
}

TEST(decmpfs_unit, decode_zlib_resource_rejects_block_table_entry_offset_past_end)
{
    // P3-2: a block table entry whose off walks past rsrc_len.
    std::array<std::uint8_t, 40> rsrc = make_valid_zlib_resource_buf();
    store_le32(rsrc.data() + 20, 999);
    std::array<std::uint8_t, 8> out{};
    EXPECT_LT(elysium::fs::hfsplus::decompress_decmpfs_resource(
                  elysium::fs::hfsplus::k_decmpfs_type_zlib_resource, 4, rsrc.data(),
                  static_cast<std::uint32_t>(rsrc.size()), out.data(),
                  static_cast<std::uint32_t>(out.size())),
              0);
}

TEST(decmpfs_unit, decode_zlib_resource_rejects_block_table_entry_size_past_end)
{
    // P3-2: a block table entry whose sz walks past rsrc_len.
    std::array<std::uint8_t, 40> rsrc = make_valid_zlib_resource_buf();
    store_le32(rsrc.data() + 24, 999);
    std::array<std::uint8_t, 8> out{};
    EXPECT_LT(elysium::fs::hfsplus::decompress_decmpfs_resource(
                  elysium::fs::hfsplus::k_decmpfs_type_zlib_resource, 4, rsrc.data(),
                  static_cast<std::uint32_t>(rsrc.size()), out.data(),
                  static_cast<std::uint32_t>(out.size())),
              0);
}

TEST(decmpfs_unit, decode_chunked_resource_rejects_header_size_below_minimum)
{
    // P3-2 (type 8/12 slot table): header_size < 8.
    std::array<std::uint8_t, 16> rsrc{};
    store_le32(rsrc.data(), 4);
    std::array<std::uint8_t, 8> out{};
    EXPECT_LT(elysium::fs::hfsplus::decompress_decmpfs_resource(
                  elysium::fs::hfsplus::k_decmpfs_type_lzvn_resource, 4, rsrc.data(),
                  static_cast<std::uint32_t>(rsrc.size()), out.data(),
                  static_cast<std::uint32_t>(out.size())),
              0);
}

TEST(decmpfs_unit, decode_chunked_resource_rejects_header_size_not_multiple_of_four)
{
    std::array<std::uint8_t, 16> rsrc{};
    store_le32(rsrc.data(), 9);
    std::array<std::uint8_t, 8> out{};
    EXPECT_LT(elysium::fs::hfsplus::decompress_decmpfs_resource(
                  elysium::fs::hfsplus::k_decmpfs_type_lzvn_resource, 4, rsrc.data(),
                  static_cast<std::uint32_t>(rsrc.size()), out.data(),
                  static_cast<std::uint32_t>(out.size())),
              0);
}

TEST(decmpfs_unit, decode_chunked_resource_rejects_decreasing_slot_end_offset)
{
    // P3-2: a slot table entry whose 'end' offset is less than the current
    // read cursor (src) -- a decreasing offset -- must be rejected, not
    // treated as a zero/negative-length chunk.
    std::array<std::uint8_t, 16> rsrc{};
    store_le32(rsrc.data(), 8);     // header_size = 8, 1 slot, src starts at 8
    store_le32(rsrc.data() + 4, 3); // slot0.end = 3, less than src (8)
    std::array<std::uint8_t, 8> out{};
    EXPECT_LT(elysium::fs::hfsplus::decompress_decmpfs_resource(
                  elysium::fs::hfsplus::k_decmpfs_type_lzvn_resource, 4, rsrc.data(),
                  static_cast<std::uint32_t>(rsrc.size()), out.data(),
                  static_cast<std::uint32_t>(out.size())),
              0);
}

TEST(decmpfs_unit, decode_chunked_resource_rejects_slot_end_past_buffer_end)
{
    std::array<std::uint8_t, 16> rsrc{};
    store_le32(rsrc.data(), 8);
    store_le32(rsrc.data() + 4, 999); // slot0.end far past rsrc_len
    std::array<std::uint8_t, 8> out{};
    EXPECT_LT(elysium::fs::hfsplus::decompress_decmpfs_resource(
                  elysium::fs::hfsplus::k_decmpfs_type_lzfse_resource, 4, rsrc.data(),
                  static_cast<std::uint32_t>(rsrc.size()), out.data(),
                  static_cast<std::uint32_t>(out.size())),
              0);
}

TEST(decmpfs_unit, parse_decmpfs_header_rejects_bad_magic)
{
    std::array<std::uint8_t, elysium::fs::hfsplus::k_decmpfs_header_size> attr{};
    store_le32(attr.data(), 0xDEADBEEFu); // not k_decmpfs_magic
    elysium::fs::hfsplus::decmpfs_header out{};
    EXPECT_EQ(elysium::fs::hfsplus::parse_decmpfs_header(
                  attr.data(), static_cast<std::uint32_t>(attr.size()), out),
              elysium::fs::k_fs_err_corrupt);
}

TEST(decmpfs_unit, parse_decmpfs_header_rejects_attr_len_below_minimum)
{
    std::array<std::uint8_t, elysium::fs::hfsplus::k_decmpfs_header_size - 1> attr{};
    elysium::fs::hfsplus::decmpfs_header out{};
    EXPECT_EQ(elysium::fs::hfsplus::parse_decmpfs_header(
                  attr.data(), static_cast<std::uint32_t>(attr.size()), out),
              elysium::fs::k_fs_err_corrupt);
}

TEST(decmpfs_unit, parse_decmpfs_header_rejects_uncompressed_size_above_maximum)
{
    std::array<std::uint8_t, elysium::fs::hfsplus::k_decmpfs_header_size> attr{};
    store_le32(attr.data(), elysium::fs::hfsplus::k_decmpfs_magic);
    store_le32(attr.data() + 4, elysium::fs::hfsplus::k_decmpfs_type_uncompressed_inline);
    const std::uint64_t too_large =
        static_cast<std::uint64_t>(elysium::fs::hfsplus::k_decmpfs_max_uncompressed) + 1u;
    for (std::size_t i = 0; i < 8u; ++i)
    {
        attr[8 + i] = static_cast<std::uint8_t>(too_large >> (8 * i));
    }
    elysium::fs::hfsplus::decmpfs_header out{};
    EXPECT_EQ(elysium::fs::hfsplus::parse_decmpfs_header(
                  attr.data(), static_cast<std::uint32_t>(attr.size()), out),
              elysium::fs::k_fs_err_invalid);
}

TEST_F(decmpfs_acl_test, read_type1_decmpfs_file)
{
    ASSERT_GE(m_vol.open("/c.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write |
                                       elysium::fs::k_fs_read),
              0);
    ASSERT_EQ(m_vol.close(0), elysium::fs::k_fs_ok);

    const char payload[] = "transparent";
    std::array<std::uint8_t, 64> attr{};
    std::uint32_t attr_len = 0;
    ASSERT_EQ(elysium::fs::hfsplus::encode_decmpfs_type1(
                  reinterpret_cast<const std::uint8_t*>(payload),
                  static_cast<std::uint32_t>(sizeof(payload) - 1), attr.data(),
                  static_cast<std::uint32_t>(attr.size()), attr_len),
              elysium::fs::k_fs_ok);
    ASSERT_EQ(
        m_vol.setxattr("/c.txt", elysium::fs::hfsplus::k_decmpfs_xattr_name, attr.data(), attr_len),
        elysium::fs::k_fs_ok);

    elysium::fs::file_stat st{};
    ASSERT_EQ(m_vol.stat("/c.txt", st), elysium::fs::k_fs_ok);
    EXPECT_EQ(st.size, static_cast<std::uint32_t>(sizeof(payload) - 1));

    const std::int32_t h = m_vol.open("/c.txt", elysium::fs::k_fs_read);
    ASSERT_GE(h, 0);
    char buf[32] = {};
    EXPECT_EQ(m_vol.read(h, reinterpret_cast<std::uint8_t*>(buf), sizeof(buf)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_STREQ(buf, payload);
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
}

TEST_F(decmpfs_acl_test, write_path_stays_uncompressed)
{
    const char msg[] = "plain-write";
    const std::int32_t h = m_vol.open(
        "/plain.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write | elysium::fs::k_fs_read);
    ASSERT_GE(h, 0);
    ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t*>(msg),
                          static_cast<std::uint32_t>(sizeof(msg) - 1)),
              static_cast<std::int32_t>(sizeof(msg) - 1));
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);

    EXPECT_EQ(m_vol.getxattr("/plain.txt", elysium::fs::hfsplus::k_decmpfs_xattr_name, nullptr, 0),
              elysium::fs::k_fs_err_not_found);
}

TEST_F(decmpfs_acl_test, acl_blob_round_trip)
{
    ASSERT_GE(m_vol.open("/acl.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write |
                                         elysium::fs::k_fs_read),
              0);
    ASSERT_EQ(m_vol.close(0), elysium::fs::k_fs_ok);

    const std::uint8_t blob[] = {0x01, 0x02, 0xaa, 0xbb, 0xcc};
    ASSERT_EQ(m_vol.set_acl_blob("/acl.txt", blob, sizeof(blob)), elysium::fs::k_fs_ok);

    std::array<std::uint8_t, 16> out{};
    const std::int32_t n =
        m_vol.get_acl_blob("/acl.txt", out.data(), static_cast<std::uint32_t>(out.size()));
    ASSERT_EQ(n, static_cast<std::int32_t>(sizeof(blob)));
    EXPECT_EQ(std::memcmp(out.data(), blob, sizeof(blob)), 0);

    EXPECT_EQ(
        m_vol.getxattr("/acl.txt", elysium::fs::hfsplus::k_acl_security_xattr_name, nullptr, 0),
        static_cast<std::int32_t>(sizeof(blob)));
}

TEST_F(decmpfs_acl_test, read_type4_zlib_resource_file)
{
    ASSERT_GE(m_vol.open("/z4.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write |
                                        elysium::fs::k_fs_read),
              0);
    ASSERT_EQ(m_vol.close(0), elysium::fs::k_fs_ok);

    const char payload[] = "hello-zlib-rsrc-type4";
    const std::uint8_t rsrc[] = {
        0,  0,  1,  0,  0,   0,  1,   45,  0,   0,  0,   45,  0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   0,   0,   0,   0,   0,   0,  0,
        0,  0,  0,  0,  0,   0,  0,   0,   0,   0,  0,   0,   41,  1,   0,   0,   0,   12, 0,
        0,  0,  29, 0,  0,   0,  120, 218, 203, 72, 205, 201, 201, 215, 173, 202, 201, 76, 210,
        45, 42, 46, 74, 214, 45, 169, 44,  72,  53, 1,   0,   89,  126, 7,   253};

    const std::int32_t rh = m_vol.open("/z4.txt", elysium::fs::k_fs_write | elysium::fs::k_fs_read |
                                                      elysium::fs::k_fs_rsrc_fork);
    ASSERT_GE(rh, 0);
    ASSERT_EQ(m_vol.write(rh, rsrc, static_cast<std::uint32_t>(sizeof(rsrc))),
              static_cast<std::int32_t>(sizeof(rsrc)));
    ASSERT_EQ(m_vol.close(rh), elysium::fs::k_fs_ok);

    std::array<std::uint8_t, 32> attr{};
    std::uint32_t attr_len = 0;
    ASSERT_EQ(elysium::fs::hfsplus::encode_decmpfs_resource_header(
                  elysium::fs::hfsplus::k_decmpfs_type_zlib_resource, sizeof(payload) - 1,
                  attr.data(), static_cast<std::uint32_t>(attr.size()), attr_len),
              elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.setxattr("/z4.txt", elysium::fs::hfsplus::k_decmpfs_xattr_name, attr.data(),
                             attr_len),
              elysium::fs::k_fs_ok);

    const std::int32_t h = m_vol.open("/z4.txt", elysium::fs::k_fs_read);
    ASSERT_GE(h, 0);
    char buf[40] = {};
    EXPECT_EQ(m_vol.read(h, reinterpret_cast<std::uint8_t*>(buf), sizeof(buf)),
              static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_STREQ(buf, payload);
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
}
