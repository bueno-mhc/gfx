// gfx.core.file_stamp: a file written twice with the same size within a second has two stamps (what
// std::filesystem::last_write_time on MinGW, whole seconds, cannot tell apart); missing files and directories have none;
// a stamp is racy for FILE_STAMP_RACY_WINDOW after its write.
#include <gtest/gtest.h>

import std;
import gfx.core.enums;
import gfx.core.file_stamp;

namespace
{

using namespace gfx;

/// Writes @p text to @p path.
void
write_text(const std::filesystem::path& path,
           std::string_view text)
{
    std::ofstream file{path, std::ios::binary | std::ios::trunc};
    file << text;
}

TEST(FileStampTest, WritesOfTheSameSizeWithinASecondHaveDifferentStamps)
{
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / std::format("gfx_file_stamp_test_{}",
        std::chrono::steady_clock::now().time_since_epoch().count());
    std::filesystem::create_directories(directory);
    const std::filesystem::path file = directory / "settings.json";

    // Three writes 50 ms apart, the same size each time: three different times (the file system's clock ticks are
    // shorter than 50 ms), one size.
    std::vector<FileStamp> stamps;
    for (const std::string_view text : {"0.6", "2.5", "0.6"})
    {
        write_text(file, text);
        const std::optional<FileStamp> stamp = file_stamp(file);
        ASSERT_TRUE(stamp.has_value());
        stamps.push_back(*stamp);
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
    EXPECT_EQ(stamps[0].size, 3U);
    EXPECT_EQ(stamps[1].size, 3U);
    EXPECT_NE(stamps[0], stamps[1]);
    EXPECT_NE(stamps[1], stamps[2]);
    EXPECT_LT(stamps[0].time, stamps[1].time);
    EXPECT_LT(stamps[1].time, stamps[2].time);

    // A file read twice without a write has one stamp.
    EXPECT_EQ(file_stamp(file), file_stamp(file));

    // No stamp for what is not a regular file.
    EXPECT_FALSE(file_stamp(directory / "missing.json").has_value());
    EXPECT_FALSE(file_stamp(directory).has_value());
    std::filesystem::remove_all(directory);
}

TEST(FileStampTest, StampsAreRacyForAWhileAfterTheirWrite)
{
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / std::format("gfx_file_stamp_racy_test_{}",
        std::chrono::steady_clock::now().time_since_epoch().count());
    std::filesystem::create_directories(directory);
    const std::filesystem::path file = directory / "settings.json";

    // Just written: racy (a later write within the file system's clock tick could keep the stamp), also from a clock read
    // a little before the write (a time in the future).
    const std::uint64_t before = file_stamp_now();
    write_text(file, "0.6");
    const std::optional<FileStamp> fresh = file_stamp(file);
    ASSERT_TRUE(fresh.has_value());
    EXPECT_TRUE(is_racy(*fresh, file_stamp_now()));
    EXPECT_TRUE(is_racy(*fresh, before));
    EXPECT_LE(before, file_stamp_now());

    // Written longer ago than the window: not racy (any write now moves the stamp).
    std::filesystem::last_write_time(file, std::filesystem::file_time_type::clock::now() - FILE_STAMP_RACY_WINDOW - std::chrono::seconds{8});
    const std::optional<FileStamp> old = file_stamp(file);
    ASSERT_TRUE(old.has_value());
    EXPECT_LT(old->time, fresh->time);
    EXPECT_FALSE(is_racy(*old, file_stamp_now()));
    std::filesystem::remove_all(directory);
}

} // namespace
