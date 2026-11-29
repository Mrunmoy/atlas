// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/hfsplus/attributes.hpp"
#include "fs/hfsplus/hfs_plus_volume.hpp"
#include "fs/hfsplus/on_disk.hpp"
#include "mock_block_device.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <string>
#include <vector>

// ── file-local ───────────────────────────────────────────────
namespace
{
// ── fixture ──────────────────────────────────────────────────
class attributes_test : public ::testing::Test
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
TEST(hfs_plus_attributes, encode_attr_key_layout)
{
    std::array<std::uint16_t, 4> name = {u'u', u's', u'e', u'r'};
    std::array<std::uint8_t, elysium::fs::hfsplus::k_attr_key_max_length> key{};
    std::uint16_t key_len = 0;
    ASSERT_EQ(
        elysium::fs::hfsplus::attributes::encode_attr_key(
            42, 0, name.data(), 4, key.data(), static_cast<std::uint16_t>(key.size()), key_len),
        elysium::fs::k_fs_ok);
    EXPECT_EQ(key_len, 20u);
    EXPECT_EQ(key[0], 0);
    EXPECT_EQ(key[1], 0);
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(key.data() + 2), 42u);
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(key.data() + 6), 0u);
    EXPECT_EQ(elysium::fs::hfsplus::load_be16(key.data() + 10), 4u);
}

TEST(hfs_plus_attributes, encode_decode_inline_record)
{
    const std::uint8_t payload[] = {1, 2, 3, 4, 5};
    std::array<std::uint8_t, elysium::fs::hfsplus::k_attr_inline_record_max> rec{};
    std::uint16_t rec_len = 0;
    ASSERT_EQ(elysium::fs::hfsplus::attributes::encode_inline_record(
                  payload, 5, rec.data(), static_cast<std::uint16_t>(rec.size()), rec_len),
              elysium::fs::k_fs_ok);
    EXPECT_EQ(rec_len, 21u);
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(rec.data()),
              elysium::fs::hfsplus::k_attr_rec_inline_data);

    const std::uint8_t* out = nullptr;
    std::uint32_t out_size = 0;
    ASSERT_EQ(
        elysium::fs::hfsplus::attributes::decode_inline_record(rec.data(), rec_len, out, out_size),
        elysium::fs::k_fs_ok);
    ASSERT_EQ(out_size, 5u);
    EXPECT_EQ(std::memcmp(out, payload, 5), 0);
}

TEST(hfs_plus_attributes, decode_inline_record_rejects_overflowing_size_field)
{
    // P2-1: a corrupted on-disk size field near UINT32_MAX must not slip
    // through decode_inline_record's bounds check via `header + out_size`
    // wrapping past UINT32_MAX in 32-bit arithmetic.
    std::array<std::uint8_t, elysium::fs::hfsplus::k_attr_inline_header_size + 8> rec{};
    elysium::fs::hfsplus::store_be32(rec.data(), elysium::fs::hfsplus::k_attr_rec_inline_data);
    elysium::fs::hfsplus::store_be32(rec.data() + 12, 0xFFFFFFF0u);

    const std::uint8_t* out = nullptr;
    std::uint32_t out_size = 0;
    EXPECT_EQ(elysium::fs::hfsplus::attributes::decode_inline_record(
                  rec.data(), static_cast<std::uint16_t>(rec.size()), out, out_size),
              elysium::fs::k_fs_err_corrupt);
}

TEST(hfs_plus_attributes, encode_decode_fork_data_record)
{
    elysium::fs::hfsplus::fork_data fork{};
    fork.logical_size = 4096;
    fork.total_blocks = 1;
    fork.extents[0].start_block = 100;
    fork.extents[0].block_count = 1;

    std::array<std::uint8_t, elysium::fs::hfsplus::k_attr_fork_data_record_size> rec{};
    std::uint16_t rec_len = 0;
    ASSERT_EQ(elysium::fs::hfsplus::attributes::encode_fork_data_record(
                  fork, rec.data(), static_cast<std::uint16_t>(rec.size()), rec_len),
              elysium::fs::k_fs_ok);
    EXPECT_EQ(rec_len, elysium::fs::hfsplus::k_attr_fork_data_record_size);
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(rec.data()),
              elysium::fs::hfsplus::k_attr_rec_fork_data);

    elysium::fs::hfsplus::fork_data decoded{};
    ASSERT_EQ(
        elysium::fs::hfsplus::attributes::decode_fork_data_record(rec.data(), rec_len, decoded),
        elysium::fs::k_fs_ok);
    EXPECT_EQ(decoded.logical_size, 4096u);
    EXPECT_EQ(decoded.total_blocks, 1u);
    EXPECT_EQ(decoded.extents[0].start_block, 100u);
}

