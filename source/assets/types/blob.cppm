/// @file blob.cppm
/// @brief BlobAsset: bytes of a schema the application knows. Cooked as a 24-byte header (magic "GBLB", version, flags,
///        schema id, size) followed by the bytes.
export module gfx.assets.types:blob;

import std;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;
import gfx.assets.core;

export namespace gfx::assets
{

/// @brief The id of the schema named @p name (FNV-1a 64; 0 is reserved for "no schema").
[[nodiscard]] constexpr auto
blob_schema(std::string_view name) noexcept -> std::uint64_t
{
    if (name.empty())
    {
        return 0;
    }
    std::uint64_t hash = 0xCBF29CE484222325ULL;
    for (const char character : name)
    {
        hash ^= static_cast<std::uint8_t>(character);
        hash *= 0x100000001B3ULL;
    }
    return hash;
}

/// @brief Bytes of a schema the application knows.
struct BlobAsset
{
    static constexpr std::string_view ASSET_TYPE_NAME = "Blob";

    std::uint64_t schema = 0;      ///< blob_schema() of its schema's name (0: none).
    std::vector<std::byte> bytes{}; ///< Its bytes.

    /// @brief Reads a cooked blob (CORRUPT when the header or the size is wrong).
    static auto decode(const DecodeInput& input) -> std::expected<BlobAsset, AssetError>;

    /// @brief An empty blob.
    static auto placeholder() -> BlobAsset
    {
        return BlobAsset{};
    }

    /// @brief The memory it holds.
    [[nodiscard]] auto memory_bytes() const noexcept -> std::uint64_t
    {
        return sizeof(BlobAsset) + bytes.capacity();
    }
};

/// @brief The cooked bytes of a blob of schema @p schema holding @p bytes.
[[nodiscard]] auto write_blob(std::uint64_t schema,
                              std::span<const std::byte> bytes) -> std::vector<std::byte>;

} // namespace gfx::assets

// The type's handle instantiated once (CLAUDE.md §6, defect 13).
template class gfx::Handle<gfx::assets::AssetTag<gfx::assets::BlobAsset>>;
