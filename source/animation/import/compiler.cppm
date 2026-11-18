/// @file compiler.cppm
/// @brief The asset compiler: imported scenes and settings into a `.gfxanim` asset. The first scene with skins (else the
///        first) gives the skeleton — its skins' joints and their ancestors (every node without skins), parents first, at
///        most MAXIMUM_JOINTS —, its skins and meshes (influences limited to the settings' 4 or 8, normals computed where
///        missing, static meshes baked into their node's rest transform); every scene gives clips, mapped to the skeleton's
///        joints by node (the first scene) or by name (the others). Clips get rotation keys inserted where normalized
///        linear interpolation would stray from the source's spherical one, keys removed while the error a joint's chain
///        would show stays within the tolerance (skeleton-aware reduction), root motion, events and curves from the
///        settings, then quantized as asked.
export module gfx.animation.import:compiler;

import std;
import gfx.animation;
import :scene;
import :settings;

export namespace gfx::animation
{

/// @brief The importer's version written in assets (AssetHeader::importer_version).
inline constexpr std::uint32_t ANIMATION_IMPORTER_VERSION = 1;

/// @brief What a compilation made.
struct CompileReport
{
    std::uint32_t joints = 0;            ///< Joints of the skeleton.
    std::uint32_t skins = 0;             ///< Skins written.
    std::uint32_t meshes = 0;            ///< Meshes written.
    std::uint32_t clips = 0;             ///< Clips written.
    std::size_t keys_before = 0;         ///< Joint keys in the sources' clips (after rotation keys were inserted).
    std::size_t keys_after = 0;          ///< Joint keys after the reduction.
    std::vector<std::string> warnings{}; ///< What was skipped or substituted (the importers' too).
};

/// @brief Compiles @p scenes with @p settings into @p writer (skeleton 0, its skins, meshes and clips). @p source_hash is
///        stored in the header (the sources' and settings' hash).
[[nodiscard]] auto compile_asset(std::span<const ImportedScene> scenes,
                                 const AssetSettings& settings,
                                 AnimationAssetWriter& writer,
                                 std::uint64_t source_hash = 0) -> std::expected<CompileReport, ImportError>;

} // namespace gfx::animation
