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
    ARRAY = 1U << 3,  ///< Sampled as an array even with one layer (virtual-texture pools: shaders read every pool alike).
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

/// @brief What an importer reads (an importer serves one kind).
enum class ImportKind : std::uint8_t
{
    SCENE,       ///< Nodes, meshes, materials, skeletons, animations (ImportedScene).
    TEXTURE,     ///< An image with its levels, layers and faces (ImportedTexture).
    TILED_IMAGE, ///< An image too large to load whole, read tile by tile (virtual textures).
    AUDIO,       ///< Sound (ImportedAudio).
    SHADER,      ///< A shader compiled to SPIR-V with its interface (ImportedShader).
    MATERIAL,    ///< Surface parameters and their textures (ImportedMaterial).
    PHYSICS,     ///< Collision shapes and soft-body descriptions (ImportedPhysics).
    WORLD,       ///< Cells, instances and layers (ImportedWorld).
    BLOB,        ///< Bytes of a schema the application knows (ImportedBlob).
    PRECOOKED,   ///< A file another tool already wrote in a runtime format (.gfxanim, .uiatlas): stored as it is under its type.
};

/// @brief Why an import failed.
enum class ImportErrorCode : std::uint8_t
{
    NONE,            ///< No error.
    UNSUPPORTED,     ///< The format is this importer's, but not this variant of it (the next importer may try).
    NOT_THIS_FORMAT, ///< Not this importer's format (the next importer tries).
    CORRUPT,         ///< The bytes are damaged or inconsistent.
    TRUNCATED,       ///< The bytes end too early.
    INVALID_CONTENT, ///< Well-formed, but its content is refused (a shader that does not compile, a schema mismatch).
    LIMIT_EXCEEDED,  ///< Larger than the import limits allow (bytes, pixels, dimensions, nesting).
    INPUT_OUTPUT,    ///< A file could not be read (the source or a reference).
    CANCELLED,       ///< The import was cancelled.
    INTERNAL,        ///< The library failed in a way the importer cannot explain (a defect).
};

/// @brief How sure an importer is that bytes are its format (from their first bytes and the path).
enum class ProbeResult : std::uint8_t
{
    NOT_THIS_FORMAT, ///< Not its format.
    POSSIBLE,        ///< Possibly its format (an extension matched, no signature to check).
    CERTAIN,         ///< Its format (a signature matched).
};

/// @brief What an importer supports. Bitmask.
enum class ImporterCapability : std::uint32_t
{
    NONE = 0,                      ///< Nothing listed.
    THREAD_SAFE = 1U << 0,         ///< import() may run on several threads at once.
    CANCELLATION = 1U << 1,        ///< import() stops early when cancelled.
    EXTERNAL_REFERENCES = 1U << 2, ///< The format names other files (read through the context's FileSource).
    HIGH_DYNAMIC_RANGE = 1U << 3,  ///< It produces floating-point data.
};

/// @brief A texel format of cooked textures: the Vulkan format's number (as KTX2 stores it) and name.
enum class TextureFormat : std::uint32_t
{
    UNDEFINED = 0,              ///< No format.
    R8_UNORM = 9,               ///< 8-bit single channel, unsigned normalized.
    R8G8_UNORM = 16,            ///< 8-bit two channels, unsigned normalized.
    R8G8B8A8_UNORM = 37,        ///< 8-bit RGBA, unsigned normalized.
    R8G8B8A8_SRGB = 43,         ///< 8-bit RGBA, sRGB-encoded color.
    R16_UNORM = 70,             ///< 16-bit single channel, unsigned normalized.
    R16_SFLOAT = 76,            ///< 16-bit single channel, half-precision floating point.
    R16G16_UNORM = 77,          ///< 16-bit two channels, unsigned normalized.
    R16G16_SFLOAT = 83,         ///< 16-bit two channels, half-precision floating point.
    R16G16B16A16_UNORM = 91,    ///< 16-bit RGBA, unsigned normalized.
    R16G16B16A16_SFLOAT = 97,   ///< 16-bit RGBA, half-precision floating point.
    R32_SFLOAT = 100,           ///< 32-bit single channel, single-precision floating point.
    R32G32_SFLOAT = 103,        ///< 32-bit two channels, single-precision floating point.
    R32G32B32A32_SFLOAT = 109,  ///< 32-bit RGBA, single-precision floating point.
    BC1_RGBA_UNORM_BLOCK = 133, ///< BC1 (DXT1) RGBA, unsigned normalized.
    BC1_RGBA_SRGB_BLOCK = 134,  ///< BC1 (DXT1) RGBA, sRGB.
    BC2_UNORM_BLOCK = 135,      ///< BC2 (DXT3) RGBA with explicit alpha, unsigned normalized.
    BC2_SRGB_BLOCK = 136,       ///< BC2 (DXT3) RGBA with explicit alpha, sRGB.
    BC3_UNORM_BLOCK = 137,      ///< BC3 (DXT5) RGBA with interpolated alpha, unsigned normalized.
    BC3_SRGB_BLOCK = 138,       ///< BC3 (DXT5) RGBA with interpolated alpha, sRGB.
    BC4_UNORM_BLOCK = 139,      ///< BC4 single channel, unsigned normalized.
    BC4_SNORM_BLOCK = 140,      ///< BC4 single channel, signed normalized.
    BC5_UNORM_BLOCK = 141,      ///< BC5 two channels, unsigned normalized (normal maps).
    BC5_SNORM_BLOCK = 142,      ///< BC5 two channels, signed normalized.
    BC6H_UFLOAT_BLOCK = 143,    ///< BC6H HDR RGB, unsigned floating point.
    BC6H_SFLOAT_BLOCK = 144,    ///< BC6H HDR RGB, signed floating point.
    BC7_UNORM_BLOCK = 145,      ///< BC7 RGBA, unsigned normalized.
    BC7_SRGB_BLOCK = 146,       ///< BC7 RGBA, sRGB.
    ASTC_4x4_UNORM_BLOCK = 157, ///< ASTC 4x4 RGBA, unsigned normalized.
    ASTC_4x4_SRGB_BLOCK = 158,  ///< ASTC 4x4 RGBA, sRGB.
};

/// @brief How a texture's color channels are encoded.
enum class TextureColorSpace : std::uint8_t
{
    LINEAR, ///< Linear values (data, normals, HDR color).
    SRGB,   ///< sRGB-encoded color (most 8-bit color images).
};

/// @brief The stage a cooked shader runs in.
enum class ShaderAssetStage : std::uint8_t
{
    VERTEX,                  ///< Vertex shader.
    TESSELLATION_CONTROL,    ///< Tessellation control shader.
    TESSELLATION_EVALUATION, ///< Tessellation evaluation shader.
    GEOMETRY,                ///< Geometry shader.
    FRAGMENT,                ///< Fragment shader.
    COMPUTE,                 ///< Compute shader.
    TASK,                    ///< Task shader.
    MESH,                    ///< Mesh shader.
    RAY_GENERATION,          ///< Ray generation shader.
    ANY_HIT,                 ///< Any-hit shader.
    CLOSEST_HIT,             ///< Closest-hit shader.
    MISS,                    ///< Miss shader.
    INTERSECTION,            ///< Intersection shader.
    CALLABLE,                ///< Callable shader.
};

/// @brief What a cooked shader's descriptor binding holds.
enum class ShaderBindingKind : std::uint8_t
{
    UNIFORM_BUFFER,         ///< A uniform buffer.
    STORAGE_BUFFER,         ///< A storage buffer.
    SAMPLED_IMAGE,          ///< A sampled image (separate from its sampler).
    COMBINED_IMAGE_SAMPLER, ///< An image with its sampler.
    STORAGE_IMAGE,          ///< A storage image.
    SAMPLER,                ///< A sampler.
    UNIFORM_TEXEL_BUFFER,   ///< A uniform texel buffer.
    STORAGE_TEXEL_BUFFER,   ///< A storage texel buffer.
    INPUT_ATTACHMENT,       ///< An input attachment.
    ACCELERATION_STRUCTURE, ///< A ray tracing acceleration structure.
};

/// @brief The type of a cooked shader's specialization constant.
enum class ShaderConstantKind : std::uint8_t
{
    BOOLEAN,  ///< A boolean (0 or 1).
    SIGNED,   ///< A 32-bit signed integer.
    UNSIGNED, ///< A 32-bit unsigned integer.
    FLOAT,    ///< A 32-bit float (its bits).
};

/// @brief The language a shader source is written in.
enum class ShaderSourceLanguage : std::uint8_t
{
    GLSL, ///< OpenGL Shading Language (Vulkan rules).
    HLSL, ///< High-Level Shading Language (through glslang).
};

/// @brief The vertex attributes a cooked mesh holds, interleaved in this order. Bitmask; the values are stored in cooked
///        meshes (docs/asset-formats.md): never renumbered.
enum class MeshAttribute : std::uint16_t
{
    NONE = 0,          ///< Nothing.
    POSITION = 1U << 0, ///< float32 × 3 (12 bytes; always present).
    NORMAL = 1U << 1,  ///< Octahedral snorm16 × 2 (4 bytes).
    TANGENT = 1U << 2, ///< Octahedral snorm16 × 2, then handedness and zero as snorm16 × 2 (8 bytes).
    UV0 = 1U << 3,     ///< float16 × 2 (4 bytes).
    UV1 = 1U << 4,     ///< float16 × 2 (4 bytes).
    COLOR = 1U << 5,   ///< unorm8 × 4 (4 bytes; linear RGBA).
    SKIN = 1U << 6,    ///< Joints uint16 × 4, then weights unorm8 × 4 summing to 255 (12 bytes).
};

/// @brief How a material's alpha is used. The values are stored in cooked materials: never renumbered.
enum class MaterialAlphaMode : std::uint8_t
{
    SOLID = 0, ///< Alpha ignored (glTF's OPAQUE: a windows.h macro).
    MASK = 1,  ///< Alpha tested against the cutoff.
    BLEND = 2, ///< Alpha blended.
};

