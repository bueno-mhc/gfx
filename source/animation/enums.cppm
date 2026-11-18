/// @file enums.cppm
/// @brief Every enumeration and constant of the gfx animation libraries (the runtime, and later the importers, the GPU
///        resolver and the physics side: one file for all). No other file of these libraries defines either; the
///        enumeration machinery (traits, verification, bitmask operators, spelling and parsing) comes from gfx.core.enums,
///        which this module re-exports. Design: docs/animation-design.md.
///
/// Conventions: enumerators and constants use SCREAMING_SNAKE_CASE and full words; names that platform headers define as
/// macros are avoided, which a CTest test checks. Values of enumerations stored in `.gfxanim` files are written out and
/// never renumbered (docs/animation-format.md).
export module gfx.animation.enums;

import std;
export import gfx.core.enums;

export namespace gfx::animation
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

/// @brief A part of the animation libraries: errors and log records name it ("[gfx::animation::ASSETS] ...").
enum class AnimationSubsystem : std::uint8_t
{
    ASSETS,             ///< The runtime format, the library of loaded assets.
    IMPORT,             ///< Importers and the asset compiler.
    SAMPLING,           ///< Skeletons, poses, clips, sampling, blending, skinning on the CPU.
    GRAPH,              ///< Blend trees, layers, state machines, parameters.
    CPU_RESOLVER,       ///< Characters, the execution policy, the CPU resolver.
    GPU_RESOLVER,       ///< The GPU resolver: palettes, skinning passes.
    TEXTURE_ANIMATION,  ///< Bone matrix, vertex animation and morph-target textures.
    INVERSE_KINEMATICS, ///< Two-bone, FABRIK and full-body solvers.
    ADAPTIVE_MOVEMENT,  ///< Probes, feet, slopes, stairs, balance.
    RAGDOLL,            ///< Ragdoll construction, controllers, blending.
};

/// @brief A section of a `.gfxanim` blob. The values are stored in files (docs/animation-format.md): new kinds are
///        appended, never renumbered; readers skip kinds they do not know.
enum class AnimationAssetSection : std::uint32_t
{
    NAMES = 0,     ///< UTF-8 names (joints, skeletons, clips, events, curves, skins, meshes) referred to by index.
    SKELETONS = 1, ///< Skeletons: parents, rest poses (SoA groups), joint names.
    CLIPS = 2,     ///< Clips: tracks, key times and values (exact or quantized), ranges, events, curves, root motion.
    SKINS = 3,     ///< Skins: palettes of joints and inverse bind matrices.
    MESHES = 4,    ///< Meshes: vertex, skin, index streams and per-vertex morph lists, laid out for upload.
};

/// @brief How much AnimationAssetView::parse() reads.
enum class AssetVerification : std::uint8_t
{
    STRUCTURE, ///< Header, section table, bounds, alignment and every section's content.
    CHECKSUMS, ///< STRUCTURE and every xxHash64 checksum (the whole blob is read).
};

/// @brief Problem AnimationAssetView::parse() found in a `.gfxanim` blob.
enum class AssetProblem : std::uint8_t
{
    TRUNCATED,                 ///< The blob is shorter than its header or than the size its header gives.
    BAD_MAGIC,                 ///< The blob does not start with ANIMATION_ASSET_MAGIC: not an animation asset.
    UNSUPPORTED_VERSION,       ///< The major version is not ANIMATION_ASSET_VERSION_MAJOR: import the sources again.
    WRONG_ENDIANNESS,          ///< The endianness tag reads differently: written big-endian.
    SIZE_MISMATCH,             ///< The size in the header is not the size of the blob.
    CHECKSUM_MISMATCH,         ///< The checksum of the header does not match the blob.
    MISALIGNED_BLOB,           ///< The blob's first byte is not at a multiple of ANIMATION_ASSET_ALIGNMENT in memory.
    SECTION_OUT_OF_BOUNDS,     ///< A section (or the section table) extends past the end of the blob.
    MISALIGNED_SECTION,        ///< A section does not start at a multiple of ANIMATION_ASSET_ALIGNMENT.
    SECTION_CHECKSUM_MISMATCH, ///< The checksum of a section does not match its bytes.
    DUPLICATE_SECTION,         ///< A section that may appear once appears several times.
    MISSING_SECTION,           ///< A section another one refers to is absent (skeletons without names).
    MALFORMED_SECTION,         ///< A section's content is inconsistent (sizes, counts, references, values).
};

