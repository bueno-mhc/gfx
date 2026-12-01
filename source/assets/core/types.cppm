/// @file types.cppm
/// @brief Asset types: what a type provides (the AssetType concept), its identity (AssetTypeId, a hash of its name: the
///        cooked type id), the input of its decoder, its registration options, and the type-erased operations the manager
///        keeps per type (decode in place, destroy, make the placeholder).
///
/// An asset type is a C++ type with a name, a decoder from cooked bytes and a placeholder:
/// @code
/// struct Blob
/// {
///     static constexpr std::string_view ASSET_TYPE_NAME = "Blob";
///     static auto decode(const DecodeInput& input) -> std::expected<Blob, AssetError>;  // any thread, no global state
///     static auto placeholder() -> Blob;                                               // what get() returns until READY
///     std::vector<std::byte> bytes;
/// };
/// manager.register_type<Blob>();
/// @endcode
/// Decoders are pure functions of their input (any worker thread may run them, several at once); they report bad input as
/// an AssetError and may throw (std::bad_alloc becomes OUT_OF_MEMORY, anything else DECODE_FAILED).
///
/// Optional members a type may have (detected): `upload(GpuUploadContext&) noexcept -> UploadResult` and
/// `release_gpu(GpuSink&) noexcept` (its GPU part, made on the owning thread until upload() returns DONE: the asset is READY
/// once those copies are done on the GPU), `memory_bytes() const noexcept` (the CPU memory it holds, counted against the CPU
/// budgets; the cooked size otherwise).
export module gfx.assets.core:types;

import std;
import gfx.assets.enums;
import gfx.assets.handles;
import gfx.assets.errors;
import :gpu;

export namespace gfx::assets
{

/// @brief The identity of an asset type: the 64-bit FNV-1a hash of its name, which cooked data stores.
class AssetTypeId
{
public:
    /// @brief "No type".
    constexpr AssetTypeId() noexcept = default;

    /// @brief The type id @p value (as cooked data stores it).
    constexpr explicit AssetTypeId(std::uint64_t value) noexcept
        : m_value{value}
    {
    }

    /// @brief The id of the type named @p name.
    [[nodiscard]] static constexpr auto from_name(std::string_view name) noexcept -> AssetTypeId
    {
        std::uint64_t hash = 0xCBF29CE484222325ULL;
        for (const char character : name)
        {
            hash ^= static_cast<std::uint8_t>(character);
            hash *= 0x100000001B3ULL;
        }
        return AssetTypeId{hash};
    }

    /// @brief The 64-bit value.
    [[nodiscard]] constexpr auto value() const noexcept -> std::uint64_t
    {
        return m_value;
    }

    /// @brief Whether it names a type.
    [[nodiscard]] constexpr auto is_valid() const noexcept -> bool
    {
        return m_value != 0;
    }

    [[nodiscard]] constexpr auto operator<=>(const AssetTypeId&) const noexcept = default;

private:
    std::uint64_t m_value = 0;
};

/// @brief What a decoder gets: the cooked bytes (valid during the call only) and what they are.
struct DecodeInput
{
    std::span<const std::byte> bytes{}; ///< The cooked bytes.
    AssetGuid guid{};                   ///< The asset.
    std::uint32_t variant = 0;          ///< The variant requested.
    std::uint16_t version = 0;          ///< The cooked format's version (within the type's accepted range).
    std::span<const UntypedAssetHandle> dependencies{}; ///< The handles of what it depends on, in the order the source lists
                                                        ///< them (keep them, do not resolve them here: they may not be READY).
};

/// @brief A type the asset manager can load: a name, a decoder from cooked bytes, a placeholder; nothrow move and
///        destruction (payloads are constructed in place by workers and destroyed by the owning thread).
template<class Type>
concept AssetType = requires(const DecodeInput& input) {
    { Type::ASSET_TYPE_NAME } -> std::convertible_to<std::string_view>;
    { Type::decode(input) } -> std::same_as<std::expected<Type, AssetError>>;
    { Type::placeholder() } -> std::same_as<Type>;
} && std::is_nothrow_move_constructible_v<Type> && std::is_nothrow_destructible_v<Type> && (sizeof(Type) <= MAXIMUM_ASSET_PAYLOAD_BYTES);

/// @brief An asset type with a GPU part (see the file's description).
template<class Type>
concept GpuAssetType = AssetType<Type> && requires(Type& asset, GpuUploadContext& context, GpuSink& sink) {
    { asset.upload(context) } noexcept -> std::same_as<UploadResult>;
    { asset.release_gpu(sink) } noexcept;
};

/// @brief An asset type telling how much CPU memory a value holds.
template<class Type>
concept MeasuredAssetType = AssetType<Type> && requires(const Type& asset) {
    { asset.memory_bytes() } noexcept -> std::convertible_to<std::uint64_t>;
};

/// @brief The id of asset type @p Type.
template<AssetType Type>
[[nodiscard]] consteval auto
asset_type_id() noexcept -> AssetTypeId
{
    return AssetTypeId::from_name(Type::ASSET_TYPE_NAME);
}

/// @brief How a type is registered.
struct AssetTypeOptions
{
    std::uint16_t minimum_version = 0;      ///< Oldest cooked format version accepted.
    std::uint16_t maximum_version = 0xFFFF; ///< Newest cooked format version accepted.
    std::uint32_t initial_capacity = 0;     ///< Payloads allocated at registration (more are added by chunks as needed).
    std::uint64_t cpu_budget = 0;           ///< CPU memory its assets may hold (0: only the manager's budget applies).
    std::uint64_t gpu_budget = 0;           ///< GPU memory its assets may hold (0: only the manager's budget applies).
};

/// @brief Uploads a payload's GPU part (AssetTypeOperations::upload).
using UploadFunction = auto (*)(void* payload, GpuUploadContext& context) noexcept -> UploadResult;

/// @brief Releases a payload's GPU part (AssetTypeOperations::release_gpu).
using ReleaseGpuFunction = void (*)(void* payload, GpuSink& sink) noexcept;

/// @brief The CPU memory a payload holds (AssetTypeOperations::memory_bytes).
using MemoryBytesFunction = auto (*)(const void* payload) noexcept -> std::uint64_t;

/// @brief A type's operations, type-erased (asset_type_operations<Type>() makes them).
struct AssetTypeOperations
{
    std::string_view name{};     ///< Type::ASSET_TYPE_NAME.
    AssetTypeId id{};            ///< asset_type_id<Type>().
    std::uint32_t size = 0;      ///< sizeof(Type).
    std::uint32_t alignment = 0; ///< alignof(Type).

