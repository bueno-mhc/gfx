// physics.tetgen (TetGen's .node and .ele files) and precooked.gfx (.gfxanim and .uiatlas files stored as they are).
module gfx.assets.import;

import std;
import gfx.core.binary;
import gfx.core.types;
import gfx.assets.enums;

namespace gfx::assets
{

namespace
{

constexpr std::array<std::string_view, 1> TETGEN_EXTENSIONS{".node"};
constexpr ImporterInformation TETGEN_INFORMATION{
    .identifier = "physics.tetgen",
    .kind = ImportKind::PHYSICS,
    .version = Version{.major = 1, .minor = 0, .patch = 0},
    .library = "gfx",
    .library_version = "1",
    .license = "MIT",
    .extensions = TETGEN_EXTENSIONS,
    .magics = {},
    .capabilities = ImporterCapability::THREAD_SAFE | ImporterCapability::CANCELLATION | ImporterCapability::EXTERNAL_REFERENCES,
};

constexpr std::array<std::string_view, 2> PRECOOKED_EXTENSIONS{".gfxanim", ".uiatlas"};
constexpr std::array<MagicBytes, 2> PRECOOKED_MAGICS{
    MagicBytes{.offset = 0, .bytes = ANIMATION_FILE_MAGIC},
    MagicBytes{.offset = 0, .bytes = UI_ATLAS_FILE_MAGIC},
};
constexpr ImporterInformation PRECOOKED_INFORMATION{
    .identifier = "precooked.gfx",
    .kind = ImportKind::PRECOOKED,
    .version = Version{.major = 1, .minor = 0, .patch = 0},
    .library = "gfx",
    .library_version = "1",
    .license = "MIT",
    .extensions = PRECOOKED_EXTENSIONS,
    .magics = PRECOOKED_MAGICS,
    .capabilities = ImporterCapability::THREAD_SAFE | ImporterCapability::CANCELLATION,
};

/// The words of a TetGen file's lines without comments (blank lines dropped), each with its line number.
[[nodiscard]] auto
tetgen_rows(std::span<const std::byte> bytes) -> std::vector<std::pair<std::size_t, std::vector<std::string_view>>>
{
    const std::string_view text{reinterpret_cast<const char*>(bytes.data()), bytes.size()};
    std::vector<std::pair<std::size_t, std::vector<std::string_view>>> rows;
    std::size_t number = 0;
    for (std::size_t start = 0; start <= text.size();)
    {
        const std::size_t end = std::min(text.find('\n', start), text.size());
        std::string_view line = text.substr(start, end - start);
        ++number;
        line = line.substr(0, std::min(line.find('#'), line.size()));
        std::vector<std::string_view> words;
        for (std::size_t at = 0; at < line.size();)
        {
            const std::size_t first = line.find_first_not_of(" \t\r", at);
            if (first == std::string_view::npos)
            {
                break;
            }
            const std::size_t last = std::min(line.find_first_of(" \t\r", first), line.size());
            words.push_back(line.substr(first, last - first));
            at = last;
        }
        if (!words.empty())
        {
            rows.emplace_back(number, std::move(words));
        }
        start = end + 1;
    }
    return rows;
}

template<class Number>
[[nodiscard]] auto
parse_number(std::string_view word) noexcept -> std::optional<Number>
{
    Number value{};
    const auto [end, error] = std::from_chars(word.data(), word.data() + word.size(), value);
    if (error != std::errc{} || end != word.data() + word.size())
    {
        return std::nullopt;
    }
    return value;
}

/// Reads TetGen meshes.
class TetgenImporter final : public PhysicsImporter
{
public:
    [[nodiscard]] auto information() const noexcept -> const ImporterInformation& override
    {
        return TETGEN_INFORMATION;
    }

    [[nodiscard]] auto probe(std::span<const std::byte> head,
                             std::string_view path) const noexcept -> ProbeResult override
    {
        // A .node file whose first word is a count.
        if (path_extension(path) != ".node")
        {
            return ProbeResult::NOT_THIS_FORMAT;
        }
        const auto first = std::ranges::find_if(head, [](std::byte byte) { return byte != std::byte{' '} && byte != std::byte{'\n'} && byte != std::byte{'\r'} && byte != std::byte{'\t'}; });
        return first != head.end() && (std::isdigit(std::to_integer<int>(*first)) != 0 || *first == std::byte{'#'}) ? ProbeResult::POSSIBLE : ProbeResult::NOT_THIS_FORMAT;
    }

