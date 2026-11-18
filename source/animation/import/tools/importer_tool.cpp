// gfx_animation_importer: imports sources (glTF 2.0, FBX, OBJ, BVH, Collada and the other formats assimp reads) with settings into a `.gfxanim` asset, optionally
// generating a C++ module embedding it (gfx_add_animation_assets() in cmake/GfxAnimationAssets.cmake runs it at build time).
//
//   gfx_animation_importer --output <file.gfxanim> [--settings <file.json>] [--depfile <file.d>] [--quiet]
//                          [--embed-module <file.cppm> --module-name <module> --constant <identifier>
//                           [--namespace <namespace>] [--embedding EMBED_DIRECTIVE|BYTE_LIST]]
//                          <source>...
//
// The first source with skins gives the skeleton, skins and meshes; every source gives clips (joints matched by name).
import std;
import gfx.core.binary;
import gfx.animation;
import gfx.animation.import;

namespace
{

using namespace gfx;
using namespace gfx::animation;

/// The command line.
struct Options
{
    std::filesystem::path output{};
    std::filesystem::path settings{};
    std::filesystem::path depfile{};
    std::filesystem::path embed_module{};
    std::string module_name{};
    std::string constant{};
    std::string namespace_name{};
    std::string importer{};
    bool byte_list = false;
    bool quiet = false;
    std::vector<std::filesystem::path> sources{};
};

constexpr std::string_view USAGE = R"(usage: gfx_animation_importer --output <file.gfxanim> [--settings <file.json>] [--depfile <file.d>] [--quiet]
                              [--importer glTF|FBX|assimp]
                              [--embed-module <file.cppm> --module-name <module> --constant <identifier>
                               [--namespace <namespace>] [--embedding EMBED_DIRECTIVE|BYTE_LIST]]
                              <source>...
Imports glTF 2.0 (.gltf, .glb), FBX, OBJ, BVH, Collada and other sources assimp reads into a .gfxanim asset (docs/animation-format.md).
--importer reads every source with that importer (assimp reads glTF, FBX and OBJ too); by default each source goes to
the first importer that recognizes it: glTF (cgltf), FBX and OBJ (ufbx), then assimp.)";

auto
parse(std::span<char*> arguments) -> Options
{
    Options options;
    for (std::size_t index = 1; index < arguments.size(); ++index)
    {
        const std::string_view argument = arguments[index];
        const auto value = [&]() -> std::string_view {
            if (index + 1 >= arguments.size())
            {
                throw std::invalid_argument{std::format("{} needs a value", argument)};
            }
            return arguments[++index];
        };
        if (argument == "--output") options.output = value();
        else if (argument == "--settings") options.settings = value();
        else if (argument == "--depfile") options.depfile = value();
        else if (argument == "--embed-module") options.embed_module = value();
        else if (argument == "--module-name") options.module_name = value();
        else if (argument == "--constant") options.constant = value();
        else if (argument == "--namespace") options.namespace_name = value();
        else if (argument == "--embedding")
        {
            const std::string_view kind = value();
            if (kind != "EMBED_DIRECTIVE" && kind != "BYTE_LIST")
            {
                throw std::invalid_argument{std::format("--embedding {} is not EMBED_DIRECTIVE or BYTE_LIST", kind)};
            }
            options.byte_list = kind == "BYTE_LIST";
        }
        else if (argument == "--quiet") options.quiet = true;
        else if (argument == "--importer") options.importer = value();
        else if (argument.starts_with("--")) throw std::invalid_argument{std::format("unknown option {}", argument)};
        else options.sources.emplace_back(argument);
    }
    if (options.output.empty() || options.sources.empty())
    {
        throw std::invalid_argument{"--output and at least one source are needed"};
    }
    if (!options.embed_module.empty() && (options.module_name.empty() || options.constant.empty()))
    {
        throw std::invalid_argument{"--embed-module needs --module-name and --constant"};
    }
    return options;
}