/// @brief A material's texture slots (metallic-roughness PBR and glTF's KHR_materials_* extensions). The values are stored in
///        cooked materials (version 1 holds the first five).
enum class MaterialTexture : std::uint8_t
{
    BASE_COLOR = 0,             ///< sRGB color and alpha.
    METALLIC_ROUGHNESS = 1,     ///< Roughness in green, metallic in blue (linear).
    NORMAL = 2,                 ///< Tangent-space normals (linear).
    OCCLUSION = 3,              ///< Ambient occlusion in red (linear).
    EMISSIVE = 4,               ///< sRGB emitted color.
    SPECULAR = 5,               ///< KHR_materials_specular: the factor in alpha (linear).
    SPECULAR_COLOR = 6,         ///< KHR_materials_specular: sRGB color.
    CLEARCOAT = 7,              ///< KHR_materials_clearcoat: the factor in red (linear).
    CLEARCOAT_ROUGHNESS = 8,    ///< KHR_materials_clearcoat: roughness in green (linear).
    CLEARCOAT_NORMAL = 9,       ///< KHR_materials_clearcoat: the coat's tangent-space normals.
    SHEEN_COLOR = 10,           ///< KHR_materials_sheen: sRGB color.
    SHEEN_ROUGHNESS = 11,       ///< KHR_materials_sheen: roughness in alpha (linear).
    TRANSMISSION = 12,          ///< KHR_materials_transmission: the factor in red (linear).
    THICKNESS = 13,             ///< KHR_materials_volume: thickness in green (linear).
    ANISOTROPY = 14,            ///< KHR_materials_anisotropy: direction in red and green, strength in blue (linear).
    IRIDESCENCE = 15,           ///< KHR_materials_iridescence: the factor in red (linear).
    IRIDESCENCE_THICKNESS = 16, ///< KHR_materials_iridescence: the film's thickness in green (linear).
};

/// @brief The glTF material extensions a material uses (its other values are the extensions' defaults). Bitmask; stored in
///        cooked materials.
enum class MaterialExtension : std::uint32_t
{
    NONE = 0,                    ///< None.
    IOR = 1U << 0,               ///< KHR_materials_ior.
    SPECULAR = 1U << 1,          ///< KHR_materials_specular.
    CLEARCOAT = 1U << 2,         ///< KHR_materials_clearcoat.
    SHEEN = 1U << 3,             ///< KHR_materials_sheen.
    TRANSMISSION = 1U << 4,      ///< KHR_materials_transmission.
    VOLUME = 1U << 5,            ///< KHR_materials_volume.
    ANISOTROPY = 1U << 6,        ///< KHR_materials_anisotropy.
    IRIDESCENCE = 1U << 7,       ///< KHR_materials_iridescence.
    DISPERSION = 1U << 8,        ///< KHR_materials_dispersion.
    TEXTURE_TRANSFORM = 1U << 9, ///< KHR_texture_transform on one of its textures at least.
};

/// @brief What a material's flags say. Bitmask; stored in cooked materials.
enum class MaterialFlag : std::uint16_t
{
    NONE = 0,              ///< Nothing.
    DOUBLE_SIDED = 1U << 0, ///< Back faces drawn (and lit with the normal flipped).
    UNLIT = 1U << 1,       ///< No lighting: the base color as it is (KHR_materials_unlit).
};

/// @brief What a texture holds: it decides AUTOMATIC encodings and how mip levels are filtered.
enum class TextureContent : std::uint8_t
{
    COLOR,      ///< Color (sRGB or linear as imported): BC7, BC6H when floating point.
    NORMAL_MAP, ///< Tangent-space normals in red and green: BC5; mip levels renormalized.
    DATA,       ///< Other data (masks, roughness, heights): BC4 for one channel, BC5 for two, else BC7 (linear).
};

/// @brief The format a texture is cooked to.
enum class TextureEncoding : std::uint8_t
{
    KEEP,      ///< The imported format, as it is (uncompressed texels or blocks).
    AUTOMATIC, ///< Chosen from the content and the channels (see TextureContent).
    BC1,       ///< BC1: RGB with one bit of alpha, 8 bytes a block.
    BC3,       ///< BC3: RGBA, 16 bytes a block.
    BC4,       ///< BC4: one channel, 8 bytes a block.
    BC5,       ///< BC5: two channels, 16 bytes a block.
    BC6H,      ///< BC6H: HDR RGB (unsigned), 16 bytes a block.
    BC7,       ///< BC7: RGBA, 16 bytes a block.
};

/// @brief The filter that makes mip levels.
enum class MipmapFilter : std::uint8_t
{
    BOX,    ///< The average of each 2 x 2 texels (3D: 2 x 2 x 2).
    LINEAR, ///< Linear interpolation.
    CUBIC,  ///< Cubic interpolation.
};

/// @brief How much time block compression may take.
enum class BlockCompressionQuality : std::uint8_t
{
    FAST, ///< BC7 in its RGBA mode 6 only; BC6H without its two-region modes.
    HIGH, ///< Every BC7 mode but the three-subset ones, every BC6H mode.
};

/// @brief How a cooked sound's samples are stored (docs/asset-formats.md "Cooked sounds"). The values are stored in cooked
///        sounds: never renumbered.
enum class AudioCodec : std::uint8_t
{
    PCM16,  ///< Interleaved signed 16-bit samples: short sounds, played from memory.
    OPUS,   ///< An Ogg Opus stream (48 kHz): music and ambience, decoded while they play.
    VORBIS, ///< An Ogg Vorbis stream, kept as it was imported.
};

/// @brief What a sound is cooked to.
enum class AudioEncoding : std::uint8_t
{
    AUTOMATIC, ///< PCM16 when shorter than the streaming threshold; else an Opus or Vorbis source kept, any other encoded as Opus.
    PCM16,     ///< Interleaved signed 16-bit samples at the source's rate.
    OPUS,      ///< Ogg Opus (resampled to 48 kHz when needed).
    KEEP,      ///< An Opus or Vorbis source's stream as it is (other sources are refused).
};

/// @brief The geometry of cooked physics data (docs/asset-formats.md "Cooked physics data"). The values are stored: never
///        renumbered. The first nine follow gfx::physics::ShapeKind (checked by gfx::assets_physics).
enum class PhysicsShapeKind : std::uint8_t
{
    SPHERE,           ///< parameters[0]: radius.
    CAPSULE,          ///< parameters[0]: half height (of the segment), [1]: radius.
    CYLINDER,         ///< parameters[0]: half height, [1]: radius.
    CONE,             ///< parameters[0]: half height, [1]: radius of the base.
    BOX,              ///< parameters[0..2]: half extents, [3]: rounding.
    CONVEX_HULL,      ///< The hull of its points (built at load), parameters[0]: rounding.
    TRIANGLE_MESH,    ///< Its points and triangles (counter-clockwise around the front); flag TWO_SIDED.
    HEIGHT_FIELD,     ///< rows × columns heights, parameters[0..2]: column spacing, height factor, row spacing.
    COMPOUND,         ///< Children, each a shape at a pose (position, rotation).
    TETRAHEDRAL_MESH, ///< Its points and tetrahedra: a soft-body volume (a root only, never a child).
};

/// @brief What an audio stream is doing.
enum class AudioStreamState : std::uint8_t
{
    PLAYING, ///< Decoding and delivering samples.
    ENDED,   ///< Every sample delivered (a stream that does not loop).
    DECODE_FAILED, ///< Its data could not be decoded: silence from then on (FAILED is a windows.h macro).
};

/// @brief What a virtual texture's borders hold at its edges (docs/asset-formats.md "Virtual textures"). The values are
///        stored: never renumbered.
enum class VirtualTextureAddress : std::uint8_t
{
    CLAMP = 0, ///< The edge texels repeated (sampled with clamping).
    WRAP = 1,  ///< The opposite edge's texels (sampled with wrapping: a tiling texture).
};

/// @brief Where a virtual texture added to a VirtualTextureProvider stands.
enum class VirtualTextureState : std::uint8_t
{
    LOADING,     ///< Its tail tile is not resident yet, or not yet in every copy of the page table: do not sample it.
    READY,       ///< Every page-table entry maps a resident tile (its own or an ancestor's): sample it.
    TAIL_FAILED, ///< Its tail tile could not be read (VIRTUAL_TEXTURE_MAXIMUM_FAILURES times): it stays unusable.
};

/// @brief Where a virtualized geometry added to a GeometryPageProvider stands.
enum class GeometryState : std::uint8_t
{
    LOADING,     ///< Its head or root pages are not on the GPU yet, or not yet in every copy of the page table: do not draw it.
    READY,       ///< Its head is uploaded and its root pages are in every copy: draw it (pages not resident draw coarser).
    ROOT_FAILED, ///< A root page could not be read (GEOMETRY_MAXIMUM_FAILURES times): unusable until retry_failed().
};

/// @brief Where a page of a virtualized geometry streamed by a GeometryPageProvider stands.
enum class GeometryPageState : std::uint8_t
{
    NOT_RESIDENT, ///< Not in the pool: its groups count as coarse enough (the coarser clusters made of them are drawn).
    LOADING,      ///< Being read, or read and waiting for its upload (or for the pages it depends on).
    RESIDENT,     ///< In the pool (in a page-table copy once that copy holds every page it depends on).
    QUARANTINED,  ///< Given up after GEOMETRY_MAXIMUM_FAILURES failed reads (until retry_failed()).
    BLOCKED,      ///< A page it depends on was given up: it cannot become resident.
};

/// @brief The attributes a virtualized geometry's vertices hold after their position (docs/asset-formats.md "Virtualized
///        geometry"), one word each, in this order. Bitmask; stored: never renumbered.
enum class GeometryAttribute : std::uint8_t
{
    NONE = 0,         ///< Positions only.
    NORMAL = 1U << 0, ///< Octahedral snorm16 × 2.
    UV0 = 1U << 1,    ///< float16 × 2.
};

/// @brief How a virtualized geometry's pages encode their clusters before compression (docs/asset-formats.md "Virtualized
///        geometry"). Stored in the head: never renumbered. Both are lossless: a page decodes to the same vertices either way.
enum class GeometryCodec : std::uint8_t
{
    MESHOPTIMIZER = 0, ///< meshoptimizer's vertex and index codecs over the page's vertices and triangles.
    DGF = 1,           ///< AMD's Dense Geometry Format: each cluster's positions and triangles in 128-byte blocks (attributes, and
                       ///< clusters too wide for a block's 16-bit offsets, through meshoptimizer's codecs).
};

