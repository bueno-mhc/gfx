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
    DEPENDENCY_FAILED,   ///< A hard dependency failed (or could not be requested): the asset cannot be used.
    DEPENDENCY_DEPTH,    ///< Its chain of hard dependencies is deeper than MAXIMUM_DEPENDENCY_DEPTH (a cycle, most likely).
    UPLOAD_FAILED,       ///< Its GPU part could not be made or uploaded.
};

/// @brief How the bytes of a pack chunk are stored. The values are stored in packs (docs/asset-formats.md): never renumbered.
enum class CompressionKind : std::uint8_t
{
    NONE = 0, ///< As they are.
    ZSTD = 1, ///< zstd (cold data: the best ratio).
    LZ4 = 2,  ///< LZ4 (latency-critical data: the fastest decompression).
};

/// @brief A section of a pack's metadata. The values are stored in packs: new kinds are appended, never renumbered; a
///        reader skips optional kinds it does not know and refuses required ones.
enum class PackSection : std::uint32_t
{
    ENTRIES = 0,    ///< The entries (assets), sorted by GUID then variant.
    CHUNKS = 1,     ///< The chunks of every entry, entry after entry.
    PATHS = 2,      ///< Source paths of the entries (each a 16-bit length then its UTF-8 bytes).
    PATH_INDEX = 3,         ///< Hashes of the normalized paths, sorted, with their entries.
    DEPENDENCIES = 4,       ///< Dependency records (GUID, variant, flags), entry after entry.
    DEPENDENCY_RANGES = 5,  ///< Per entry (in the entries' order): its first dependency record and their count (CSR).
};

/// @brief Properties of a pack section. Bitmask; stored in packs.
enum class PackSectionFlag : std::uint32_t
{
    NONE = 0,           ///< No flag.
    REQUIRED = 1U << 0, ///< A reader that does not know the section's kind must refuse the pack.
};

/// @brief Problem PackView::parse() found in a pack.
enum class PackProblem : std::uint8_t
{
    TRUNCATED,                  ///< Shorter than its header or than the sizes its header gives.
    BAD_MAGIC,                  ///< Does not start with PACK_MAGIC: not a pack.
    UNSUPPORTED_VERSION,        ///< Its major version is not PACK_VERSION_MAJOR: cook it again.
    WRONG_ENDIANNESS,           ///< The endianness tag reads differently: written big-endian.
    HEADER_CHECKSUM_MISMATCH,   ///< The header's checksum does not match.
    METADATA_CHECKSUM_MISMATCH, ///< The metadata's checksum does not match.
    SECTION_OUT_OF_BOUNDS,      ///< A section (or the section table) lies outside the metadata.
    DUPLICATE_SECTION,          ///< A section appears twice.
    MISSING_SECTION,            ///< A section the pack needs is absent.
    UNKNOWN_REQUIRED_SECTION,   ///< A required section of a kind this reader does not know.
    MALFORMED_SECTION,          ///< A section's content is inconsistent (sizes, order, references, limits).
};

/// @brief Why a path was refused by the virtual filesystem (untrusted input: mods, downloaded packs).
enum class PathProblem : std::uint8_t
{
    EMPTY,             ///< Nothing left once normalized.
    TOO_LONG,          ///< Longer than MAXIMUM_ASSET_PATH_BYTES.
    INVALID_UTF8,      ///< Not valid UTF-8.
    ROOTED,            ///< Starts at a root ("/a", "\\server\share").
    DRIVE_LETTER,      ///< Names a drive ("C:").
    PARENT_REFERENCE,  ///< Contains "..": paths may not leave their mount.
    CONTROL_CHARACTER, ///< Contains a control character (below U+0020) or one of < > : " | ? *.
};

/// @brief An IO backend: how reads reach the files.
enum class IoBackendKind : std::uint8_t
{
    COMPLETION_PORT, ///< Overlapped reads on an IO completion port (Windows), unbuffered when aligned.
    THREAD_POOL,     ///< Positional reads on a pool of threads (portable).
    FAULT_INJECTING, ///< Wraps another backend and injects errors, damage and latency (tests).
};

/// @brief How a file is opened for reading. Bitmask.
enum class IoOpenFlag : std::uint32_t
{
    NONE = 0,             ///< Buffered by the operating system.
    UNBUFFERED = 1U << 0, ///< Around the operating system's cache (offsets, sizes and buffers aligned to the sector size).
};

