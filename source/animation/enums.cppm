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

/// @brief A node of an animation graph.
enum class GraphNodeKind : std::uint8_t
{
    CLIP,           ///< Samples the clip bound to a clip slot (its own time, speed, loop mode, sync group).
    BLEND,          ///< Two inputs blended by a float parameter in [0, 1].
    BLEND_SPACE_1D, ///< Inputs placed along a line, blended by a float parameter between the two nearest.
    BLEND_SPACE_2D, ///< Inputs placed in a plane, blended by two float parameters (gradient-band weights).
    LAYERS,         ///< A base and layers on top, each weighted by a parameter and masked, overriding or adding.
    ADDITIVE,       ///< A base and an additive input (deltas) applied with a weight parameter.
    STATE_MACHINE,  ///< States (sub-graphs) and transitions between them (crossfade or inertialization).
    POSE_SNAPSHOT,  ///< A pose the application stored on the character (a ragdoll's last pose to get up from).
};

/// @brief The type of a graph parameter.
enum class ParameterKind : std::uint8_t
{
    FLOAT,   ///< A real number (blend weights, blend-space coordinates, comparisons).
    INTEGER, ///< A whole number (comparisons).
    BOOLEAN, ///< True or false.
    TRIGGER, ///< Set by fire(), cleared by the transition it lets through (or at the end of the update).
};

/// @brief What a transition condition tests.
enum class ConditionKind : std::uint8_t
{
    TRIGGERED,  ///< A TRIGGER parameter was fired (and is consumed by the transition taken).
    GREATER,    ///< A FLOAT or INTEGER parameter is greater than the value.
    LESS,       ///< A FLOAT or INTEGER parameter is less than the value.
    EQUAL,      ///< An INTEGER parameter equals the value.
    IS_TRUE,    ///< A BOOLEAN parameter is true.
    IS_FALSE,   ///< A BOOLEAN parameter is false.
    STATE_ENDS, ///< The source state's clips reached their end (ONCE) or the value's fraction of their duration (LOOP).
    STATE_TIME, ///< The source state has been active for at least the value in seconds.
};

/// @brief How a transition blends its source state into its target.
enum class TransitionBlend : std::uint8_t
{
    CROSSFADE,       ///< Both states evaluated and blended over the duration.
    INERTIALIZATION, ///< Only the target evaluated; the source's offset and velocity decay over the duration (quintic, Bollo).
};

/// @brief The shape of a crossfade's weight over its duration.
enum class BlendCurve : std::uint8_t
{
    LINEAR, ///< Proportional to the elapsed fraction.
    SMOOTH, ///< Smoothstep: 3t² − 2t³ (no jump in speed at either end).
};

/// @brief Why an animation graph is refused (compile errors name these; run-time checks list them).
enum class GraphProblem : std::uint8_t
{
    CAPACITY_EXCEEDED,       ///< More nodes, parameters, states, transitions, conditions, values or masks than a graph holds.
    MISSING_ROOT,            ///< The graph has no root node.
    MISSING_NAME,            ///< A parameter, clip slot, state, mask or state machine has no name.
    DUPLICATE_PARAMETER,     ///< Two parameters have the same name.
    DUPLICATE_STATE,         ///< Two states of a state machine have the same name.
    DUPLICATE_MASK,          ///< Two masks have the same name.
    UNKNOWN_NODE,            ///< A node refers to a node that does not exist.
    UNKNOWN_PARAMETER,       ///< A node or condition refers to a parameter that does not exist.
    UNKNOWN_STATE,           ///< A transition names a state its state machine lacks.
    UNKNOWN_MASK,            ///< A layer names a mask the graph lacks.
    PARAMETER_KIND_MISMATCH, ///< A parameter is used as another kind (a trigger compared, a boolean blended).
    NODE_USED_TWICE,         ///< A node has two parents (graphs are trees).
    UNUSED_NODE,             ///< A node is neither the root nor under it.
    WRONG_INPUT_COUNT,       ///< A node has a number of inputs its kind does not take.
    BLEND_SPACE_POSITIONS,   ///< A blend space's positions are not increasing (1D) or two coincide (2D).
    EMPTY_STATE_MACHINE,     ///< A state machine has no state.
    UNREACHABLE_STATE,       ///< No transition leads to a state other than the initial one.
    INVALID_VALUE,           ///< A duration, speed, weight or threshold is not finite or out of range.
    TOO_DEEP,                ///< Nodes nest deeper than MAXIMUM_GRAPH_DEPTH.
    EMPTY_MASK,              ///< A mask names no joint.
};

