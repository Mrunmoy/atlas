// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>

#include "fs/types.hpp"
#include "fs_cli_parse.hpp"
#include "gtest/gtest.h"

#include <cstring>

// ── cases ────────────────────────────────────────────────────
TEST(fs_cli_parse_test, tokenize_empty)
{
    char line[] = "";
    elysium::fscli::argv args{};
    ASSERT_TRUE(elysium::fscli::tokenize(line, &args));
    EXPECT_EQ(args.argc, 0u);
}

TEST(fs_cli_parse_test, tokenize_whitespace_only)
{
    char line[] = "   \t  ";
    elysium::fscli::argv args{};
    ASSERT_TRUE(elysium::fscli::tokenize(line, &args));
    EXPECT_EQ(args.argc, 0u);
}

TEST(fs_cli_parse_test, tokenize_simple)
{
    char line[] = "write /a hello";
    elysium::fscli::argv args{};
    ASSERT_TRUE(elysium::fscli::tokenize(line, &args));
    ASSERT_EQ(args.argc, 3u);
    EXPECT_STREQ(args.argv[0], "write");
    EXPECT_STREQ(args.argv[1], "/a");
    EXPECT_STREQ(args.argv[2], "hello");
}

TEST(fs_cli_parse_test, tokenize_collapses_whitespace)
{
    char line[] = "  mount   \t  ";
    elysium::fscli::argv args{};
    ASSERT_TRUE(elysium::fscli::tokenize(line, &args));
    ASSERT_EQ(args.argc, 1u);
    EXPECT_STREQ(args.argv[0], "mount");
}

TEST(fs_cli_parse_test, format_confirm_gating)
{
    char ok[] = "format confirm";
    elysium::fscli::argv args{};
    ASSERT_TRUE(elysium::fscli::tokenize(ok, &args));
    EXPECT_TRUE(elysium::fscli::is_format_confirm(args));
    EXPECT_FALSE(elysium::fscli::is_format_confirm_hfs_x(args));

    char hfsx[] = "format confirm hfsx";
    ASSERT_TRUE(elysium::fscli::tokenize(hfsx, &args));
    EXPECT_TRUE(elysium::fscli::is_format_confirm(args));
    EXPECT_TRUE(elysium::fscli::is_format_confirm_hfs_x(args));

    char bare[] = "format";
    ASSERT_TRUE(elysium::fscli::tokenize(bare, &args));
    EXPECT_FALSE(elysium::fscli::is_format_confirm(args));

    char wrong[] = "format yes";
    ASSERT_TRUE(elysium::fscli::tokenize(wrong, &args));
    EXPECT_FALSE(elysium::fscli::is_format_confirm(args));
}

TEST(fs_cli_parse_test, parse_u32)
{
    std::uint32_t v = 0;
    EXPECT_TRUE(elysium::fscli::parse_u32("0", &v));
    EXPECT_EQ(v, 0u);
    EXPECT_TRUE(elysium::fscli::parse_u32("42", &v));
    EXPECT_EQ(v, 42u);
    EXPECT_FALSE(elysium::fscli::parse_u32("", &v));
    EXPECT_FALSE(elysium::fscli::parse_u32("12a", &v));
}

TEST(fs_cli_parse_test, parse_open_flags)
{
    std::uint32_t flags = 0;
    ASSERT_TRUE(elysium::fscli::parse_open_flags("rwct", &flags));
    EXPECT_EQ(flags, elysium::fs::k_fs_read | elysium::fs::k_fs_write | elysium::fs::k_fs_create |
                         elysium::fs::k_fs_trunc);
    ASSERT_TRUE(elysium::fscli::parse_open_flags("rR", &flags));
    EXPECT_EQ(flags, elysium::fs::k_fs_read | elysium::fs::k_fs_rsrc_fork);
    EXPECT_FALSE(elysium::fscli::parse_open_flags("", &flags));
    EXPECT_FALSE(elysium::fscli::parse_open_flags("rx", &flags));
}
