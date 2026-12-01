// blob.json (canonical JSON through nlohmann/json) and blob.binary (bytes as they are).
module;

#include "json_canonical.hpp"

module gfx.assets.import;

import std;
import gfx.core.types;
import gfx.assets.enums;

namespace gfx::assets
{

namespace
{

constexpr std::array<std::string_view, 1> JSON_EXTENSIONS{".json"};
constexpr std::array<std::string_view, 1> BINARY_EXTENSIONS{".bin"};

constexpr ImporterInformation JSON_INFORMATION{
    .identifier = "blob.json",
    .kind = ImportKind::BLOB,
    .version = Version{.major = 1, .minor = 0, .patch = 0},
    .library = "nlohmann/json",
    .library_version = "3.12.0",
    .license = "MIT",
    .extensions = JSON_EXTENSIONS,
    .magics = {},
    .capabilities = ImporterCapability::THREAD_SAFE,
};

constexpr ImporterInformation BINARY_INFORMATION{
    .identifier = "blob.binary",
    .kind = ImportKind::BLOB,
    .version = Version{.major = 1, .minor = 0, .patch = 0},
    .library = "",
    .library_version = "",
    .license = "MIT",
    .extensions = BINARY_EXTENSIONS,
    .magics = {},
    .capabilities = ImporterCapability::THREAD_SAFE,
};

/// JSON documents, made canonical.
class JsonBlobImporter final : public BlobImporter
{
public:
    [[nodiscard]] auto information() const noexcept -> const ImporterInformation& override
    {
        return JSON_INFORMATION;
    }

    [[nodiscard]] auto import(const ByteSource& source,
                              const BlobImportSettings& settings,
                              const ImportContext& context) const noexcept -> std::expected<ImportedBlob, ImportError> override
    {
        try
        {
            if (context.cancelled())
            {
                return import_failure(ImportErrorCode::CANCELLED, "cancelled", source.path);
            }
            if (source.bytes.size() > context.limits.maximum_bytes)
            {
                return import_failure(ImportErrorCode::LIMIT_EXCEEDED, "the document is larger than the limit", source.path);
            }
            ImportedBlob blob{.schema = blob_schema(settings.schema)};
            std::array<char, 512> error{};
            const int result = gfx_canonical_json(
                reinterpret_cast<const char*>(source.bytes.data()), source.bytes.size(), context.limits.maximum_nesting, &blob,
                [](void* target, const char* bytes, unsigned long long count)
                {
                    auto& filled = *static_cast<ImportedBlob*>(target);
                    const auto* first = reinterpret_cast<const std::byte*>(bytes);
                    filled.bytes.assign(first, first + count);
                },
                error.data(), error.size());
            if (result == 2)
            {
                return import_failure(ImportErrorCode::LIMIT_EXCEEDED, error.data(), source.path);
            }
            if (result != 0)
            {
                const bool empty = std::ranges::all_of(source.bytes, [](std::byte byte) { return std::isspace(std::to_integer<int>(byte)) != 0; });
                return import_failure(empty ? ImportErrorCode::TRUNCATED : ImportErrorCode::CORRUPT, std::format("not JSON: {}", error.data()), source.path);
            }
            return blob;
        }
        catch (const std::bad_alloc&)
        {
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED, "no memory for the document", source.path);
        }
        catch (...)
        {
            return import_failure(ImportErrorCode::INTERNAL, "the document could not be imported", source.path);
        }
    }
};

/// Bytes as they are.
class BinaryBlobImporter final : public BlobImporter
{
public:
    [[nodiscard]] auto information() const noexcept -> const ImporterInformation& override
    {
        return BINARY_INFORMATION;
    }

    [[nodiscard]] auto import(const ByteSource& source,
                              const BlobImportSettings& settings,
                              const ImportContext& context) const noexcept -> std::expected<ImportedBlob, ImportError> override
    {
        try
        {
            if (context.cancelled())
            {
                return import_failure(ImportErrorCode::CANCELLED, "cancelled", source.path);
            }
            if (source.bytes.size() > context.limits.maximum_bytes)
            {
                return import_failure(ImportErrorCode::LIMIT_EXCEEDED, "the blob is larger than the limit", source.path);
            }
            return ImportedBlob{.schema = blob_schema(settings.schema), .bytes = {source.bytes.begin(), source.bytes.end()}};
        }
        catch (...)
        {
            return import_failure(ImportErrorCode::LIMIT_EXCEEDED, "no memory for the blob", source.path);
        }
    }
};

} // namespace

auto
make_json_blob_importer() -> std::unique_ptr<BlobImporter>
{
    return std::make_unique<JsonBlobImporter>();
}

auto
make_binary_blob_importer() -> std::unique_ptr<BlobImporter>
{
    return std::make_unique<BinaryBlobImporter>();
}

} // namespace gfx::assets