    [[nodiscard]] auto import(const ByteSource& source,
                              const PhysicsImportSettings& settings,
                              const ImportContext& context) const noexcept -> std::expected<ImportedPhysics, ImportError> override
    {
        try
        {
            return read(source, settings, context);
        }
        catch (const std::bad_alloc&)
        {
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED, "no memory for the mesh", source.path);
        }
        catch (...)
        {
            return import_failure(ImportErrorCode::INTERNAL, "the mesh could not be imported", source.path);
        }
    }

private:
    [[nodiscard]] static auto read(const ByteSource& source,
                                   const PhysicsImportSettings& settings,
                                   const ImportContext& context) -> std::expected<ImportedPhysics, ImportError>
    {
        if (context.cancelled())
        {
            return import_failure(ImportErrorCode::CANCELLED, "cancelled", source.path);
        }
        if (source.bytes.size() > context.limits.maximum_bytes)
        {
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED, std::format("{} bytes, more than the limit of {}", source.bytes.size(), context.limits.maximum_bytes),
                                  source.path);
        }
        if (!std::isfinite(settings.scale) || settings.scale <= 0.0F)
        {
            return import_failure(ImportErrorCode::INVALID_CONTENT, "a scale that is not a positive number", source.path);
        }
        // The .ele file beside the .node file.
        if (context.files == nullptr)
        {
            return import_failure(ImportErrorCode::INPUT_OUTPUT, "the .ele file beside it cannot be read without a FileSource", source.path);
        }
        const std::u8string stem = std::filesystem::path{std::u8string{source.path.begin(), source.path.end()}}.stem().generic_u8string();
        const std::string element_name = std::string{stem.begin(), stem.end()} + ".ele";
        const std::expected<std::pair<std::string, std::vector<std::byte>>, ImportError> element = context.files->read(element_name, source.path, context.limits);
        if (!element)
        {
            return std::unexpected(element.error());
        }
        const auto failure = [&](std::string_view file, std::size_t line, std::string_view problem) {
            return import_failure(ImportErrorCode::CORRUPT, std::format("{} line {}: {}", file, line, problem), source.path);
        };

        // The vertices: "<count> 3 <attributes> <markers>", then "<index> <x> <y> <z> ...".
        const auto nodes = tetgen_rows(source.bytes);
        if (nodes.empty() || nodes[0].second.size() < 2 || parse_number<std::uint32_t>(nodes[0].second[1]) != 3U)
        {
            return failure(".node", nodes.empty() ? 1 : nodes[0].first, "the header is not '<vertices> 3 <attributes> <markers>'");
        }
        const std::optional<std::uint64_t> vertex_count = parse_number<std::uint64_t>(nodes[0].second[0]);
        if (!vertex_count || *vertex_count + 1 != nodes.size() || *vertex_count < 4)
        {
            return failure(".node", nodes[0].first, "the vertex count disagrees with the rows (or is below 4)");
        }
        ImportedPhysics imported{};
        PhysicsShapeData& mesh = imported.shape;
        mesh.kind = PhysicsShapeKind::TETRAHEDRAL_MESH;
        std::optional<std::int64_t> base{};
        for (std::size_t row = 1; row < nodes.size(); ++row)
        {
            const auto& [line, words] = nodes[row];
            const std::optional<std::int64_t> index = words.empty() ? std::nullopt : parse_number<std::int64_t>(words[0]);
            if (words.size() < 4 || !index)
            {
                return failure(".node", line, "a vertex row is '<index> <x> <y> <z>'");
            }
            base = base ? base : index;
            if (*base > 1 || *index != *base + static_cast<std::int64_t>(row - 1))
            {
                return failure(".node", line, "vertex indices count from 0 or 1, in order");
            }
            std::array<float, 3> point{};
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                const std::optional<float> value = parse_number<float>(words[axis + 1]);
                if (!value || !std::isfinite(*value))
                {
                    return failure(".node", line, "a coordinate is not a finite number");
                }
                point[axis] = *value * settings.scale;
            }
            mesh.points.push_back(point);
        }

        // The tetrahedra: "<count> 4 <attributes>", then "<index> <a> <b> <c> <d> ...", oriented positively.
        if (context.cancelled())
        {
            return import_failure(ImportErrorCode::CANCELLED, "cancelled", source.path);
        }
        const auto elements = tetgen_rows(element->second);
        if (elements.empty() || elements[0].second.size() < 2 || parse_number<std::uint32_t>(elements[0].second[1]) != 4U)
        {
            return failure(".ele", elements.empty() ? 1 : elements[0].first, "the header is not '<tetrahedra> 4 <attributes>'");
        }
        const std::optional<std::uint64_t> tetrahedron_count = parse_number<std::uint64_t>(elements[0].second[0]);
        if (!tetrahedron_count || *tetrahedron_count + 1 != elements.size() || *tetrahedron_count == 0)
        {
            return failure(".ele", elements[0].first, "the tetrahedron count disagrees with the rows");
        }
        for (std::size_t row = 1; row < elements.size(); ++row)
        {
            const auto& [line, words] = elements[row];
            if (words.size() < 5)
            {
                return failure(".ele", line, "a tetrahedron row is '<index> <a> <b> <c> <d>'");
            }
            std::array<std::uint32_t, 4> tetrahedron{};
            for (std::size_t corner = 0; corner < 4; ++corner)
            {
                const std::optional<std::int64_t> index = parse_number<std::int64_t>(words[corner + 1]);
                if (!index || *index - *base < 0 || static_cast<std::uint64_t>(*index - *base) >= mesh.points.size())
                {
                    return failure(".ele", line, "a corner's index is out of range");
                }
                tetrahedron[corner] = static_cast<std::uint32_t>(*index - *base);
            }
            const auto corner = [&](std::size_t at) { return mesh.points[tetrahedron[at]]; };
            const auto edge = [&](std::size_t at, std::size_t axis) { return static_cast<double>(corner(at)[axis]) - corner(0)[axis]; };
            const double volume = edge(1, 0) * (edge(2, 1) * edge(3, 2) - edge(2, 2) * edge(3, 1)) - edge(1, 1) * (edge(2, 0) * edge(3, 2) - edge(2, 2) * edge(3, 0))
                                  + edge(1, 2) * (edge(2, 0) * edge(3, 1) - edge(2, 1) * edge(3, 0));
            if (volume < 0.0)
            {
                std::swap(tetrahedron[2], tetrahedron[3]);
            }
            mesh.tetrahedra.push_back(tetrahedron);
        }
        return imported;
    }
};

