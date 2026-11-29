// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/hfsplus/hfs_plus_volume.hpp"
#include "fs/hfsplus/on_disk.hpp"
#include "mock_block_device.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstring>

// ── file-local ───────────────────────────────────────────────
namespace
{
// ── fixture ──────────────────────────────────────────────────
class links_perms_test : public ::testing::Test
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

    void create_file_with_payload(const char* path, const char* payload)
    {
        const std::int32_t h = m_vol.open(path, elysium::fs::k_fs_create | elysium::fs::k_fs_write |
                                                    elysium::fs::k_fs_read);
        ASSERT_GE(h, 0);
        ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t*>(payload),
                              static_cast<std::uint32_t>(std::strlen(payload))),
                  static_cast<std::int32_t>(std::strlen(payload)));
        ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
    }

    elysium::fs::hfsplus::hfs_plus_volume m_vol;
};
} // namespace

// ── cases ────────────────────────────────────────────────────
TEST_F(links_perms_test, create_file_stamps_default_bsd_mode)
{
    create_file_with_payload("/a.txt", "x");
    elysium::fs::file_stat st{};
    ASSERT_EQ(m_vol.stat("/a.txt", st), elysium::fs::k_fs_ok);
    EXPECT_EQ(st.mode, static_cast<std::uint16_t>(elysium::fs::k_s_if_reg | 0644));
    EXPECT_EQ(st.uid, 0u);
    EXPECT_EQ(st.gid, 0u);

    ASSERT_EQ(m_vol.mkdir("/d"), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.stat("/d", st), elysium::fs::k_fs_ok);
    EXPECT_EQ(st.mode, static_cast<std::uint16_t>(elysium::fs::k_s_if_dir | 0755));
}

TEST_F(links_perms_test, chmod_chown_round_trip)
{
    create_file_with_payload("/mode.txt", "m");
    ASSERT_EQ(m_vol.chmod("/mode.txt", 0600), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.chown("/mode.txt", 7, 9), elysium::fs::k_fs_ok);

    elysium::fs::file_stat st{};
    ASSERT_EQ(m_vol.stat("/mode.txt", st), elysium::fs::k_fs_ok);
    EXPECT_EQ(st.mode, static_cast<std::uint16_t>(elysium::fs::k_s_if_reg | 0600));
    EXPECT_EQ(st.uid, 7u);
    EXPECT_EQ(st.gid, 9u);
}

TEST_F(links_perms_test, symlink_create_readlink_and_open_follow)
{
    create_file_with_payload("/target.txt", "hello-link");
    ASSERT_EQ(m_vol.symlink("/target.txt", "/alias"), elysium::fs::k_fs_ok);

    char buf[64]{};
    const std::int32_t n = m_vol.readlink("/alias", buf, sizeof(buf));
    ASSERT_EQ(n, static_cast<std::int32_t>(std::strlen("/target.txt")));
    EXPECT_STREQ(buf, "/target.txt");

    elysium::fs::file_stat st{};
    ASSERT_EQ(m_vol.stat("/alias", st), elysium::fs::k_fs_ok);
    EXPECT_EQ(st.mode & elysium::fs::k_s_ifmt, elysium::fs::k_s_if_lnk);

    const std::int32_t h = m_vol.open("/alias", elysium::fs::k_fs_read);
    ASSERT_GE(h, 0);
    char data[32]{};
    ASSERT_EQ(m_vol.read(h, reinterpret_cast<std::uint8_t*>(data), sizeof(data)), 10);
    EXPECT_STREQ(data, "hello-link");
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
}

TEST_F(links_perms_test, symlink_relative_target_followed_on_open)
{
    create_file_with_payload("/t.txt", "z");
    ASSERT_EQ(m_vol.symlink("t.txt", "/rel"), elysium::fs::k_fs_ok);
    const std::int32_t h = m_vol.open("/rel", elysium::fs::k_fs_read);
    ASSERT_GE(h, 0);
    char data[8]{};
    ASSERT_EQ(m_vol.read(h, reinterpret_cast<std::uint8_t*>(data), sizeof(data)), 1);
    EXPECT_STREQ(data, "z");
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
}

TEST_F(links_perms_test, symlink_relative_dot_dot_rejected)
{
    create_file_with_payload("/t.txt", "z");
    ASSERT_EQ(m_vol.symlink("../t.txt", "/rel"), elysium::fs::k_fs_ok);
    EXPECT_EQ(m_vol.open("/rel", elysium::fs::k_fs_read), elysium::fs::k_fs_err_invalid);
}