/// @brief How a track finds values between its keys.
enum class Interpolation : std::uint8_t
{
    STEP,         ///< The previous key's value until the next key.
    LINEAR,       ///< Linear between keys; rotations by normalized linear interpolation along the shorter way.
    CUBIC_SPLINE, ///< Cubic Hermite between keys with in and out tangents (glTF); rotations normalized.
};

/// @brief How a clip's playback ends.
enum class LoopMode : std::uint8_t
{
    ONCE, ///< Stops at its end (or start, played backward).
    LOOP, ///< Wraps around.
};

/// @brief What a clip's root motion takes from its root joint.
enum class RootMotionMode : std::uint8_t
{
    NONE,                ///< Nothing: the root joint moves as animated.
    TRANSLATION,         ///< The horizontal translation (x, z); the root keeps its height.
    TRANSLATION_AND_YAW, ///< The horizontal translation and the rotation about the vertical axis.
    FULL,                ///< The whole translation and rotation.
};

/// @brief How a blend layer combines with the layers under it.
enum class LayerBlendMode : std::uint8_t
{
    OVERRIDE, ///< Weighted average with the other override layers.
    ADDITIVE, ///< Its deltas (an additive clip's pose) applied on top, scaled by its weight.
};

/// @brief What a clip track animates.
enum class TrackTarget : std::uint8_t
{
    TRANSLATION,      ///< A joint's translation (3 components).
    ROTATION,         ///< A joint's rotation (4 components: x, y, z, w).
    SCALE,            ///< A joint's scale (3 components).
    MORPH_WEIGHT,     ///< A morph target's weight (1 component).
    CURVE,            ///< A named float curve (1 component).
    ROOT_TRANSLATION, ///< The extracted root motion's translation (3 components).
    ROOT_ROTATION,    ///< The extracted root motion's rotation (4 components).
};

/// @brief How a track's values are stored.
enum class KeyEncoding : std::uint8_t
{
    EXACT,     ///< 32-bit floats.
    QUANTIZED, ///< 16-bit words: rotations "smallest three", translations and scales over the track's range.
};

/// @brief Properties of a clip. Bitmask.
enum class ClipFlag : std::uint32_t
{
    NONE = 0,          ///< No flag.
    ADDITIVE = 1U << 0, ///< Its values are deltas from a reference pose.
};

// =================================================================================================
// Constants
// =================================================================================================

/// @brief "No track": a clip without root motion has NO_TRACK as its root-motion tracks.
inline constexpr std::uint32_t NO_TRACK = 0xFFFFFFFFU;

/// @brief "No skin": a static mesh's skin in `.gfxanim` assets.
inline constexpr std::uint32_t NO_SKIN = 0xFFFFFFFFU;

/// @brief Joint influences of a vertex, at most (4 or 8 per mesh).
inline constexpr std::uint32_t MAXIMUM_SKIN_INFLUENCES = 8;

/// @brief Total blend weight under which a joint keeps the rest pose (no override layer covers it).
inline constexpr float BLEND_WEIGHT_EPSILON = 1.0e-5F;

/// @brief Joints of a skeleton, at most (joint indices fit 16 bits with NO_PARENT_JOINT to spare; palettes index 8 bits).
inline constexpr std::uint32_t MAXIMUM_JOINTS = 256;

/// @brief The parent of a root joint.
inline constexpr std::uint16_t NO_PARENT_JOINT = 0xFFFF;

/// @brief Joints per SoA group of a local pose: one per lane of a 128-bit SIMD register.
inline constexpr std::uint32_t SOA_JOINTS = 4;

/// @brief How far from 1 the squared length of a stored rotation may be (the reader refuses others).
inline constexpr float ROTATION_LENGTH_TOLERANCE = 1.0e-3F;

/// @brief The first 8 bytes of every `.gfxanim` blob.
inline constexpr std::array<char, 8> ANIMATION_ASSET_MAGIC{'G', 'F', 'X', 'A', 'N', 'I', 'M', 'A'};

