/// @file enums.cppm
/// @brief Every enumeration and constant of the gfx asset libraries (the runtime, and later its storage, pipeline, pillars,
///        bridges and cooker: one file for all). No other file of these libraries defines either; the enumeration
///        machinery (traits, verification, bitmask operators, spelling and parsing) comes from gfx.core.enums, which this
///        module re-exports. Design: docs/asset-manager-design.md.
///
/// Conventions: enumerators and constants use SCREAMING_SNAKE_CASE and full words; names that platform headers define as
/// macros are avoided, which a CTest test checks.
export module gfx.assets.enums;

import std;
export import gfx.core.enums;

export namespace gfx::assets
{

// The bitmask operators and helpers of gfx, found by argument-dependent lookup for the bitmask enumerations of this
// namespace too.
using gfx::operator|;
using gfx::operator&;
using gfx::operator^;
using gfx::operator~;
using gfx::operator|=;
using gfx::operator&=;
using gfx::operator^=;
using gfx::has_all;
using gfx::has_any;
using gfx::is_empty;
using gfx::to_string;

// =================================================================================================
// Enumerations
// =================================================================================================

/// @brief A part of the asset libraries: errors and log records name it ("[gfx::assets::CORE] ...").
enum class AssetSubsystem : std::uint8_t
{
    CORE,            ///< The asset table, the registry of types, requests, references, bundles, the pump.
    STORAGE,         ///< The virtual filesystem, packs, IO backends, compression, checksums.
    PIPELINE,        ///< The stages between a request and a published asset, budgets, dependencies.
    RESIDENCY,       ///< Budgets, eviction, the residency governor.
    VIRTUAL_TEXTURE, ///< Virtual textures: tiles, page tables, feedback.
    GEOMETRY,        ///< Virtualized geometry: cluster hierarchies, pages.
    WORLD,           ///< World streaming: cells, streaming sources, activation.
    IMPORT,          ///< Importers, encoders, the cooker.
    GRAPHICS,        ///< The bridge to the graphics library (the GPU sink).
    PHYSICS,         ///< The bridge to the physics library (physics data, cell activation).
};

/// @brief Where an asset is between its request and its release. A reader sees each state published by the owning
///        thread's pump() (or, for READING and DECODING, by the worker that runs its job).
enum class AssetState : std::uint8_t
{
    UNLOADED,  ///< Not requested, released and evicted, or the handle is stale (its slot holds another asset now).
    QUEUED,    ///< Requested; waiting for the pump to start its job.
    READING,   ///< Its job is reading the cooked bytes.
    DECODING,  ///< Its job is turning the bytes into the asset.
    UPLOADING, ///< Its GPU part is being uploaded (types with one, from the pipeline phase on).
    READY,     ///< Published: get() returns it.
    LOAD_FAILED, ///< It could not be loaded (error() says why): get() returns the type's placeholder.
    EVICTING,  ///< Unreferenced and evicted: its memory is freed a few frames later.
};

/// @brief How urgently a request is served: requests of a more urgent class start first. Smaller values are more urgent.
enum class RequestPriority : std::uint8_t
{
    CRITICAL, ///< Needed now (what a frame cannot be drawn without).
    HIGH,     ///< Needed soon (visible detail, virtual-texture tiles).
    NORMAL,   ///< The default.
    LOW,      ///< Wanted, not urgent.
    PREFETCH, ///< Speculative: may be needed later; evicted first.
};

/// @brief Why an asset failed (or a request could not be honored). Values, not exceptions: failures are the asset's
///        state, and its consumers get the placeholder.
enum class AssetErrorCode : std::uint8_t
{
    NONE,                ///< No error.
    NOT_FOUND,           ///< The source has no asset with that GUID and variant.
    WRONG_TYPE,          ///< The source's asset is of another type than the one requested.
    UNSUPPORTED_VERSION, ///< The cooked format version is outside the range the type accepts: cook it again.
    READ_FAILED,         ///< The bytes could not be read (an IO error).
    CORRUPT,             ///< The bytes are damaged (a checksum, a size or a structure does not match).
    DECODE_FAILED,       ///< The type's decoder refused the bytes or threw.
    OUT_OF_MEMORY,       ///< Memory for the asset could not be allocated.
    LIMIT_EXCEEDED,      ///< A size or count is above a configured limit.
    CANCELLED,           ///< The request was dropped before it was served.
    CAPACITY_EXCEEDED,   ///< The asset table is full (AssetManagerConfiguration::maximum_assets).
};

// =================================================================================================
// Constants
// =================================================================================================

/// @brief Bytes of a cache line: counters, queue heads and tails written by different threads are this far apart.
inline constexpr std::size_t CACHE_LINE_BYTES = 64;

/// @brief Shards of a ShardedCounter: threads add to their own shard (no cache line bounces between cores).
inline constexpr std::uint32_t ASSET_COUNTER_SHARDS = 32;

/// @brief Asset types a manager can register (a slot stores its type in 8 bits).
inline constexpr std::uint32_t MAXIMUM_ASSET_TYPES = 64;

/// @brief "No type": the type index of a free slot.
inline constexpr std::uint8_t NO_ASSET_TYPE = 0xFF;

/// @brief Slots of the asset table allocated together (a chunk holds the hot words, counts and cold fields of as many
///        assets: the table grows by chunks and never moves a slot).
inline constexpr std::uint32_t ASSET_TABLE_CHUNK_SLOTS = 4096;

/// @brief Largest number of slots: a handle has 24 bits of slot index.
inline constexpr std::uint32_t MAXIMUM_ASSET_SLOTS = 1U << 24U;

/// @brief Payloads of one asset type allocated together (a type's payloads never move either).
inline constexpr std::uint32_t ASSET_PAYLOAD_CHUNK_ITEMS = 256;

/// @brief "No payload": the payload index of a slot whose asset holds none (queued, failed, evicted).
inline constexpr std::uint32_t NO_ASSET_PAYLOAD = 0xFFFFFFFFU;

/// @brief "No index": the end of an intrusive list or stack of slot indices.
inline constexpr std::uint32_t NO_ASSET_INDEX = 0xFFFFFFFFU;

/// @brief Default AssetManagerConfiguration::maximum_assets: live and cached assets at once.
inline constexpr std::uint32_t DEFAULT_MAXIMUM_ASSETS = 65536;

/// @brief Default AssetManagerConfiguration::reclamation_frames: frames between an asset's eviction and the reuse of its
///        memory and slot (a pointer get() returned stays valid until the end of the frame it was taken in).
inline constexpr std::uint32_t DEFAULT_RECLAMATION_FRAMES = 2;

/// @brief Entries a source may number (SourceLocation::entry): the manager keeps one slot word per entry.
inline constexpr std::uint32_t MAXIMUM_ASSET_SOURCE_ENTRIES = 1U << 24U;

/// @brief Payload-size limit of an asset type (larger types keep their data behind a pointer or a span).
inline constexpr std::uint32_t MAXIMUM_ASSET_PAYLOAD_BYTES = 1U << 16U;

} // namespace gfx::assets

