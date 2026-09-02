#include "fs/FileSystem.h"

#include <gtest/gtest.h>

TEST(FileSystemRegistry, ParseFatLittleFsAndHfsPlus)
{
    fs::FileSystemType type = fs::FileSystemType::Fat;
    EXPECT_EQ(fs::parseFileSystemType("fat", &type), fs::kFsOk);
    EXPECT_EQ(type, fs::FileSystemType::Fat);

    EXPECT_EQ(fs::parseFileSystemType("littlefs", &type), fs::kFsOk);
    EXPECT_EQ(type, fs::FileSystemType::LittleFs);

    EXPECT_EQ(fs::parseFileSystemType("hfsplus", &type), fs::kFsOk);
    EXPECT_EQ(type, fs::FileSystemType::HfsPlus);
}

TEST(FileSystemRegistry, ParseRejectsUnknownAndNull)
{
    fs::FileSystemType type = fs::FileSystemType::Fat;
    EXPECT_EQ(fs::parseFileSystemType("ext4", &type), fs::kFsErrInvalid);
    EXPECT_EQ(fs::parseFileSystemType(nullptr, &type), fs::kFsErrInvalid);
    EXPECT_EQ(fs::parseFileSystemType("fat", nullptr), fs::kFsErrInvalid);
}

TEST(FileSystemRegistry, BothBackendsRegisteredOnHost)
{
    ASSERT_NE(fs::backend(fs::FileSystemType::Fat), nullptr);
    ASSERT_NE(fs::backend(fs::FileSystemType::LittleFs), nullptr);
    EXPECT_NE(fs::backend(fs::FileSystemType::Fat), fs::backend(fs::FileSystemType::LittleFs));
}

TEST(FileSystemRegistry, LookupRejectsOutOfRange)
{
    EXPECT_EQ(fs::backend(static_cast<fs::FileSystemType>(99)), nullptr);
}

TEST(FileSystemRegistry, RequireAbsolutePath)
{
    EXPECT_EQ(fs::requireAbsolutePath("/note.txt"), fs::kFsOk);
    EXPECT_EQ(fs::requireAbsolutePath("/"), fs::kFsOk);
    EXPECT_EQ(fs::requireAbsolutePath(nullptr), fs::kFsErrInvalid);
    EXPECT_EQ(fs::requireAbsolutePath(""), fs::kFsErrInvalid);
    EXPECT_EQ(fs::requireAbsolutePath("rel.txt"), fs::kFsErrInvalid);
}
