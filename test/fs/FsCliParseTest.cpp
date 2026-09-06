#include "gtest/gtest.h"

#include "FsCliParse.h"

#include "fs/Types.h"

#include <cstring>

TEST(FsCliParseTest, TokenizeEmpty)
{
    char line[] = "";
    fscli::Argv args{};
    ASSERT_TRUE(fscli::tokenize(line, &args));
    EXPECT_EQ(args.argc, 0u);
}

TEST(FsCliParseTest, TokenizeWhitespaceOnly)
{
    char line[] = "   \t  ";
    fscli::Argv args{};
    ASSERT_TRUE(fscli::tokenize(line, &args));
    EXPECT_EQ(args.argc, 0u);
}

TEST(FsCliParseTest, TokenizeSimple)
{
    char line[] = "write /a hello";
    fscli::Argv args{};
    ASSERT_TRUE(fscli::tokenize(line, &args));
    ASSERT_EQ(args.argc, 3u);
    EXPECT_STREQ(args.argv[0], "write");
    EXPECT_STREQ(args.argv[1], "/a");
    EXPECT_STREQ(args.argv[2], "hello");
}

TEST(FsCliParseTest, TokenizeCollapsesWhitespace)
{
    char line[] = "  mount   \t  ";
    fscli::Argv args{};
    ASSERT_TRUE(fscli::tokenize(line, &args));
    ASSERT_EQ(args.argc, 1u);
    EXPECT_STREQ(args.argv[0], "mount");
}

TEST(FsCliParseTest, FormatConfirmGating)
{
    char ok[] = "format confirm";
    fscli::Argv args{};
    ASSERT_TRUE(fscli::tokenize(ok, &args));
    EXPECT_TRUE(fscli::isFormatConfirm(args));
    EXPECT_FALSE(fscli::isFormatConfirmHfsX(args));

    char hfsx[] = "format confirm hfsx";
    ASSERT_TRUE(fscli::tokenize(hfsx, &args));
    EXPECT_TRUE(fscli::isFormatConfirm(args));
    EXPECT_TRUE(fscli::isFormatConfirmHfsX(args));

    char bare[] = "format";
    ASSERT_TRUE(fscli::tokenize(bare, &args));
    EXPECT_FALSE(fscli::isFormatConfirm(args));

    char wrong[] = "format yes";
    ASSERT_TRUE(fscli::tokenize(wrong, &args));
    EXPECT_FALSE(fscli::isFormatConfirm(args));
}

TEST(FsCliParseTest, ParseU32)
{
    std::uint32_t v = 0;
    EXPECT_TRUE(fscli::parseU32("0", &v));
    EXPECT_EQ(v, 0u);
    EXPECT_TRUE(fscli::parseU32("42", &v));
    EXPECT_EQ(v, 42u);
    EXPECT_FALSE(fscli::parseU32("", &v));
    EXPECT_FALSE(fscli::parseU32("12a", &v));
}

TEST(FsCliParseTest, ParseOpenFlags)
{
    std::uint32_t flags = 0;
    ASSERT_TRUE(fscli::parseOpenFlags("rwct", &flags));
    EXPECT_EQ(flags, fs::kFsRead | fs::kFsWrite | fs::kFsCreate | fs::kFsTrunc);
    ASSERT_TRUE(fscli::parseOpenFlags("rR", &flags));
    EXPECT_EQ(flags, fs::kFsRead | fs::kFsRsrcFork);
    EXPECT_FALSE(fscli::parseOpenFlags("", &flags));
    EXPECT_FALSE(fscli::parseOpenFlags("rx", &flags));
}
