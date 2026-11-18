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