/// @brief What a mount of the virtual filesystem holds.
enum class MountKind : std::uint8_t
{
    PACK,      ///< An asset pack (.gfxpack): entries by GUID and by path.
    DIRECTORY, ///< A directory of loose files (development): by path only.
};

/// @brief How a mounted pack's bytes are reached.
enum class MountAccess : std::uint8_t
{
    READ,   ///< Read through the operating system (unbuffered when MountDescription::unbuffered).
    MAPPED, ///< Mapped into memory (small, read-mostly packs).
};

/// @brief Properties of an asset's dependency. Bitmask; stored in packs.
enum class AssetDependencyFlag : std::uint32_t
{
    NONE = 0,       ///< A soft dependency: requested with the asset, never awaited (finer mips, finer levels of detail).
    HARD = 1U << 0, ///< The asset is READY only once this dependency is (a material's textures and shader).
};

/// @brief What an asset type's upload() did this frame.
enum class UploadStatus : std::uint8_t
{
    DONE,     ///< Finished: usable once the copies it recorded (this frame or earlier ones) are done on the GPU.
    DEFERRED, ///< Not finished (out of this frame's staging or upload budget, or uploaded in parts): called again next frame.
    FAILURE,  ///< Its GPU part cannot be made: the asset fails (UPLOAD_FAILED).
};

/// @brief How a GPU buffer the sink makes is used. Bitmask.
enum class GpuBufferUsage : std::uint32_t
{
    NONE = 0,               ///< Nothing named.
    VERTICES = 1U << 0,     ///< Vertex data.
    INDICES = 1U << 1,      ///< Index data.
    STORAGE = 1U << 2,      ///< Read (and written) by shaders.
    UNIFORM = 1U << 3,      ///< Constants read by shaders.
    INDIRECT = 1U << 4,     ///< Indirect draw or dispatch arguments.
};

/// @brief Properties of a GPU texture the sink makes. Bitmask.
enum class GpuTextureFlag : std::uint32_t
{
    NONE = 0,         ///< A plain 2D (or array) texture.
    CUBE = 1U << 0,   ///< Six faces per layer.
    VOLUME = 1U << 1, ///< A 3D texture.
    SPARSE = 1U << 2, ///< Its pages are committed and decommitted one by one (virtual-texture pools).
};

/// @brief How short a memory pool is: the residency governor's view.
enum class ResidencyPressure : std::uint8_t
{
    NORMAL,   ///< Within budget.
    HIGH,     ///< Above the high-water share of the budget: providers shrink, in order.
    CRITICAL, ///< At or above the budget: providers shrink hard, new admissions are deferred.
};

/// @brief A memory tier an asset occupies.
enum class MemoryTier : std::uint8_t
{
    CPU, ///< Main memory (decoded payloads, caches).
    GPU, ///< Device memory (textures, buffers, pools).
};