/// @brief Where a character's joints come from this frame.
enum class JointSource : std::uint8_t
{
    CPU_EVALUATION,   ///< The graph evaluated on the CPU (and the procedural pipeline after it).
    TEXTURE_PLAYBACK, ///< The GPU samples a baked bone matrix texture: no joint work on the CPU.
    PREVIOUS_POSE,    ///< The last pose kept (update-rate level of detail).
    SKIPPED,          ///< Culled: times advance (and events, when wanted), nothing is produced.
    GPU_EVALUATION,   ///< The graph's control on the CPU, its pose evaluated on the GPU (a pose program): no CPU pose.
};

/// @brief A command of a pose program (the evaluation of an animation graph, run on the GPU).
enum class PoseCommandKind : std::uint8_t
{
    SAMPLE,   ///< A clip sampled at a time into a register (the rest pose under it, the identity for an additive clip).
    BLEND,    ///< Consecutive registers averaged by weights into the first (the rest pose where they weigh nothing).
    OVERRIDE, ///< A register blended over another at a weight, per joint by a mask.
    ADDITIVE, ///< A register's deltas applied to another at a weight, per joint by a mask.
    SNAPSHOT, ///< The character's stored pose snapshot into a register.
    INERTIALIZE, ///< A state machine's inertialization offsets (taken from its history when the transition starts) decayed onto a register.
    HISTORY,  ///< A register shifted into a state machine's last two poses (what inertialization starts from).
    TWO_BONE, ///< Two-bone IK on the final pose (after the program's other commands; operands: the chain and its target).
    FABRIK,   ///< FABRIK on the final pose (operands: the chain, its limits and its target).
    LOOK_AT,  ///< Look-at on the final pose (operands: the chain and its target).
    ADAPT,    ///< The adaptive layers (feet, pelvis, slopes, stairs, balance, legs) on the pose before the chains, from the ground
              ///< probes a GPU physics world answered; the next step's probes written from the final pose.
};

/// @brief Where a character's vertices are skinned this frame.
enum class SkinningPath : std::uint8_t
{
    GPU_COMPUTE, ///< A compute pass writes skinned vertices every later pass reuses.
    GPU_VERTEX,  ///< The application's vertex shader skins from the palette.
    CPU,         ///< Skinned on the CPU into the character's vertices.
    NONE,        ///< Not skinned (no mesh, or joints only).
};

/// @brief How an inverse kinematics joint limit restricts a joint's rotation.
enum class JointLimitKind : std::uint8_t
{
    NONE,        ///< Unrestricted.
    HINGE,       ///< Only a rotation about one axis, within a range of angles.
    SWING_TWIST, ///< A swing within a cone about an axis and a twist about it within a range.
};

/// @brief The shape a ground probe casts.
enum class ProbeKind : std::uint8_t
{
    RAY,    ///< A ray (a point moved along the direction).
    SPHERE, ///< A sphere moved along the direction.
};

/// @brief Stairs the adaptive layers found ahead of a character.
enum class StairState : std::uint8_t
{
    NONE, ///< No step ahead.
    UP,   ///< A step up ahead.
    DOWN, ///< A step down ahead.
};

/// @brief The shape of a ragdoll part.
enum class RagdollShape : std::uint8_t
{
    CAPSULE, ///< From the joint to its child (or along the part axis), of the part radius.
    BOX,     ///< A box of the part half extents, centered between the joint and its child.
    SPHERE,  ///< A sphere of the part radius at the joint.
};

/// @brief How a ragdoll part is joined to its parent part.
enum class RagdollJoint : std::uint8_t
{
    CONE_TWIST,      ///< A swing cone about the twist axis and a twist range (shoulders, hips, spine, neck).
    HINGE,           ///< One rotation about the axis within a range (knees, elbows).
    BALL_AND_SOCKET, ///< Free rotation about the joint.
    FIXED,           ///< No relative motion (a welded part).
};

/// @brief Where a ragdoll blend controller is between animation and physics.
enum class RagdollState : std::uint8_t
{
    ANIMATION,             ///< The pose is the animation; the bodies follow it.
    BLENDING_TO_RAGDOLL,   ///< The pose moves from the animation to the bodies over the blend time.
    RAGDOLL,               ///< The pose is the bodies.
    BLENDING_TO_ANIMATION, ///< The pose moves from the bodies back to the animation over the blend time.
};