    /// Decodes @p input into a Type constructed at @p destination; NONE on success (nothing constructed otherwise).
    auto (*decode)(const DecodeInput& input, void* destination) noexcept -> AssetError = nullptr;

    /// Destroys the Type at @p payload.
    void (*destroy)(void* payload) noexcept = nullptr;

    /// Constructs the placeholder at @p destination (at registration; may throw).
    void (*make_placeholder)(void* destination) = nullptr;

    /// Uploads the Type at @p payload (owning thread); nullptr for types without a GPU part.
    UploadFunction upload = nullptr;

    /// Releases the GPU part of the Type at @p payload (owning thread); nullptr for types without a GPU part.
    ReleaseGpuFunction release_gpu = nullptr;

    /// The CPU memory the Type at @p payload holds; nullptr: count its cooked size.
    MemoryBytesFunction memory_bytes = nullptr;
};

/// @brief The operations of asset type @p Type.
template<AssetType Type>
[[nodiscard]] constexpr auto
asset_type_operations() noexcept -> AssetTypeOperations
{
    return AssetTypeOperations{
        .name = Type::ASSET_TYPE_NAME,
        .id = asset_type_id<Type>(),
        .size = static_cast<std::uint32_t>(sizeof(Type)),
        .alignment = static_cast<std::uint32_t>(alignof(Type)),
        .decode = [](const DecodeInput& input, void* destination) noexcept -> AssetError
        {
            // The decoder's value moved into place; its refusals and exceptions become the asset's error.
            try
            {
                std::expected<Type, AssetError> decoded = Type::decode(input);
                if (!decoded)
                {
                    AssetError error = decoded.error();
                    if (error.code == AssetErrorCode::NONE)
                    {
                        error.code = AssetErrorCode::DECODE_FAILED;
                    }
                    error.guid = input.guid;
                    return error;
                }
                ::new (destination) Type(std::move(*decoded));
                return AssetError{};
            }
            catch (const std::bad_alloc&)
            {
                return AssetError{.code = AssetErrorCode::OUT_OF_MEMORY, .message = "the decoder ran out of memory", .guid = input.guid};
            }
            catch (...)
            {
                return AssetError{.code = AssetErrorCode::DECODE_FAILED, .message = "the decoder threw an exception", .guid = input.guid};
            }
        },
        .destroy = [](void* payload) noexcept { static_cast<Type*>(payload)->~Type(); },
        .make_placeholder = [](void* destination) { ::new (destination) Type(Type::placeholder()); },
        .upload = [] -> UploadFunction
        {
            if constexpr (GpuAssetType<Type>)
            {
                return [](void* payload, GpuUploadContext& context) noexcept -> UploadResult { return static_cast<Type*>(payload)->upload(context); };
            }
            else
            {
                return nullptr;
            }
        }(),
        .release_gpu = [] -> ReleaseGpuFunction
        {
            if constexpr (GpuAssetType<Type>)
            {
                return [](void* payload, GpuSink& sink) noexcept { static_cast<Type*>(payload)->release_gpu(sink); };
            }
            else
            {
                return nullptr;
            }
        }(),
        .memory_bytes = [] -> MemoryBytesFunction
        {
            if constexpr (MeasuredAssetType<Type>)
            {
                return [](const void* payload) noexcept -> std::uint64_t { return static_cast<const Type*>(payload)->memory_bytes(); };
            }
            else
            {
                return nullptr;
            }
        }(),
    };
}

} // namespace gfx::assets