/// @brief A stage of an asset's way from request to READY, for latency histograms.
enum class LatencyStage : std::uint8_t
{
    QUEUE,  ///< From its request to the dispatch of its read (waiting for budget, priority, dependencies).
    IO,     ///< Its read: from dispatch to bytes fetched.
    DECODE, ///< Decompression and decoding on a worker.
    UPLOAD, ///< From decoded to READY (the GPU upload and its fence).
    TOTAL,  ///< From its request to READY.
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

/// @brief The first bytes of every asset pack.
inline constexpr std::array<char, 8> PACK_MAGIC{'G', 'F', 'X', 'P', 'A', 'C', 'K', '\0'};

/// @brief The pack format's major version: readers refuse other majors (packs are cooked again).
inline constexpr std::uint16_t PACK_VERSION_MAJOR = 1;

/// @brief The pack format's minor version: compatible additions (optional sections).
inline constexpr std::uint16_t PACK_VERSION_MINOR = 1;

/// @brief Written as a 32-bit little-endian number: a big-endian writer is detected.
inline constexpr std::uint32_t PACK_ENDIANNESS_TAG = 0x01020304U;

/// @brief Bytes of a pack's header.
inline constexpr std::uint32_t PACK_HEADER_BYTES = 64;

/// @brief Bytes of a pack section record.
inline constexpr std::uint32_t PACK_SECTION_RECORD_BYTES = 32;

/// @brief Bytes of a pack entry record.
inline constexpr std::uint32_t PACK_ENTRY_RECORD_BYTES = 64;

/// @brief Bytes of a pack chunk record.
inline constexpr std::uint32_t PACK_CHUNK_RECORD_BYTES = 32;

/// @brief Bytes of a pack path-index record.
inline constexpr std::uint32_t PACK_PATH_INDEX_RECORD_BYTES = 16;

/// @brief Alignment of a pack's metadata and sections.
inline constexpr std::uint32_t PACK_METADATA_ALIGNMENT = 64;

/// @brief Default alignment of an entry's first chunk in a pack (a sector: unbuffered reads of it need no rounding).
inline constexpr std::uint32_t DEFAULT_PACK_ENTRY_ALIGNMENT = 4096;

/// @brief Default uncompressed bytes of a pack chunk (chunks are read and decompressed independently).
inline constexpr std::uint32_t DEFAULT_PACK_CHUNK_BYTES = 128U * 1024U;

/// @brief Largest uncompressed chunk a reader accepts.
inline constexpr std::uint32_t MAXIMUM_PACK_CHUNK_BYTES = 16U * 1024U * 1024U;

/// @brief Largest expansion a reader accepts from a compressed chunk (uncompressed <= stored × this): a decompression bomb
///        is refused before any byte is decompressed.
inline constexpr std::uint32_t MAXIMUM_DECOMPRESSION_RATIO = 255;

/// @brief Largest normalized path, in bytes.
inline constexpr std::uint32_t MAXIMUM_ASSET_PATH_BYTES = 1024;

/// @brief "No path": an entry without a source path.
inline constexpr std::uint32_t NO_PACK_PATH = 0xFFFFFFFFU;

/// @brief Sector size assumed for unbuffered reads when the device does not say (offsets, sizes and buffers aligned to it).
inline constexpr std::uint32_t DEFAULT_IO_SECTOR_BYTES = 4096;

/// @brief Default reads in flight at once on an IO backend.
inline constexpr std::uint32_t DEFAULT_IO_QUEUE_DEPTH = 32;

/// @brief Default gap two reads may leave between them and still be merged into one.
inline constexpr std::uint32_t DEFAULT_READ_COALESCING_GAP = 64U * 1024U;

/// @brief Default largest read the read planner makes by merging.
inline constexpr std::uint32_t DEFAULT_MAXIMUM_MERGED_READ = 2U * 1024U * 1024U;

/// @brief Dependencies one asset may declare.
inline constexpr std::uint32_t MAXIMUM_ASSET_DEPENDENCIES = 64;

/// @brief Longest chain of hard dependencies followed (deeper: DEPENDENCY_DEPTH, a cycle cooking let through).
inline constexpr std::uint32_t MAXIMUM_DEPENDENCY_DEPTH = 32;

/// @brief Bytes of a pack dependency record.
inline constexpr std::uint32_t PACK_DEPENDENCY_RECORD_BYTES = 32;

/// @brief Bytes of a pack dependency-range record.
inline constexpr std::uint32_t PACK_DEPENDENCY_RANGE_RECORD_BYTES = 8;

/// @brief Default threshold above which a pump() (or, when enabled, a request) is reported as a stall.
inline constexpr std::chrono::microseconds DEFAULT_STALL_THRESHOLD{100};

/// @brief Sub-buckets per power of two of a latency histogram (log-linear: relative error under 1/16).
inline constexpr std::uint32_t LATENCY_HISTOGRAM_SUB_BUCKETS = 16;

/// @brief Powers of two a latency histogram spans (from 1 ns: up to about 1 100 s).
inline constexpr std::uint32_t LATENCY_HISTOGRAM_OCTAVES = 40;

/// @brief Share of a pool's budget above which its pressure is HIGH.
inline constexpr double RESIDENCY_HIGH_WATER = 0.9;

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
        EnumeratorName{assets::AssetErrorCode::DEPENDENCY_FAILED, "DEPENDENCY_FAILED"},
        EnumeratorName{assets::AssetErrorCode::DEPENDENCY_DEPTH, "DEPENDENCY_DEPTH"},
        EnumeratorName{assets::AssetErrorCode::UPLOAD_FAILED, "UPLOAD_FAILED"},
    };
};

template<>
struct EnumerationTraits<assets::CompressionKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::CompressionKind::NONE, "NONE"},
        EnumeratorName{assets::CompressionKind::ZSTD, "ZSTD"},
        EnumeratorName{assets::CompressionKind::LZ4, "LZ4"},
    };
};