/// @brief Major version of the format this reader understands: another major version is refused (assets are build
///        products: import the sources again).
inline constexpr std::uint16_t ANIMATION_ASSET_VERSION_MAJOR = 1;

/// @brief Minor version this writer writes: readers skip sections of kinds they do not know.
inline constexpr std::uint16_t ANIMATION_ASSET_VERSION_MINOR = 0;

/// @brief Stored little-endian: reads 0x01020304 when the blob was written little-endian.
inline constexpr std::uint32_t ANIMATION_ASSET_ENDIANNESS_TAG = 0x01020304U;

/// @brief Alignment of the blob in memory, of every section and of every array read in place (SoA groups, matrices).
inline constexpr std::uint32_t ANIMATION_ASSET_ALIGNMENT = 16;

/// @brief Bytes of the header at the start of a blob.
inline constexpr std::uint32_t ANIMATION_ASSET_HEADER_SIZE = 64;

} // namespace gfx::animation

// =================================================================================================
// Enumeration descriptions
// =================================================================================================
export namespace gfx
{

template<>
struct EnumerationTraits<animation::AnimationSubsystem>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::string_view BACKEND_LIBRARY = "gfx::animation"; ///< Errors name these "gfx::animation::<NAME>".
    static constexpr std::array NAMES{
        EnumeratorName{animation::AnimationSubsystem::ASSETS, "ASSETS"},
        EnumeratorName{animation::AnimationSubsystem::IMPORT, "IMPORT"},
        EnumeratorName{animation::AnimationSubsystem::SAMPLING, "SAMPLING"},
        EnumeratorName{animation::AnimationSubsystem::GRAPH, "GRAPH"},
        EnumeratorName{animation::AnimationSubsystem::CPU_RESOLVER, "CPU_RESOLVER"},
        EnumeratorName{animation::AnimationSubsystem::GPU_RESOLVER, "GPU_RESOLVER"},
        EnumeratorName{animation::AnimationSubsystem::TEXTURE_ANIMATION, "TEXTURE_ANIMATION"},
        EnumeratorName{animation::AnimationSubsystem::INVERSE_KINEMATICS, "INVERSE_KINEMATICS"},
        EnumeratorName{animation::AnimationSubsystem::ADAPTIVE_MOVEMENT, "ADAPTIVE_MOVEMENT"},
        EnumeratorName{animation::AnimationSubsystem::RAGDOLL, "RAGDOLL"},
    };
};

template<>
struct EnumerationTraits<animation::AnimationAssetSection>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::AnimationAssetSection::NAMES, "NAMES"},
        EnumeratorName{animation::AnimationAssetSection::SKELETONS, "SKELETONS"},
        EnumeratorName{animation::AnimationAssetSection::CLIPS, "CLIPS"},
        EnumeratorName{animation::AnimationAssetSection::SKINS, "SKINS"},
        EnumeratorName{animation::AnimationAssetSection::MESHES, "MESHES"},
    };
};

template<>
struct EnumerationTraits<animation::AssetVerification>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::AssetVerification::STRUCTURE, "STRUCTURE"},
        EnumeratorName{animation::AssetVerification::CHECKSUMS, "CHECKSUMS"},
    };
};

template<>
struct EnumerationTraits<animation::AssetProblem>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::AssetProblem::TRUNCATED, "TRUNCATED"},
        EnumeratorName{animation::AssetProblem::BAD_MAGIC, "BAD_MAGIC"},
        EnumeratorName{animation::AssetProblem::UNSUPPORTED_VERSION, "UNSUPPORTED_VERSION"},
        EnumeratorName{animation::AssetProblem::WRONG_ENDIANNESS, "WRONG_ENDIANNESS"},
        EnumeratorName{animation::AssetProblem::SIZE_MISMATCH, "SIZE_MISMATCH"},
        EnumeratorName{animation::AssetProblem::CHECKSUM_MISMATCH, "CHECKSUM_MISMATCH"},
        EnumeratorName{animation::AssetProblem::MISALIGNED_BLOB, "MISALIGNED_BLOB"},
        EnumeratorName{animation::AssetProblem::SECTION_OUT_OF_BOUNDS, "SECTION_OUT_OF_BOUNDS"},
        EnumeratorName{animation::AssetProblem::MISALIGNED_SECTION, "MISALIGNED_SECTION"},
        EnumeratorName{animation::AssetProblem::SECTION_CHECKSUM_MISMATCH, "SECTION_CHECKSUM_MISMATCH"},
        EnumeratorName{animation::AssetProblem::DUPLICATE_SECTION, "DUPLICATE_SECTION"},
        EnumeratorName{animation::AssetProblem::MISSING_SECTION, "MISSING_SECTION"},
        EnumeratorName{animation::AssetProblem::MALFORMED_SECTION, "MALFORMED_SECTION"},
    };
};