/// @brief The sections of a virtualized geometry's head (docs/asset-formats.md "Virtualized geometry"). The values are stored:
///        never renumbered.
enum class GeometrySection : std::uint8_t
{
    MESHES = 0,            ///< A record per mesh (one material each): its hierarchy's root, its counts, its box.
    NODES = 1,             ///< The hierarchies' nodes: a frame, then a child record per slot (quantized sphere, error, pointer).
    GROUPS = 2,            ///< A record per cluster group: the sphere and error of its simplified version, its clusters, its page.
    CLUSTERS = 3,          ///< A record per cluster: its culling sphere, the group it refines, its group, its counts.
    PAGES = 4,             ///< A record per page: where its bytes are, its sizes and checksum, its groups, clusters, dependencies.
    PAGE_DEPENDENCIES = 5, ///< Page indices: the pages each page needs resident first.
    ROOT_PAGES = 6,        ///< The stored bytes of the root pages (every terminal group): a coarse mesh in one read.
};

/// @brief What a child record of a virtualized geometry's hierarchy node points to. The values are stored: never renumbered.
enum class GeometryChildKind : std::uint8_t
{
    EMPTY = 0, ///< Nothing (a node with fewer children than its width).
    NODE = 1,  ///< A node (its index).
    GROUP = 2, ///< Cluster groups (the first's index and their count).
};

/// @brief What a world cell's manifest says of an asset it lists. The values are stored: never renumbered.
enum class WorldCellAssetFlag : std::uint32_t
{
    NONE = 0,        ///< Used by this cell alone (stored with it, in the cell's run of the pack).
    SHARED = 1U << 0, ///< Used by other cells too (stored after every cell).
};

/// @brief Where a cell of a world streamed by a WorldStreamer stands.
enum class WorldCellState : std::uint8_t
{
    UNLOADED,     ///< Not held (its assets may still be cached by the manager).
    REQUESTED,    ///< Its manifest is requested.
    LOADING,      ///< Its manifest is READY; the assets it lists are requested.
    LOADED,       ///< Every asset it lists is READY or LOAD_FAILED: waiting for (or in) its activation.
    ACTIVE,       ///< Every activator activated it.
    DEACTIVATING, ///< No source wants it within its unload radius: its activators deactivate it, a slice at a time.
};

/// @brief How shaders read a field of a GPU-visible record (GpuRecordField): core's (gfx.core.gpu_records).
using gfx::GpuFieldType;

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

/// @brief Bytes an import reads at most by default (ImportLimits::maximum_bytes).
inline constexpr std::uint64_t DEFAULT_MAXIMUM_IMPORT_BYTES = 1ULL << 30U;

/// @brief Pixels an imported image may have at most by default (ImportLimits::maximum_pixels): 16 384 × 16 384.
inline constexpr std::uint64_t DEFAULT_MAXIMUM_IMAGE_PIXELS = 1ULL << 28U;

/// @brief Largest width, height or depth of a texture.
inline constexpr std::uint32_t MAXIMUM_TEXTURE_DIMENSION = 65536;

/// @brief Magic of a cooked blob ("GBLB").
inline constexpr std::array<char, 4> BLOB_MAGIC{'G', 'B', 'L', 'B'};

/// @brief Version of the cooked blob format.
inline constexpr std::uint16_t BLOB_FORMAT_VERSION = 1;

/// @brief Bytes of a cooked blob's header.
inline constexpr std::uint32_t BLOB_HEADER_BYTES = 24;

/// @brief Magic of a cooked shader ("GSHD").
inline constexpr std::array<char, 4> SHADER_MAGIC{'G', 'S', 'H', 'D'};

/// @brief Version of the cooked shader format.
inline constexpr std::uint16_t SHADER_FORMAT_VERSION = 1;

/// @brief Bytes of a cooked shader's header.
inline constexpr std::uint32_t SHADER_HEADER_BYTES = 48;

/// @brief Bytes of a cooked shader's binding record.
inline constexpr std::uint32_t SHADER_BINDING_RECORD_BYTES = 24;

/// @brief Bytes of a cooked shader's specialization-constant record.
inline constexpr std::uint32_t SHADER_CONSTANT_RECORD_BYTES = 16;

/// @brief Longest name in a cooked shader (entry point, binding, constant).
inline constexpr std::uint32_t MAXIMUM_SHADER_NAME_BYTES = 256;

/// @brief Payload-size limit of an asset type (larger types keep their data behind a pointer or a span).
inline constexpr std::uint32_t MAXIMUM_ASSET_PAYLOAD_BYTES = 1U << 16U;

/// @brief The most array layers of a texture the runtime reads.
inline constexpr std::uint32_t MAXIMUM_TEXTURE_LAYERS = 2048;

/// @brief The most bytes of texels a texture the runtime reads holds (every level, layer and face).
inline constexpr std::uint64_t MAXIMUM_TEXTURE_BYTES = 4ULL << 30U;

/// @brief The zstd level of cooked KTX2 textures' supercompression.
inline constexpr int TEXTURE_SUPERCOMPRESSION_LEVEL = 10;

/// @brief Block rows a job of the texture cooker encodes at once (a band: encoded independently, so the bytes do not depend
///        on the number of threads).
inline constexpr std::uint32_t TEXTURE_ENCODE_BAND_BLOCK_ROWS = 16;

/// @brief The `format` of `.meta` sidecars.
inline constexpr std::string_view ASSET_META_FORMAT = "gfx.asset.meta";

/// @brief The `version` of `.meta` sidecars this library writes (and the newest it reads).
inline constexpr std::int64_t ASSET_META_VERSION = 1;

/// @brief Bytes of a cooked mesh's header (docs/asset-formats.md "Cooked meshes").
inline constexpr std::uint32_t MESH_HEADER_BYTES = 64;

/// @brief Bytes of a cooked mesh's submesh record.
inline constexpr std::uint32_t MESH_SUBMESH_BYTES = 16;

/// @brief Bytes of a cooked material of the current version, 2 (docs/asset-formats.md "Cooked materials").
inline constexpr std::uint32_t MATERIAL_BYTES = 768;

/// @brief Bytes of a cooked material of version 1 (still read).
inline constexpr std::uint32_t MATERIAL_VERSION_1_BYTES = 128;

/// @brief Texture slots of a material (MaterialTexture's enumerators).
inline constexpr std::uint32_t MATERIAL_TEXTURE_SLOTS = 17;

/// @brief Texture slots a cooked material of version 1 holds (the metallic-roughness model's).
inline constexpr std::uint32_t MATERIAL_VERSION_1_TEXTURE_SLOTS = 5;

/// @brief A material texture slot with no texture.
inline constexpr std::uint32_t NO_MATERIAL_TEXTURE = 0xFFFFFFFFU;

/// @brief The most vertices a cooked mesh holds.
inline constexpr std::uint32_t MAXIMUM_MESH_VERTICES = 1U << 26U;

/// @brief The most indices a cooked mesh holds.
inline constexpr std::uint32_t MAXIMUM_MESH_INDICES = 1U << 28U;

/// @brief The KTXwriter of cooked textures (libktx adds its own version).
inline constexpr std::string_view TEXTURE_WRITER = "gfx asset cooker";

/// @brief Magic of cooked physics data ("GPHY").
inline constexpr std::array<char, 4> PHYSICS_MAGIC{'G', 'P', 'H', 'Y'};

/// @brief Version of the cooked physics format.
inline constexpr std::uint16_t PHYSICS_FORMAT_VERSION = 1;

/// @brief Bytes of cooked physics data's header.
inline constexpr std::uint32_t PHYSICS_HEADER_BYTES = 16;

/// @brief Bytes of a node (a shape) of cooked physics data, before its arrays.
inline constexpr std::uint32_t PHYSICS_NODE_BYTES = 48;

/// @brief Bytes of a compound child's pose (position, rotation) before its node.
inline constexpr std::uint32_t PHYSICS_POSE_BYTES = 28;

/// @brief The deepest nesting of compounds in cooked physics data.
inline constexpr std::uint32_t MAXIMUM_PHYSICS_COMPOUND_DEPTH = 8;

/// @brief The runtime type of cooked physics data (gfx::assets_physics' PhysicsAsset).
inline constexpr std::string_view PHYSICS_ASSET_TYPE_NAME = "PhysicsAsset";

/// @brief The runtime type of `.gfxanim` files (gfx::assets_animation's AnimationAsset).
inline constexpr std::string_view ANIMATION_ASSET_TYPE_NAME = "AnimationAsset";

/// @brief The runtime type of `.uiatlas` files (gfx::assets_ui's UiAtlasAsset).
inline constexpr std::string_view UI_ATLAS_ASSET_TYPE_NAME = "UiAtlasAsset";

/// @brief The first bytes of a `.gfxanim` file (gfx::animation's ANIMATION_ASSET_MAGIC: the bridge checks they agree).
inline constexpr std::string_view ANIMATION_FILE_MAGIC = "GFXANIMA";

/// @brief The first bytes of a `.uiatlas` file (gfx::ui's UI_ATLAS_MAGIC: the bridge checks they agree).
inline constexpr std::string_view UI_ATLAS_FILE_MAGIC = "GFXUIATL";

/// @brief Magic of a cooked sound ("GAUD").
inline constexpr std::array<char, 4> AUDIO_MAGIC{'G', 'A', 'U', 'D'};

/// @brief Version of the cooked sound format.
inline constexpr std::uint16_t AUDIO_FORMAT_VERSION = 1;

/// @brief Bytes of a cooked sound's header (docs/asset-formats.md "Cooked sounds").
inline constexpr std::uint32_t AUDIO_HEADER_BYTES = 48;

/// @brief The most channels a sound has (Opus' and Vorbis' surround mappings go to 7.1).
inline constexpr std::uint32_t MAXIMUM_AUDIO_CHANNELS = 8;

/// @brief The lowest sample rate of a sound.
inline constexpr std::uint32_t MINIMUM_AUDIO_SAMPLE_RATE = 8000;