template<>
struct EnumerationTraits<assets::PackSection>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::PackSection::ENTRIES, "ENTRIES"},
        EnumeratorName{assets::PackSection::CHUNKS, "CHUNKS"},
        EnumeratorName{assets::PackSection::PATHS, "PATHS"},
        EnumeratorName{assets::PackSection::PATH_INDEX, "PATH_INDEX"},
        EnumeratorName{assets::PackSection::DEPENDENCIES, "DEPENDENCIES"},
        EnumeratorName{assets::PackSection::DEPENDENCY_RANGES, "DEPENDENCY_RANGES"},
    };
};

template<>
struct EnumerationTraits<assets::PackSectionFlag>
{
    static constexpr bool IS_BITMASK = true;
    static constexpr std::array NAMES{
        EnumeratorName{assets::PackSectionFlag::REQUIRED, "REQUIRED"},
    };
};

template<>
struct EnumerationTraits<assets::PackProblem>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::PackProblem::TRUNCATED, "TRUNCATED"},
        EnumeratorName{assets::PackProblem::BAD_MAGIC, "BAD_MAGIC"},
        EnumeratorName{assets::PackProblem::UNSUPPORTED_VERSION, "UNSUPPORTED_VERSION"},
        EnumeratorName{assets::PackProblem::WRONG_ENDIANNESS, "WRONG_ENDIANNESS"},
        EnumeratorName{assets::PackProblem::HEADER_CHECKSUM_MISMATCH, "HEADER_CHECKSUM_MISMATCH"},
        EnumeratorName{assets::PackProblem::METADATA_CHECKSUM_MISMATCH, "METADATA_CHECKSUM_MISMATCH"},
        EnumeratorName{assets::PackProblem::SECTION_OUT_OF_BOUNDS, "SECTION_OUT_OF_BOUNDS"},
        EnumeratorName{assets::PackProblem::DUPLICATE_SECTION, "DUPLICATE_SECTION"},
        EnumeratorName{assets::PackProblem::MISSING_SECTION, "MISSING_SECTION"},
        EnumeratorName{assets::PackProblem::UNKNOWN_REQUIRED_SECTION, "UNKNOWN_REQUIRED_SECTION"},
        EnumeratorName{assets::PackProblem::MALFORMED_SECTION, "MALFORMED_SECTION"},
    };
};

template<>
struct EnumerationTraits<assets::PathProblem>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::PathProblem::EMPTY, "EMPTY"},
        EnumeratorName{assets::PathProblem::TOO_LONG, "TOO_LONG"},
        EnumeratorName{assets::PathProblem::INVALID_UTF8, "INVALID_UTF8"},
        EnumeratorName{assets::PathProblem::ROOTED, "ROOTED"},
        EnumeratorName{assets::PathProblem::DRIVE_LETTER, "DRIVE_LETTER"},
        EnumeratorName{assets::PathProblem::PARENT_REFERENCE, "PARENT_REFERENCE"},
        EnumeratorName{assets::PathProblem::CONTROL_CHARACTER, "CONTROL_CHARACTER"},
    };
};

template<>
struct EnumerationTraits<assets::IoBackendKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::IoBackendKind::COMPLETION_PORT, "COMPLETION_PORT"},
        EnumeratorName{assets::IoBackendKind::THREAD_POOL, "THREAD_POOL"},
        EnumeratorName{assets::IoBackendKind::FAULT_INJECTING, "FAULT_INJECTING"},
    };
};

template<>
struct EnumerationTraits<assets::IoOpenFlag>
{
    static constexpr bool IS_BITMASK = true;
    static constexpr std::array NAMES{
        EnumeratorName{assets::IoOpenFlag::UNBUFFERED, "UNBUFFERED"},
    };
};

template<>
struct EnumerationTraits<assets::MountKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::MountKind::PACK, "PACK"},
        EnumeratorName{assets::MountKind::DIRECTORY, "DIRECTORY"},
    };
};

template<>
struct EnumerationTraits<assets::MountAccess>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::MountAccess::READ, "READ"},
        EnumeratorName{assets::MountAccess::MAPPED, "MAPPED"},
    };
};

template<>
struct EnumerationTraits<assets::AssetDependencyFlag>
{
    static constexpr bool IS_BITMASK = true;
    static constexpr std::array NAMES{
        EnumeratorName{assets::AssetDependencyFlag::HARD, "HARD"},
    };
};

