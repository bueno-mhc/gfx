/// @file handles.cppm
/// @brief The handles and identities of the asset libraries.
///
/// - **AssetGuid**: the 128-bit stable identity of an asset, stored in cooked metadata and `.meta` sidecars; never a path
///   (paths change, GUIDs do not). Written "01234567-89ab-cdef-0123-456789abcdef" (`"..."_guid` after `using namespace
///   gfx::assets::literals;`, checked at compile time).
/// - **AssetHandle<Type>**: the weak, typed name of an asset in one AssetManager's table: Handle<AssetTag<Type>> from
///   gfx.core.handles (24-bit slot, 8-bit generation; a stale handle — its slot freed and reused — is detected by the
///   generation and resolves to the type's placeholder). AssetReference<Type> (gfx.assets.core) is the strong form.
///
/// A module that defines an asset type and uses its handle in its interface instantiates `gfx::Handle<AssetTag<Type>>`
/// explicitly, once (as this module does for UntypedAssetTag): GCC 16 fails to merge a handle instantiated by several
/// modules (CLAUDE.md §6, defect 13).
export module gfx.assets.handles;

import std;
export import gfx.core.handles;

export namespace gfx::assets
{

// ================================================================================================= Handles

/// @brief Tag of AssetHandle<Type>: named after the asset type (Type::ASSET_TYPE_NAME).
template<class Type>
struct AssetTag
{
    static constexpr std::string_view NAME = Type::ASSET_TYPE_NAME;
};

/// @brief Names an asset of type @p Type in an AssetManager (weak: it keeps nothing loaded).
template<class Type>
using AssetHandle = Handle<AssetTag<Type>>;

/// @brief Tag of UntypedAssetHandle.
struct UntypedAssetTag
{
    static constexpr std::string_view NAME = "Asset";
};

/// @brief Names an asset of any type (bundle members, debug views).
using UntypedAssetHandle = Handle<UntypedAssetTag>;

/// @brief Tag of IoFile.
struct IoFileTag
{
    static constexpr std::string_view NAME = "IoFile";
};

/// @brief Names a file opened by an IO backend.
using IoFile = Handle<IoFileTag>;

/// @brief Tag of MountHandle.
struct MountTag
{
    static constexpr std::string_view NAME = "Mount";
};

/// @brief Names a mount of a virtual filesystem.
using MountHandle = Handle<MountTag>;

/// @brief Tag of GpuBufferHandle.
struct GpuBufferTag
{
    static constexpr std::string_view NAME = "GpuBuffer";
};

/// @brief Names a GPU buffer a GpuSink made for an asset.
using GpuBufferHandle = Handle<GpuBufferTag>;

/// @brief Tag of GpuTextureHandle.
struct GpuTextureTag
{
    static constexpr std::string_view NAME = "GpuTexture";
};

/// @brief Names a GPU texture a GpuSink made for an asset.
using GpuTextureHandle = Handle<GpuTextureTag>;

/// @brief Tag of VirtualTextureHandle.
struct VirtualTextureTag
{
    static constexpr std::string_view NAME = "VirtualTexture";
};

/// @brief Names a virtual texture added to a VirtualTextureProvider.
using VirtualTextureHandle = Handle<VirtualTextureTag>;

/// @brief Tag of GeometryHandle.
struct GeometryTag
{
    static constexpr std::string_view NAME = "Geometry";
};

/// @brief Names a virtualized geometry added to a GeometryPageProvider.
using GeometryHandle = Handle<GeometryTag>;

// ================================================================================================= GUIDs

/// @brief The stable identity of an asset: 128 bits, the nil GUID (all zero) naming nothing.
class AssetGuid
{
public:
    /// @brief The nil GUID.
    constexpr AssetGuid() noexcept = default;

    /// @brief The GUID whose first 64 bits (the first 16 hexadecimal digits) are @p high and last 64 bits @p low.
    constexpr AssetGuid(std::uint64_t high,
                        std::uint64_t low) noexcept
        : m_high{high}
        , m_low{low}
    {
    }

