// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/types.hpp"
#include "fs_cli_parse.hpp"
#include "gtest/gtest.h"

#include <cstring>

TEST(fs_cli_parse_test, tokenize_empty)
{
    char line[] = "";
    fscli::argv args{};
    ASSERT_TRUE(fscli::tokenize(line, &args));
    EXPECT_EQ(args.argc, 0u);
}

TEST(fs_cli_parse_test, tokenize_whitespace_only)
{
    char line[] = "   \t  ";
    fscli::argv args{};
    ASSERT_TRUE(fscli::tokenize(line, &args));
    EXPECT_EQ(args.argc, 0u);
}

TEST(fs_cli_parse_test, tokenize_simple)
{
    char line[] = "write /a hello";
    fscli::argv args{};
    ASSERT_TRUE(fscli::tokenize(line, &args));
    ASSERT_EQ(args.argc, 3u);
    EXPECT_STREQ(args.argv[0], "write");
    EXPECT_STREQ(args.argv[1], "/a");
    EXPECT_STREQ(args.argv[2], "hello");
}

TEST(fs_cli_parse_test, tokenize_collapses_whitespace)
{
    char line[] = "  mount   \t  ";
    fscli::argv args{};
    ASSERT_TRUE(fscli::tokenize(line, &args));
    ASSERT_EQ(args.argc, 1u);
    EXPECT_STREQ(args.argv[0], "mount");
}

TEST(fs_cli_parse_test, format_confirm_gating)
{
    char ok[] = "format confirm";
    fscli::argv args{};
    ASSERT_TRUE(fscli::tokenize(ok, &args));
    EXPECT_TRUE(fscli::is_format_confirm(args));
    EXPECT_FALSE(fscli::is_format_confirm_hfs_x(args));

    char hfsx[] = "format confirm hfsx";
    ASSERT_TRUE(fscli::tokenize(hfsx, &args));
    EXPECT_TRUE(fscli::is_format_confirm(args));
    EXPECT_TRUE(fscli::is_format_confirm_hfs_x(args));

    char bare[] = "format";
    ASSERT_TRUE(fscli::tokenize(bare, &args));
    EXPECT_FALSE(fscli::is_format_confirm(args));

    char wrong[] = "format yes";
    ASSERT_TRUE(fscli::tokenize(wrong, &args));
    EXPECT_FALSE(fscli::is_format_confirm(args));
}

TEST(fs_cli_parse_test, parse_u32)
{
    std::uint32_t v = 0;
    EXPECT_TRUE(fscli::parse_u32("0", &v));
    EXPECT_EQ(v, 0u);
    EXPECT_TRUE(fscli::parse_u32("42", &v));
    EXPECT_EQ(v, 42u);
    EXPECT_FALSE(fscli::parse_u32("", &v));
    EXPECT_FALSE(fscli::parse_u32("12a", &v));
}

TEST(fs_cli_parse_test, parse_open_flags)
{
    std::uint32_t flags = 0;
    ASSERT_TRUE(fscli::parse_open_flags("rwct", &flags));
    EXPECT_EQ(flags, fs::k_fs_read | fs::k_fs_write | fs::k_fs_create | fs::k_fs_trunc);
    ASSERT_TRUE(fscli::parse_open_flags("rR", &flags));
    EXPECT_EQ(flags, fs::k_fs_read | fs::k_fs_rsrc_fork);
    EXPECT_FALSE(fscli::parse_open_flags("", &flags));
    EXPECT_FALSE(fscli::parse_open_flags("rx", &flags));
}