TEST_F(attributes_test, format_creates_empty_attributes_tree)
{
    EXPECT_GT(m_vol.get_volume_header().attributes_file.total_blocks, 0u);
    EXPECT_TRUE(m_vol.get_attributes().is_bound());

    elysium::fs::hfsplus::bt_header ah{};
    ASSERT_EQ(m_vol.attributes_tree().read_header(ah), elysium::fs::k_fs_ok);
    EXPECT_EQ(ah.root, 0u);
    EXPECT_EQ(ah.leaf_records, 0u);
    EXPECT_EQ(ah.max_key_length, elysium::fs::hfsplus::k_attr_key_max_length);
}

TEST_F(attributes_test, list_skips_one_overlong_name_instead_of_failing_whole_enumeration)
{
    // P2-2: a legitimate multi-byte name (e.g. long CJK) whose UTF-8 form
    // exceeds list()'s fixed name_utf8 scratch buffer, even though it fits
    // comfortably within the on-disk k_max_attr_name_len (127 UTF-16 units)
    // limit, must not abort the entire listxattr() enumeration -- every
    // other attribute must still be listed.
    ASSERT_EQ(m_vol.open("/wide-name.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write |
                                               elysium::fs::k_fs_read),
              0);
    ASSERT_EQ(m_vol.close(0), elysium::fs::k_fs_ok);

    // 30 CJK code points (U+6587, 3 bytes each in UTF-8) = 30 UTF-16 units
    // on disk (well under 127) but 90 UTF-8 bytes -- longer than
    // k_max_path_len(64), the size of list()'s name_utf8 scratch buffer.
    std::string long_name;
    for (int i = 0; i < 30; ++i)
    {
        long_name += "\xE6\x96\x87";
    }
    const char payload[] = "long-name-value";
    ASSERT_EQ(m_vol.setxattr("/wide-name.txt", long_name.c_str(),
                             reinterpret_cast<const std::uint8_t*>(payload),
                             static_cast<std::uint32_t>(sizeof(payload) - 1)),
              elysium::fs::k_fs_ok);

    const char* short_name = "user.short";
    ASSERT_EQ(m_vol.setxattr("/wide-name.txt", short_name,
                             reinterpret_cast<const std::uint8_t*>(payload),
                             static_cast<std::uint32_t>(sizeof(payload) - 1)),
              elysium::fs::k_fs_ok);

    std::array<char, 256> list_buf{};
    const std::int32_t list_len = m_vol.listxattr("/wide-name.txt", list_buf.data(),
                                                  static_cast<std::uint32_t>(list_buf.size()));
    ASSERT_GT(list_len, 0);

    bool saw_short = false;
    for (const char* p = list_buf.data(); p < list_buf.data() + list_len;)
    {
        if (std::strcmp(p, short_name) == 0)
        {
            saw_short = true;
        }
        p += std::strlen(p) + 1;
    }
    EXPECT_TRUE(saw_short) << "the short-named attribute must still be listed even though the "
                              "long-named one was skipped";

    // The short attribute is still independently gettable regardless of the
    // long one's listing status.
    ASSERT_EQ(m_vol.getxattr("/wide-name.txt", short_name, nullptr, 0),
              static_cast<std::int32_t>(sizeof(payload) - 1));
}

