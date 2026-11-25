/// @file import.cppm
/// @brief The animation importers and asset compiler (`import gfx.animation.import;`, target gfx::animation_import): the
///        intermediate representation every importer fills (:scene), the settings and errors (:settings), the plugin
///        interface and registry with the built-in glTF 2.0 (cgltf), FBX and OBJ (ufbx) and assimp (BVH, Collada, more) importers (:registry), and
///        the compiler writing `.gfxanim` assets (:compiler). Linked by tools, by the build (gfx_animation_importer,
///        gfx_add_animation_assets()) and by Debug applications for hot reload; the runtime never needs it.
export module gfx.animation.import;

export import gfx.animation;
export import :scene;
export import :settings;
export import :registry;
export import :compiler;

import std;

namespace gfx::animation
{

/// Why assimp must not read the glTF source @p source — cgltf finds it invalid, or a skin has no inverseBindMatrices (optional
/// in glTF 2.0, dereferenced unconditionally by assimp 6.0.6's glTF2 importer: found by the importers' fuzzer) —, or nothing.
[[nodiscard]] auto gltf_unsafe_for_assimp(const ImportSource& source) -> std::optional<std::string>;

} // namespace gfx::animation
