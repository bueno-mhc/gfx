// gfx_asset_cooker: cooks sources (files, or directories walked for files with a `.meta` sidecar) into an asset pack
// (.gfxpack), through the derived-data cache when one is given (gfx_add_assets() in cmake/GfxAssets.cmake runs it at build
// time).
//
//   gfx_asset_cooker --output <pack.gfxpack> [--root <directory>] [--cache <directory>] [--threads <count>]
//                    [--depfile <file.d>] [--search <directory>]... [--create-meta] [--quiet] <source>...
//
// --root      paths stored in the pack are relative to it, and sources may reference files under it only (default: the
//             current directory)
// --cache     the derived-data cache's directory (default: none)
// --threads   threads encoding textures (default 1; the pack's bytes are the same whatever the count)
// --depfile   writes the files the pack depends on (Make syntax: sources, sidecars, included files)
// --search    a directory searched for references (shader includes); may repeat
// --create-meta  writes a sidecar with a new GUID beside each source that has none (once, by hand: never in a build)
//
// Exit codes: 0 cooked; 1 a source could not be cooked (its path and the reason on the standard error); 2 the command line.
import std;
import gfx.assets.import;

namespace
{

using namespace gfx;
using namespace gfx::assets;

/// The command line.
struct Options
{
    std::filesystem::path output{};
    std::filesystem::path root{};
    std::filesystem::path cache{};
    std::filesystem::path depfile{};
    std::vector<std::string> search{};
    std::vector<std::filesystem::path> sources{};
    std::uint32_t threads = 1;
    bool create_meta = false;
    bool quiet = false;
};

/// A path as UTF-8 text with '/' separators.
auto
utf8(const std::filesystem::path& path) -> std::string
{
    const std::u8string text = path.generic_u8string();
    return std::string{text.begin(), text.end()};
}

/// UTF-8 text as a path.
auto
path_of(std::string_view text) -> std::filesystem::path
{
    return std::filesystem::path{std::u8string{text.begin(), text.end()}};
}

/// Reads the command line.
auto
parse(std::span<char*> arguments) -> Options
{
    Options options;
    for (std::size_t index = 1; index < arguments.size(); ++index)
    {
        const std::string_view argument = arguments[index];
        const auto value = [&]() -> std::string_view
        {
            if (index + 1 >= arguments.size())
            {
                throw std::invalid_argument{std::format("{} needs a value", argument)};
            }
            return arguments[++index];
        };
        if (argument == "--output") options.output = path_of(value());
        else if (argument == "--root") options.root = path_of(value());
        else if (argument == "--cache") options.cache = path_of(value());
        else if (argument == "--depfile") options.depfile = path_of(value());
        else if (argument == "--search") options.search.emplace_back(value());
        else if (argument == "--create-meta") options.create_meta = true;
        else if (argument == "--quiet") options.quiet = true;
        else if (argument == "--threads")
        {
            const std::string_view text = value();
            const auto [end, problem] = std::from_chars(text.data(), text.data() + text.size(), options.threads);
            if (problem != std::errc{} || end != text.data() + text.size() || options.threads == 0 || options.threads > 256)
            {
                throw std::invalid_argument{std::format("--threads {} is not a count from 1 to 256", text)};
            }
        }
        else if (argument.starts_with("--")) throw std::invalid_argument{std::format("unknown option {}", argument)};
        else options.sources.push_back(path_of(argument));
    }
    if (options.output.empty() || options.sources.empty())
    {
        throw std::invalid_argument{"--output and at least one source are needed"};
    }
    if (options.root.empty())
    {
        options.root = std::filesystem::current_path();
    }
    return options;
}

/// The files to cook: the sources given, directories walked for files with a sidecar (sorted: the same order every run).
auto
expand(const Options& options) -> std::vector<std::filesystem::path>
{
    std::vector<std::filesystem::path> files;
    for (const std::filesystem::path& source : options.sources)
    {
        if (std::filesystem::is_directory(source))
        {
            std::vector<std::filesystem::path> found;
            for (const auto& entry : std::filesystem::recursive_directory_iterator{source})
            {
                const std::filesystem::path& path = entry.path();
                if (entry.is_regular_file() && path.extension() != ".meta" && (options.create_meta || std::filesystem::exists(path_of(meta_path(utf8(path))))))
                {
                    found.push_back(path);
                }
            }
            std::ranges::sort(found, {}, [](const std::filesystem::path& path) { return utf8(path); });
            files.insert(files.end(), found.begin(), found.end());
        }
        else
        {
            files.push_back(source);
        }
    }
    return files;
}

/// @p path for a depfile (spaces and '#' escaped).
auto
depfile_path(const std::string& path) -> std::string
{
    std::string escaped;
    for (const char character : path)
    {
        if (character == ' ' || character == '#')
        {
            escaped += '\\';
        }
        escaped += character;
    }
    return escaped;
}

auto
run(const Options& options) -> int
{
    // Each source cooked in order (textures encoded on the threads), then the pack and the depfile written.
    std::optional<DerivedDataCache> cache;
    if (!options.cache.empty())
    {
        cache.emplace(utf8(options.cache));
    }
    std::optional<ThreadJobScheduler> scheduler;
    if (options.threads > 1)
    {
        scheduler.emplace(options.threads);
    }
    AssetCooker cooker{CookerDescription{.cache = cache ? &*cache : nullptr,
                                         .scheduler = scheduler ? &*scheduler : nullptr,
                                         .root = utf8(std::filesystem::absolute(options.root)),
                                         .search_directories = options.search,
                                         .create_missing_meta = options.create_meta}};
    std::vector<CookedAsset> assets;
    for (const std::filesystem::path& source : expand(options))
    {
        std::expected<std::vector<CookedAsset>, ImportError> cooked = cooker.cook(utf8(std::filesystem::absolute(source)));
        if (!cooked)
        {
            const ImportError& error = cooked.error();
            std::println(std::cerr, "gfx_asset_cooker: {}: {} ({})", error.path.empty() ? utf8(source) : error.path, error.message, to_string(error.code));
            return 1;
        }
        std::ranges::move(*cooked, std::back_inserter(assets));
    }
    const std::expected<void, ImportError> written = write_asset_pack(assets, utf8(options.output));
    if (!written)
    {
        std::println(std::cerr, "gfx_asset_cooker: {}: {}", utf8(options.output), written.error().message);
        return 1;
    }
    if (!options.depfile.empty())
    {
        std::set<std::string> files;
        for (const CookedAsset& asset : assets)
        {
            files.insert(asset.files.begin(), asset.files.end());
        }
        std::string text = depfile_path(utf8(options.output)) + ":";
        for (const std::string& file : files)
        {
            text += " \\\n  " + depfile_path(file);
        }
        std::ofstream depfile{options.depfile, std::ios::binary | std::ios::trunc};
        depfile << text << "\n";
    }
    if (!options.quiet)
    {
        const CookerStatistics statistics = cooker.statistics();
        std::println("gfx_asset_cooker: {} assets ({} cooked, {} from the cache) into {} ({} bytes)", assets.size(), statistics.cooked, statistics.cached,
                     utf8(options.output), std::filesystem::file_size(options.output));
        for (const ImportDiagnostic& diagnostic : cooker.diagnostics().entries())
        {
            if (diagnostic.severity >= LogSeverity::WARNING)
            {
                std::println("  warning: {}", diagnostic.message);
            }
        }
    }
    return 0;
}

} // namespace

auto
main(int argument_count,
     char** arguments) -> int
{
    try
    {
        return run(parse(std::span{arguments, static_cast<std::size_t>(argument_count)}));
    }
    catch (const std::invalid_argument& exception)
    {
        std::println(std::cerr, "gfx_asset_cooker: {}\n"
                                "usage: gfx_asset_cooker --output <pack.gfxpack> [--root <directory>] [--cache <directory>] [--threads <count>]\n"
                                "                        [--depfile <file.d>] [--search <directory>]... [--create-meta] [--quiet] <source>...",
                     exception.what());
        return 2;
    }
    catch (const std::exception& exception)
    {
        std::println(std::cerr, "gfx_asset_cooker: {}", exception.what());
        return 1;
    }
}
