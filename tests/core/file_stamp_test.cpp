// gfx.core.file_stamp: a file written twice with the same size within a second has two stamps (what
// std::filesystem::last_write_time on MinGW, whole seconds, cannot tell apart); missing files and directories have none.
#include <gtest/gtest.h>

import std;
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

} // namespace
