// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/file_system.hpp"

#include <gtest/gtest.h>

TEST(file_system_registry, parse_fat_little_fs_and_hfs_plus)
{
    fs::file_system_type type = fs::file_system_type::fat;
    EXPECT_EQ(fs::parse_file_system_type("fat", &type), fs::k_fs_ok);
    EXPECT_EQ(type, fs::file_system_type::fat);

    EXPECT_EQ(fs::parse_file_system_type("littlefs", &type), fs::k_fs_ok);
    EXPECT_EQ(type, fs::file_system_type::little_fs);

    EXPECT_EQ(fs::parse_file_system_type("hfsplus", &type), fs::k_fs_ok);
    EXPECT_EQ(type, fs::file_system_type::hfs_plus);
}

TEST(file_system_registry, parse_rejects_unknown_and_null)
{
    fs::file_system_type type = fs::file_system_type::fat;
    EXPECT_EQ(fs::parse_file_system_type("ext4", &type), fs::k_fs_err_invalid);
    EXPECT_EQ(fs::parse_file_system_type(nullptr, &type), fs::k_fs_err_invalid);
    EXPECT_EQ(fs::parse_file_system_type("fat", nullptr), fs::k_fs_err_invalid);
}

TEST(file_system_registry, both_backends_registered_on_host)
{
    ASSERT_NE(fs::backend(fs::file_system_type::fat), nullptr);
    ASSERT_NE(fs::backend(fs::file_system_type::little_fs), nullptr);
    EXPECT_NE(fs::backend(fs::file_system_type::fat), fs::backend(fs::file_system_type::little_fs));
}

TEST(file_system_registry, lookup_rejects_out_of_range)
{
    EXPECT_EQ(fs::backend(static_cast<fs::file_system_type>(99)), nullptr);
}

TEST(file_system_registry, require_absolute_path)
{
    EXPECT_EQ(fs::require_absolute_path("/note.txt"), fs::k_fs_ok);
    EXPECT_EQ(fs::require_absolute_path("/"), fs::k_fs_ok);
    EXPECT_EQ(fs::require_absolute_path(nullptr), fs::k_fs_err_invalid);
    EXPECT_EQ(fs::require_absolute_path(""), fs::k_fs_err_invalid);
    EXPECT_EQ(fs::require_absolute_path("rel.txt"), fs::k_fs_err_invalid);
}