/// @brief How a simulated ragdoll moves.
enum class RagdollMode : std::uint8_t
{
    PASSIVE, ///< Limp: only the joints, their friction and the world act.
    ACTIVE,  ///< Muscles drive the parts toward the animated pose.
};

/// @brief Which way a ragdoll lies when it comes to rest.
enum class GetUpSide : std::uint8_t
{
    FACE_UP,   ///< On its back.
    FACE_DOWN, ///< On its front.
};

/// @brief What AnimationLibrary::reload_asset() did with a new version of an asset.
enum class AssetReloadResult : std::uint8_t
{
    RELOADED, ///< Its clips were replaced behind their handles (characters rebind at their next update).
    REFUSED,  ///< Valid but incompatible (a skeleton changed): nothing replaced; characters must be created again.
    UNREADABLE, ///< Unreadable or not a valid asset: nothing replaced.
};

/// @brief What went wrong in an AnimationSystem update (AnimationFrameReport::problems): the hot path never throws.
enum class AnimationFrameProblem : std::uint32_t
{
    NONE = 0,                  ///< Nothing.
    EVENTS_DROPPED = 1U << 0,  ///< An event queue was full: events were dropped.
    BUDGET_DEMOTIONS = 1U << 1, ///< The CPU budget kept characters at their previous pose.
    FALLBACKS = 1U << 2,       ///< Choices could not be honored (GPU skinning or texture playback unavailable or refused).
    CLIPS_REBOUND = 1U << 3,   ///< Characters rebound their clips after a hot reload (cursors reset).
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

/// @brief Nodes of an animation graph, at most.
inline constexpr std::uint32_t MAXIMUM_GRAPH_NODES = 128;

/// @brief Parameters of an animation graph, at most.
inline constexpr std::uint32_t MAXIMUM_GRAPH_PARAMETERS = 64;

/// @brief States of an animation graph (all its state machines), at most.
inline constexpr std::uint32_t MAXIMUM_GRAPH_STATES = 64;

/// @brief Transitions of an animation graph, at most.
inline constexpr std::uint32_t MAXIMUM_GRAPH_TRANSITIONS = 128;

/// @brief Transition conditions of an animation graph, at most.
inline constexpr std::uint32_t MAXIMUM_GRAPH_CONDITIONS = 256;

/// @brief Inputs of the nodes of an animation graph (children and layers), at most.
inline constexpr std::uint32_t MAXIMUM_GRAPH_INPUTS = 256;

/// @brief Blend-space coordinates of an animation graph, at most.
inline constexpr std::uint32_t MAXIMUM_GRAPH_VALUES = 512;

/// @brief Masks of an animation graph, at most.
inline constexpr std::uint32_t MAXIMUM_GRAPH_MASKS = 16;

/// @brief Joints named by the masks of an animation graph, at most.
inline constexpr std::uint32_t MAXIMUM_GRAPH_MASK_JOINTS = 128;

/// @brief How deep the nodes of an animation graph nest, at most.
inline constexpr std::uint32_t MAXIMUM_GRAPH_DEPTH = 16;

/// @brief "No node", "no parameter", "no mask", "any state" in graph definitions.
inline constexpr std::uint16_t NO_GRAPH_NODE = 0xFFFF;

/// @brief Events of clips contributing less than this weight are not reported (graphs may change it).
inline constexpr float DEFAULT_EVENT_WEIGHT_THRESHOLD = 0.5F;

/// @brief Commands of a pose program, at most.
inline constexpr std::uint32_t MAXIMUM_POSE_COMMANDS = 128;

/// @brief Blend weights of a pose program, at most.
inline constexpr std::uint32_t MAXIMUM_POSE_WEIGHTS = 1024;

/// @brief Pose registers a pose program uses, at most (its graph's pose buffers: deeper graphs are evaluated on the CPU).
inline constexpr std::uint32_t MAXIMUM_POSE_REGISTERS = 16;

/// @brief State machines one pose program evaluates, at most.
inline constexpr std::uint32_t MAXIMUM_POSE_MACHINES = 32;

/// @brief "No mask" in a pose command.
inline constexpr std::uint16_t NO_POSE_MASK = 0xFFFF;

/// @brief Joints of a FABRIK chain, at most.
inline constexpr std::uint32_t MAXIMUM_FABRIK_JOINTS = 16;

/// @brief Joints of a look-at chain, at most.
inline constexpr std::uint32_t MAXIMUM_LOOK_AT_JOINTS = 4;

/// @brief Inverse kinematics chains of a character the system solves, at most.
inline constexpr std::uint32_t MAXIMUM_CHARACTER_CHAINS = 8;

/// @brief Effectors of a full-body inverse kinematics problem, at most.
inline constexpr std::uint32_t MAXIMUM_FULL_BODY_EFFECTORS = 8;

/// @brief Joints a full-body inverse kinematics problem moves, at most.
inline constexpr std::uint32_t MAXIMUM_FULL_BODY_JOINTS = 32;

/// @brief Feet of a procedural rig, at most.
inline constexpr std::uint32_t MAXIMUM_FEET = 4;

/// @brief Ground probes a character casts per update, at most (one per foot, two for stairs).
inline constexpr std::uint32_t MAXIMUM_PROBES_PER_CHARACTER = 8;

/// @brief Parts (bodies) of a ragdoll, at most.
inline constexpr std::uint32_t MAXIMUM_RAGDOLL_PARTS = 32;

/// @brief "No part": a root part has no parent part.
inline constexpr std::uint32_t NO_RAGDOLL_PART = 0xFFFFFFFF;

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

template<>
struct EnumerationTraits<animation::GraphNodeKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::GraphNodeKind::CLIP, "CLIP"},
        EnumeratorName{animation::GraphNodeKind::BLEND, "BLEND"},
        EnumeratorName{animation::GraphNodeKind::BLEND_SPACE_1D, "BLEND_SPACE_1D"},
        EnumeratorName{animation::GraphNodeKind::BLEND_SPACE_2D, "BLEND_SPACE_2D"},
        EnumeratorName{animation::GraphNodeKind::LAYERS, "LAYERS"},
        EnumeratorName{animation::GraphNodeKind::ADDITIVE, "ADDITIVE"},
        EnumeratorName{animation::GraphNodeKind::STATE_MACHINE, "STATE_MACHINE"},
        EnumeratorName{animation::GraphNodeKind::POSE_SNAPSHOT, "POSE_SNAPSHOT"},
    };
};

