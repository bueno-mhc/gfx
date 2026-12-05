/// @file importer.cppm
/// @brief The importer interface (one per kind and library): what it is (ImporterInformation: identifier, kind, version,
///        library and its license, extensions, signatures, capabilities), whether bytes are its format (probe()), and the
///        import itself, which never throws across the interface (std::expected<Imported, ImportError>).
export module gfx.assets.import:importer;

import std;
import gfx.core.types;
import gfx.assets.enums;
import :context;
import :imported;

export namespace gfx::assets
{

/// @brief Bytes a format starts with at @p offset.
struct MagicBytes
{
    std::uint32_t offset = 0;   ///< Where they are.
    std::string_view bytes{};   ///< What they are (raw bytes in a string view).
};

/// @brief What an importer is.
struct ImporterInformation
{
    std::string_view identifier{};                       ///< "<kind>.<library>" ("texture.stb_image"): pins and logs name it.
    ImportKind kind = ImportKind::TEXTURE;               ///< What it reads.
    Version version{};                                   ///< The importer's own version (part of the derived-data cache key).
    std::string_view library{};                          ///< The library behind it ("stb_image").
    std::string_view library_version{};                  ///< Its version ("2.30").
    std::string_view license{};                          ///< Its SPDX identifier ("MIT"), checked against the allow-list.
    std::span<const std::string_view> extensions{};      ///< Extensions it reads, lowercase with the dot (".png").
    std::span<const MagicBytes> magics{};                ///< Signatures of its formats (any one matches).
    ImporterCapability capabilities = ImporterCapability::NONE; ///< What it supports.
};

/// @brief The lowercase extension of @p path, with its dot ("" when none).
[[nodiscard]] auto path_extension(std::string_view path) -> std::string;

/// @brief CERTAIN when @p head starts with one of @p information's signatures, POSSIBLE when only @p path's extension is
///        one of its extensions, NOT_THIS_FORMAT otherwise. Importers refine it (an extension whose format has a signature
///        that does not match is not theirs).
[[nodiscard]] auto probe_by_information(const ImporterInformation& information,
                                        std::span<const std::byte> head,
                                        std::string_view path) noexcept -> ProbeResult;

/// @brief Reads one family of formats into @p Imported, configured by @p Settings.
template<class Imported, class Settings>
class Importer
{
public:
    using ImportedType = Imported;
    using SettingsType = Settings;

    virtual ~Importer() = default;

    /// @brief What it is.
    [[nodiscard]] virtual auto information() const noexcept -> const ImporterInformation& = 0;

    /// @brief How sure it is that @p head (a source's first bytes, possibly all) at @p path is its format.
    [[nodiscard]] virtual auto probe(std::span<const std::byte> head,
                                     std::string_view path) const noexcept -> ProbeResult
    {
        return probe_by_information(information(), head, path);
    }

    /// @brief What @p source holds, or why not. Never throws (std::bad_alloc becomes LIMIT_EXCEEDED, anything else
    ///        INTERNAL, in the implementations).
    [[nodiscard]] virtual auto import(const ByteSource& source,
                                      const Settings& settings,
                                      const ImportContext& context) const noexcept -> std::expected<Imported, ImportError> = 0;
};

/// @brief Importers of textures.
using TextureImporter = Importer<ImportedTexture, TextureImportSettings>;

/// @brief Importers of shaders.
using ShaderImporter = Importer<ImportedShader, ShaderImportSettings>;

/// @brief Importers of blobs.
using BlobImporter = Importer<ImportedBlob, BlobImportSettings>;

/// @brief An importer of scenes (nodes, meshes, materials, images).
using SceneImporter = Importer<ImportedScene, SceneImportSettings>;

/// @brief Imports sounds.
using AudioImporter = Importer<ImportedAudio, AudioImportSettings>;

/// @brief Imports physics data.
using PhysicsImporter = Importer<ImportedPhysics, PhysicsImportSettings>;

/// @brief Imports files already in a runtime format.
using PrecookedImporter = Importer<ImportedPrecooked, PrecookedImportSettings>;

} // namespace gfx::assets