/// The bytes of @p path.
auto
read_bytes(const std::filesystem::path& path) -> std::vector<std::byte>
{
    std::ifstream file{path, std::ios::binary};
    if (!file)
    {
        throw std::runtime_error{std::format("{}: cannot be opened", path.string())};
    }
    std::vector<char> characters{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
    std::vector<std::byte> bytes(characters.size());
    std::ranges::transform(characters, bytes.begin(), [](char character) { return static_cast<std::byte>(character); });
    return bytes;
}

/// Writes @p text to @p path.
void
write_text(const std::filesystem::path& path,
           std::string_view text)
{
    std::ofstream file{path, std::ios::binary};
    file.write(text.data(), static_cast<std::streamsize>(text.size()));
    if (!file)
    {
        throw std::runtime_error{std::format("{}: cannot be written", path.string())};
    }
}

/// A path as a depfile spells it (spaces escaped, forward slashes).
auto
depfile_path(const std::filesystem::path& path) -> std::string
{
    std::string text;
    for (const char character : std::filesystem::absolute(path).generic_string())
    {
        if (character == ' ')
        {
            text += '\\';
        }
        text += character;
    }
    return text;
}

/// The module embedding @p asset: a 16-byte aligned array of its bytes (#embed of the file, or byte literals).
auto
embedding_module(const Options& options,
                 std::span<const std::byte> asset) -> std::string
{
    const std::string bytes_name = options.constant + "_bytes";
    const bool named = !options.namespace_name.empty();
    std::string text = std::format("// Generated by gfx_animation_importer: do not edit.\n"
                                   "// The animation asset {}, embedded at compile time: read it with gfx::animation::AnimationAssetView.\n"
                                   "export module {};\n\nimport std;\n\n",
                                   options.output.filename().string(), options.module_name);
    text += named ? std::format("namespace {}\n{{\n\n", options.namespace_name) : std::string{};
    text += std::format("alignas(16) inline constexpr unsigned char {}[] = {{\n", bytes_name);
    if (!options.byte_list)
    {
        text += std::format("#embed \"{}\"\n", std::filesystem::absolute(options.output).generic_string());
    }
    else
    {
        for (std::size_t index = 0; index < asset.size(); ++index)
        {
            const std::string_view separator = index % 16 != 0 ? " " : (index == 0 ? "    " : "\n    ");
            text += std::format("{}0x{:02X},", separator, std::to_integer<unsigned>(asset[index]));
        }
        text += "\n";
    }
    text += "};\n";
    text += named ? std::format("\n}} // namespace {}\n", options.namespace_name) : std::string{};
    text += named ? std::format("\nexport namespace {}\n{{\n\n", options.namespace_name) : std::string{"\nexport "};
    text += std::format("alignas(16) inline constexpr std::array<std::byte, sizeof({0})> {1} = std::bit_cast<std::array<std::byte, sizeof({0})>>({0});\n",
                        bytes_name, options.constant);
    text += named ? std::format("\n}} // namespace {}\n", options.namespace_name) : std::string{};
    return text;
}

auto
run(const Options& options) -> int
{
    // Settings, then every source imported; the hash of every input for the header.
    AssetSettings settings;
    std::uint64_t hash = 0;
    if (!options.settings.empty())
    {
        const std::vector<std::byte> bytes = read_bytes(options.settings);
        hash = xxhash64(bytes, hash);
        const std::expected<AssetSettings, ImportError> read =
            read_asset_settings(std::string_view{reinterpret_cast<const char*>(bytes.data()), bytes.size()}, options.settings.string());
        if (!read)
        {
            std::println(std::cerr, "gfx_animation_importer: {}", describe_import_error(read.error()));
            return 1;
        }
        settings = *read;
    }
    // Every built-in importer, or the one asked for alone.
    ImporterRegistry registry = ImporterRegistry::with_builtins();
    if (!options.importer.empty())
    {
        std::unique_ptr<ImporterPlugin> chosen = options.importer == "glTF" ? make_gltf_importer()
                                                 : options.importer == "FBX"  ? make_fbx_importer()
                                                 : options.importer == "assimp" ? make_assimp_importer()
                                                                                : nullptr;
        if (chosen == nullptr)
        {
            std::println(std::cerr, "gfx_animation_importer: --importer {} is not glTF, FBX or assimp", options.importer);
            return 2;
        }
        registry = ImporterRegistry{};
        registry.register_plugin(std::move(chosen));
    }
    std::vector<ImportedScene> scenes;
    for (const std::filesystem::path& source : options.sources)
    {
        const std::vector<std::byte> bytes = read_bytes(source);
        hash = xxhash64(bytes, hash);
        std::expected<ImportedScene, ImportError> scene = import_scene(registry, {.path = source, .bytes = bytes});
        if (!scene)
        {
            std::println(std::cerr, "gfx_animation_importer: {}", describe_import_error(scene.error()));
            return 1;
        }
        scenes.push_back(std::move(*scene));
    }

    // Compiled, written, and checked as any reader will.
    AnimationAssetWriter writer;
    const std::expected<CompileReport, ImportError> report = compile_asset(scenes, settings, writer, hash);
    if (!report)
    {
        std::println(std::cerr, "gfx_animation_importer: {}", describe_import_error(report.error()));
        return 1;
    }
    const std::vector<std::byte> asset = writer.write();
    const std::expected<AnimationAssetView, AssetReadError> view = AnimationAssetView::parse(asset);
    if (!view)
    {
        std::println(std::cerr, "gfx_animation_importer: the written asset is invalid: {}", describe_asset_error(view.error()));
        return 1;
    }
    std::filesystem::create_directories(std::filesystem::absolute(options.output).parent_path());
    write_text(options.output, std::string_view{reinterpret_cast<const char*>(asset.data()), asset.size()});
    if (!options.embed_module.empty())
    {
        write_text(options.embed_module, embedding_module(options, asset));
    }
    if (!options.depfile.empty())
    {
        std::string text = std::format("{}:", depfile_path(options.output));
        for (const std::filesystem::path& source : options.sources)
        {
            text += std::format(" {}", depfile_path(source));
        }
        if (!options.settings.empty())
        {
            text += std::format(" {}", depfile_path(options.settings));
        }
        write_text(options.depfile, text + "\n");
    }
    if (!options.quiet)
    {
        std::println("gfx_animation_importer: {} ({} bytes): {} joints, {} skins, {} meshes, {} clips, joint keys {} -> {}", options.output.string(), asset.size(),
                     report->joints, report->skins, report->meshes, report->clips, report->keys_before, report->keys_after);
    }
    for (const std::string& warning : report->warnings)
    {
        std::println(std::cerr, "gfx_animation_importer: warning: {}", warning);
    }
    return 0;
}

} // namespace

auto
main(int count,
     char** arguments) -> int
{
    try
    {
        return run(parse({arguments, static_cast<std::size_t>(count)}));
    }
    catch (const std::exception& error)
    {
        std::println(std::cerr, "gfx_animation_importer: {}\n{}", error.what(), USAGE);
        return 2;
    }
}