/// @brief The highest sample rate of a sound.
inline constexpr std::uint32_t MAXIMUM_AUDIO_SAMPLE_RATE = 192000;

/// @brief The sample rate Opus streams decode to.
inline constexpr std::uint32_t OPUS_SAMPLE_RATE = 48000;

/// @brief Samples (at 48 kHz) of each Opus packet the cooker writes: 20 ms.
inline constexpr std::uint32_t OPUS_FRAME_SAMPLES = 960;

/// @brief Magic of a virtual texture's head ("GVTX"; docs/asset-formats.md "Virtual textures").
inline constexpr std::array<char, 4> VIRTUAL_TEXTURE_MAGIC{'G', 'V', 'T', 'X'};

/// @brief Version of the virtual-texture format.
inline constexpr std::uint16_t VIRTUAL_TEXTURE_FORMAT_VERSION = 1;

/// @brief Bytes of a virtual texture's header.
inline constexpr std::uint32_t VIRTUAL_TEXTURE_HEADER_BYTES = 64;

/// @brief Bytes of a virtual texture's layer record.
inline constexpr std::uint32_t VIRTUAL_TEXTURE_LAYER_BYTES = 16;

/// @brief Bytes of a virtual texture's level record.
inline constexpr std::uint32_t VIRTUAL_TEXTURE_LEVEL_BYTES = 16;

/// @brief Bytes of a virtual texture's directory entry (one tile of one layer).
inline constexpr std::uint32_t VIRTUAL_TEXTURE_TILE_ENTRY_BYTES = 16;

/// @brief Texels across a tile's core by default (its border adds VIRTUAL_TEXTURE_BORDER on each side).
inline constexpr std::uint32_t VIRTUAL_TEXTURE_TILE_SIZE = 128;

/// @brief The smallest tile core a virtual texture may have.
inline constexpr std::uint32_t MINIMUM_VIRTUAL_TEXTURE_TILE_SIZE = 64;

/// @brief The largest tile core a virtual texture may have.
inline constexpr std::uint32_t MAXIMUM_VIRTUAL_TEXTURE_TILE_SIZE = 256;

/// @brief Texels of border around each tile's core (from its neighbors: filtering and anisotropy never read past a tile).
inline constexpr std::uint32_t VIRTUAL_TEXTURE_BORDER = 4;

/// @brief The widest and tallest virtual texture (texels of level 0).
inline constexpr std::uint32_t MAXIMUM_VIRTUAL_TEXTURE_SIZE = 1U << 18U;

/// @brief The most layers a virtual texture has (albedo, normal, roughness-metal-occlusion, ...: one page table).
inline constexpr std::uint32_t MAXIMUM_VIRTUAL_TEXTURE_LAYERS = 4;

/// @brief The runtime type of a virtual texture's head (VirtualTextureAsset).
inline constexpr std::string_view VIRTUAL_TEXTURE_ASSET_TYPE_NAME = "VirtualTexture";

/// @brief The type of a virtual texture's tile data in a pack (read by ranges, never loaded whole as an asset).
inline constexpr std::string_view VIRTUAL_TEXTURE_TILES_TYPE_NAME = "VirtualTextureTiles";

/// @brief The key a virtual texture's tile data derives its GUID from (derive_asset_guid(head's GUID, this)).
inline constexpr std::string_view VIRTUAL_TEXTURE_TILES_KEY = "virtual_texture/tiles";

/// @brief Tiles across and down a group the cooker stores along a Hilbert curve (groups follow each other along each band of
///        that many tile rows; a curve ends beside the next group's start, so neighbors stay near each other on disk).
inline constexpr std::uint32_t VIRTUAL_TEXTURE_ORDER_GROUP = 8;

/// @brief Rows the virtual-texture cooker reads from a source at a time.
inline constexpr std::uint32_t VIRTUAL_TEXTURE_SOURCE_ROWS = 32;

/// @brief The default compression level of virtual-texture tiles (zstd; LZ4 high compression takes 1 to 12).
inline constexpr int VIRTUAL_TEXTURE_COMPRESSION_LEVEL = 9;

/// @brief Virtual textures a VirtualTextureProvider serves at most (a feedback entry holds the texture in 16 bits).
inline constexpr std::uint32_t MAXIMUM_VIRTUAL_TEXTURES = 1U << 16U;

/// @brief Levels a virtual texture's page-table record has room for (2^18 texels in tiles of 64: 13 levels).
inline constexpr std::uint32_t MAXIMUM_VIRTUAL_TEXTURE_LEVELS = 16;

/// @brief Tile pools a VirtualTextureProvider has at most (one per tile size and set of layer formats).
inline constexpr std::uint32_t MAXIMUM_VIRTUAL_TEXTURE_POOLS = 8;

/// @brief Words of the page-table buffer's header (docs/asset-formats.md "Virtual-texture page tables").
inline constexpr std::uint32_t VIRTUAL_TEXTURE_TABLE_HEADER_WORDS = 16;

/// @brief Words of a pool's record in the page-table buffer.
inline constexpr std::uint32_t VIRTUAL_TEXTURE_POOL_RECORD_WORDS = 16;

/// @brief Word of a pool record where its layers' shader indices begin (GpuSink::shader_index() of each layer's texture array).
inline constexpr std::uint32_t VIRTUAL_TEXTURE_POOL_RECORD_IMAGES_WORD = 8;

/// @brief Words of a virtual texture's record in the page-table buffer.
inline constexpr std::uint32_t VIRTUAL_TEXTURE_RECORD_WORDS = 32;

/// @brief Word of a texture record where its levels' first entries begin (one word per level).
inline constexpr std::uint32_t VIRTUAL_TEXTURE_RECORD_LEVELS_WORD = 8;

/// @brief Bit of a page-table entry set when it maps a tile.
inline constexpr std::uint32_t VIRTUAL_PAGE_VALID = 1U << 31U;

/// @brief Shift of a page-table entry's level (5 bits): the level of the tile it maps (its own, or an ancestor's).
inline constexpr std::uint32_t VIRTUAL_PAGE_LEVEL_SHIFT = 24;

/// @brief Mask of a page-table entry's pool slot.
inline constexpr std::uint32_t VIRTUAL_PAGE_SLOT_MASK = (1U << 24U) - 1U;

/// @brief The highest mip bias a VirtualTextureProvider raises under memory pressure.
inline constexpr std::uint32_t MAXIMUM_VIRTUAL_TEXTURE_MIP_BIAS = 4;

/// @brief Words before the entries of a virtual-texture feedback buffer: the entries appended (also those past the
///        capacity), the capacity, two reserved (docs/asset-formats.md "Virtual-texture feedback buffers").
inline constexpr std::uint32_t VIRTUAL_TEXTURE_FEEDBACK_HEADER_WORDS = 4;

/// @brief Updates a virtual-texture request stays without feedback asking for it again.
inline constexpr std::uint32_t VIRTUAL_TEXTURE_REQUEST_FRAMES = 60;

/// @brief Updates since its last use during which a resident tile is not evicted (feedback often reports a visible tile only
///        every few frames).
inline constexpr std::uint32_t VIRTUAL_TEXTURE_PROTECTED_FRAMES = 4;

/// @brief Updates without memory pressure after which a VirtualTextureProvider lowers its mip bias by one and lets its pools
///        grow back by an eighth.
inline constexpr std::uint32_t VIRTUAL_TEXTURE_RELAX_FRAMES = 120;

/// @brief Updates before a tile that failed to load is requested again.
inline constexpr std::uint32_t VIRTUAL_TEXTURE_RETRY_FRAMES = 30;

/// @brief Failures after which a tile is not requested again (a tail tile: the texture is TAIL_FAILED).
inline constexpr std::uint32_t VIRTUAL_TEXTURE_MAXIMUM_FAILURES = 3;

/// @brief The largest read alignment (unbuffered packs: the sector size) a VirtualTextureProvider reads tiles with.
inline constexpr std::uint32_t VIRTUAL_TEXTURE_MAXIMUM_READ_ALIGNMENT = 4096;

/// @brief Buckets of a VirtualTextureProvider's frames-to-resolve histogram (the last counts that many frames and more).
inline constexpr std::uint32_t VIRTUAL_TEXTURE_RESOLVE_BUCKETS = 64;

/// @brief Magic of a virtualized geometry's head ("GGEO"; docs/asset-formats.md "Virtualized geometry").
inline constexpr std::array<char, 4> GEOMETRY_MAGIC{'G', 'G', 'E', 'O'};

/// @brief Magic of the trailer ending a virtualized geometry's page data ("GGEF": its footer, a copy of the head, before it).
inline constexpr std::array<char, 4> GEOMETRY_FOOTER_MAGIC{'G', 'G', 'E', 'F'};

/// @brief Version of the virtualized-geometry format (2: each cluster's backface cone in the word version 1 reserved).
inline constexpr std::uint16_t GEOMETRY_FORMAT_VERSION = 2;

/// @brief Bytes of a virtualized geometry's header.
inline constexpr std::uint32_t GEOMETRY_HEADER_BYTES = 128;

/// @brief Bytes of an entry of a virtualized geometry's section table.
inline constexpr std::uint32_t GEOMETRY_SECTION_ENTRY_BYTES = 16;

/// @brief Alignment of each section of a virtualized geometry's head (any range of them can be bound as a storage buffer).
inline constexpr std::uint32_t GEOMETRY_SECTION_ALIGNMENT = 256;

/// @brief Bytes of a mesh record.
inline constexpr std::uint32_t GEOMETRY_MESH_BYTES = 64;

/// @brief Bytes of a hierarchy node's frame and of each of its child records (read as uvec4).
inline constexpr std::uint32_t GEOMETRY_NODE_ENTRY_BYTES = 16;

/// @brief Bytes of a cluster group's record.
inline constexpr std::uint32_t GEOMETRY_GROUP_BYTES = 32;

/// @brief Bytes of a cluster's record.
inline constexpr std::uint32_t GEOMETRY_CLUSTER_BYTES = 32;

/// @brief Bytes of a page's record.
inline constexpr std::uint32_t GEOMETRY_PAGE_RECORD_BYTES = 48;

/// @brief Bytes of the trailer ending a virtualized geometry's page data.
inline constexpr std::uint32_t GEOMETRY_TRAILER_BYTES = 24;

