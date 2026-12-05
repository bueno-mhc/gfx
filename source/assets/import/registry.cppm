/// @file registry.cppm
/// @brief The importers an import may use, per kind, and the choice among them: a pinned importer alone when one is named
///        (by a project or a `.meta`), else the importers whose probe is CERTAIN, then those for which it is POSSIBLE, in the
///        order they were added; NOT_THIS_FORMAT and UNSUPPORTED hand the source to the next candidate; every choice is noted
///        in the diagnostics. ImporterRegistry::with_builtins() holds the adapters of this library (adapters.cppm).
export module gfx.assets.import:registry;

import std;
import gfx.assets.enums;
import :context;
import :imported;
import :importer;

export namespace gfx::assets
{

/// @brief The importers of every kind (see the file's description).
class ImporterRegistry
{
public:
    /// @brief A registry of no importer.
    ImporterRegistry() = default;

    ImporterRegistry(ImporterRegistry&&) noexcept = default;
    auto operator=(ImporterRegistry&&) noexcept -> ImporterRegistry& = default;

    /// @brief A registry of the built-in adapters (adapters.cppm): textures, scenes, sounds, shaders, blobs.
    [[nodiscard]] static auto with_builtins() -> ImporterRegistry;

    /// @brief Adds @p importer (tried after those of its kind added before).
    void add(std::unique_ptr<TextureImporter> importer)
    {
        m_textures.push_back(std::move(importer));
    }

    /// @brief Adds @p importer.
    void add(std::unique_ptr<ShaderImporter> importer)
    {
        m_shaders.push_back(std::move(importer));
    }

    /// @brief Adds @p importer.
    void add(std::unique_ptr<BlobImporter> importer)
    {
        m_blobs.push_back(std::move(importer));
    }

    /// @brief Adds @p importer.
    void add(std::unique_ptr<SceneImporter> importer)
    {
        m_scenes.push_back(std::move(importer));
    }

    /// @brief Adds @p importer.
    void add(std::unique_ptr<AudioImporter> importer)
    {
        m_audio.push_back(std::move(importer));
    }

    /// @brief Adds @p importer.
    void add(std::unique_ptr<PhysicsImporter> importer)
    {
        m_physics.push_back(std::move(importer));
    }

    /// @brief Adds @p importer.
    void add(std::unique_ptr<PrecookedImporter> importer)
    {
        m_precooked.push_back(std::move(importer));
    }

    /// @brief Imports @p source as a texture (see the file's description); @p pinned names the only importer to use.
    [[nodiscard]] auto import_texture(const ByteSource& source,
                                      const TextureImportSettings& settings,
                                      const ImportContext& context,
                                      std::string_view pinned = {}) const -> std::expected<ImportedTexture, ImportError>
    {
        return import_with(m_textures, source, settings, context, pinned);
    }

    /// @brief Imports @p source as a shader.
    [[nodiscard]] auto import_shader(const ByteSource& source,
                                     const ShaderImportSettings& settings,
                                     const ImportContext& context,
                                     std::string_view pinned = {}) const -> std::expected<ImportedShader, ImportError>
    {
        return import_with(m_shaders, source, settings, context, pinned);
    }

    /// @brief Imports @p source as a scene.
    [[nodiscard]] auto import_scene(const ByteSource& source,
                                    const SceneImportSettings& settings,
                                    const ImportContext& context,
                                    std::string_view pinned = {}) const -> std::expected<ImportedScene, ImportError>
    {
        return import_with(m_scenes, source, settings, context, pinned);
    }

    /// @brief Imports @p source as a sound.
    [[nodiscard]] auto import_audio(const ByteSource& source,
                                    const AudioImportSettings& settings,
                                    const ImportContext& context,
                                    std::string_view pinned = {}) const -> std::expected<ImportedAudio, ImportError>
    {
        return import_with(m_audio, source, settings, context, pinned);
    }

    /// @brief Imports @p source as physics data.
    [[nodiscard]] auto import_physics(const ByteSource& source,
                                      const PhysicsImportSettings& settings,
                                      const ImportContext& context,
                                      std::string_view pinned = {}) const -> std::expected<ImportedPhysics, ImportError>
    {
        return import_with(m_physics, source, settings, context, pinned);
    }