TEST_F(links_perms_test, hard_link_share_data_and_survive_partial_remove)
{
    create_file_with_payload("/orig.txt", "shared");
    ASSERT_EQ(m_vol.link("/orig.txt", "/other.txt"), elysium::fs::k_fs_ok);

    const std::int32_t h1 =
        m_vol.open("/other.txt", elysium::fs::k_fs_write | elysium::fs::k_fs_read);
    ASSERT_GE(h1, 0);
    ASSERT_EQ(m_vol.write(h1, reinterpret_cast<const std::uint8_t*>("SHARED"), 6), 6);
    ASSERT_EQ(m_vol.close(h1), elysium::fs::k_fs_ok);

    const std::int32_t h2 = m_vol.open("/orig.txt", elysium::fs::k_fs_read);
    ASSERT_GE(h2, 0);
    char data[16]{};
    ASSERT_EQ(m_vol.read(h2, reinterpret_cast<std::uint8_t*>(data), sizeof(data)), 6);
    EXPECT_STREQ(data, "SHARED");
    ASSERT_EQ(m_vol.close(h2), elysium::fs::k_fs_ok);

    ASSERT_EQ(m_vol.remove("/orig.txt"), elysium::fs::k_fs_ok);
    elysium::fs::file_stat st{};
    EXPECT_EQ(m_vol.stat("/orig.txt", st), elysium::fs::k_fs_err_not_found);

    ASSERT_EQ(m_vol.stat("/other.txt", st), elysium::fs::k_fs_ok);
    EXPECT_EQ(st.size, 6u);

    const std::int32_t h3 = m_vol.open("/other.txt", elysium::fs::k_fs_read);
    ASSERT_GE(h3, 0);
    std::memset(data, 0, sizeof(data));
    ASSERT_EQ(m_vol.read(h3, reinterpret_cast<std::uint8_t*>(data), sizeof(data)), 6);
    EXPECT_STREQ(data, "SHARED");
    ASSERT_EQ(m_vol.close(h3), elysium::fs::k_fs_ok);

    ASSERT_EQ(m_vol.remove("/other.txt"), elysium::fs::k_fs_ok);
    EXPECT_EQ(m_vol.stat("/other.txt", st), elysium::fs::k_fs_err_not_found);
}

TEST_F(links_perms_test, hard_link_third_name_increments)
{
    create_file_with_payload("/a.txt", "abc");
    ASSERT_EQ(m_vol.link("/a.txt", "/b.txt"), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.link("/a.txt", "/c.txt"), elysium::fs::k_fs_ok);

    ASSERT_EQ(m_vol.remove("/a.txt"), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.remove("/b.txt"), elysium::fs::k_fs_ok);

    const std::int32_t h = m_vol.open("/c.txt", elysium::fs::k_fs_read);
    ASSERT_GE(h, 0);
    char buf[8]{};
    ASSERT_EQ(m_vol.read(h, reinterpret_cast<std::uint8_t*>(buf), sizeof(buf)), 3);
    EXPECT_STREQ(buf, "abc");
    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.remove("/c.txt"), elysium::fs::k_fs_ok);
}

TEST_F(links_perms_test, link_on_open_file_returns_busy)
{
    create_file_with_payload("/orig.txt", "abc");

    const std::int32_t h =
        m_vol.open("/orig.txt", elysium::fs::k_fs_write | elysium::fs::k_fs_read);
    ASSERT_GE(h, 0);

    // link() moves the source's catalog entry (or bumps an inode's link
    // count) while an open_slot still targets the old (parent, name) --
    // exactly the race remove() already guards against with is_file_open().
    EXPECT_EQ(m_vol.link("/orig.txt", "/other.txt"), elysium::fs::k_fs_err_busy);
    elysium::fs::file_stat st{};
    EXPECT_EQ(m_vol.stat("/other.txt", st), elysium::fs::k_fs_err_not_found);

    ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);

    // Once closed, the same link() succeeds normally.
    EXPECT_EQ(m_vol.link("/orig.txt", "/other.txt"), elysium::fs::k_fs_ok);
    EXPECT_EQ(m_vol.stat("/other.txt", st), elysium::fs::k_fs_ok);
}