/// @brief The bytes a decoded page takes at most by default (the size of a slot of a GPU page pool).
inline constexpr std::uint32_t GEOMETRY_PAGE_BYTES = 128U * 1024U;

/// @brief The smallest decoded page a virtualized geometry may have.
inline constexpr std::uint32_t MINIMUM_GEOMETRY_PAGE_BYTES = 16U * 1024U;

/// @brief The largest decoded page a virtualized geometry may have.
inline constexpr std::uint32_t MAXIMUM_GEOMETRY_PAGE_BYTES = 1024U * 1024U;

/// @brief Triangles a cluster holds at most by default (as many vertices).
inline constexpr std::uint32_t GEOMETRY_CLUSTER_TRIANGLES = 128;

/// @brief The fewest triangles a cluster may be configured to hold at most.
inline constexpr std::uint32_t MINIMUM_GEOMETRY_CLUSTER_TRIANGLES = 16;

/// @brief The most triangles (and vertices) a cluster may hold (8-bit vertex indices within a cluster).
inline constexpr std::uint32_t MAXIMUM_GEOMETRY_CLUSTER_TRIANGLES = 256;

/// @brief Bits of each axis of a quantized position by default (positions on a grid over the geometry's box: shared
///        vertices decode to the same float in every cluster and level).
inline constexpr std::uint32_t GEOMETRY_POSITION_BITS = 18;

/// @brief The fewest bits a quantized position axis may have.
inline constexpr std::uint32_t MINIMUM_GEOMETRY_POSITION_BITS = 8;

/// @brief The most bits a quantized position axis may have.
inline constexpr std::uint32_t MAXIMUM_GEOMETRY_POSITION_BITS = 24;

/// @brief Children of a hierarchy node by default (4: a frame and four child records, 80 bytes).
inline constexpr std::uint32_t GEOMETRY_HIERARCHY_WIDTH = 4;

/// @brief The most children a hierarchy node may have.
inline constexpr std::uint32_t MAXIMUM_GEOMETRY_HIERARCHY_WIDTH = 8;

/// @brief The deepest a mesh's hierarchy may be (traversals keep a fixed stack of this many levels).
inline constexpr std::uint32_t MAXIMUM_GEOMETRY_HIERARCHY_DEPTH = 32;

/// @brief Meshes a virtualized geometry holds at most (a group stores its mesh in 16 bits).
inline constexpr std::uint32_t MAXIMUM_GEOMETRY_MESHES = 65535;

/// @brief Levels a mesh's cluster graph has at most (a group stores its level in 8 bits).
inline constexpr std::uint32_t MAXIMUM_GEOMETRY_LEVELS = 255;

/// @brief Clusters a group holds at most (a group stores its count in 8 bits).
inline constexpr std::uint32_t MAXIMUM_GEOMETRY_GROUP_CLUSTERS = 255;

/// @brief No group: what an original cluster (one no simplification made) refines.
inline constexpr std::uint32_t GEOMETRY_NO_GROUP = 0xFFFFFFFFU;

/// @brief Codes of a hierarchy error per octave (a 16-bit logarithmic scale: 2^(code / steps - offset), rounded up).
inline constexpr std::uint32_t GEOMETRY_ERROR_STEPS = 256;

/// @brief Octaves below 1 a hierarchy error code reaches (code 1 is 2^-128).
inline constexpr std::uint32_t GEOMETRY_ERROR_OFFSET = 128;

/// @brief The hierarchy error code of an infinite error (a terminal group: never replaced by a coarser one).
inline constexpr std::uint32_t GEOMETRY_ERROR_INFINITE = 65535;

/// @brief How much larger than its children's a group's radius is made, at least (relative): the decisions stay monotonic
///        whatever the rounding of the distances.
inline constexpr double GEOMETRY_RADIUS_MARGIN = 1.0 / 4096.0;

/// @brief How much larger than its children's a group's error is made, at least (relative).
inline constexpr double GEOMETRY_ERROR_MARGIN = 1.0 / 1024.0;

/// @brief The default compression level of virtualized-geometry pages (zstd; LZ4 high compression takes 1 to 12).
inline constexpr int GEOMETRY_COMPRESSION_LEVEL = 9;

/// @brief Triangles a scene's mesh has at least to be cooked as virtualized geometry by default (smaller ones stay meshes).
inline constexpr std::uint32_t GEOMETRY_SCENE_MINIMUM_TRIANGLES = 4096;

/// @brief The runtime type of a virtualized geometry's head (GeometryAsset).
inline constexpr std::string_view GEOMETRY_ASSET_TYPE_NAME = "Geometry";

/// @brief The type of a virtualized geometry's page data in a pack (read by ranges, never loaded whole as an asset).
inline constexpr std::string_view GEOMETRY_PAGES_TYPE_NAME = "GeometryPages";

/// @brief Virtualized geometries a GeometryPageProvider streams at most (a feedback entry names one in a word).
inline constexpr std::uint32_t MAXIMUM_STREAMED_GEOMETRIES = 1U << 16U;

/// @brief Words of a geometry page table's header (docs/asset-formats.md "Virtualized-geometry page tables").
inline constexpr std::uint32_t GEOMETRY_TABLE_HEADER_WORDS = 16;

/// @brief Words of a geometry's record in the page table.
inline constexpr std::uint32_t GEOMETRY_RECORD_WORDS = 8;

/// @brief A geometry record's flag: the geometry is streamed (its record and entries are valid).
inline constexpr std::uint32_t GEOMETRY_RECORD_LIVE = 1;

/// @brief Bytes of a decoded page's header (geometry_page_layout(): clusters, vertices, triangles, vertex stride).
inline constexpr std::uint32_t GEOMETRY_DECODED_PAGE_HEADER_BYTES = 16;

/// @brief Bytes of a decoded page's cluster record (first vertex, vertices, first triangle, triangles).
inline constexpr std::uint32_t GEOMETRY_DECODED_CLUSTER_BYTES = 16;

/// @brief Bytes of a DGF block (GeometryCodec::DGF pages: AMD's Dense Geometry Format).
inline constexpr std::uint32_t GEOMETRY_DGF_BLOCK_BYTES = 128;

/// @brief Triangles, and vertices, of a DGF block at most.
inline constexpr std::uint32_t GEOMETRY_DGF_BLOCK_TRIANGLES = 64;

/// @brief Bits of a DGF block's vertex offsets at most: a cluster spanning 2^16 grid steps or more on an axis is encoded through
///        meshoptimizer's codecs instead (DGF pages hold both kinds of clusters).
inline constexpr std::uint32_t GEOMETRY_DGF_OFFSET_BITS = 16;

/// @brief What a DGF page subtracts from grid coordinates (0 to 2^24 − 1) so that a block's anchor fits DGF's signed 24 bits.
inline constexpr std::int32_t GEOMETRY_DGF_POSITION_BIAS = 1 << 23;

/// @brief Bit of a geometry page-table entry set when the page is resident.
inline constexpr std::uint32_t GEOMETRY_PAGE_VALID = 1U << 31U;

/// @brief Mask of a geometry page-table entry's pool slot.
inline constexpr std::uint32_t GEOMETRY_PAGE_SLOT_MASK = (1U << 24U) - 1U;

/// @brief The highest level-of-detail bias (halvings of the traversal's lod_scale) a GeometryPageProvider raises under
///        memory pressure.
inline constexpr std::uint32_t MAXIMUM_GEOMETRY_LOD_BIAS = 4;

/// @brief Updates a geometry page request stays without feedback asking for it again.
inline constexpr std::uint32_t GEOMETRY_REQUEST_FRAMES = 60;

/// @brief Updates since its last use during which a resident page is not evicted.
inline constexpr std::uint32_t GEOMETRY_PROTECTED_FRAMES = 4;

/// @brief Updates without memory pressure after which a GeometryPageProvider lowers its level-of-detail bias by one and lets
///        its pool grow back by an eighth.
inline constexpr std::uint32_t GEOMETRY_RELAX_FRAMES = 120;

/// @brief Updates before a page that failed to load is read again.
inline constexpr std::uint32_t GEOMETRY_RETRY_FRAMES = 30;

/// @brief Failures after which a page is not read again (a root page: the geometry is ROOT_FAILED).
inline constexpr std::uint32_t GEOMETRY_MAXIMUM_FAILURES = 3;

/// @brief The largest read alignment (unbuffered packs: the sector size) a GeometryPageProvider reads pages with.
inline constexpr std::uint32_t GEOMETRY_MAXIMUM_READ_ALIGNMENT = 4096;

/// @brief Buckets of a GeometryPageProvider's frames-to-resolve histogram (the last counts that many frames and more).
inline constexpr std::uint32_t GEOMETRY_RESOLVE_BUCKETS = 64;

/// @brief The key a virtualized geometry's page data derives its GUID from (derive_asset_guid(head's GUID, this)); a scene's
///        meshes use "geometry/<index>/pages" under the scene's GUID.
inline constexpr std::string_view GEOMETRY_PAGES_KEY = "geometry/pages";

/// @brief The Opus bit rate the cooker uses per channel by default.
inline constexpr std::uint32_t DEFAULT_OPUS_BITRATE_PER_CHANNEL = 64000;

/// @brief Sounds at least this long are streamed (AudioEncoding::AUTOMATIC): shorter ones are cooked as PCM16.
inline constexpr double DEFAULT_AUDIO_STREAMING_SECONDS = 5.0;

/// @brief The most frames (samples per channel) an import may decode: 30 minutes at 48 kHz.
inline constexpr std::uint64_t DEFAULT_MAXIMUM_AUDIO_FRAMES = 48000ULL * 60 * 30;

/// @brief Milliseconds of audio an AudioStream's ring holds at least: the decode thread keeps it full, the consumer reads it.
inline constexpr std::uint32_t AUDIO_STREAM_RING_MILLISECONDS = 250;

/// @brief Frames the decode thread decodes at once into a stream's ring.
inline constexpr std::uint32_t AUDIO_STREAM_DECODE_FRAMES = 1024;

/// @brief Milliseconds the decode thread waits between passes over its streams.
inline constexpr std::uint32_t AUDIO_STREAM_POLL_MILLISECONDS = 5;

