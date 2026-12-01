// The asset storage layer's IO throughput against the device (docs/asset-manager-design.md §12: 128 KiB reads at queue
// depth 8 or more should reach 90 % of the device's sequential read). Writes a file of pseudo-random bytes, then reads it
// unbuffered (around the operating system's cache): first the device's best sequential read (the fastest of 128 KiB to
// 1 MiB reads at 16 to 64 in flight, completion port), then 128 KiB reads at several queue depths on the completion-port
// and thread-pool backends, and random 128 KiB reads, each as a share of the device's best. Usage:
//   gfx_asset_io_benchmark [--directory <dir>] [--size <MiB>] [--block <KiB>] [--depths 8,16,32] [--threads 8] [--keep]
import std;
import gfx.assets;

namespace
{

using namespace gfx;
using namespace gfx::assets;

struct Options
{
    std::filesystem::path directory = std::filesystem::current_path();
    std::uint64_t size_mebibytes = 1024;
    std::uint64_t block_kibibytes = 128;
    std::vector<std::uint32_t> depths{8, 16, 32};
    std::uint32_t threads = 8;
    bool keep = false;
};

auto
parse(int count,
      char** arguments) -> Options
{
    Options options;
    for (int index = 1; index < count; ++index)
    {
        const std::string_view argument = arguments[index];
        const auto next = [&]() -> std::string_view { return index + 1 < count ? std::string_view{arguments[++index]} : std::string_view{}; };
        const auto number = [](std::string_view text) { std::uint64_t value = 0; std::from_chars(text.data(), text.data() + text.size(), value); return value; };
        if (argument == "--directory")
        {
            options.directory = std::filesystem::path{next()};
        }
        else if (argument == "--size")
        {
            options.size_mebibytes = number(next());
        }
        else if (argument == "--block")
        {
            options.block_kibibytes = number(next());
        }
        else if (argument == "--threads")
        {
            options.threads = static_cast<std::uint32_t>(number(next()));
        }
        else if (argument == "--depths")
        {
            options.depths.clear();
            for (const auto part : std::views::split(next(), ','))
            {
                options.depths.push_back(static_cast<std::uint32_t>(number(std::string_view{part.begin(), part.end()})));
            }
        }
        else if (argument == "--keep")
        {
            options.keep = true;
        }
    }
    return options;
}

/// Reads [0, @p size) of @p path with @p backend in reads of @p block bytes, @p depth in flight, in order or shuffled:
/// MB/s (10^6 bytes a second), or a negative value on failure.
auto
measure(IoBackend& backend,
        const std::string& path,
        std::uint64_t size,
        std::uint64_t block,
        std::uint32_t depth,
        bool shuffled) -> double
{
    const std::expected<IoFile, AssetError> file = backend.open(path, IoOpenFlag::UNBUFFERED);
    if (!file)
    {
        std::println("cannot open {}", path);
        return -1.0;
    }
    std::vector<std::uint64_t> offsets;
    for (std::uint64_t offset = 0; offset + block <= size; offset += block)
    {
        offsets.push_back(offset);
    }
    if (shuffled)
    {
        std::ranges::shuffle(offsets, std::mt19937_64{9});
    }
    std::vector<AlignedBuffer> buffers;
    std::vector<std::uint32_t> free_buffers;
    for (std::uint32_t index = 0; index < depth; ++index)
    {
        buffers.emplace_back(static_cast<std::size_t>(block), 4096);
        free_buffers.push_back(index);
    }
    std::size_t next = 0;
    std::uint64_t read = 0;
    std::uint64_t failed = 0;
    std::array<IoCompletion, 64> completions{};
    const auto start = std::chrono::steady_clock::now();
    while (read + failed < offsets.size())
    {
        // As many reads as free buffers, then the completions.
        while (next < offsets.size() && !free_buffers.empty())
        {
            const std::uint32_t buffer = free_buffers.back();
            const std::array request{IoRequest{.file = *file, .offset = offsets[next], .destination = buffers[buffer].bytes(), .tag = buffer}};
            if (backend.submit(request) == 0)
            {
                break;
            }
            free_buffers.pop_back();
            ++next;
        }
        const std::size_t taken = backend.wait(completions, std::chrono::milliseconds{1000});
        for (std::size_t index = 0; index < taken; ++index)
        {
            (completions[index].result == AssetErrorCode::NONE ? read : failed) += 1;
            free_buffers.push_back(static_cast<std::uint32_t>(completions[index].tag));
        }
    }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    backend.close(*file);
    if (failed > 0)
    {
        std::println("{} reads failed", failed);
        return -1.0;
    }
    return static_cast<double>(read * block) / seconds / 1.0e6;
}

} // namespace