TEST_F(attributes_test, set_get_list_remove_round_trip)
{
    ASSERT_EQ(m_vol.open("/note.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write |
                                          elysium::fs::k_fs_read),
              0);
    ASSERT_EQ(m_vol.close(0), elysium::fs::k_fs_ok);

    const char* name = "user.comment";
    const char payload[] = "hello-xattr";
    ASSERT_EQ(m_vol.setxattr("/note.txt", name, reinterpret_cast<const std::uint8_t*>(payload),
                             static_cast<std::uint32_t>(sizeof(payload) - 1)),
              elysium::fs::k_fs_ok);

    const std::int32_t need = m_vol.getxattr("/note.txt", name, nullptr, 0);
    ASSERT_EQ(need, static_cast<std::int32_t>(sizeof(payload) - 1));

    std::array<std::uint8_t, 32> buf{};
    ASSERT_EQ(m_vol.getxattr("/note.txt", name, buf.data(), static_cast<std::uint32_t>(buf.size())),
              need);
    EXPECT_EQ(std::memcmp(buf.data(), payload, static_cast<std::size_t>(need)), 0);

    const std::int32_t list_need = m_vol.listxattr("/note.txt", nullptr, 0);
    ASSERT_GT(list_need, 0);
    std::array<char, 64> list_buf{};
    ASSERT_EQ(
        m_vol.listxattr("/note.txt", list_buf.data(), static_cast<std::uint32_t>(list_buf.size())),
        list_need);
    EXPECT_STREQ(list_buf.data(), name);

    ASSERT_EQ(m_vol.removexattr("/note.txt", name), elysium::fs::k_fs_ok);
    EXPECT_EQ(m_vol.getxattr("/note.txt", name, nullptr, 0), elysium::fs::k_fs_err_not_found);
    EXPECT_EQ(m_vol.listxattr("/note.txt", nullptr, 0), 0);
}