/// @brief Taps on each side of the cooker's windowed-sinc resampler (Kaiser window).
inline constexpr std::uint32_t AUDIO_RESAMPLER_HALF_TAPS = 32;

/// @brief The type name of a world (WorldAsset: its cell size, data layers and cells).
inline constexpr std::string_view WORLD_ASSET_TYPE_NAME = "World";

/// @brief The type name of a world cell's manifest (WorldCellAsset: the assets it needs and their instances).
inline constexpr std::string_view WORLD_CELL_ASSET_TYPE_NAME = "WorldCell";

/// @brief The version of the world and cell formats this build writes and reads.
inline constexpr std::uint16_t WORLD_FORMAT_VERSION = 1;

/// @brief A world cell's side in meters by default (cells are squares over X and Z, unbounded in Y).
inline constexpr float WORLD_CELL_SIZE = 128.0F;

/// @brief The data layer a world's cells go in by default.
inline constexpr std::string_view WORLD_DEFAULT_LAYER = "default";

/// @brief Data layers a world holds at most.
inline constexpr std::uint32_t MAXIMUM_WORLD_LAYERS = 64;

/// @brief Bytes of a data layer's name at most (UTF-8).
inline constexpr std::uint32_t MAXIMUM_WORLD_LAYER_NAME_BYTES = 255;

/// @brief Cells a world holds at most (every layer).
inline constexpr std::uint32_t MAXIMUM_WORLD_CELLS = 1U << 22U;

/// @brief Assets a cell lists at most.
inline constexpr std::uint32_t MAXIMUM_WORLD_CELL_ASSETS = 1U << 16U;

/// @brief Instances a cell holds at most.
inline constexpr std::uint32_t MAXIMUM_WORLD_CELL_INSTANCES = 1U << 20U;

/// @brief A cell coordinate's magnitude at most in a cooked world (its records store 32-bit coordinates; WorldPosition holds
///        64-bit cells).
inline constexpr std::int64_t MAXIMUM_WORLD_CELL_COORDINATE = (std::int64_t{1} << 30) - 1;

/// @brief No asset (an instance without a collision shape).
inline constexpr std::uint32_t WORLD_NO_ASSET = 0xFFFFFFFFU;

/// @brief The key of a scene's world (derive_asset_guid(scene GUID, WORLD_KEY)); its cells' are "cell/<layer>/<x>/<z>".
inline constexpr std::string_view WORLD_KEY = "world";

/// @brief Meters around a streaming source within which cells are wanted (WorldStreamerDescription::load_radius).
inline constexpr float WORLD_LOAD_RADIUS = 256.0F;

/// @brief Meters around a streaming source beyond which cells are released (larger than the load radius: hysteresis).
inline constexpr float WORLD_UNLOAD_RADIUS = 320.0F;

/// @brief Seconds of a source's velocity the streaming policy follows ahead (cells along that path are wanted too).
inline constexpr float WORLD_PREDICTION_SECONDS = 2.0F;

/// @brief Cells a streamer holds REQUESTED or LOADING at once.
inline constexpr std::uint32_t WORLD_MAXIMUM_LOADING_CELLS = 16;

/// @brief Time an update of a streamer gives cell activations and deactivations.
inline constexpr std::chrono::nanoseconds WORLD_ACTIVATION_BUDGET{1'000'000};

/// @brief Share of the path to a cell reached by prediction alone added to its key (it comes after the cells the source is near).
inline constexpr double WORLD_PREDICTION_KEY_SHARE = 0.5;

/// @brief Cells added to the key of a cell behind a source's view direction.
inline constexpr double WORLD_BEHIND_VIEW_PENALTY = 0.5;

/// @brief The memory guard's lowest factor on a streamer's radii.
inline constexpr float WORLD_MINIMUM_RADIUS_FACTOR = 0.5F;

/// @brief The factor the memory guard multiplies a streamer's radii by under HIGH pressure.
inline constexpr float WORLD_RADIUS_SHRINK_HIGH = 0.85F;

/// @brief The factor the memory guard multiplies a streamer's radii by under CRITICAL pressure.
inline constexpr float WORLD_RADIUS_SHRINK_CRITICAL = 0.7F;

/// @brief What the memory guard adds back to a streamer's radius factor after WORLD_RELAX_UPDATES quiet updates (up to 1).
inline constexpr float WORLD_RADIUS_RELAX_STEP = 0.1F;

/// @brief Quiet updates (no shrink) before the memory guard raises a streamer's radius factor again.
inline constexpr std::uint32_t WORLD_RELAX_UPDATES = 120;

/// @brief Updates before a cell whose manifest failed is requested again (reloaded).
inline constexpr std::uint32_t WORLD_RETRY_UPDATES = 60;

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
        EnumeratorName{assets::GpuTextureFlag::ARRAY, "ARRAY"},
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

template<>
struct EnumerationTraits<assets::ImportKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::ImportKind::SCENE, "SCENE"},
        EnumeratorName{assets::ImportKind::TEXTURE, "TEXTURE"},
        EnumeratorName{assets::ImportKind::TILED_IMAGE, "TILED_IMAGE"},
        EnumeratorName{assets::ImportKind::AUDIO, "AUDIO"},
        EnumeratorName{assets::ImportKind::SHADER, "SHADER"},
        EnumeratorName{assets::ImportKind::MATERIAL, "MATERIAL"},
        EnumeratorName{assets::ImportKind::PHYSICS, "PHYSICS"},
        EnumeratorName{assets::ImportKind::WORLD, "WORLD"},
        EnumeratorName{assets::ImportKind::BLOB, "BLOB"},
        EnumeratorName{assets::ImportKind::PRECOOKED, "PRECOOKED"},
    };
};

template<>
struct EnumerationTraits<assets::ImportErrorCode>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::ImportErrorCode::NONE, "NONE"},
        EnumeratorName{assets::ImportErrorCode::UNSUPPORTED, "UNSUPPORTED"},
        EnumeratorName{assets::ImportErrorCode::NOT_THIS_FORMAT, "NOT_THIS_FORMAT"},
        EnumeratorName{assets::ImportErrorCode::CORRUPT, "CORRUPT"},
        EnumeratorName{assets::ImportErrorCode::TRUNCATED, "TRUNCATED"},
        EnumeratorName{assets::ImportErrorCode::INVALID_CONTENT, "INVALID_CONTENT"},
        EnumeratorName{assets::ImportErrorCode::LIMIT_EXCEEDED, "LIMIT_EXCEEDED"},
        EnumeratorName{assets::ImportErrorCode::INPUT_OUTPUT, "INPUT_OUTPUT"},
        EnumeratorName{assets::ImportErrorCode::CANCELLED, "CANCELLED"},
        EnumeratorName{assets::ImportErrorCode::INTERNAL, "INTERNAL"},
    };
};

template<>
struct EnumerationTraits<assets::ProbeResult>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::ProbeResult::NOT_THIS_FORMAT, "NOT_THIS_FORMAT"},
        EnumeratorName{assets::ProbeResult::POSSIBLE, "POSSIBLE"},
        EnumeratorName{assets::ProbeResult::CERTAIN, "CERTAIN"},
    };
};

template<>
struct EnumerationTraits<assets::ImporterCapability>
{
    static constexpr bool IS_BITMASK = true;
    static constexpr std::array NAMES{
        EnumeratorName{assets::ImporterCapability::THREAD_SAFE, "THREAD_SAFE"},
        EnumeratorName{assets::ImporterCapability::CANCELLATION, "CANCELLATION"},
        EnumeratorName{assets::ImporterCapability::EXTERNAL_REFERENCES, "EXTERNAL_REFERENCES"},
        EnumeratorName{assets::ImporterCapability::HIGH_DYNAMIC_RANGE, "HIGH_DYNAMIC_RANGE"},
    };
};

template<>
struct EnumerationTraits<assets::TextureFormat>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr bool IS_SPARSE = true;
    static constexpr std::array NAMES{
        EnumeratorName{assets::TextureFormat::UNDEFINED, "UNDEFINED"},
        EnumeratorName{assets::TextureFormat::R8_UNORM, "R8_UNORM"},
        EnumeratorName{assets::TextureFormat::R8G8_UNORM, "R8G8_UNORM"},
        EnumeratorName{assets::TextureFormat::R8G8B8A8_UNORM, "R8G8B8A8_UNORM"},
        EnumeratorName{assets::TextureFormat::R8G8B8A8_SRGB, "R8G8B8A8_SRGB"},
        EnumeratorName{assets::TextureFormat::R16_UNORM, "R16_UNORM"},
        EnumeratorName{assets::TextureFormat::R16_SFLOAT, "R16_SFLOAT"},
        EnumeratorName{assets::TextureFormat::R16G16_UNORM, "R16G16_UNORM"},
        EnumeratorName{assets::TextureFormat::R16G16_SFLOAT, "R16G16_SFLOAT"},
        EnumeratorName{assets::TextureFormat::R16G16B16A16_UNORM, "R16G16B16A16_UNORM"},
        EnumeratorName{assets::TextureFormat::R16G16B16A16_SFLOAT, "R16G16B16A16_SFLOAT"},
        EnumeratorName{assets::TextureFormat::R32_SFLOAT, "R32_SFLOAT"},
        EnumeratorName{assets::TextureFormat::R32G32_SFLOAT, "R32G32_SFLOAT"},
        EnumeratorName{assets::TextureFormat::R32G32B32A32_SFLOAT, "R32G32B32A32_SFLOAT"},
        EnumeratorName{assets::TextureFormat::BC1_RGBA_UNORM_BLOCK, "BC1_RGBA_UNORM_BLOCK"},
        EnumeratorName{assets::TextureFormat::BC1_RGBA_SRGB_BLOCK, "BC1_RGBA_SRGB_BLOCK"},
        EnumeratorName{assets::TextureFormat::BC2_UNORM_BLOCK, "BC2_UNORM_BLOCK"},
        EnumeratorName{assets::TextureFormat::BC2_SRGB_BLOCK, "BC2_SRGB_BLOCK"},
        EnumeratorName{assets::TextureFormat::BC3_UNORM_BLOCK, "BC3_UNORM_BLOCK"},
        EnumeratorName{assets::TextureFormat::BC3_SRGB_BLOCK, "BC3_SRGB_BLOCK"},
        EnumeratorName{assets::TextureFormat::BC4_UNORM_BLOCK, "BC4_UNORM_BLOCK"},
        EnumeratorName{assets::TextureFormat::BC4_SNORM_BLOCK, "BC4_SNORM_BLOCK"},
        EnumeratorName{assets::TextureFormat::BC5_UNORM_BLOCK, "BC5_UNORM_BLOCK"},
        EnumeratorName{assets::TextureFormat::BC5_SNORM_BLOCK, "BC5_SNORM_BLOCK"},
        EnumeratorName{assets::TextureFormat::BC6H_UFLOAT_BLOCK, "BC6H_UFLOAT_BLOCK"},
        EnumeratorName{assets::TextureFormat::BC6H_SFLOAT_BLOCK, "BC6H_SFLOAT_BLOCK"},
        EnumeratorName{assets::TextureFormat::BC7_UNORM_BLOCK, "BC7_UNORM_BLOCK"},
        EnumeratorName{assets::TextureFormat::BC7_SRGB_BLOCK, "BC7_SRGB_BLOCK"},
        EnumeratorName{assets::TextureFormat::ASTC_4x4_UNORM_BLOCK, "ASTC_4x4_UNORM_BLOCK"},
        EnumeratorName{assets::TextureFormat::ASTC_4x4_SRGB_BLOCK, "ASTC_4x4_SRGB_BLOCK"},
    };
};