auto
main(int count,
     char** arguments) -> int
{
    const Options options = parse(count, arguments);
    const std::uint64_t size = options.size_mebibytes * 1024 * 1024;
    const std::uint64_t block = options.block_kibibytes * 1024;
    const std::filesystem::path file = options.directory / "gfx_asset_io_benchmark.bin";
    const std::u8string file_text = file.generic_u8string();
    const std::string path{file_text.begin(), file_text.end()};

    // The file: pseudo-random bytes (nothing compresses or deduplicates on the way), written in 64 MiB pieces.
    {
        std::ofstream output{file, std::ios::binary | std::ios::trunc};
        std::vector<std::uint64_t> piece(8 * 1024 * 1024);
        std::mt19937_64 random{1};
        for (std::uint64_t written = 0; written < size; written += piece.size() * sizeof(std::uint64_t))
        {
            for (std::uint64_t& word : piece)
            {
                word = random();
            }
            output.write(reinterpret_cast<const char*>(piece.data()),
                         static_cast<std::streamsize>(std::min<std::uint64_t>(size - written, piece.size() * sizeof(std::uint64_t))));
        }
        if (!output)
        {
            std::println("cannot write {}", path);
            return 1;
        }
    }
    std::println("{} MiB file, unbuffered reads (around the operating system's cache)", options.size_mebibytes);

    // The device's best, then the backends at the asked block size.
    double baseline = 0.0;
    int status = 0;
    try
    {
        // The device's sequential read: the best of 128 KiB to 1 MiB reads at 16 to 64 in flight.
        std::string best{};
        for (const std::uint64_t device_block : {128ULL * 1024ULL, 256ULL * 1024ULL, 512ULL * 1024ULL, 1024ULL * 1024ULL})
        {
            for (const std::uint32_t device_depth : {16U, 32U, 64U})
            {
                CompletionPortIoBackend port{device_depth};
                const double speed = measure(port, path, size, device_block, device_depth, false);
                if (speed > baseline)
                {
                    baseline = speed;
                    best = std::format("{} KiB reads, {} in flight", device_block / 1024, device_depth);
                }
            }
        }
        std::println("{:<44} {:>9.0f} MB/s ({})", "device: the best sequential read", baseline, best);
        for (const std::uint32_t depth : options.depths)
        {
            CompletionPortIoBackend backend{depth};
            const double speed = measure(backend, path, size, block, depth, false);
            std::println("{:<44} {:>9.0f} MB/s {:>6.1f} %", std::format("completion port: {} KiB, {} in flight", options.block_kibibytes, depth), speed,
                         100.0 * speed / baseline);
            status |= speed < 0 ? 1 : 0;
        }
        CompletionPortIoBackend random_backend{32};
        const double random_speed = measure(random_backend, path, size, block, 32, true);
        std::println("{:<44} {:>9.0f} MB/s {:>6.1f} %", std::format("completion port: {} KiB random, 32 in flight", options.block_kibibytes), random_speed,
                     100.0 * random_speed / baseline);
    }
    catch (const BackendCapabilityError&)
    {
        std::println("no completion port on this platform");
    }
    for (const std::uint32_t depth : options.depths)
    {
        ThreadPoolIoBackend backend{std::max(options.threads, depth), depth};
        const double speed = measure(backend, path, size, block, depth, false);
        std::println("{:<44} {:>9.0f} MB/s {:>6.1f} %", std::format("thread pool: {} KiB, {} in flight", options.block_kibibytes, depth), speed,
                     baseline > 0 ? 100.0 * speed / baseline : 0.0);
        status |= speed < 0 ? 1 : 0;
    }
    if (!options.keep)
    {
        std::error_code error;
        std::filesystem::remove(file, error);
    }
    return status;
}