// =================================================================================================
// Enumeration descriptions
// =================================================================================================
export namespace gfx
{

template<>
struct EnumerationTraits<assets::AssetSubsystem>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::string_view BACKEND_LIBRARY = "gfx::assets"; ///< Errors name these "gfx::assets::<NAME>".
    static constexpr std::array NAMES{
        EnumeratorName{assets::AssetSubsystem::CORE, "CORE"},
        EnumeratorName{assets::AssetSubsystem::STORAGE, "STORAGE"},
        EnumeratorName{assets::AssetSubsystem::PIPELINE, "PIPELINE"},
        EnumeratorName{assets::AssetSubsystem::RESIDENCY, "RESIDENCY"},
        EnumeratorName{assets::AssetSubsystem::VIRTUAL_TEXTURE, "VIRTUAL_TEXTURE"},
        EnumeratorName{assets::AssetSubsystem::GEOMETRY, "GEOMETRY"},
        EnumeratorName{assets::AssetSubsystem::WORLD, "WORLD"},
        EnumeratorName{assets::AssetSubsystem::IMPORT, "IMPORT"},
        EnumeratorName{assets::AssetSubsystem::GRAPHICS, "GRAPHICS"},
        EnumeratorName{assets::AssetSubsystem::PHYSICS, "PHYSICS"},
    };
};

template<>
struct EnumerationTraits<assets::AssetState>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::AssetState::UNLOADED, "UNLOADED"},
        EnumeratorName{assets::AssetState::QUEUED, "QUEUED"},
        EnumeratorName{assets::AssetState::READING, "READING"},
        EnumeratorName{assets::AssetState::DECODING, "DECODING"},
        EnumeratorName{assets::AssetState::UPLOADING, "UPLOADING"},
        EnumeratorName{assets::AssetState::READY, "READY"},
        EnumeratorName{assets::AssetState::LOAD_FAILED, "LOAD_FAILED"},
        EnumeratorName{assets::AssetState::EVICTING, "EVICTING"},
    };
};

template<>
struct EnumerationTraits<assets::RequestPriority>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::RequestPriority::CRITICAL, "CRITICAL"},
        EnumeratorName{assets::RequestPriority::HIGH, "HIGH"},
        EnumeratorName{assets::RequestPriority::NORMAL, "NORMAL"},
        EnumeratorName{assets::RequestPriority::LOW, "LOW"},
        EnumeratorName{assets::RequestPriority::PREFETCH, "PREFETCH"},
    };
};

template<>
struct EnumerationTraits<assets::AssetErrorCode>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::AssetErrorCode::NONE, "NONE"},
        EnumeratorName{assets::AssetErrorCode::NOT_FOUND, "NOT_FOUND"},
        EnumeratorName{assets::AssetErrorCode::WRONG_TYPE, "WRONG_TYPE"},
        EnumeratorName{assets::AssetErrorCode::UNSUPPORTED_VERSION, "UNSUPPORTED_VERSION"},
        EnumeratorName{assets::AssetErrorCode::READ_FAILED, "READ_FAILED"},
        EnumeratorName{assets::AssetErrorCode::CORRUPT, "CORRUPT"},
        EnumeratorName{assets::AssetErrorCode::DECODE_FAILED, "DECODE_FAILED"},
        EnumeratorName{assets::AssetErrorCode::OUT_OF_MEMORY, "OUT_OF_MEMORY"},
        EnumeratorName{assets::AssetErrorCode::LIMIT_EXCEEDED, "LIMIT_EXCEEDED"},
        EnumeratorName{assets::AssetErrorCode::CANCELLED, "CANCELLED"},
        EnumeratorName{assets::AssetErrorCode::CAPACITY_EXCEEDED, "CAPACITY_EXCEEDED"},
    };
};

} // namespace gfx

namespace gfx::enumeration_verification
{

static_assert(verify<assets::AssetSubsystem>(), "EnumerationTraits<assets::AssetSubsystem>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::AssetState>(), "EnumerationTraits<assets::AssetState>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::RequestPriority>(), "EnumerationTraits<assets::RequestPriority>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::AssetErrorCode>(), "EnumerationTraits<assets::AssetErrorCode>::NAMES is out of sync with the enumeration");

} // namespace gfx::enumeration_verification