template<>
struct EnumerationTraits<assets::UploadStatus>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::UploadStatus::DONE, "DONE"},
        EnumeratorName{assets::UploadStatus::DEFERRED, "DEFERRED"},
        EnumeratorName{assets::UploadStatus::FAILURE, "FAILURE"},
    };
};

template<>
struct EnumerationTraits<assets::GpuBufferUsage>
{
    static constexpr bool IS_BITMASK = true;
    static constexpr std::array NAMES{
        EnumeratorName{assets::GpuBufferUsage::VERTICES, "VERTICES"},
        EnumeratorName{assets::GpuBufferUsage::INDICES, "INDICES"},
        EnumeratorName{assets::GpuBufferUsage::STORAGE, "STORAGE"},
        EnumeratorName{assets::GpuBufferUsage::UNIFORM, "UNIFORM"},
        EnumeratorName{assets::GpuBufferUsage::INDIRECT, "INDIRECT"},
    };
};

template<>
struct EnumerationTraits<assets::GpuTextureFlag>
{
    static constexpr bool IS_BITMASK = true;
    static constexpr std::array NAMES{
        EnumeratorName{assets::GpuTextureFlag::CUBE, "CUBE"},
        EnumeratorName{assets::GpuTextureFlag::VOLUME, "VOLUME"},
        EnumeratorName{assets::GpuTextureFlag::SPARSE, "SPARSE"},
    };
};

template<>
struct EnumerationTraits<assets::ResidencyPressure>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::ResidencyPressure::NORMAL, "NORMAL"},
        EnumeratorName{assets::ResidencyPressure::HIGH, "HIGH"},
        EnumeratorName{assets::ResidencyPressure::CRITICAL, "CRITICAL"},
    };
};

template<>
struct EnumerationTraits<assets::MemoryTier>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::MemoryTier::CPU, "CPU"},
        EnumeratorName{assets::MemoryTier::GPU, "GPU"},
    };
};

template<>
struct EnumerationTraits<assets::LatencyStage>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::LatencyStage::QUEUE, "QUEUE"},
        EnumeratorName{assets::LatencyStage::IO, "IO"},
        EnumeratorName{assets::LatencyStage::DECODE, "DECODE"},
        EnumeratorName{assets::LatencyStage::UPLOAD, "UPLOAD"},
        EnumeratorName{assets::LatencyStage::TOTAL, "TOTAL"},
    };
};

} // namespace gfx

namespace gfx::enumeration_verification
{

static_assert(verify<assets::AssetSubsystem>(), "EnumerationTraits<assets::AssetSubsystem>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::AssetState>(), "EnumerationTraits<assets::AssetState>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::RequestPriority>(), "EnumerationTraits<assets::RequestPriority>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::AssetErrorCode>(), "EnumerationTraits<assets::AssetErrorCode>::NAMES is out of sync with the enumeration");

static_assert(verify<assets::CompressionKind>(), "EnumerationTraits<assets::CompressionKind>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::PackSection>(), "EnumerationTraits<assets::PackSection>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::PackSectionFlag>(), "EnumerationTraits<assets::PackSectionFlag>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::PackProblem>(), "EnumerationTraits<assets::PackProblem>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::PathProblem>(), "EnumerationTraits<assets::PathProblem>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::IoBackendKind>(), "EnumerationTraits<assets::IoBackendKind>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::IoOpenFlag>(), "EnumerationTraits<assets::IoOpenFlag>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::MountKind>(), "EnumerationTraits<assets::MountKind>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::MountAccess>(), "EnumerationTraits<assets::MountAccess>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::AssetDependencyFlag>(), "EnumerationTraits<assets::AssetDependencyFlag>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::UploadStatus>(), "EnumerationTraits<assets::UploadStatus>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::GpuBufferUsage>(), "EnumerationTraits<assets::GpuBufferUsage>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::GpuTextureFlag>(), "EnumerationTraits<assets::GpuTextureFlag>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::ResidencyPressure>(), "EnumerationTraits<assets::ResidencyPressure>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::MemoryTier>(), "EnumerationTraits<assets::MemoryTier>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::LatencyStage>(), "EnumerationTraits<assets::LatencyStage>::NAMES is out of sync with the enumeration");
} // namespace gfx::enumeration_verification
