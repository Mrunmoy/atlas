// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/file_system.hpp"

#include <gtest/gtest.h>

// ── cases ────────────────────────────────────────────────────
TEST(file_system_registry, parse_fat_little_fs_and_hfs_plus)
{
    elysium::fs::file_system_type type = elysium::fs::file_system_type::fat;
    EXPECT_EQ(elysium::fs::parse_file_system_type("fat", &type), elysium::fs::k_fs_ok);
    EXPECT_EQ(type, elysium::fs::file_system_type::fat);

    EXPECT_EQ(elysium::fs::parse_file_system_type("littlefs", &type), elysium::fs::k_fs_ok);
    EXPECT_EQ(type, elysium::fs::file_system_type::little_fs);

    EXPECT_EQ(elysium::fs::parse_file_system_type("hfsplus", &type), elysium::fs::k_fs_ok);
    EXPECT_EQ(type, elysium::fs::file_system_type::hfs_plus);
}

TEST(file_system_registry, parse_rejects_unknown_and_null)
{
    elysium::fs::file_system_type type = elysium::fs::file_system_type::fat;
    EXPECT_EQ(elysium::fs::parse_file_system_type("ext4", &type), elysium::fs::k_fs_err_invalid);
    EXPECT_EQ(elysium::fs::parse_file_system_type(nullptr, &type), elysium::fs::k_fs_err_invalid);
    EXPECT_EQ(elysium::fs::parse_file_system_type("fat", nullptr), elysium::fs::k_fs_err_invalid);
}

TEST(file_system_registry, both_backends_registered_on_host)
{
    ASSERT_NE(elysium::fs::backend(elysium::fs::file_system_type::fat), nullptr);
    ASSERT_NE(elysium::fs::backend(elysium::fs::file_system_type::little_fs), nullptr);
    EXPECT_NE(elysium::fs::backend(elysium::fs::file_system_type::fat),
              elysium::fs::backend(elysium::fs::file_system_type::little_fs));
}

TEST(file_system_registry, lookup_rejects_out_of_range)
{
    EXPECT_EQ(elysium::fs::backend(static_cast<elysium::fs::file_system_type>(99)), nullptr);
}

TEST(file_system_registry, require_absolute_path)
{
    EXPECT_EQ(elysium::fs::require_absolute_path("/note.txt"), elysium::fs::k_fs_ok);
    EXPECT_EQ(elysium::fs::require_absolute_path("/"), elysium::fs::k_fs_ok);
    EXPECT_EQ(elysium::fs::require_absolute_path(nullptr), elysium::fs::k_fs_err_invalid);
    EXPECT_EQ(elysium::fs::require_absolute_path(""), elysium::fs::k_fs_err_invalid);
    EXPECT_EQ(elysium::fs::require_absolute_path("rel.txt"), elysium::fs::k_fs_err_invalid);
}