template<>
struct EnumerationTraits<animation::ParameterKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::ParameterKind::FLOAT, "FLOAT"},
        EnumeratorName{animation::ParameterKind::INTEGER, "INTEGER"},
        EnumeratorName{animation::ParameterKind::BOOLEAN, "BOOLEAN"},
        EnumeratorName{animation::ParameterKind::TRIGGER, "TRIGGER"},
    };
};

template<>
struct EnumerationTraits<animation::ConditionKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::ConditionKind::TRIGGERED, "TRIGGERED"},
        EnumeratorName{animation::ConditionKind::GREATER, "GREATER"},
        EnumeratorName{animation::ConditionKind::LESS, "LESS"},
        EnumeratorName{animation::ConditionKind::EQUAL, "EQUAL"},
        EnumeratorName{animation::ConditionKind::IS_TRUE, "IS_TRUE"},
        EnumeratorName{animation::ConditionKind::IS_FALSE, "IS_FALSE"},
        EnumeratorName{animation::ConditionKind::STATE_ENDS, "STATE_ENDS"},
        EnumeratorName{animation::ConditionKind::STATE_TIME, "STATE_TIME"},
    };
};

template<>
struct EnumerationTraits<animation::TransitionBlend>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::TransitionBlend::CROSSFADE, "CROSSFADE"},
        EnumeratorName{animation::TransitionBlend::INERTIALIZATION, "INERTIALIZATION"},
    };
};

template<>
struct EnumerationTraits<animation::BlendCurve>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::BlendCurve::LINEAR, "LINEAR"},
        EnumeratorName{animation::BlendCurve::SMOOTH, "SMOOTH"},
    };
};