template<>
struct EnumerationTraits<animation::Interpolation>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::Interpolation::STEP, "STEP"},
        EnumeratorName{animation::Interpolation::LINEAR, "LINEAR"},
        EnumeratorName{animation::Interpolation::CUBIC_SPLINE, "CUBIC_SPLINE"},
    };
};

template<>
struct EnumerationTraits<animation::LoopMode>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::LoopMode::ONCE, "ONCE"},
        EnumeratorName{animation::LoopMode::LOOP, "LOOP"},
    };
};

template<>
struct EnumerationTraits<animation::RootMotionMode>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::RootMotionMode::NONE, "NONE"},
        EnumeratorName{animation::RootMotionMode::TRANSLATION, "TRANSLATION"},
        EnumeratorName{animation::RootMotionMode::TRANSLATION_AND_YAW, "TRANSLATION_AND_YAW"},
        EnumeratorName{animation::RootMotionMode::FULL, "FULL"},
    };
};

template<>
struct EnumerationTraits<animation::LayerBlendMode>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::LayerBlendMode::OVERRIDE, "OVERRIDE"},
        EnumeratorName{animation::LayerBlendMode::ADDITIVE, "ADDITIVE"},
    };
};

template<>
struct EnumerationTraits<animation::TrackTarget>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::TrackTarget::TRANSLATION, "TRANSLATION"},
        EnumeratorName{animation::TrackTarget::ROTATION, "ROTATION"},
        EnumeratorName{animation::TrackTarget::SCALE, "SCALE"},
        EnumeratorName{animation::TrackTarget::MORPH_WEIGHT, "MORPH_WEIGHT"},
        EnumeratorName{animation::TrackTarget::CURVE, "CURVE"},
        EnumeratorName{animation::TrackTarget::ROOT_TRANSLATION, "ROOT_TRANSLATION"},
        EnumeratorName{animation::TrackTarget::ROOT_ROTATION, "ROOT_ROTATION"},
    };
};

template<>
struct EnumerationTraits<animation::KeyEncoding>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::KeyEncoding::EXACT, "EXACT"},
        EnumeratorName{animation::KeyEncoding::QUANTIZED, "QUANTIZED"},
    };
};

template<>
struct EnumerationTraits<animation::ClipFlag>
{
    static constexpr bool IS_BITMASK = true;
    static constexpr std::array NAMES{
        EnumeratorName{animation::ClipFlag::ADDITIVE, "ADDITIVE"},
    };
};

} // namespace gfx

namespace gfx::enumeration_verification
{

static_assert(verify<animation::AnimationSubsystem>(), "EnumerationTraits<animation::AnimationSubsystem>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::AnimationAssetSection>(), "EnumerationTraits<animation::AnimationAssetSection>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::AssetVerification>(), "EnumerationTraits<animation::AssetVerification>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::AssetProblem>(), "EnumerationTraits<animation::AssetProblem>::NAMES is out of sync with the enumeration");

static_assert(verify<animation::Interpolation>(), "EnumerationTraits<animation::Interpolation>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::LoopMode>(), "EnumerationTraits<animation::LoopMode>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::RootMotionMode>(), "EnumerationTraits<animation::RootMotionMode>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::LayerBlendMode>(), "EnumerationTraits<animation::LayerBlendMode>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::TrackTarget>(), "EnumerationTraits<animation::TrackTarget>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::KeyEncoding>(), "EnumerationTraits<animation::KeyEncoding>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::ClipFlag>(), "EnumerationTraits<animation::ClipFlag>::NAMES is out of sync with the enumeration");
} // namespace gfx::enumeration_verification