    /// @brief Imports @p source as a file already in a runtime format.
    [[nodiscard]] auto import_precooked(const ByteSource& source,
                                        const PrecookedImportSettings& settings,
                                        const ImportContext& context,
                                        std::string_view pinned = {}) const -> std::expected<ImportedPrecooked, ImportError>
    {
        return import_with(m_precooked, source, settings, context, pinned);
    }

    /// @brief Imports @p source as a blob.
    [[nodiscard]] auto import_blob(const ByteSource& source,
                                   const BlobImportSettings& settings,
                                   const ImportContext& context,
                                   std::string_view pinned = {}) const -> std::expected<ImportedBlob, ImportError>
    {
        return import_with(m_blobs, source, settings, context, pinned);
    }

    /// @brief The information of every importer, of every kind.
    [[nodiscard]] auto importers() const -> std::vector<const ImporterInformation*>;

    /// @brief The kind an importer of @p source would read, judged by probing every importer: the kind of the most certain
    ///        one (std::nullopt when none recognizes it).
    [[nodiscard]] auto kind_of(const ByteSource& source) const noexcept -> std::optional<ImportKind>;

    /// @brief The importers of @p kind in the order they are tried, as text ("identifier version library library_version;"
    ///        each): part of derived-data cache keys, so adding, removing, reordering or upgrading one cooks again.
    [[nodiscard]] auto fingerprint(ImportKind kind) const -> std::string;

private:
    /// Probes, orders and tries the candidates of one kind.
    template<class Imported, class Settings>
    [[nodiscard]] static auto import_with(const std::vector<std::unique_ptr<Importer<Imported, Settings>>>& importers,
                                          const ByteSource& source,
                                          const Settings& settings,
                                          const ImportContext& context,
                                          std::string_view pinned) -> std::expected<Imported, ImportError>
    {
        // The candidates: the pinned one, or every one that may read it, most certain first (then in order).
        std::vector<const Importer<Imported, Settings>*> candidates;
        if (!pinned.empty())
        {
            for (const auto& importer : importers)
            {
                if (importer->information().identifier == pinned)
                {
                    candidates.push_back(importer.get());
                }
            }
            if (candidates.empty())
            {
                return import_failure(ImportErrorCode::UNSUPPORTED, std::format("no importer is named '{}'", pinned), source.path);
            }
        }
        else
        {
            for (const ProbeResult wanted : {ProbeResult::CERTAIN, ProbeResult::POSSIBLE})
            {
                for (const auto& importer : importers)
                {
                    if (importer->probe(source.bytes, source.path) == wanted)
                    {
                        candidates.push_back(importer.get());
                    }
                }
            }
            if (candidates.empty())
            {
                return import_failure(ImportErrorCode::NOT_THIS_FORMAT, "no importer recognizes the format", source.path);
            }
        }

        // Each in turn until one reads it (or fails for another reason than the format).
        ImportError last{};
        for (const Importer<Imported, Settings>* importer : candidates)
        {
            std::expected<Imported, ImportError> imported = importer->import(source, settings, context);
            if (imported)
            {
                context.note(std::format("'{}' imported by {}", source.path, importer->information().identifier));
                return imported;
            }
            last = std::move(imported.error());
            if (last.code != ImportErrorCode::NOT_THIS_FORMAT && last.code != ImportErrorCode::UNSUPPORTED)
            {
                return std::unexpected(std::move(last));
            }
            context.note(std::format("'{}': {} declined ({})", source.path, importer->information().identifier, last.message));
        }
        return std::unexpected(std::move(last));
    }

private:
    std::vector<std::unique_ptr<TextureImporter>> m_textures{};
    std::vector<std::unique_ptr<ShaderImporter>> m_shaders{};
    std::vector<std::unique_ptr<BlobImporter>> m_blobs{};
    std::vector<std::unique_ptr<SceneImporter>> m_scenes{};
    std::vector<std::unique_ptr<AudioImporter>> m_audio{};
    std::vector<std::unique_ptr<PhysicsImporter>> m_physics{};
    std::vector<std::unique_ptr<PrecookedImporter>> m_precooked{};
};

} // namespace gfx::assets