template<>
struct EnumerationTraits<animation::GraphProblem>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::GraphProblem::CAPACITY_EXCEEDED, "CAPACITY_EXCEEDED"},
        EnumeratorName{animation::GraphProblem::MISSING_ROOT, "MISSING_ROOT"},
        EnumeratorName{animation::GraphProblem::MISSING_NAME, "MISSING_NAME"},
        EnumeratorName{animation::GraphProblem::DUPLICATE_PARAMETER, "DUPLICATE_PARAMETER"},
        EnumeratorName{animation::GraphProblem::DUPLICATE_STATE, "DUPLICATE_STATE"},
        EnumeratorName{animation::GraphProblem::DUPLICATE_MASK, "DUPLICATE_MASK"},
        EnumeratorName{animation::GraphProblem::UNKNOWN_NODE, "UNKNOWN_NODE"},
        EnumeratorName{animation::GraphProblem::UNKNOWN_PARAMETER, "UNKNOWN_PARAMETER"},
        EnumeratorName{animation::GraphProblem::UNKNOWN_STATE, "UNKNOWN_STATE"},
        EnumeratorName{animation::GraphProblem::UNKNOWN_MASK, "UNKNOWN_MASK"},
        EnumeratorName{animation::GraphProblem::PARAMETER_KIND_MISMATCH, "PARAMETER_KIND_MISMATCH"},
        EnumeratorName{animation::GraphProblem::NODE_USED_TWICE, "NODE_USED_TWICE"},
        EnumeratorName{animation::GraphProblem::UNUSED_NODE, "UNUSED_NODE"},
        EnumeratorName{animation::GraphProblem::WRONG_INPUT_COUNT, "WRONG_INPUT_COUNT"},
        EnumeratorName{animation::GraphProblem::BLEND_SPACE_POSITIONS, "BLEND_SPACE_POSITIONS"},
        EnumeratorName{animation::GraphProblem::EMPTY_STATE_MACHINE, "EMPTY_STATE_MACHINE"},
        EnumeratorName{animation::GraphProblem::UNREACHABLE_STATE, "UNREACHABLE_STATE"},
        EnumeratorName{animation::GraphProblem::INVALID_VALUE, "INVALID_VALUE"},
        EnumeratorName{animation::GraphProblem::TOO_DEEP, "TOO_DEEP"},
        EnumeratorName{animation::GraphProblem::EMPTY_MASK, "EMPTY_MASK"},
    };
};

template<>
struct EnumerationTraits<animation::JointSource>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::JointSource::CPU_EVALUATION, "CPU_EVALUATION"},
        EnumeratorName{animation::JointSource::TEXTURE_PLAYBACK, "TEXTURE_PLAYBACK"},
        EnumeratorName{animation::JointSource::PREVIOUS_POSE, "PREVIOUS_POSE"},
        EnumeratorName{animation::JointSource::SKIPPED, "SKIPPED"},
        EnumeratorName{animation::JointSource::GPU_EVALUATION, "GPU_EVALUATION"},
    };
};

template<>
struct EnumerationTraits<animation::PoseCommandKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::PoseCommandKind::SAMPLE, "SAMPLE"},
        EnumeratorName{animation::PoseCommandKind::BLEND, "BLEND"},
        EnumeratorName{animation::PoseCommandKind::OVERRIDE, "OVERRIDE"},
        EnumeratorName{animation::PoseCommandKind::ADDITIVE, "ADDITIVE"},
        EnumeratorName{animation::PoseCommandKind::SNAPSHOT, "SNAPSHOT"},
        EnumeratorName{animation::PoseCommandKind::INERTIALIZE, "INERTIALIZE"},
        EnumeratorName{animation::PoseCommandKind::HISTORY, "HISTORY"},
        EnumeratorName{animation::PoseCommandKind::TWO_BONE, "TWO_BONE"},
        EnumeratorName{animation::PoseCommandKind::FABRIK, "FABRIK"},
        EnumeratorName{animation::PoseCommandKind::LOOK_AT, "LOOK_AT"},
        EnumeratorName{animation::PoseCommandKind::ADAPT, "ADAPT"},
    };
};

template<>
struct EnumerationTraits<animation::SkinningPath>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::SkinningPath::GPU_COMPUTE, "GPU_COMPUTE"},
        EnumeratorName{animation::SkinningPath::GPU_VERTEX, "GPU_VERTEX"},
        EnumeratorName{animation::SkinningPath::CPU, "CPU"},
        EnumeratorName{animation::SkinningPath::NONE, "NONE"},
    };
};

template<>
struct EnumerationTraits<animation::JointLimitKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::JointLimitKind::NONE, "NONE"},
        EnumeratorName{animation::JointLimitKind::HINGE, "HINGE"},
        EnumeratorName{animation::JointLimitKind::SWING_TWIST, "SWING_TWIST"},
    };
};

template<>
struct EnumerationTraits<animation::ProbeKind>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::ProbeKind::RAY, "RAY"},
        EnumeratorName{animation::ProbeKind::SPHERE, "SPHERE"},
    };
};

template<>
struct EnumerationTraits<animation::StairState>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::StairState::NONE, "NONE"},
        EnumeratorName{animation::StairState::UP, "UP"},
        EnumeratorName{animation::StairState::DOWN, "DOWN"},
    };
};

