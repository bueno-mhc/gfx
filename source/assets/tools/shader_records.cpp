// gfx_asset_shader_records — writes the GLSL of the asset libraries' GPU-visible records (docs/asset-manager-design.md §8,
// answer 19): the build runs it to make gfx/assets/geometry_records.glsl from the C++ descriptions (gfx.assets.types and
// gfx.assets.geometry), which gfx/assets/geometry.glsl includes. The file is rewritten only when its text changes.
//
//   gfx_asset_shader_records <output directory>
import std;
import gfx.assets;

namespace
{

using namespace gfx::assets;

/// Writes @p text to @p path unless it already holds it: false on failure.
auto
write_if_changed(const std::filesystem::path& path,
                 std::string_view text) -> bool
{
    {
        std::ifstream existing{path, std::ios::binary};
        if (existing)
        {
            const std::string held{std::istreambuf_iterator<char>{existing}, std::istreambuf_iterator<char>{}};
            if (held == text)
            {
                return true;
            }
        }
    }
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    std::ofstream file{path, std::ios::binary | std::ios::trunc};
    file.write(text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(file);
}

} // namespace

auto
main(int argument_count,
     char** arguments) -> int
{
    if (argument_count != 2)
    {
        std::println(std::cerr, "usage: gfx_asset_shader_records <output directory>");
        return 2;
    }
    const std::filesystem::path directory{arguments[1]};
    const std::string geometry = geometry_records_glsl();
    if (!write_if_changed(directory / "gfx" / "assets" / "geometry_records.glsl", geometry))
    {
        std::println(std::cerr, "gfx_asset_shader_records: cannot write {}", (directory / "gfx" / "assets" / "geometry_records.glsl").string());
        return 1;
    }
    return 0;
}
