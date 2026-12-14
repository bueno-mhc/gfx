// The import side's common parts: extensions and probing by signature, the FileSource (references resolved, normalized and
// kept inside the root), the registry's built-ins and kinds, cooking into the runtime's formats.
module gfx.assets.import;

import std;
import gfx.assets.enums;

namespace gfx::assets
{

namespace
{

/// @p path lexically normal, with '/' separators.
auto
normal(const std::filesystem::path& path) -> std::filesystem::path
{
    return path.lexically_normal();
}

/// Whether @p path lies under @p root (both lexically normal and absolute or both relative).
auto
inside(const std::filesystem::path& path,
       const std::filesystem::path& root) -> bool
{
    const std::filesystem::path relative = path.lexically_relative(root);
    return !relative.empty() && *relative.begin() != ".." && !relative.is_absolute();
}

auto
utf8(const std::filesystem::path& path) -> std::string
{
    const std::u8string text = path.generic_u8string();
    return std::string{text.begin(), text.end()};
}

auto
from_utf8(std::string_view text) -> std::filesystem::path
{
    return std::filesystem::path{std::u8string{text.begin(), text.end()}};
}

} // namespace

// ================================================================================================= Probing

auto
path_extension(std::string_view path) -> std::string
{
    const std::size_t slash = path.find_last_of("/\\");
    const std::size_t dot = path.find_last_of('.');
    if (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash))
    {
        return {};
    }
    std::string extension{path.substr(dot)};
    std::ranges::transform(extension, extension.begin(), [](char character) { return static_cast<char>(std::tolower(static_cast<unsigned char>(character))); });
    return extension;
}

auto
probe_by_information(const ImporterInformation& information,
                     std::span<const std::byte> head,
                     std::string_view path) noexcept -> ProbeResult
{
    for (const MagicBytes& magic : information.magics)
    {
        if (magic.offset + magic.bytes.size() <= head.size()
            && std::ranges::equal(head.subspan(magic.offset, magic.bytes.size()), magic.bytes,
                                  [](std::byte byte, char character) { return std::to_integer<unsigned char>(byte) == static_cast<unsigned char>(character); }))
        {
            return ProbeResult::CERTAIN;
        }
    }
    try
    {
        const std::string extension = path_extension(path);
        if (!extension.empty() && std::ranges::find(information.extensions, extension) != information.extensions.end())
        {
            return ProbeResult::POSSIBLE;
        }
    }
    catch (...)
    {
    }
    return ProbeResult::NOT_THIS_FORMAT;
}

// ================================================================================================= FileSource

FileSource::FileSource(std::string root)
    : m_root{root.empty() ? std::string{} : utf8(normal(std::filesystem::absolute(from_utf8(root))))}
{
}

void
FileSource::add_search_directory(std::string directory)
{
    m_search_directories.push_back(utf8(normal(std::filesystem::absolute(from_utf8(directory)))));
}

auto
FileSource::read(std::string_view reference,
                 std::string_view referencing_file,
                 const ImportLimits& limits) const -> std::expected<std::pair<std::string, std::vector<std::byte>>, ImportError>
{
    // Candidates: next to the referencing file, then the search directories; the first inside the root that exists.
    if (m_root.empty())
    {
        return import_failure(ImportErrorCode::INPUT_OUTPUT, std::format("'{}' is referenced, but no file may be read", reference), std::string{referencing_file});
    }
    const std::filesystem::path root = from_utf8(m_root);
    const std::filesystem::path wanted = from_utf8(reference);
    std::vector<std::filesystem::path> candidates;
    if (!referencing_file.empty())
    {
        candidates.push_back(normal(std::filesystem::absolute(from_utf8(referencing_file)).parent_path() / wanted));
    }
    for (const std::string& directory : m_search_directories)
    {
        candidates.push_back(normal(from_utf8(directory) / wanted));
    }
    for (const std::filesystem::path& candidate : candidates)
    {
        std::error_code error;
        if (!inside(candidate, root) || !std::filesystem::is_regular_file(candidate, error))
        {
            continue;
        }
        const std::uintmax_t size = std::filesystem::file_size(candidate, error);
        if (error || size > limits.maximum_bytes)
        {
            return import_failure(error ? ImportErrorCode::INPUT_OUTPUT : ImportErrorCode::LIMIT_EXCEEDED, std::format("'{}' cannot be read or is too large", reference),
                                  utf8(candidate));
        }
        std::ifstream stream{candidate, std::ios::binary};
        std::vector<std::byte> bytes(static_cast<std::size_t>(size));
        stream.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!stream)
        {
            return import_failure(ImportErrorCode::INPUT_OUTPUT, std::format("'{}' could not be read", reference), utf8(candidate));
        }
        // Recorded with the hash of these bytes; a later read returning other bytes marks the file as changed meanwhile.
        std::string resolved = utf8(candidate);
        const Hash128 hash = xxh3_128(bytes);
        {
            const std::scoped_lock lock{m_mutex};
            const auto found = std::ranges::find(m_read, resolved, &FileRead::path);
            if (found == m_read.end())
            {
                m_read.push_back(FileRead{.path = resolved, .hash = hash});
            }
            else if (found->hash != hash)
            {
                found->changed = true;
            }
        }
        return std::pair{std::move(resolved), std::move(bytes)};
    }
    return import_failure(ImportErrorCode::INPUT_OUTPUT, std::format("'{}' is not found inside '{}'", reference, m_root), std::string{referencing_file});
}