template<>
struct EnumerationTraits<animation::RagdollShape>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::RagdollShape::CAPSULE, "CAPSULE"},
        EnumeratorName{animation::RagdollShape::BOX, "BOX"},
        EnumeratorName{animation::RagdollShape::SPHERE, "SPHERE"},
    };
};

template<>
struct EnumerationTraits<animation::RagdollJoint>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::RagdollJoint::CONE_TWIST, "CONE_TWIST"},
        EnumeratorName{animation::RagdollJoint::HINGE, "HINGE"},
        EnumeratorName{animation::RagdollJoint::BALL_AND_SOCKET, "BALL_AND_SOCKET"},
        EnumeratorName{animation::RagdollJoint::FIXED, "FIXED"},
    };
};

template<>
struct EnumerationTraits<animation::RagdollState>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::RagdollState::ANIMATION, "ANIMATION"},
        EnumeratorName{animation::RagdollState::BLENDING_TO_RAGDOLL, "BLENDING_TO_RAGDOLL"},
        EnumeratorName{animation::RagdollState::RAGDOLL, "RAGDOLL"},
        EnumeratorName{animation::RagdollState::BLENDING_TO_ANIMATION, "BLENDING_TO_ANIMATION"},
    };
};

template<>
struct EnumerationTraits<animation::RagdollMode>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::RagdollMode::PASSIVE, "PASSIVE"},
        EnumeratorName{animation::RagdollMode::ACTIVE, "ACTIVE"},
    };
};

template<>
struct EnumerationTraits<animation::GetUpSide>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::GetUpSide::FACE_UP, "FACE_UP"},
        EnumeratorName{animation::GetUpSide::FACE_DOWN, "FACE_DOWN"},
    };
};

template<>
struct EnumerationTraits<animation::AssetReloadResult>
{
    static constexpr bool IS_BITMASK = false;
    static constexpr std::array NAMES{
        EnumeratorName{animation::AssetReloadResult::RELOADED, "RELOADED"},
        EnumeratorName{animation::AssetReloadResult::REFUSED, "REFUSED"},
        EnumeratorName{animation::AssetReloadResult::UNREADABLE, "UNREADABLE"},
    };
};

template<>
struct EnumerationTraits<animation::AnimationFrameProblem>
{
    static constexpr bool IS_BITMASK = true;
    static constexpr std::array NAMES{
        EnumeratorName{animation::AnimationFrameProblem::EVENTS_DROPPED, "EVENTS_DROPPED"},
        EnumeratorName{animation::AnimationFrameProblem::BUDGET_DEMOTIONS, "BUDGET_DEMOTIONS"},
        EnumeratorName{animation::AnimationFrameProblem::FALLBACKS, "FALLBACKS"},
        EnumeratorName{animation::AnimationFrameProblem::CLIPS_REBOUND, "CLIPS_REBOUND"},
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
static_assert(verify<animation::GraphNodeKind>(), "EnumerationTraits<animation::GraphNodeKind>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::ParameterKind>(), "EnumerationTraits<animation::ParameterKind>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::ConditionKind>(), "EnumerationTraits<animation::ConditionKind>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::TransitionBlend>(), "EnumerationTraits<animation::TransitionBlend>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::BlendCurve>(), "EnumerationTraits<animation::BlendCurve>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::GraphProblem>(), "EnumerationTraits<animation::GraphProblem>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::JointSource>(), "EnumerationTraits<animation::JointSource>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::SkinningPath>(), "EnumerationTraits<animation::SkinningPath>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::JointLimitKind>(), "EnumerationTraits<animation::JointLimitKind>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::ProbeKind>(), "EnumerationTraits<animation::ProbeKind>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::StairState>(), "EnumerationTraits<animation::StairState>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::RagdollShape>(), "EnumerationTraits<animation::RagdollShape>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::RagdollJoint>(), "EnumerationTraits<animation::RagdollJoint>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::RagdollState>(), "EnumerationTraits<animation::RagdollState>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::RagdollMode>(), "EnumerationTraits<animation::RagdollMode>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::GetUpSide>(), "EnumerationTraits<animation::GetUpSide>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::AssetReloadResult>(), "EnumerationTraits<animation::AssetReloadResult>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::AnimationFrameProblem>(), "EnumerationTraits<animation::AnimationFrameProblem>::NAMES is out of sync with the enumeration");
static_assert(verify<animation::PoseCommandKind>(), "EnumerationTraits<animation::PoseCommandKind>::NAMES is out of sync with the enumeration");
} // namespace gfx::enumeration_verification
