// Toolchain defect detector (tests/toolchain/defects/CMakeLists.txt): MinGW's libstdc++ reads
// std::filesystem::last_write_time through _wstat64, in whole seconds, so a file written twice within a second with the
// same size looks unchanged (the asset watcher missed the second of two quick edits). The program writes a file three
// times 20 ms apart and exits 0 while every time it reads is a whole second (the defect), 1 once times have a finer
// resolution. Workaround: gfx::file_stamp (source/core/file_stamp.cppm) in the hot reloads' watchers.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>

int
main()
{
    const std::filesystem::path file = std::filesystem::current_path() / "gfx_last_write_time_probe.txt";
    int whole_seconds = 0;
    for (int write = 0; write < 3; ++write)
    {
        {
            std::ofstream out{file, std::ios::binary | std::ios::trunc};
            out << write;
        }
        const auto since_epoch = std::filesystem::last_write_time(file).time_since_epoch();
        const long long nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(since_epoch).count();
        whole_seconds += nanoseconds % 1000000000LL == 0 ? 1 : 0;
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }
    std::error_code error;
    std::filesystem::remove(file, error);
    std::printf("%d of 3 write times were whole seconds\n", whole_seconds);
    return whole_seconds == 3 ? 0 : 1;
}