auto
FileSource::files_read() const -> std::vector<std::string>
{
    const std::scoped_lock lock{m_mutex};
    std::vector<std::string> paths;
    paths.reserve(m_read.size());
    for (const FileRead& read : m_read)
    {
        paths.push_back(read.path);
    }
    return paths;
}

auto
FileSource::reads() const -> std::vector<FileRead>
{
    const std::scoped_lock lock{m_mutex};
    return m_read;
}

// ================================================================================================= Registry

auto
ImporterRegistry::with_builtins() -> ImporterRegistry
{
    ImporterRegistry registry;
    registry.add(make_stb_image_importer());
    registry.add(make_directxtex_importer());
    registry.add(make_ktx_importer());
    registry.add(make_openexr_importer());
    registry.add(make_gltf_importer());
    registry.add(make_dr_libs_audio_importer());
    registry.add(make_vorbis_audio_importer());
    registry.add(make_opus_audio_importer());
    registry.add(make_tetgen_importer());
    registry.add(make_precooked_importer());
    registry.add(make_glslang_importer());
    registry.add(make_json_blob_importer());
    registry.add(make_binary_blob_importer());
    return registry;
}

auto
ImporterRegistry::fingerprint(ImportKind kind) const -> std::string
{
    std::string text;
    for (const ImporterInformation* information : importers())
    {
        if (information->kind == kind)
        {
            text += std::format("{} {}.{}.{} {} {};", information->identifier, information->version.major, information->version.minor,
                                information->version.patch, information->library, information->library_version);
        }
    }
    return text;
}

auto
ImporterRegistry::importers() const -> std::vector<const ImporterInformation*>
{
    std::vector<const ImporterInformation*> all;
    for (const auto& importer : m_textures)
    {
        all.push_back(&importer->information());
    }
    for (const auto& importer : m_shaders)
    {
        all.push_back(&importer->information());
    }
    for (const auto& importer : m_scenes)
    {
        all.push_back(&importer->information());
    }
    for (const auto& importer : m_audio)
    {
        all.push_back(&importer->information());
    }
    for (const auto& importer : m_physics)
    {
        all.push_back(&importer->information());
    }
    for (const auto& importer : m_precooked)
    {
        all.push_back(&importer->information());
    }
    for (const auto& importer : m_blobs)
    {
        all.push_back(&importer->information());
    }
    return all;
}

auto
ImporterRegistry::kind_of(const ByteSource& source) const noexcept -> std::optional<ImportKind>
{
    // The most certain probe of any kind; among equals, textures, then shaders, then scenes, then sounds, physics, precooked files, then blobs.
    std::optional<ImportKind> found{};
    ProbeResult best = ProbeResult::NOT_THIS_FORMAT;
    const auto consider = [&](const auto& importers)
    {
        for (const auto& importer : importers)
        {
            const ProbeResult result = importer->probe(source.bytes, source.path);
            if (std::to_underlying(result) > std::to_underlying(best))
            {
                best = result;
                found = importer->information().kind;
            }
        }
    };
    consider(m_textures);
    consider(m_shaders);
    consider(m_scenes);
    consider(m_audio);
    consider(m_physics);
    consider(m_precooked);
    consider(m_blobs);
    return found;
}

// ================================================================================================= Cooking

auto
cook_blob(const ImportedBlob& blob) -> std::vector<std::byte>
{
    return write_blob(blob.schema, blob.bytes);
}

auto
cook_shader(const ImportedShader& shader) -> std::vector<std::byte>
{
    return write_shader(shader.shader);
}

} // namespace gfx::assets