TEST_F(attributes_test, xattr_persists_across_remount)
{
    ASSERT_EQ(m_vol.open("/persist.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write |
                                             elysium::fs::k_fs_read),
              0);
    ASSERT_EQ(m_vol.close(0), elysium::fs::k_fs_ok);

    const char* name = "user.tag";
    const char payload[] = "sticky";
    ASSERT_EQ(m_vol.setxattr("/persist.txt", name, reinterpret_cast<const std::uint8_t*>(payload),
                             static_cast<std::uint32_t>(sizeof(payload) - 1)),
              elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.unmount(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);

    std::array<std::uint8_t, 16> buf{};
    ASSERT_EQ(
        m_vol.getxattr("/persist.txt", name, buf.data(), static_cast<std::uint32_t>(buf.size())),
        static_cast<std::int32_t>(sizeof(payload) - 1));
    EXPECT_EQ(std::memcmp(buf.data(), payload, sizeof(payload) - 1), 0);
}

TEST_F(attributes_test, multiple_attributes_list_and_replace)
{
    ASSERT_EQ(m_vol.open("/multi.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write |
                                           elysium::fs::k_fs_read),
              0);
    ASSERT_EQ(m_vol.close(0), elysium::fs::k_fs_ok);

    ASSERT_EQ(
        m_vol.setxattr("/multi.txt", "user.a", reinterpret_cast<const std::uint8_t*>("one"), 3),
        elysium::fs::k_fs_ok);
    ASSERT_EQ(
        m_vol.setxattr("/multi.txt", "user.b", reinterpret_cast<const std::uint8_t*>("two"), 3),
        elysium::fs::k_fs_ok);
    ASSERT_EQ(
        m_vol.setxattr("/multi.txt", "user.a", reinterpret_cast<const std::uint8_t*>("ONE!"), 4),
        elysium::fs::k_fs_ok);

    std::array<std::uint8_t, 8> buf{};
    ASSERT_EQ(m_vol.getxattr("/multi.txt", "user.a", buf.data(), 8), 4);
    EXPECT_EQ(std::memcmp(buf.data(), "ONE!", 4), 0);

    std::array<char, 64> list_buf{};
    const std::int32_t n =
        m_vol.listxattr("/multi.txt", list_buf.data(), static_cast<std::uint32_t>(list_buf.size()));
    ASSERT_GT(n, 0);
    // Names are NUL-separated; both should appear.
    bool saw_a = false;
    bool saw_b = false;
    for (std::int32_t i = 0; i < n;)
    {
        const char* entry = list_buf.data() + i;
        if (std::strcmp(entry, "user.a") == 0)
        {
            saw_a = true;
        }
        if (std::strcmp(entry, "user.b") == 0)
        {
            saw_b = true;
        }
        i += static_cast<std::int32_t>(std::strlen(entry)) + 1;
    }
    EXPECT_TRUE(saw_a);
    EXPECT_TRUE(saw_b);
}

TEST_F(attributes_test, large_inline_value_round_trip)
{
    ASSERT_EQ(m_vol.open("/wide.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write |
                                          elysium::fs::k_fs_read),
              0);
    ASSERT_EQ(m_vol.close(0), elysium::fs::k_fs_ok);

    std::array<std::uint8_t, 1500> payload{};
    for (std::size_t i = 0; i < payload.size(); ++i)
    {
        payload[i] = static_cast<std::uint8_t>(i & 0xffu);
    }
    ASSERT_EQ(m_vol.setxattr("/wide.txt", "user.wide", payload.data(),
                             static_cast<std::uint32_t>(payload.size())),
              elysium::fs::k_fs_ok);

    std::array<std::uint8_t, 1500> got{};
    const std::int32_t n = m_vol.getxattr("/wide.txt", "user.wide", got.data(),
                                          static_cast<std::uint32_t>(got.size()));
    ASSERT_EQ(n, static_cast<std::int32_t>(payload.size()));
    EXPECT_EQ(std::memcmp(got.data(), payload.data(), payload.size()), 0);
}

TEST(hfs_plus_attributes, encode_decode_attr_extents_record)
{
    std::array<elysium::fs::hfsplus::extent, 8> extents{};
    extents[0] = {100, 2};
    extents[1] = {200, 1};

    std::array<std::uint8_t, elysium::fs::hfsplus::k_attr_extents_record_size> rec{};
    std::uint16_t rec_len = 0;
    ASSERT_EQ(elysium::fs::hfsplus::attributes::encode_attr_extents_record(
                  extents, rec.data(), static_cast<std::uint16_t>(rec.size()), rec_len),
              elysium::fs::k_fs_ok);
    EXPECT_EQ(rec_len, elysium::fs::hfsplus::k_attr_extents_record_size);
    EXPECT_EQ(elysium::fs::hfsplus::load_be32(rec.data()),
              elysium::fs::hfsplus::k_attr_rec_extents);

    std::array<elysium::fs::hfsplus::extent, 8> got{};
    ASSERT_EQ(
        elysium::fs::hfsplus::attributes::decode_attr_extents_record(rec.data(), rec_len, got),
        elysium::fs::k_fs_ok);
    EXPECT_EQ(got[0].start_block, 100u);
    EXPECT_EQ(got[0].block_count, 2u);
    EXPECT_EQ(got[1].start_block, 200u);
    EXPECT_EQ(got[1].block_count, 1u);
    EXPECT_EQ(got[2].block_count, 0u);
}

TEST_F(attributes_test, attr_extents_round_trip_remount_and_free)
{
    // Fragment all user free space into 1-block holes so a 9-block attr fork
    // needs AttrExtents (ninth descriptor) rather than one coalesced extent.
    const std::uint32_t user_start = m_vol.first_user_abn();
    const std::uint32_t total = m_vol.get_volume_header().total_blocks;
    for (std::uint32_t abn = user_start; abn < total; abn += 2)
    {
        if (!m_vol.allocation().is_used(abn))
        {
            ASSERT_EQ(m_vol.allocation().set_range(abn, 1), elysium::fs::k_fs_ok);
            ASSERT_GT(m_vol.get_volume_header().free_blocks, 0u);
            --m_vol.get_volume_header().free_blocks;
        }
    }

    ASSERT_EQ(m_vol.open("/ext.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write |
                                         elysium::fs::k_fs_read),
              0);
    ASSERT_EQ(m_vol.close(0), elysium::fs::k_fs_ok);

    const std::uint32_t bs = m_vol.get_volume_header().block_size;
    constexpr std::uint32_t k_need_blocks = 9;
    const std::uint32_t k_size = k_need_blocks * bs;
    std::vector<std::uint8_t> payload(k_size);
    for (std::uint32_t i = 0; i < k_size; ++i)
    {
        payload[i] = static_cast<std::uint8_t>((i * 17u) & 0xffu);
    }

    const std::uint32_t free_before = m_vol.get_volume_header().free_blocks;
    ASSERT_EQ(m_vol.setxattr("/ext.txt", "user.ext", payload.data(), k_size), elysium::fs::k_fs_ok);
    EXPECT_EQ(m_vol.get_volume_header().free_blocks, free_before - k_need_blocks);

    std::uint32_t cnid = 0;
    ASSERT_EQ(m_vol.get_catalog().resolve_path("/ext.txt", cnid), elysium::fs::k_fs_ok);
    std::uint32_t rec_type = 0;
    elysium::fs::hfsplus::fork_data fork{};
    ASSERT_EQ(m_vol.get_attributes().inspect(cnid, "user.ext", rec_type, fork),
              elysium::fs::k_fs_ok);
    ASSERT_EQ(rec_type, elysium::fs::hfsplus::k_attr_rec_fork_data);
    EXPECT_EQ(fork.total_blocks, k_need_blocks);
    EXPECT_EQ(fork.logical_size, k_size);

    std::uint32_t covered = 0;
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        covered += fork.extents[i].block_count;
    }
    ASSERT_EQ(covered, 8u);

    std::array<elysium::fs::hfsplus::extent, 8> overflow{};
    bool found = false;
    ASSERT_EQ(
        m_vol.get_attributes().lookup_attr_extents(cnid, "user.ext", covered, overflow, found),
        elysium::fs::k_fs_ok);
    ASSERT_TRUE(found);
    EXPECT_EQ(overflow[0].block_count, 1u);
    EXPECT_EQ(overflow[1].block_count, 0u);

    std::vector<std::uint8_t> got(k_size);
    ASSERT_EQ(m_vol.getxattr("/ext.txt", "user.ext", got.data(), k_size),
              static_cast<std::int32_t>(k_size));
    EXPECT_EQ(std::memcmp(got.data(), payload.data(), k_size), 0);

    ASSERT_EQ(m_vol.unmount(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    std::vector<std::uint8_t> again(k_size);
    ASSERT_EQ(m_vol.getxattr("/ext.txt", "user.ext", again.data(), k_size),
              static_cast<std::int32_t>(k_size));
    EXPECT_EQ(std::memcmp(again.data(), payload.data(), k_size), 0);

    const std::uint32_t free_mid = m_vol.get_volume_header().free_blocks;
    ASSERT_EQ(m_vol.removexattr("/ext.txt", "user.ext"), elysium::fs::k_fs_ok);
    EXPECT_EQ(m_vol.get_volume_header().free_blocks, free_mid + k_need_blocks);
    EXPECT_EQ(m_vol.getxattr("/ext.txt", "user.ext", nullptr, 0), elysium::fs::k_fs_err_not_found);

    found = false;
    ASSERT_EQ(
        m_vol.get_attributes().lookup_attr_extents(cnid, "user.ext", covered, overflow, found),
        elysium::fs::k_fs_ok);
    EXPECT_FALSE(found);
}

TEST_F(attributes_test, fork_data_round_trip_and_remount)
{
    ASSERT_EQ(m_vol.open("/big.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write |
                                         elysium::fs::k_fs_read),
              0);
    ASSERT_EQ(m_vol.close(0), elysium::fs::k_fs_ok);

    constexpr std::uint32_t k_size = elysium::fs::hfsplus::k_attr_inline_max_size + 1;
    std::array<std::uint8_t, k_size> big{};
    for (std::uint32_t i = 0; i < k_size; ++i)
    {
        big[i] = static_cast<std::uint8_t>(i & 0xffu);
    }

    const std::uint32_t free_before = m_vol.get_volume_header().free_blocks;
    ASSERT_EQ(m_vol.setxattr("/big.txt", "user.big", big.data(), k_size), elysium::fs::k_fs_ok);
    EXPECT_LT(m_vol.get_volume_header().free_blocks, free_before);

    const std::int32_t need = m_vol.getxattr("/big.txt", "user.big", nullptr, 0);
    ASSERT_EQ(need, static_cast<std::int32_t>(k_size));

    std::array<std::uint8_t, k_size> got{};
    ASSERT_EQ(m_vol.getxattr("/big.txt", "user.big", got.data(), k_size),
              static_cast<std::int32_t>(k_size));
    EXPECT_EQ(std::memcmp(got.data(), big.data(), k_size), 0);

    ASSERT_EQ(m_vol.unmount(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    std::array<std::uint8_t, k_size> again{};
    ASSERT_EQ(m_vol.getxattr("/big.txt", "user.big", again.data(), k_size),
              static_cast<std::int32_t>(k_size));
    EXPECT_EQ(std::memcmp(again.data(), big.data(), k_size), 0);

    const std::uint32_t free_mid = m_vol.get_volume_header().free_blocks;
    ASSERT_EQ(m_vol.removexattr("/big.txt", "user.big"), elysium::fs::k_fs_ok);
    EXPECT_GT(m_vol.get_volume_header().free_blocks, free_mid);
    EXPECT_EQ(m_vol.getxattr("/big.txt", "user.big", nullptr, 0), elysium::fs::k_fs_err_not_found);
}

TEST_F(attributes_test, fork_data_replace_with_inline_frees_blocks)
{
    ASSERT_EQ(m_vol.open("/swap.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write |
                                          elysium::fs::k_fs_read),
              0);
    ASSERT_EQ(m_vol.close(0), elysium::fs::k_fs_ok);

    std::array<std::uint8_t, elysium::fs::hfsplus::k_attr_inline_max_size + 16> big{};
    big.fill(0x5A);
    ASSERT_EQ(
        m_vol.setxattr("/swap.txt", "user.v", big.data(), static_cast<std::uint32_t>(big.size())),
        elysium::fs::k_fs_ok);
    const std::uint32_t free_after_fork = m_vol.get_volume_header().free_blocks;

    const std::uint8_t small[] = {'o', 'k'};
    ASSERT_EQ(m_vol.setxattr("/swap.txt", "user.v", small, 2), elysium::fs::k_fs_ok);
    EXPECT_GT(m_vol.get_volume_header().free_blocks, free_after_fork);

    std::uint8_t got[4]{};
    ASSERT_EQ(m_vol.getxattr("/swap.txt", "user.v", got, 4), 2);
    EXPECT_EQ(got[0], 'o');
    EXPECT_EQ(got[1], 'k');
}

TEST_F(attributes_test, rejects_oversized_fork_data_value)
{
    ASSERT_EQ(m_vol.open("/huge.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write |
                                          elysium::fs::k_fs_read),
              0);
    ASSERT_EQ(m_vol.close(0), elysium::fs::k_fs_ok);

    // Size query path: allocate on stack only the max+1 would be huge; use set with
    // a reported size via a small buffer is invalid — call allocate path by size
    // through setxattr which checks k_attr_fork_data_max_size before reading all bytes.
    // Use a heap-free pattern: pass nullptr with size > max is rejected as Invalid;
    // pass a 1-byte buffer with oversized length is also Invalid. Cap check uses
    // buf_size alone when buf non-null — fill max+1 would need 64KiB+1 stack.
    std::vector<std::uint8_t> huge(elysium::fs::hfsplus::k_attr_fork_data_max_size + 1u, 0xCD);
    EXPECT_EQ(m_vol.setxattr("/huge.txt", "user.huge", huge.data(),
                             static_cast<std::uint32_t>(huge.size())),
              elysium::fs::k_fs_err_no_space);
}

TEST_F(attributes_test, setxattr_stamps_has_attributes_flag)
{
    ASSERT_EQ(m_vol.open("/flag.txt", elysium::fs::k_fs_create | elysium::fs::k_fs_write |
                                          elysium::fs::k_fs_read),
              0);
    ASSERT_EQ(m_vol.close(0), elysium::fs::k_fs_ok);
    const std::uint8_t v[] = {'x'};
    ASSERT_EQ(m_vol.setxattr("/flag.txt", "user.x", v, 1), elysium::fs::k_fs_ok);

    elysium::fs::hfsplus::catalog_lookup_result lr{};
    ASSERT_EQ(m_vol.get_catalog().lookup(elysium::fs::hfsplus::k_cn_root_folder, "flag.txt", lr),
              elysium::fs::k_fs_ok);
    elysium::fs::hfsplus::catalog_file_record fr{};
    ASSERT_EQ(elysium::fs::hfsplus::catalog::decode_file_record(lr.record_buf, lr.record_len, fr),
              elysium::fs::k_fs_ok);
    EXPECT_NE(fr.flags & elysium::fs::hfsplus::k_catalog_has_attributes_mask, 0u);
}
