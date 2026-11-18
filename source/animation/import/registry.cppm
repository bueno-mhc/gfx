/// @file registry.cppm
/// @brief Importers: an ImporterPlugin reads one family of formats into an ImportedScene; the ImporterRegistry chooses one
///        by the file's first bytes, then its extension. The built-in plugins are made by make_gltf_importer() (glTF 2.0
///        through cgltf), make_fbx_importer() (FBX and OBJ through ufbx) and make_assimp_importer() (BVH, Collada and every
///        other format the Open Asset Import Library reads); ImporterRegistry::with_builtins() registers all three, and
///        applications add others (formats behind their own SDKs). A registry of make_assimp_importer() alone reads glTF,
///        FBX and OBJ through assimp too.
export module gfx.animation.import:registry;

import std;
import :scene;
import :settings;

export namespace gfx::animation
{

/// @brief A source to import: its path (for messages and the files next to it) and its bytes.
struct ImportSource
{
    std::filesystem::path path{};       ///< Where it was read (may be a name only).
    std::span<const std::byte> bytes{}; ///< Its contents.
};

/// @brief Reads one family of formats.
class ImporterPlugin
{
public:
    virtual ~ImporterPlugin() = default;

    /// @brief The format's name ("glTF").
    [[nodiscard]] virtual auto name() const noexcept -> std::string_view = 0;

    /// @brief File extensions it reads, lowercase with the dot (".gltf").
    [[nodiscard]] virtual auto extensions() const noexcept -> std::span<const std::string_view> = 0;

    /// @brief Whether @p head (a file's first bytes, possibly all of them) looks like its format.
    [[nodiscard]] virtual auto probe(std::span<const std::byte> head) const noexcept -> bool = 0;

    /// @brief The scene @p source holds, or why not.
    [[nodiscard]] virtual auto import(const ImportSource& source) const -> std::expected<ImportedScene, ImportError> = 0;
};

/// @brief The plugins an import may use.
class ImporterRegistry
{
public:
    /// @brief A registry of no plugin.
    ImporterRegistry() = default;

    /// @brief A registry of the built-in plugins: glTF 2.0 and FBX/OBJ first, assimp for every other format.
    [[nodiscard]] static auto with_builtins() -> ImporterRegistry;

    /// @brief Adds @p plugin (tried before the earlier ones).
    void register_plugin(std::unique_ptr<ImporterPlugin> plugin);

    /// @brief The plugin for @p path whose probe accepts @p head, else the first whose extensions include @p path's, or
    ///        nullptr.
    [[nodiscard]] auto find(const std::filesystem::path& path,
                            std::span<const std::byte> head) const noexcept -> const ImporterPlugin*;

    /// @brief The plugin named @p name, or nullptr.
    [[nodiscard]] auto find_named(std::string_view name) const noexcept -> const ImporterPlugin*;

    /// @brief The plugins, the latest registered first.
    [[nodiscard]] auto plugins() const noexcept -> std::span<const std::unique_ptr<ImporterPlugin>>;

private:
    std::vector<std::unique_ptr<ImporterPlugin>> m_plugins{};
};

/// @brief glTF 2.0 (.gltf with its buffers next to it, .glb) through cgltf (MIT), named "glTF".
[[nodiscard]] auto make_gltf_importer() -> std::unique_ptr<ImporterPlugin>;

/// @brief FBX (binary and ASCII) and OBJ through ufbx (MIT), converted to +Y up and meters, named "FBX".
[[nodiscard]] auto make_fbx_importer() -> std::unique_ptr<ImporterPlugin>;

/// @brief Every format of the Open Asset Import Library (assimp 6.0.6, BSD-3-Clause) built here — BVH, Collada, DirectX X,
///        MD5, SMD, IQM, 3DS, PLY, STL, glTF, FBX, OBJ — named "assimp".
[[nodiscard]] auto make_assimp_importer() -> std::unique_ptr<ImporterPlugin>;

/// @brief The scene in @p source, read by the plugin of @p registry that takes it.
[[nodiscard]] auto import_scene(const ImporterRegistry& registry,
                                const ImportSource& source) -> std::expected<ImportedScene, ImportError>;

/// @brief The scene in the file @p path (read whole), read by the plugin of @p registry that takes it.
[[nodiscard]] auto import_file(const ImporterRegistry& registry,
                               const std::filesystem::path& path) -> std::expected<ImportedScene, ImportError>;

} // namespace gfx::animation