/// Recognizes `.gfxanim` and `.uiatlas` files.
class PrecookedFileImporter final : public PrecookedImporter
{
public:
    [[nodiscard]] auto information() const noexcept -> const ImporterInformation& override
    {
        return PRECOOKED_INFORMATION;
    }

    [[nodiscard]] auto probe(std::span<const std::byte> head,
                             std::string_view path) const noexcept -> ProbeResult override
    {
        // By their magic only (an extension without it is not theirs).
        return probe_by_information(PRECOOKED_INFORMATION, head, path) == ProbeResult::CERTAIN ? ProbeResult::CERTAIN : ProbeResult::NOT_THIS_FORMAT;
    }

    [[nodiscard]] auto import(const ByteSource& source,
                              const PrecookedImportSettings& /*settings*/,
                              const ImportContext& context) const noexcept -> std::expected<ImportedPrecooked, ImportError> override
    {
        try
        {
            if (context.cancelled())
            {
                return import_failure(ImportErrorCode::CANCELLED, "cancelled", source.path);
            }
            if (source.bytes.size() > context.limits.maximum_bytes)
            {
                return import_failure(ImportErrorCode::LIMIT_EXCEEDED, std::format("{} bytes, more than the limit of {}", source.bytes.size(), context.limits.maximum_bytes),
                                      source.path);
            }
            const std::string_view head{reinterpret_cast<const char*>(source.bytes.data()), std::min<std::size_t>(source.bytes.size(), 8)};
            if (head == ANIMATION_FILE_MAGIC)
            {
                // The header's total size (offset 24) is the file's.
                if (source.bytes.size() < 64 || load_little_endian<std::uint64_t>(source.bytes, 24) != source.bytes.size())
                {
                    return import_failure(ImportErrorCode::TRUNCATED, "a .gfxanim file shorter or longer than its header says", source.path);
                }
                return ImportedPrecooked{.type_name = std::string{ANIMATION_ASSET_TYPE_NAME}, .bytes = {source.bytes.begin(), source.bytes.end()}};
            }
            if (head == UI_ATLAS_FILE_MAGIC)
            {
                if (source.bytes.size() < UI_ATLAS_MINIMUM_BYTES)
                {
                    return import_failure(ImportErrorCode::TRUNCATED, "a .uiatlas file shorter than its header", source.path);
                }
                return ImportedPrecooked{.type_name = std::string{UI_ATLAS_ASSET_TYPE_NAME}, .bytes = {source.bytes.begin(), source.bytes.end()}};
            }
            return import_failure(ImportErrorCode::NOT_THIS_FORMAT, "neither a .gfxanim nor a .uiatlas file", source.path);
        }
        catch (const std::bad_alloc&)
        {
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED, "no memory for the file", source.path);
        }
    }

private:
    /// A `.uiatlas` header's size.
    static constexpr std::size_t UI_ATLAS_MINIMUM_BYTES = 64;
};

} // namespace

auto
precooked_type_name(std::span<const std::byte> bytes) noexcept -> std::optional<std::string_view>
{
    const std::string_view head{reinterpret_cast<const char*>(bytes.data()), std::min<std::size_t>(bytes.size(), 8)};
    if (head == ANIMATION_FILE_MAGIC)
    {
        return ANIMATION_ASSET_TYPE_NAME;
    }
    if (head == UI_ATLAS_FILE_MAGIC)
    {
        return UI_ATLAS_ASSET_TYPE_NAME;
    }
    return std::nullopt;
}

auto
make_tetgen_importer() -> std::unique_ptr<PhysicsImporter>
{
    return std::make_unique<TetgenImporter>();
}

auto
make_precooked_importer() -> std::unique_ptr<PrecookedImporter>
{
    return std::make_unique<PrecookedFileImporter>();
}

} // namespace gfx::assets