template<>
struct EnumerationTraits<assets::TextureColorSpace>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::TextureColorSpace::LINEAR, "LINEAR"},
        EnumeratorName{assets::TextureColorSpace::SRGB, "SRGB"},
    };
};

template<>
struct EnumerationTraits<assets::ShaderAssetStage>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::ShaderAssetStage::VERTEX, "VERTEX"},
        EnumeratorName{assets::ShaderAssetStage::TESSELLATION_CONTROL, "TESSELLATION_CONTROL"},
        EnumeratorName{assets::ShaderAssetStage::TESSELLATION_EVALUATION, "TESSELLATION_EVALUATION"},
        EnumeratorName{assets::ShaderAssetStage::GEOMETRY, "GEOMETRY"},
        EnumeratorName{assets::ShaderAssetStage::FRAGMENT, "FRAGMENT"},
        EnumeratorName{assets::ShaderAssetStage::COMPUTE, "COMPUTE"},
        EnumeratorName{assets::ShaderAssetStage::TASK, "TASK"},
        EnumeratorName{assets::ShaderAssetStage::MESH, "MESH"},
        EnumeratorName{assets::ShaderAssetStage::RAY_GENERATION, "RAY_GENERATION"},
        EnumeratorName{assets::ShaderAssetStage::ANY_HIT, "ANY_HIT"},
        EnumeratorName{assets::ShaderAssetStage::CLOSEST_HIT, "CLOSEST_HIT"},
        EnumeratorName{assets::ShaderAssetStage::MISS, "MISS"},
        EnumeratorName{assets::ShaderAssetStage::INTERSECTION, "INTERSECTION"},
        EnumeratorName{assets::ShaderAssetStage::CALLABLE, "CALLABLE"},
    };
};

template<>
struct EnumerationTraits<assets::ShaderBindingKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::ShaderBindingKind::UNIFORM_BUFFER, "UNIFORM_BUFFER"},
        EnumeratorName{assets::ShaderBindingKind::STORAGE_BUFFER, "STORAGE_BUFFER"},
        EnumeratorName{assets::ShaderBindingKind::SAMPLED_IMAGE, "SAMPLED_IMAGE"},
        EnumeratorName{assets::ShaderBindingKind::COMBINED_IMAGE_SAMPLER, "COMBINED_IMAGE_SAMPLER"},
        EnumeratorName{assets::ShaderBindingKind::STORAGE_IMAGE, "STORAGE_IMAGE"},
        EnumeratorName{assets::ShaderBindingKind::SAMPLER, "SAMPLER"},
        EnumeratorName{assets::ShaderBindingKind::UNIFORM_TEXEL_BUFFER, "UNIFORM_TEXEL_BUFFER"},
        EnumeratorName{assets::ShaderBindingKind::STORAGE_TEXEL_BUFFER, "STORAGE_TEXEL_BUFFER"},
        EnumeratorName{assets::ShaderBindingKind::INPUT_ATTACHMENT, "INPUT_ATTACHMENT"},
        EnumeratorName{assets::ShaderBindingKind::ACCELERATION_STRUCTURE, "ACCELERATION_STRUCTURE"},
    };
};

template<>
struct EnumerationTraits<assets::ShaderConstantKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::ShaderConstantKind::BOOLEAN, "BOOLEAN"},
        EnumeratorName{assets::ShaderConstantKind::SIGNED, "SIGNED"},
        EnumeratorName{assets::ShaderConstantKind::UNSIGNED, "UNSIGNED"},
        EnumeratorName{assets::ShaderConstantKind::FLOAT, "FLOAT"},
    };
};

template<>
struct EnumerationTraits<assets::ShaderSourceLanguage>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::ShaderSourceLanguage::GLSL, "GLSL"},
        EnumeratorName{assets::ShaderSourceLanguage::HLSL, "HLSL"},
    };
};

template<>
struct EnumerationTraits<assets::MeshAttribute>
{
    static constexpr bool IS_BITMASK = true;
    static constexpr std::array NAMES{
        EnumeratorName{assets::MeshAttribute::POSITION, "POSITION"},
        EnumeratorName{assets::MeshAttribute::NORMAL, "NORMAL"},
        EnumeratorName{assets::MeshAttribute::TANGENT, "TANGENT"},
        EnumeratorName{assets::MeshAttribute::UV0, "UV0"},
        EnumeratorName{assets::MeshAttribute::UV1, "UV1"},
        EnumeratorName{assets::MeshAttribute::COLOR, "COLOR"},
        EnumeratorName{assets::MeshAttribute::SKIN, "SKIN"},
    };
};

template<>
struct EnumerationTraits<assets::MaterialAlphaMode>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::MaterialAlphaMode::SOLID, "SOLID"},
        EnumeratorName{assets::MaterialAlphaMode::MASK, "MASK"},
        EnumeratorName{assets::MaterialAlphaMode::BLEND, "BLEND"},
    };
};

template<>
struct EnumerationTraits<assets::MaterialTexture>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::MaterialTexture::BASE_COLOR, "BASE_COLOR"},
        EnumeratorName{assets::MaterialTexture::METALLIC_ROUGHNESS, "METALLIC_ROUGHNESS"},
        EnumeratorName{assets::MaterialTexture::NORMAL, "NORMAL"},
        EnumeratorName{assets::MaterialTexture::OCCLUSION, "OCCLUSION"},
        EnumeratorName{assets::MaterialTexture::EMISSIVE, "EMISSIVE"},
        EnumeratorName{assets::MaterialTexture::SPECULAR, "SPECULAR"},
        EnumeratorName{assets::MaterialTexture::SPECULAR_COLOR, "SPECULAR_COLOR"},
        EnumeratorName{assets::MaterialTexture::CLEARCOAT, "CLEARCOAT"},
        EnumeratorName{assets::MaterialTexture::CLEARCOAT_ROUGHNESS, "CLEARCOAT_ROUGHNESS"},
        EnumeratorName{assets::MaterialTexture::CLEARCOAT_NORMAL, "CLEARCOAT_NORMAL"},
        EnumeratorName{assets::MaterialTexture::SHEEN_COLOR, "SHEEN_COLOR"},
        EnumeratorName{assets::MaterialTexture::SHEEN_ROUGHNESS, "SHEEN_ROUGHNESS"},
        EnumeratorName{assets::MaterialTexture::TRANSMISSION, "TRANSMISSION"},
        EnumeratorName{assets::MaterialTexture::THICKNESS, "THICKNESS"},
        EnumeratorName{assets::MaterialTexture::ANISOTROPY, "ANISOTROPY"},
        EnumeratorName{assets::MaterialTexture::IRIDESCENCE, "IRIDESCENCE"},
        EnumeratorName{assets::MaterialTexture::IRIDESCENCE_THICKNESS, "IRIDESCENCE_THICKNESS"},
    };
};

template<>
struct EnumerationTraits<assets::MaterialFlag>
{
    static constexpr bool IS_BITMASK = true;
    static constexpr std::array NAMES{
        EnumeratorName{assets::MaterialFlag::DOUBLE_SIDED, "DOUBLE_SIDED"},
        EnumeratorName{assets::MaterialFlag::UNLIT, "UNLIT"},
    };
};

template<>
struct EnumerationTraits<assets::MaterialExtension>
{
    static constexpr bool IS_BITMASK = true;
    static constexpr std::array NAMES{
        EnumeratorName{assets::MaterialExtension::IOR, "IOR"},
        EnumeratorName{assets::MaterialExtension::SPECULAR, "SPECULAR"},
        EnumeratorName{assets::MaterialExtension::CLEARCOAT, "CLEARCOAT"},
        EnumeratorName{assets::MaterialExtension::SHEEN, "SHEEN"},
        EnumeratorName{assets::MaterialExtension::TRANSMISSION, "TRANSMISSION"},
        EnumeratorName{assets::MaterialExtension::VOLUME, "VOLUME"},
        EnumeratorName{assets::MaterialExtension::ANISOTROPY, "ANISOTROPY"},
        EnumeratorName{assets::MaterialExtension::IRIDESCENCE, "IRIDESCENCE"},
        EnumeratorName{assets::MaterialExtension::DISPERSION, "DISPERSION"},
        EnumeratorName{assets::MaterialExtension::TEXTURE_TRANSFORM, "TEXTURE_TRANSFORM"},
    };
};

template<>
struct EnumerationTraits<assets::TextureContent>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::TextureContent::COLOR, "COLOR"},
        EnumeratorName{assets::TextureContent::NORMAL_MAP, "NORMAL_MAP"},
        EnumeratorName{assets::TextureContent::DATA, "DATA"},
    };
};

