// SPDX-License-Identifier: LGPL-2.1-or-later

#include <gtest/gtest.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <zipios++/ziphead.h>
#include <zipios++/zipfile.h>

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
TEST(ZipFile, TestValidity)
{
    zipios::ZipFile zf;
    EXPECT_EQ(zf.isValid(), false);
    EXPECT_THROW(zf.entries(), zipios::InvalidStateException);
    EXPECT_THROW(
        zf.getEntry("inexistant", zipios::FileCollection::MatchPath::MATCH),
        zipios::InvalidStateException
    );
    EXPECT_THROW(
        zf.getEntry("inexistant", zipios::FileCollection::MatchPath::IGNORE),
        zipios::InvalidStateException
    );
    EXPECT_THROW(
        zf.getInputStream("inexistant", zipios::FileCollection::MatchPath::MATCH),
        zipios::InvalidStateException
    );
    EXPECT_THROW(
        zf.getInputStream("inexistant", zipios::FileCollection::MatchPath::IGNORE),
        zipios::InvalidStateException
    );
    EXPECT_THROW(zf.getName(), zipios::InvalidStateException);
    EXPECT_THROW(zf.size(), zipios::InvalidStateException);
    zf.close();
    EXPECT_EQ(zf.isValid(), false);
}

TEST(ZipFile, TestNonExisting)
{
    zipios::ZipFile zf("this/file/does/not/exist");
    EXPECT_EQ(zf.isValid(), false);
}

class ZipFileTest: public ::testing::Test
{
protected:
    void SetUp() override
    {
        std::random_device device;
        directory = std::filesystem::temp_directory_path()
            / ("zipios-test-" + std::to_string(device()) + std::to_string(device()));
        ASSERT_TRUE(std::filesystem::create_directory(directory));
        archive = directory / "empty.zip";

        std::ofstream os(archive, std::ios::out | std::ios::binary);
        os << static_cast<char>(0x50);
        os << static_cast<char>(0x4B);
        os << static_cast<char>(0x05);
        os << static_cast<char>(0x06);
        for (int i = 0; i < 18; ++i) {
            os << static_cast<char>(0x00);
        }
        os.close();
        ASSERT_FALSE(os.fail());
    }
    void TearDown() override
    {
        std::error_code error;
        std::filesystem::remove_all(directory, error);
    }

    std::filesystem::path directory;
    std::filesystem::path archive;
};

// Enters an empty directory before the archive is written and goes back in
// TearDown, which also runs after a failed check.
class ZipFileInEmptyCwdTest: public ZipFileTest
{
protected:
    void SetUp() override
    {
        previous = std::filesystem::current_path();
        std::filesystem::path empty = std::filesystem::temp_directory_path()
            / ("zipios-cwd-" + std::to_string(std::random_device {}()));
        ASSERT_TRUE(std::filesystem::create_directory(empty));
        emptyDirectory = empty;
        std::filesystem::current_path(emptyDirectory);
        ZipFileTest::SetUp();
    }
    void TearDown() override
    {
        ZipFileTest::TearDown();
        std::error_code error;
        std::filesystem::current_path(previous, error);
        std::filesystem::remove_all(emptyDirectory, error);
    }

    std::filesystem::path previous;
    std::filesystem::path emptyDirectory;
};

TEST_F(ZipFileTest, TestValid)
{
    zipios::ZipFile zf(archive.string());
    EXPECT_EQ(zf.isValid(), true);
    EXPECT_EQ(zf.entries().empty(), true);
    EXPECT_EQ(zf.getName(), archive.string());
    EXPECT_EQ(zf.size(), 0);
    zf.close();
    EXPECT_EQ(zf.isValid(), false);
}

TEST_F(ZipFileInEmptyCwdTest, TestValidLeavesTheCurrentDirectoryEmpty)
{
    ASSERT_EQ(std::filesystem::current_path(), emptyDirectory);
    zipios::ZipFile zf(archive.string());
    EXPECT_EQ(zf.isValid(), true);
    EXPECT_EQ(zf.entries().empty(), true);
    zf.close();
    EXPECT_TRUE(std::filesystem::is_empty(emptyDirectory));
}

TEST(ZipCDirEntry, newEntryHasNoUninitializedHeaderFields)
{
    // The local header is written from these values when an entry is opened.
    const zipios::ZipCDirEntry entry("name");
    EXPECT_EQ(entry.getTime(), 0);
    EXPECT_EQ(entry.getCrc(), 0U);
    EXPECT_EQ(entry.getSize(), 0U);
    EXPECT_EQ(entry.getCompressedSize(), 0U);
    EXPECT_EQ(entry.getLocalHeaderOffset(), 0U);
}
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