    /// @brief Reads "01234567-89ab-cdef-0123-456789abcdef" (hyphens after the 8th, 12th, 16th and 20th digit) or the 32
    ///        digits alone, either case; std::nullopt for anything else.
    [[nodiscard]] static constexpr auto parse(std::string_view text) noexcept -> std::optional<AssetGuid>
    {
        // The hyphenated form has its hyphens at fixed places; the plain form has none.
        const bool hyphenated = text.size() == 36;
        if (!hyphenated && text.size() != 32)
        {
            return std::nullopt;
        }
        std::uint64_t words[2]{};
        std::size_t digits = 0;
        for (std::size_t position = 0; position < text.size(); ++position)
        {
            const char character = text[position];
            if (hyphenated && (position == 8 || position == 13 || position == 18 || position == 23))
            {
                if (character != '-')
                {
                    return std::nullopt;
                }
                continue;
            }
            std::uint64_t value = 0;
            if (character >= '0' && character <= '9')
            {
                value = static_cast<std::uint64_t>(character - '0');
            }
            else if (character >= 'a' && character <= 'f')
            {
                value = static_cast<std::uint64_t>(character - 'a' + 10);
            }
            else if (character >= 'A' && character <= 'F')
            {
                value = static_cast<std::uint64_t>(character - 'A' + 10);
            }
            else
            {
                return std::nullopt;
            }
            words[digits / 16] = (words[digits / 16] << 4U) | value;
            ++digits;
        }
        return AssetGuid{words[0], words[1]};
    }

    /// @brief The first 64 bits.
    [[nodiscard]] constexpr auto high() const noexcept -> std::uint64_t
    {
        return m_high;
    }

    /// @brief The last 64 bits.
    [[nodiscard]] constexpr auto low() const noexcept -> std::uint64_t
    {
        return m_low;
    }

    /// @brief Whether it names something (is not the nil GUID).
    [[nodiscard]] constexpr auto is_valid() const noexcept -> bool
    {
        return (m_high | m_low) != 0;
    }

    /// @brief Same as is_valid().
    [[nodiscard]] constexpr explicit operator bool() const noexcept
    {
        return is_valid();
    }

    /// @brief GUIDs compare as 128-bit numbers.
    [[nodiscard]] constexpr auto operator<=>(const AssetGuid&) const noexcept = default;

private:
    std::uint64_t m_high = 0;
    std::uint64_t m_low = 0;
};

namespace literals
{

/// Called by `_guid` on malformed text: not constexpr, so the literal fails to compile with this name in the message.
inline void
asset_guid_literal_is_not_a_guid() noexcept
{
}

/// @brief A GUID checked at compile time: `"01234567-89ab-cdef-0123-456789abcdef"_guid`.
consteval auto
operator""_guid(const char* text,
                std::size_t length) -> AssetGuid
{
    const std::optional<AssetGuid> guid = AssetGuid::parse(std::string_view{text, length});
    if (!guid)
    {
        asset_guid_literal_is_not_a_guid();
    }
    return guid.value_or(AssetGuid{});
}

} // namespace literals

} // namespace gfx::assets

/// @brief Hashes a GUID (its two halves mixed), so GUIDs can key unordered containers.
template<>
struct std::hash<gfx::assets::AssetGuid>
{
    [[nodiscard]] auto operator()(const gfx::assets::AssetGuid& guid) const noexcept -> std::size_t
    {
        std::uint64_t value = guid.high() ^ (guid.low() * 0x9E3779B97F4A7C15ULL);
        value ^= value >> 31U;
        value *= 0xBF58476D1CE4E5B9ULL;
        value ^= value >> 29U;
        return static_cast<std::size_t>(value);
    }
};

/// @brief Formats a GUID as "01234567-89ab-cdef-0123-456789abcdef".
template<>
struct std::formatter<gfx::assets::AssetGuid, char> : std::formatter<std::string_view, char>
{
    template<class FormatContext>
    auto format(const gfx::assets::AssetGuid& guid, FormatContext& context) const -> FormatContext::iterator
    {
        // The canonical 8-4-4-4-12 grouping of the 32 hexadecimal digits.
        const std::string text = std::format("{:08x}-{:04x}-{:04x}-{:04x}-{:012x}", guid.high() >> 32U, (guid.high() >> 16U) & 0xFFFFU,
                                             guid.high() & 0xFFFFU, guid.low() >> 48U, guid.low() & 0xFFFFFFFFFFFFULL);
        return std::formatter<std::string_view, char>::format(text, context);
    }
};

// The untyped asset handle instantiated here, once (CLAUDE.md §6, defect 13).
template class gfx::Handle<gfx::assets::UntypedAssetTag>;
template class gfx::Handle<gfx::assets::IoFileTag>;
template class gfx::Handle<gfx::assets::MountTag>;
template class gfx::Handle<gfx::assets::GpuBufferTag>;
template class gfx::Handle<gfx::assets::GpuTextureTag>;
template class gfx::Handle<gfx::assets::VirtualTextureTag>;
template class gfx::Handle<gfx::assets::GeometryTag>;