template<>
struct EnumerationTraits<assets::TextureEncoding>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::TextureEncoding::KEEP, "KEEP"},
        EnumeratorName{assets::TextureEncoding::AUTOMATIC, "AUTOMATIC"},
        EnumeratorName{assets::TextureEncoding::BC1, "BC1"},
        EnumeratorName{assets::TextureEncoding::BC3, "BC3"},
        EnumeratorName{assets::TextureEncoding::BC4, "BC4"},
        EnumeratorName{assets::TextureEncoding::BC5, "BC5"},
        EnumeratorName{assets::TextureEncoding::BC6H, "BC6H"},
        EnumeratorName{assets::TextureEncoding::BC7, "BC7"},
    };
};

template<>
struct EnumerationTraits<assets::MipmapFilter>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::MipmapFilter::BOX, "BOX"},
        EnumeratorName{assets::MipmapFilter::LINEAR, "LINEAR"},
        EnumeratorName{assets::MipmapFilter::CUBIC, "CUBIC"},
    };
};

template<>
struct EnumerationTraits<assets::BlockCompressionQuality>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::BlockCompressionQuality::FAST, "FAST"},
        EnumeratorName{assets::BlockCompressionQuality::HIGH, "HIGH"},
    };
};

template<>
struct EnumerationTraits<assets::PhysicsShapeKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::PhysicsShapeKind::SPHERE, "SPHERE"},
        EnumeratorName{assets::PhysicsShapeKind::CAPSULE, "CAPSULE"},
        EnumeratorName{assets::PhysicsShapeKind::CYLINDER, "CYLINDER"},
        EnumeratorName{assets::PhysicsShapeKind::CONE, "CONE"},
        EnumeratorName{assets::PhysicsShapeKind::BOX, "BOX"},
        EnumeratorName{assets::PhysicsShapeKind::CONVEX_HULL, "CONVEX_HULL"},
        EnumeratorName{assets::PhysicsShapeKind::TRIANGLE_MESH, "TRIANGLE_MESH"},
        EnumeratorName{assets::PhysicsShapeKind::HEIGHT_FIELD, "HEIGHT_FIELD"},
        EnumeratorName{assets::PhysicsShapeKind::COMPOUND, "COMPOUND"},
        EnumeratorName{assets::PhysicsShapeKind::TETRAHEDRAL_MESH, "TETRAHEDRAL_MESH"},
    };
};

template<>
struct EnumerationTraits<assets::AudioCodec>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::AudioCodec::PCM16, "PCM16"},
        EnumeratorName{assets::AudioCodec::OPUS, "OPUS"},
        EnumeratorName{assets::AudioCodec::VORBIS, "VORBIS"},
    };
};

template<>
struct EnumerationTraits<assets::AudioEncoding>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::AudioEncoding::AUTOMATIC, "AUTOMATIC"},
        EnumeratorName{assets::AudioEncoding::PCM16, "PCM16"},
        EnumeratorName{assets::AudioEncoding::OPUS, "OPUS"},
        EnumeratorName{assets::AudioEncoding::KEEP, "KEEP"},
    };
};

template<>
struct EnumerationTraits<assets::AudioStreamState>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::AudioStreamState::PLAYING, "PLAYING"},
        EnumeratorName{assets::AudioStreamState::ENDED, "ENDED"},
        EnumeratorName{assets::AudioStreamState::DECODE_FAILED, "DECODE_FAILED"},
    };
};

template<>
struct EnumerationTraits<assets::VirtualTextureAddress>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::VirtualTextureAddress::CLAMP, "CLAMP"},
        EnumeratorName{assets::VirtualTextureAddress::WRAP, "WRAP"},
    };
};

template<>
struct EnumerationTraits<assets::VirtualTextureState>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::VirtualTextureState::LOADING, "LOADING"},
        EnumeratorName{assets::VirtualTextureState::READY, "READY"},
        EnumeratorName{assets::VirtualTextureState::TAIL_FAILED, "TAIL_FAILED"},
    };
};

template<>
struct EnumerationTraits<assets::GeometryState>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::GeometryState::LOADING, "LOADING"},
        EnumeratorName{assets::GeometryState::READY, "READY"},
        EnumeratorName{assets::GeometryState::ROOT_FAILED, "ROOT_FAILED"},
    };
};

template<>
struct EnumerationTraits<assets::GeometryPageState>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::GeometryPageState::NOT_RESIDENT, "NOT_RESIDENT"},
        EnumeratorName{assets::GeometryPageState::LOADING, "LOADING"},
        EnumeratorName{assets::GeometryPageState::RESIDENT, "RESIDENT"},
        EnumeratorName{assets::GeometryPageState::QUARANTINED, "QUARANTINED"},
        EnumeratorName{assets::GeometryPageState::BLOCKED, "BLOCKED"},
    };
};

template<>
struct EnumerationTraits<assets::GeometryAttribute>
{
    static constexpr bool IS_BITMASK = true;
    static constexpr std::array NAMES{
        EnumeratorName{assets::GeometryAttribute::NORMAL, "NORMAL"},
        EnumeratorName{assets::GeometryAttribute::UV0, "UV0"},
    };
};

template<>
struct EnumerationTraits<assets::WorldCellAssetFlag>
{
    static constexpr bool IS_BITMASK = true;
    static constexpr std::array NAMES{
        EnumeratorName{assets::WorldCellAssetFlag::SHARED, "SHARED"},
    };
};

template<>
struct EnumerationTraits<assets::WorldCellState>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::WorldCellState::UNLOADED, "UNLOADED"},
        EnumeratorName{assets::WorldCellState::REQUESTED, "REQUESTED"},
        EnumeratorName{assets::WorldCellState::LOADING, "LOADING"},
        EnumeratorName{assets::WorldCellState::LOADED, "LOADED"},
        EnumeratorName{assets::WorldCellState::ACTIVE, "ACTIVE"},
        EnumeratorName{assets::WorldCellState::DEACTIVATING, "DEACTIVATING"},
    };
};

template<>
struct EnumerationTraits<assets::GeometryCodec>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::GeometryCodec::MESHOPTIMIZER, "MESHOPTIMIZER"},
        EnumeratorName{assets::GeometryCodec::DGF, "DGF"},
    };
};

template<>
struct EnumerationTraits<assets::GeometrySection>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::GeometrySection::MESHES, "MESHES"},
        EnumeratorName{assets::GeometrySection::NODES, "NODES"},
        EnumeratorName{assets::GeometrySection::GROUPS, "GROUPS"},
        EnumeratorName{assets::GeometrySection::CLUSTERS, "CLUSTERS"},
        EnumeratorName{assets::GeometrySection::PAGES, "PAGES"},
        EnumeratorName{assets::GeometrySection::PAGE_DEPENDENCIES, "PAGE_DEPENDENCIES"},
        EnumeratorName{assets::GeometrySection::ROOT_PAGES, "ROOT_PAGES"},
    };
};

template<>
struct EnumerationTraits<assets::GeometryChildKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{assets::GeometryChildKind::EMPTY, "EMPTY"},
        EnumeratorName{assets::GeometryChildKind::NODE, "NODE"},
        EnumeratorName{assets::GeometryChildKind::GROUP, "GROUP"},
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
static_assert(verify<assets::ImportKind>(), "EnumerationTraits<assets::ImportKind>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::ImportErrorCode>(), "EnumerationTraits<assets::ImportErrorCode>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::ProbeResult>(), "EnumerationTraits<assets::ProbeResult>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::ImporterCapability>(), "EnumerationTraits<assets::ImporterCapability>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::TextureFormat>(), "EnumerationTraits<assets::TextureFormat>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::TextureColorSpace>(), "EnumerationTraits<assets::TextureColorSpace>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::ShaderAssetStage>(), "EnumerationTraits<assets::ShaderAssetStage>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::ShaderBindingKind>(), "EnumerationTraits<assets::ShaderBindingKind>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::ShaderConstantKind>(), "EnumerationTraits<assets::ShaderConstantKind>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::ShaderSourceLanguage>(), "EnumerationTraits<assets::ShaderSourceLanguage>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::MeshAttribute>(), "EnumerationTraits<assets::MeshAttribute>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::MaterialAlphaMode>(), "EnumerationTraits<assets::MaterialAlphaMode>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::MaterialTexture>(), "EnumerationTraits<assets::MaterialTexture>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::MaterialFlag>(), "EnumerationTraits<assets::MaterialFlag>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::MaterialExtension>(), "EnumerationTraits<assets::MaterialExtension>::NAMES is out of sync with the enumeration");
static_assert(ENUMERATOR_COUNT<assets::MaterialTexture> == assets::MATERIAL_TEXTURE_SLOTS);
static_assert(verify<assets::TextureContent>(), "EnumerationTraits<assets::TextureContent>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::TextureEncoding>(), "EnumerationTraits<assets::TextureEncoding>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::MipmapFilter>(), "EnumerationTraits<assets::MipmapFilter>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::BlockCompressionQuality>(), "EnumerationTraits<assets::BlockCompressionQuality>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::PhysicsShapeKind>(), "EnumerationTraits<assets::PhysicsShapeKind>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::AudioCodec>(), "EnumerationTraits<assets::AudioCodec>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::AudioEncoding>(), "EnumerationTraits<assets::AudioEncoding>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::AudioStreamState>(), "EnumerationTraits<assets::AudioStreamState>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::VirtualTextureAddress>(), "EnumerationTraits<assets::VirtualTextureAddress>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::VirtualTextureState>(), "EnumerationTraits<assets::VirtualTextureState>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::GeometryState>(), "EnumerationTraits<assets::GeometryState>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::GeometryPageState>(), "EnumerationTraits<assets::GeometryPageState>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::GeometryAttribute>(), "EnumerationTraits<assets::GeometryAttribute>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::GeometryCodec>(), "EnumerationTraits<assets::GeometryCodec>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::WorldCellAssetFlag>(), "EnumerationTraits<assets::WorldCellAssetFlag>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::WorldCellState>(), "EnumerationTraits<assets::WorldCellState>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::GeometrySection>(), "EnumerationTraits<assets::GeometrySection>::NAMES is out of sync with the enumeration");
static_assert(verify<assets::GeometryChildKind>(), "EnumerationTraits<assets::GeometryChildKind>::NAMES is out of sync with the enumeration");
} // namespace gfx::enumeration_verification
