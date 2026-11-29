// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/hfsplus/hfs_plus_volume.hpp"
#include "fs/hfsplus/on_disk.hpp"
#include "mock_block_device.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <cstring>

// ── file-local ───────────────────────────────────────────────
namespace
{
// ── fixture ──────────────────────────────────────────────────
class tn1150_conformance_test : public ::testing::Test
{
protected:
    void SetUp() override
    {
        elysium::test::init_mock_disk(4096);
        ASSERT_EQ(m_vol.bind(&elysium::test::g_mock_block_dev), elysium::fs::k_fs_ok);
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
TEST_F(tn1150_conformance_test, journaled_format_checklist)
{
    ASSERT_EQ(m_vol.format(false, true), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    EXPECT_NE(m_vol.get_volume_header().attributes & elysium::fs::hfsplus::k_attr_journaled, 0u);

    ASSERT_EQ(m_vol.mkdir("/gate"), elysium::fs::k_fs_ok);

    // Resource fork
    {
        const std::int32_t h =
            m_vol.open("/gate/f.bin",
                       elysium::fs::k_fs_create | elysium::fs::k_fs_write | elysium::fs::k_fs_read);
        ASSERT_GE(h, 0);
        ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
        const std::int32_t rh =
            m_vol.open("/gate/f.bin", elysium::fs::k_fs_write | elysium::fs::k_fs_read |
                                          elysium::fs::k_fs_rsrc_fork);
        ASSERT_GE(rh, 0);
        const char rsrc[] = "R";
        ASSERT_EQ(m_vol.write(rh, reinterpret_cast<const std::uint8_t*>(rsrc), 1), 1);
        ASSERT_EQ(m_vol.close(rh), elysium::fs::k_fs_ok);
    }

    // xattr
    {
        const char v[] = "v";
        ASSERT_EQ(
            m_vol.setxattr("/gate/f.bin", "user.k", reinterpret_cast<const std::uint8_t*>(v), 1),
            elysium::fs::k_fs_ok);
        EXPECT_EQ(m_vol.getxattr("/gate/f.bin", "user.k", nullptr, 0), 1);
    }

    // symlink + hard link + chmod
    {
        const std::int32_t h =
            m_vol.open("/gate/t.txt",
                       elysium::fs::k_fs_create | elysium::fs::k_fs_write | elysium::fs::k_fs_read);
        ASSERT_GE(h, 0);
        const char payload[] = "t";
        ASSERT_EQ(m_vol.write(h, reinterpret_cast<const std::uint8_t*>(payload), 1), 1);
        ASSERT_EQ(m_vol.close(h), elysium::fs::k_fs_ok);
        ASSERT_EQ(m_vol.symlink("/gate/t.txt", "/gate/s"), elysium::fs::k_fs_ok);
        ASSERT_EQ(m_vol.link("/gate/t.txt", "/gate/h"), elysium::fs::k_fs_ok);
        ASSERT_EQ(m_vol.chmod("/gate/t.txt", 0600), elysium::fs::k_fs_ok);
    }

    // Unicode NFD cafe (composed U+00E9 → decomposes for compare)
    {
        ASSERT_EQ(m_vol.mkdir("/gate/caf\xc3\xa9"), elysium::fs::k_fs_ok);
        elysium::fs::file_stat st{};
        // Look up with NFD form: c a f e + combining acute
        EXPECT_EQ(m_vol.stat("/gate/caf\x65\xcc\x81", st), elysium::fs::k_fs_ok);
        EXPECT_NE(st.attributes & elysium::fs::k_attr_directory, 0);
    }

    // Hiragana GA: NFC U+304C vs NFD KA+voiced mark
    {
        ASSERT_EQ(m_vol.mkdir("/gate/\xe3\x81\x8c"), elysium::fs::k_fs_ok);
        elysium::fs::file_stat st{};
        EXPECT_EQ(m_vol.stat("/gate/\xe3\x81\x8b\xe3\x82\x99", st), elysium::fs::k_fs_ok);
        EXPECT_NE(st.attributes & elysium::fs::k_attr_directory, 0);
    }

    std::uint32_t errors = 0;
    EXPECT_EQ(m_vol.check(errors), elysium::fs::k_fs_ok);
    EXPECT_EQ(errors, 0u);
}

TEST_F(tn1150_conformance_test, hfsx_format_case_sensitive)
{
    ASSERT_EQ(m_vol.format(true, true), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);
    EXPECT_EQ(m_vol.get_volume_header().signature, elysium::fs::hfsplus::k_sig_hfs_x);
    ASSERT_EQ(m_vol.mkdir("/A"), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mkdir("/a"), elysium::fs::k_fs_ok);
}

TEST_F(tn1150_conformance_test, btree_extend_smoke)
{
    ASSERT_EQ(m_vol.format(), elysium::fs::k_fs_ok);
    ASSERT_EQ(m_vol.mount(), elysium::fs::k_fs_ok);

    // Enough creates to exercise catalog growth on a small formatted tree.
    char path[32]{};
    for (int i = 0; i < 64; ++i)
    {
        std::snprintf(path, sizeof(path), "/n%02d", i);
        ASSERT_EQ(m_vol.mkdir(path), elysium::fs::k_fs_ok) << path;
    }
    std::uint32_t errors = 0;
    EXPECT_EQ(m_vol.check(errors), elysium::fs::k_fs_ok);
}
