// The GPU resolver: meshes uploaded once (a header and their streams in one device-local buffer each, staged and copied by
// prepare()), an output pool with two ranges per character (this frame's and the last), per frame one transient region
// holding the work list, the palettes and the morph weights the system's jobs submit, bone textures baked per clip and skin,
// and one playback instance per character; record() dispatches skinning.comp over the work list. Profiler scopes
// "Animation GPU: ...". GPU_EVALUATION characters (AG0): their skeletons, skins and clips uploaded once as blobs (a header
// and arrays in one device-local buffer each), per frame a job and the pose program with its operands in the frame region,
// pose registers in a device-local scratch buffer; pose_evaluation.comp runs before skinning.comp and writes the palettes.
module;

#define GFX_PROFILE_CATEGORY ::gfx::profiler::ProfilerCategory::ANIMATION
#include <gfx/profiler.hpp>

module gfx.animation.gpu;

import std;
import gfx.enums;
import gfx.errors;
import gfx.handles;
import gfx.interface;
import gfx.core.handles;
import gfx.profiler;
import gfx.animation;
import gfx.animation.gpu.shaders;

namespace gfx::animation
{

namespace
{

/// Vertices per workgroup of skinning.comp (each workgroup loads its character's palette into shared memory once).
constexpr std::uint32_t WORKGROUP_SIZE = 256;

/// Shared memory of skinning.comp: three rows of MAXIMUM_JOINTS palette entries.
constexpr std::uint32_t PALETTE_CACHE_BYTES = MAXIMUM_JOINTS * 3 * 16;

/// Shared memory of pose_evaluation.comp: the model rows and the final local pose (10 floats) of MAXIMUM_JOINTS joints.
constexpr std::uint32_t EVALUATION_SHARED_BYTES = MAXIMUM_JOINTS * 3 * 16 + MAXIMUM_JOINTS * 10 * 4;

/// Words of a work item and of a mesh header (skinning.comp's layouts).
constexpr std::uint32_t ITEM_WORDS = 8;
constexpr std::uint32_t HEADER_WORDS = 16;
constexpr std::uint32_t NO_MORPH_WEIGHTS = 0xFFFFFFFFU;

/// Work item word 7: the palette entries, with this bit when the palette comes from the character's bone texture (word 1 is
/// then its playback instance).
constexpr std::uint32_t TEXTURE_PALETTE = 0x80000000U;

/// No playback instance.
constexpr std::uint32_t NO_INSTANCE = 0xFFFFFFFFU;

/// Playback times are kept relative to an epoch moved forward by this much (start times rewritten) to keep float seconds
/// precise.
constexpr double EPOCH_STEP = 1024.0;

/// A playback instance is rewritten when its frame and the clip time's differ by more than this many frames.
constexpr float PHASE_TOLERANCE = 0.01F;
constexpr std::uint32_t VERTEX_WORDS = 5;

/// Words of an evaluation job (pose_evaluation.comp's layout: 16, then 8 the ADAPT command's outputs), invocations of its
/// workgroups, "nothing" in its tables.
constexpr std::uint32_t JOB_WORDS = 24;

/// The adaptive layers on the GPU: floats of a character's state, probe requests per character, the ADAPT operands the
/// resolver fills (after the system's 58), bytes of the batch's header, of a request and of a result.
constexpr std::uint32_t ADAPT_STATE_FLOATS = 70;
constexpr std::uint32_t ADAPT_PROBES = 8;
constexpr std::uint32_t ADAPT_FILLED = 58;
constexpr std::uint32_t PROBE_HEADER_BYTES = 16;
constexpr std::uint32_t PROBE_REQUEST_BYTES = 64;
constexpr std::uint32_t PROBE_RESULT_BYTES = 48;

/// The body feed of the GPU ragdolls (gpu_xpbd's GPU_XPBD_FEED_HEADER/ENTRY/STATE_BYTES): a count word in a 16-byte header,
/// 128 bytes per entry, 64 bytes per state.
constexpr std::uint32_t FEED_HEADER_BYTES = 16;
constexpr std::uint32_t FEED_ENTRY_BYTES = 128;
constexpr std::uint32_t FEED_STATE_BYTES = 64;

/// A ragdoll's block in the frame (job word 14): part count, first entry, flags, blend weight, the world's position and
/// orientation, an active ragdoll's settings (AG6); per part its joint, body slot, center of mass (0 while kinematic), weight,
/// and an active ragdoll's mass, center of mass, inertia, parent part, connections, muscle.
constexpr std::uint32_t RAGDOLL_HEADER_WORDS = 27;
constexpr std::uint32_t RAGDOLL_PART_WORDS = 21;
constexpr std::uint32_t RAGDOLL_FOLLOW = 1;
constexpr std::uint32_t RAGDOLL_READ = 2;
constexpr std::uint32_t RAGDOLL_ACTIVE = 4;
constexpr std::uint32_t RAGDOLL_RECOVER = 8;
constexpr std::uint32_t RAGDOLL_MUSCLES = 16;

/// An active ragdoll's state kept on the GPU, per feed entry (AG6): the part joint's last animated model rotation, whether set;
/// on the ragdoll's first entry the steps separated, the fall, the standing height.
constexpr std::uint32_t MUSCLE_STATE_FLOATS = 8;
constexpr std::uint32_t NO_RAGDOLL = 0xFFFFFFFFU;
constexpr std::uint32_t EVALUATION_WORKGROUP_SIZE = 64;
constexpr std::uint32_t NO_BLOB = 0xFFFFFFFFU;

/// Words of the blobs' headers.
constexpr std::uint32_t BLOB_HEADER_WORDS = 8;

/// Floats a state machine keeps per joint on the GPU: its last two poses (10 each) and its inertialization offsets (18).
constexpr std::uint32_t HISTORY_FLOATS = 38;

/// pose_evaluation.comp's push constants.
struct EvaluationPush
{
    std::uint32_t frame_buffer = 0;
    std::uint32_t jobs_first = 0;
    std::uint32_t job_count = 0;
    std::uint32_t scratch_buffer = 0;
    std::uint32_t history_buffer = 0;
    std::uint32_t adapt_state_buffer = 0;
    std::uint32_t probe_requests = 0;
    std::uint32_t probe_results = 0;
    std::uint32_t feed_entries = 0;
    std::uint32_t feed_states = 0;
    std::uint32_t ragdoll_state = 0;
};

/// [first, first + count) taken from @p ranges, first fit (nullopt: no room).
auto
take_range(std::vector<std::pair<std::uint32_t, std::uint32_t>>& ranges,
           std::uint32_t count) -> std::optional<std::uint32_t>
{
    for (auto& [first, size] : ranges)
    {
        if (size >= count)
        {
            const std::uint32_t at = first;
            first += count;
            size -= count;
            return at;
        }
    }
    return std::nullopt;
}

/// [first, first + count) given back to @p ranges (neighbors merged).
void
give_range(std::vector<std::pair<std::uint32_t, std::uint32_t>>& ranges,
           std::uint32_t first,
           std::uint32_t count)
{
    ranges.emplace_back(first, count);
    std::ranges::sort(ranges);
    std::vector<std::pair<std::uint32_t, std::uint32_t>> merged;
    for (const auto& range : ranges)
    {
        if (!merged.empty() && merged.back().first + merged.back().second == range.first)
        {
            merged.back().second += range.second;
        }
        else if (range.second > 0)
        {
            merged.push_back(range);
        }
    }
    ranges = std::move(merged);
}

/// @p values appended to @p words as their bits.
void
append_floats(std::vector<std::uint32_t>& words,
              std::span<const float> values)
{
    for (const float value : values)
    {
        words.push_back(std::bit_cast<std::uint32_t>(value));
    }
}

/// @p skeleton as pose_evaluation.comp reads it: joints, depth levels, then the offsets of the parents (0xFFFFFFFF for
/// roots), the depths and the rest pose (10 floats per joint: translation, rotation, scale).
auto
skeleton_words(const SkeletonView& skeleton) -> std::vector<std::uint32_t>
{
    const std::uint32_t joints = skeleton.joint_count();
    std::vector<std::uint32_t> words(BLOB_HEADER_WORDS, 0U);
    words[0] = joints;
    words[2] = static_cast<std::uint32_t>(words.size());
    std::vector<std::uint32_t> depths(joints, 0U);
    std::uint32_t levels = joints > 0 ? 1U : 0U;
    for (std::uint32_t joint = 0; joint < joints; ++joint)
    {
        const JointIndex parent = skeleton.parents()[joint];
        words.push_back(parent == NO_PARENT_JOINT ? NO_BLOB : parent);
        depths[joint] = parent == NO_PARENT_JOINT ? 0U : depths[parent] + 1U;
        levels = std::max(levels, depths[joint] + 1U);
    }
    words[1] = levels;
    words[3] = static_cast<std::uint32_t>(words.size());
    words.insert(words.end(), depths.begin(), depths.end());
    words[4] = static_cast<std::uint32_t>(words.size());
    for (std::uint32_t joint = 0; joint < joints; ++joint)
    {
        const JointTransform rest = soa_joint(skeleton.rest_pose()[joint / SOA_JOINTS], joint % SOA_JOINTS);
        append_floats(words, std::array{rest.translation.x, rest.translation.y, rest.translation.z, rest.rotation.x, rest.rotation.y, rest.rotation.z,
                                        rest.rotation.w, rest.scale.x, rest.scale.y, rest.scale.z});
    }
    words.push_back(0U);
    return words;
}

/// @p skin as pose_evaluation.comp reads it: entries, the offsets of their joints and of their inverse binds (12 floats).
auto
skin_words(const SkinView& skin) -> std::vector<std::uint32_t>
{
    const SkinView::Parts& parts = skin.parts();
    std::vector<std::uint32_t> words(BLOB_HEADER_WORDS, 0U);
    words[0] = skin.size();
    words[1] = static_cast<std::uint32_t>(words.size());
    words.insert(words.end(), parts.joints.begin(), parts.joints.end());
    words[2] = static_cast<std::uint32_t>(words.size());
    for (const AffineMatrix& bind : parts.inverse_bind)
    {
        for (const Vector4& row : bind.rows)
        {
            append_floats(words, std::array{row.x, row.y, row.z, row.w});
        }
    }
    words.push_back(0U);
    return words;
}

/// @p clip's joint tracks as pose_evaluation.comp reads them: joints, flags (1: additive), then the offsets of the channels
/// (per joint translation, rotation, scale: key count (0: none), first time, first value, interpolation | quantized << 2 |
/// range << 8), the times, the exact values, the 16-bit words (two per word, the first low) and the ranges (minimum, extent).
auto
clip_words(const ClipView& clip,
           std::uint32_t joints) -> std::vector<std::uint32_t>
{
    const ClipView::Parts& parts = clip.parts();
    std::vector<std::uint32_t> words(BLOB_HEADER_WORDS + std::size_t{joints} * 12, 0U);
    words[0] = joints;
    words[1] = clip.is_additive() ? 1U : 0U;
    words[2] = BLOB_HEADER_WORDS;
    for (const ClipTrack& track : parts.tracks)
    {
        // Joint tracks come first (sample_clip() stops at the first other one).
        const std::uint32_t channel = track.target == TrackTarget::TRANSLATION ? 0U
                                      : track.target == TrackTarget::ROTATION  ? 1U
                                      : track.target == TrackTarget::SCALE     ? 2U
                                                                               : NO_BLOB;
        if (channel == NO_BLOB)
        {
            break;
        }
        if (track.target_index >= joints)
        {
            continue;
        }
        const std::uint32_t interpolation = track.interpolation == Interpolation::STEP ? 0U : track.interpolation == Interpolation::LINEAR ? 1U : 2U;
        const std::size_t at = BLOB_HEADER_WORDS + std::size_t{track.target_index} * 12 + std::size_t{channel} * 4;
        words[at] = track.key_count;
        words[at + 1] = track.first_time;
        words[at + 2] = track.first_value;
        words[at + 3] = interpolation | (track.encoding == KeyEncoding::QUANTIZED ? 4U : 0U) | (track.range << 8U);
    }
    words[3] = static_cast<std::uint32_t>(words.size());
    append_floats(words, parts.times);
    words[4] = static_cast<std::uint32_t>(words.size());
    append_floats(words, parts.values);
    words[5] = static_cast<std::uint32_t>(words.size());
    for (std::size_t index = 0; index < parts.words.size(); index += 2)
    {
        const std::uint32_t second = index + 1 < parts.words.size() ? parts.words[index + 1] : 0U;
        words.push_back(std::uint32_t{parts.words[index]} | (second << 16U));
    }
    words[6] = static_cast<std::uint32_t>(words.size());
    for (const TrackRange& range : parts.ranges)
    {
        append_floats(words, std::array{range.minimum.x, range.minimum.y, range.minimum.z, range.extent.x, range.extent.y, range.extent.z});
    }
    words.push_back(0U);
    return words;
}

/// skinning.comp's push constants.
struct Push
{
    std::uint32_t frame_buffer = 0;
    std::uint32_t work_first = 0;
    std::uint32_t work_count = 0;
    std::uint32_t output_buffer = 0;
    std::uint32_t playback_buffer = 0;
    std::uint32_t playback_first = 0;
    float now = 0.0F;
};

/// @p mesh as skinning.comp reads it: the header, then positions, normals, tangents, joints (bytes), weights (16 bits),
/// morph offsets and morph deltas, each at a word offset the header gives.
auto
mesh_words(const SkinnedMeshView& mesh) -> std::vector<std::uint32_t>
{
    const SkinnedMeshView::Parts& parts = mesh.parts();
    std::vector<std::uint32_t> words(HEADER_WORDS, 0U);
    words[0] = parts.vertex_count;
    words[1] = parts.influences;
    words[2] = parts.morph_target_count;
    const auto start = [&](std::size_t header) { words[header] = static_cast<std::uint32_t>(words.size()); };
    start(3);
    for (const Vector3& position : parts.positions)
    {
        words.insert(words.end(), {std::bit_cast<std::uint32_t>(position.x), std::bit_cast<std::uint32_t>(position.y), std::bit_cast<std::uint32_t>(position.z)});
    }
    start(4);
    words.insert(words.end(), parts.normals.begin(), parts.normals.end());
    start(5);
    words.insert(words.end(), parts.tangents.begin(), parts.tangents.end());
    start(6);
    for (std::size_t index = 0; index < parts.joints.size(); index += 4)
    {
        std::uint32_t word = 0;
        for (std::size_t byte = 0; byte < 4 && index + byte < parts.joints.size(); ++byte)
        {
            word |= std::uint32_t{parts.joints[index + byte]} << (8U * byte);
        }
        words.push_back(word);
    }
    start(7);
    for (std::size_t index = 0; index < parts.weights.size(); index += 2)
    {
        const std::uint32_t second = index + 1 < parts.weights.size() ? parts.weights[index + 1] : 0U;
        words.push_back(std::uint32_t{parts.weights[index]} | (second << 16U));
    }
    if (!parts.morph_offsets.empty())
    {
        start(8);
        words.insert(words.end(), parts.morph_offsets.begin(), parts.morph_offsets.end());
        start(9);
        for (const MorphDelta& delta : parts.morph_deltas)
        {
            words.push_back(delta.target);
            for (const Vector3& vector : {delta.position, delta.normal, delta.tangent})
            {
                words.insert(words.end(), {std::bit_cast<std::uint32_t>(vector.x), std::bit_cast<std::uint32_t>(vector.y), std::bit_cast<std::uint32_t>(vector.z)});
            }
        }
    }
    words.push_back(0U);
    return words;
}

/// The skinning pass's writes before vertex input and every shader reads them.
constexpr GlobalMemoryBarrier PASS_TO_READERS{.source_stages = PipelineStage::COMPUTE_SHADER,
                                              .source_access = MemoryAccess::SHADER_STORAGE_WRITE,
                                              .destination_stages = PipelineStage::VERTEX_INPUT | PipelineStage::VERTEX_SHADER | PipelineStage::FRAGMENT_SHADER
                                                                    | PipelineStage::COMPUTE_SHADER | PipelineStage::TRANSFER,
                                              .destination_access = MemoryAccess::VERTEX_ATTRIBUTE_READ | MemoryAccess::SHADER_STORAGE_READ
                                                                    | MemoryAccess::TRANSFER_READ};

/// The evaluation pass's writes (palettes, registers) before the skinning pass reads them, and a frame's before the next
/// frame's evaluation writes the registers again.
constexpr GlobalMemoryBarrier EVALUATION_ORDER{.source_stages = PipelineStage::COMPUTE_SHADER,
                                               .source_access = MemoryAccess::SHADER_STORAGE_WRITE,
                                               .destination_stages = PipelineStage::COMPUTE_SHADER,
                                               .destination_access = MemoryAccess::SHADER_STORAGE_READ | MemoryAccess::SHADER_STORAGE_WRITE};

/// The evaluation pass's writes the CPU reads frames later (the ADAPT outputs in the frame region).
constexpr GlobalMemoryBarrier PASS_TO_HOST{.source_stages = PipelineStage::COMPUTE_SHADER,
                                           .source_access = MemoryAccess::SHADER_STORAGE_WRITE,
                                           .destination_stages = PipelineStage::HOST,
                                           .destination_access = MemoryAccess::HOST_READ};

/// Fills of the probe requests in order; then the fills before the evaluation pass reads and writes.
constexpr GlobalMemoryBarrier TRANSFER_ORDER{.source_stages = PipelineStage::TRANSFER,
                                             .source_access = MemoryAccess::TRANSFER_WRITE,
                                             .destination_stages = PipelineStage::TRANSFER,
                                             .destination_access = MemoryAccess::TRANSFER_WRITE};
constexpr GlobalMemoryBarrier TRANSFER_TO_PASS{.source_stages = PipelineStage::TRANSFER,
                                               .source_access = MemoryAccess::TRANSFER_WRITE,
                                               .destination_stages = PipelineStage::COMPUTE_SHADER,
                                               .destination_access = MemoryAccess::SHADER_STORAGE_READ | MemoryAccess::SHADER_STORAGE_WRITE};

/// Earlier reads of the outputs (two frames back) before the pass writes over them.
constexpr GlobalMemoryBarrier READERS_TO_PASS{.source_stages = PipelineStage::VERTEX_INPUT | PipelineStage::VERTEX_SHADER | PipelineStage::FRAGMENT_SHADER
                                                               | PipelineStage::COMPUTE_SHADER | PipelineStage::TRANSFER,
                                              .source_access = MemoryAccess::NONE,
                                              .destination_stages = PipelineStage::COMPUTE_SHADER,
                                              .destination_access = MemoryAccess::SHADER_STORAGE_WRITE};

} // namespace

struct GpuAnimationResolver::State
{
    /// A mesh on the GPU.
    struct GpuMesh
    {
        std::unique_ptr<Buffer> buffer{};
        std::unique_ptr<Buffer> staging{};
        std::uint64_t staged_frame = 0;
        bool uploaded = false;
        std::uint32_t vertex_count = 0;
        std::uint32_t influences = 0;
        std::uint32_t morph_targets = 0;
    };

    /// A character the resolver knows.
    struct CharacterEntry
    {
        bool registered = false;
        std::uint32_t mesh = 0;
        std::array<std::uint32_t, 2> first_vertex{};
        std::uint32_t vertex_count = 0;
        std::uint32_t palette_first = 0;
        std::uint32_t palette_joints = 0;
        std::uint64_t palette_frame = ~std::uint64_t{0};
        SkinHandle skin{};
        std::uint32_t instance = NO_INSTANCE;
        ClipHandle playing{};
        const BoneTexture* texture = nullptr;
        std::uint64_t playback_frame = ~std::uint64_t{0};
        bool evaluable = false;               ///< Its skeleton, skin and clips are blobs (GPU_EVALUATION).
        std::uint32_t skeleton = 0;           ///< Its skeleton's blob.
        std::uint32_t joint_count = 0;        ///< Its skeleton's joints.
        std::uint32_t skin_entries = 0;       ///< Its skin's palette entries.
        std::uint32_t skin_blob = 0;          ///< Its skin's blob.
        std::uint32_t adapt_slot = 0xFFFFFFFFU; ///< Its adaptive state and probe slots (none: not adapted on the GPU).
        std::uint32_t adapt_frames = 0;       ///< Frames its probes were written since its slot was taken.
        ProceduralOutput adapt_output{};      ///< What its adaptive layers did, as last read back.
        bool adapt_output_valid = false;
        std::uint32_t history_first = 0;      ///< Its state machines' histories and offsets in the history buffer.
        std::uint32_t history_floats = 0;     ///< Their floats (0: no state machine).
        std::uint32_t state_machines = 0;     ///< Its graph's state machines.
        std::vector<std::uint32_t> clips{};   ///< Per graph slot: the clip's blob, or NO_BLOB.
        std::uint32_t ragdoll_first = NO_RAGDOLL; ///< Its ragdoll's first feed entry (none: no ragdoll).
        std::vector<GpuRagdollPart> ragdoll_parts{}; ///< Its ragdoll's parts.
        std::array<float, MAXIMUM_RAGDOLL_PARTS> ragdoll_part_weights{}; ///< Each part's blend weight.
        float ragdoll_weight = 0.0F;          ///< The blend weight.
        bool ragdoll_simulated = false;       ///< Dynamic bodies (else kinematic, following).
        std::uint32_t ragdoll_frames = 0;     ///< Frames its entries were written since it was registered.
        std::vector<GpuMusclePart> muscles{}; ///< An active ragdoll's parts (empty: passive).
        GpuMuscleFrame muscle_frame{};        ///< Its settings (parts in `muscles`).
        std::array<std::uint32_t, MAXIMUM_RAGDOLL_PARTS> connections{}; ///< The muscles meeting at each part.
        GpuRagdollReport ragdoll_report{};    ///< As last read back.
    };

    /// A skeleton, skin or clip on the GPU (GPU_EVALUATION): one buffer, uploaded by prepare().
    struct GpuBlob
    {
        std::unique_ptr<Buffer> buffer{};
        std::unique_ptr<Buffer> staging{};
        std::uint64_t staged_frame = 0;
        bool uploaded = false;
        ClipHandle clip{};       ///< A clip's handle (made again after a hot reload).
        std::uint32_t joints = 0; ///< A skeleton's joints; a clip's skeleton's.
    };

    State(Device& device_reference,
          const AnimationLibrary& library_reference,
          const GpuAnimationResolverDescription& description_value,
          std::uint64_t bytes_per_frame)
        : device{&device_reference}
        , library{&library_reference}
        , description{description_value}
        , frame{device_reference, bytes_per_frame, description_value.frames_in_flight, BufferUsage::STORAGE, MemoryLocation::HOST_UPLOAD, "animation frame data"}
        , playback{device_reference, description_value.maximum_characters, description_value.frames_in_flight}
    {
    }

    Device* device = nullptr;
    const AnimationLibrary* library = nullptr;
    GpuAnimationResolverDescription description{};
    TransientBufferAllocator frame;
    std::unique_ptr<ShaderModule> module{};
    std::shared_ptr<ComputePipeline> pipeline{};
    std::unique_ptr<Buffer> outputs{};
    std::vector<std::unique_ptr<GpuMesh>> meshes{};
    std::vector<CharacterEntry> characters{};
    std::vector<std::pair<std::uint32_t, std::uint32_t>> free_ranges{};
    std::vector<std::uint32_t> pending_uploads{};
    TexturePlayback playback;
    std::map<std::pair<ClipHandle, SkinHandle>, std::unique_ptr<BoneTexture>> textures{};
    std::vector<BoneTexture*> pending_textures{};
    std::vector<std::uint32_t> free_instances{};
    double epoch = 0.0;
    bool epoch_set = false;
    float now = 0.0F;

    // GPU_EVALUATION: the pass, the blobs (by handle index), the scratch buffer.
    std::unique_ptr<ShaderModule> evaluation_module{};
    std::shared_ptr<ComputePipeline> evaluation_pipeline{};
    std::unique_ptr<Buffer> scratch{};
    std::unique_ptr<Buffer> histories{};
    std::vector<std::pair<std::uint32_t, std::uint32_t>> free_history_ranges{};
    std::vector<std::unique_ptr<GpuBlob>> skeletons{};
    std::vector<std::unique_ptr<GpuBlob>> skins{};
    std::vector<std::unique_ptr<GpuBlob>> clips{};
    std::vector<GpuBlob*> pending_blobs{};
    std::vector<std::pair<std::uint64_t, std::unique_ptr<Buffer>>> retired{};
    std::uint64_t library_generation = 0;
    bool clips_stale = false;

    // Adaptive layers on the GPU: state, probe requests and results, free slots, slots to clear, the filter; per frame in
    // flight the character of each job (outputs read back when the region comes round again).
    std::unique_ptr<Buffer> adapt_state{};
    std::unique_ptr<Buffer> probe_requests{};
    std::unique_ptr<Buffer> probe_results{};
    std::vector<std::uint32_t> free_adapt_slots{};
    std::vector<std::uint32_t> clear_adapt_slots{};
    std::array<std::uint32_t, 4> probe_filter{};
    std::int32_t probe_group = 0;
    bool probes_connected = false;
    bool probes_cleared = false;
    std::vector<std::vector<std::uint32_t>> job_characters{};

    // GPU ragdolls: the body feed's entries and states, free entries.
    std::unique_ptr<Buffer> feed_entries{};
    std::unique_ptr<Buffer> feed_states{};
    std::vector<std::pair<std::uint32_t, std::uint32_t>> free_feed_ranges{};
    bool feed_cleared = false;
    std::unique_ptr<Buffer> ragdoll_state{};
    std::vector<std::pair<std::uint32_t, std::uint32_t>> clear_ragdoll_states{}; ///< Entries [first, first + count) to clear.

    // This frame.
    std::uint64_t frame_number = 0;
    TransientAllocation work{};
    TransientAllocation palettes{};
    TransientAllocation weights{};
    std::atomic<std::uint32_t> item_count{0};
    std::atomic<std::uint32_t> palette_used{0};
    std::atomic<std::uint32_t> weights_used{0};
    std::atomic<std::uint32_t> palettes_received{0};
    std::atomic<std::uint32_t> refused{0};
    std::atomic<std::uint32_t> texture_played{0};
    std::atomic<std::uint32_t> playback_writes{0};
    TransientAllocation jobs{};
    TransientAllocation evaluation{};
    std::atomic<std::uint32_t> adapted{0};
    std::atomic<std::uint32_t> ragdolls{0};
    std::atomic<std::uint32_t> active_ragdolls{0};
    std::atomic<std::uint32_t> job_count{0};
    std::atomic<std::uint32_t> evaluation_used{0};
    std::atomic<std::uint32_t> scratch_used{0};
    std::uint32_t evaluations = 0;
    std::uint32_t items = 0;
    std::uint32_t workgroups = 0;
    GpuAnimationStatistics statistics{};

    /// Vertices [first, first + count) of the output pool, first fit (nullopt: no room).
    auto allocate_range(std::uint32_t count) -> std::optional<std::uint32_t>
    {
        return take_range(free_ranges, count);
    }

    /// A blob of @p words named @p name, staged for the next prepare().
    auto make_blob(std::span<const std::uint32_t> words,
                   std::string_view name) -> std::unique_ptr<GpuBlob>
    {
        const std::span<const std::byte> bytes = std::as_bytes(words);
        auto blob = std::make_unique<GpuBlob>();
        blob->buffer = device->create_buffer({.size = bytes.size(), .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_DESTINATION,
                                              .debug_name = std::format("{} {}", description.debug_name, name)});
        blob->staging = device->create_buffer({.size = bytes.size(), .usage = BufferUsage::TRANSFER_SOURCE, .location = MemoryLocation::HOST_UPLOAD,
                                               .debug_name = "animation blob staging"});
        std::ranges::copy(bytes, blob->staging->mapped_memory().begin());
        blob->staging->flush_mapped_range();
        pending_blobs.push_back(blob.get());
        return blob;
    }

    /// The blob of clip @p clip (handle index @p index) of a skeleton of @p joints, made on first use.
    auto clip_blob(ClipHandle clip,
                   std::uint32_t index,
                   std::uint32_t joints) -> std::uint32_t
    {
        if (clips.size() <= index)
        {
            clips.resize(index + 1U);
        }
        if (clips[index] == nullptr)
        {
            const ClipView view = library->clip(clip);
            clips[index] = make_blob(clip_words(view, joints), std::format("clip '{}'", view.name()));
            clips[index]->clip = clip;
            clips[index]->joints = joints;
        }
        return index;
    }

    void free_range(std::uint32_t first,
                    std::uint32_t count)
    {
        give_range(free_ranges, first, count);
    }

    /// A character's histories given back (it is released or registered again).
    void free_histories(CharacterEntry& entry)
    {
        if (entry.history_floats > 0)
        {
            give_range(free_history_ranges, entry.history_first, entry.history_floats);
            entry.history_floats = 0;
        }
    }
};

GpuAnimationResolver::GpuAnimationResolver(Device& device,
                                           const AnimationLibrary& library,
                                           GpuAnimationResolverDescription description)
{
    // The capacities checked against the device; the frame region holds the work list, palettes and weights.
    description.frames_in_flight = std::max(1U, description.frames_in_flight);
    const std::uint64_t bytes_per_frame = std::uint64_t{description.maximum_characters} * ITEM_WORDS * 4
                                          + std::uint64_t{description.maximum_palette_entries} * 48 + std::uint64_t{description.maximum_morph_weights} * 4
                                          + std::uint64_t{description.maximum_characters} * JOB_WORDS * 4 + std::uint64_t{description.evaluation_words} * 4 + 1024;
    const std::uint64_t output_bytes = std::uint64_t{description.output_vertices} * VERTEX_WORDS * 4;
    const std::uint64_t scratch_bytes = std::uint64_t{description.evaluation_registers} * 4;
    const std::uint64_t history_bytes = std::uint64_t{description.evaluation_histories} * 4;
    const std::uint64_t range = device.physical_device().properties().limits.maximum_storage_buffer_range;
    if (bytes_per_frame * description.frames_in_flight > range || output_bytes > range || scratch_bytes > range || history_bytes > range)
    {
        throw BackendCapabilityError({.backend = AnimationSubsystem::GPU_RESOLVER,
                                      .operation = "GpuAnimationResolver::GpuAnimationResolver",
                                      .capability = std::format("storage buffers of {} bytes",
                                                                std::max({bytes_per_frame * description.frames_in_flight, output_bytes, scratch_bytes, history_bytes})),
                                      .reason = std::format("'{}' lets shaders address {} bytes of a storage buffer", device.physical_device().properties().name, range),
                                      .suggestion = "lower the description's capacities (characters, palette entries, morph weights, output vertices, "
                                                    "evaluation words, registers and histories)"});
    }
    // The pass's workgroups: 256 invocations, the palette in 12 KiB of shared memory, one workgroup per 256 output vertices.
    const DeviceLimits& limits = device.physical_device().properties().limits;
    const std::uint32_t workgroups = std::max((description.output_vertices + WORKGROUP_SIZE - 1) / WORKGROUP_SIZE, description.maximum_characters);
    if (limits.maximum_compute_workgroup_invocations < WORKGROUP_SIZE || limits.maximum_compute_workgroup_size[0] < WORKGROUP_SIZE
        || limits.maximum_compute_shared_memory_size < std::max(PALETTE_CACHE_BYTES, EVALUATION_SHARED_BYTES)
        || limits.maximum_compute_workgroup_count[0] < workgroups)
    {
        throw BackendCapabilityError({.backend = AnimationSubsystem::GPU_RESOLVER,
                                      .operation = "GpuAnimationResolver::GpuAnimationResolver",
                                      .capability = std::format("compute workgroups of {} invocations with {} bytes of shared memory, {} workgroups per dispatch",
                                                                WORKGROUP_SIZE, std::max(PALETTE_CACHE_BYTES, EVALUATION_SHARED_BYTES), workgroups),
                                      .reason = std::format("'{}' allows {} invocations, {} bytes of shared memory and {} workgroups",
                                                            device.physical_device().properties().name, limits.maximum_compute_workgroup_invocations,
                                                            limits.maximum_compute_shared_memory_size, limits.maximum_compute_workgroup_count[0]),
                                      .suggestion = "skin these characters on the CPU (SkinningPath::CPU), or lower output_vertices"});
    }
    m_state = std::make_unique<State>(device, library, description, bytes_per_frame);
    State& state = *m_state;
    state.module = device.create_shader_module(shaders::skinning_comp);
    state.pipeline = device.create_compute_pipeline({.shader = state.module->handle(), .debug_name = "animation skinning"});
    state.outputs = device.create_buffer({.size = std::max<std::uint64_t>(output_bytes, 16),
                                          .usage = BufferUsage::STORAGE | BufferUsage::VERTEX | BufferUsage::TRANSFER_SOURCE,
                                          .debug_name = std::format("{} skinned vertices", description.debug_name)});
    state.free_ranges.emplace_back(0U, description.output_vertices);
    state.library_generation = library.generation();
    state.evaluation_module = device.create_shader_module(shaders::pose_evaluation_comp);
    state.evaluation_pipeline = device.create_compute_pipeline({.shader = state.evaluation_module->handle(), .debug_name = "animation pose evaluation"});
    state.scratch = device.create_buffer({.size = std::max<std::uint64_t>(scratch_bytes, 16), .usage = BufferUsage::STORAGE,
                                          .debug_name = std::format("{} pose registers", description.debug_name)});
    state.histories = device.create_buffer({.size = std::max<std::uint64_t>(history_bytes, 16), .usage = BufferUsage::STORAGE,
                                            .debug_name = std::format("{} pose histories", description.debug_name)});
    state.free_history_ranges.emplace_back(0U, description.evaluation_histories);
    state.job_characters.resize(description.frames_in_flight);
    for (std::vector<std::uint32_t>& characters : state.job_characters)
    {
        characters.assign(description.maximum_characters, 0xFFFFFFFFU);
    }
    if (description.adaptive_characters > 0)
    {
        const std::uint32_t requests = description.adaptive_characters * ADAPT_PROBES;
        state.adapt_state = device.create_buffer({.size = std::uint64_t{description.adaptive_characters} * ADAPT_STATE_FLOATS * 4,
                                                  .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_DESTINATION,
                                                  .debug_name = std::format("{} adaptive state", description.debug_name)});
        state.probe_requests = device.create_buffer({.size = PROBE_HEADER_BYTES + std::uint64_t{requests} * PROBE_REQUEST_BYTES,
                                                     .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_DESTINATION,
                                                     .sharing = SharingMode::CONCURRENT,
                                                     .debug_name = std::format("{} probe requests", description.debug_name)});
        state.probe_results = device.create_buffer({.size = std::uint64_t{requests} * PROBE_RESULT_BYTES,
                                                    .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_DESTINATION,
                                                    .sharing = SharingMode::CONCURRENT,
                                                    .debug_name = std::format("{} probe results", description.debug_name)});
        for (std::uint32_t slot = description.adaptive_characters; slot-- > 0;)
        {
            state.free_adapt_slots.push_back(slot);
        }
        state.clear_adapt_slots.reserve(description.adaptive_characters);
    }
    if (description.ragdoll_parts > 0)
    {
        state.feed_entries = device.create_buffer({.size = FEED_HEADER_BYTES + std::uint64_t{description.ragdoll_parts} * FEED_ENTRY_BYTES,
                                                   .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_DESTINATION,
                                                   .sharing = SharingMode::CONCURRENT,
                                                   .debug_name = std::format("{} ragdoll feed", description.debug_name)});
        state.feed_states = device.create_buffer({.size = std::uint64_t{description.ragdoll_parts} * FEED_STATE_BYTES,
                                                  .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_DESTINATION,
                                                  .sharing = SharingMode::CONCURRENT,
                                                  .debug_name = std::format("{} ragdoll states", description.debug_name)});
        state.free_feed_ranges.emplace_back(0U, description.ragdoll_parts);
        state.ragdoll_state = device.create_buffer({.size = std::uint64_t{description.ragdoll_parts} * MUSCLE_STATE_FLOATS * 4,
                                                    .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_DESTINATION,
                                                    .debug_name = std::format("{} ragdoll muscles", description.debug_name)});
    }
}

GpuAnimationResolver::~GpuAnimationResolver() = default;

auto
GpuAnimationResolver::register_character(CharacterHandle character,
                                         SkinnedMeshHandle mesh) -> bool
{
    // The mesh made on the GPU once (uploaded by the next prepare()), two output ranges for the character.
    State& state = *m_state;
    const std::uint32_t mesh_index = mesh.index(handle_key());
    if (state.meshes.size() <= mesh_index)
    {
        state.meshes.resize(mesh_index + 1U);
    }
    if (state.meshes[mesh_index] == nullptr)
    {
        const SkinnedMeshView view = state.library->mesh(mesh);
        const std::vector<std::uint32_t> words = mesh_words(view);
        const std::span<const std::byte> bytes = std::as_bytes(std::span{words});
        auto gpu_mesh = std::make_unique<State::GpuMesh>();
        gpu_mesh->vertex_count = view.vertex_count();
        gpu_mesh->influences = view.parts().influences;
        gpu_mesh->morph_targets = view.parts().morph_target_count;
        gpu_mesh->buffer = state.device->create_buffer({.size = bytes.size(), .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_DESTINATION,
                                                        .debug_name = std::format("{} mesh '{}'", state.description.debug_name, view.parts().name)});
        gpu_mesh->staging = state.device->create_buffer({.size = bytes.size(), .usage = BufferUsage::TRANSFER_SOURCE, .location = MemoryLocation::HOST_UPLOAD,
                                                         .debug_name = "animation mesh staging"});
        std::ranges::copy(bytes, gpu_mesh->staging->mapped_memory().begin());
        gpu_mesh->staging->flush_mapped_range();
        state.meshes[mesh_index] = std::move(gpu_mesh);
        state.pending_uploads.push_back(mesh_index);
    }
    const State::GpuMesh& gpu_mesh = *state.meshes[mesh_index];
    const std::uint32_t index = character.index(handle_key());
    if (state.characters.size() <= index)
    {
        state.characters.resize(index + 1U);
    }
    const std::optional<std::uint32_t> first = state.allocate_range(gpu_mesh.vertex_count);
    const std::optional<std::uint32_t> second = first ? state.allocate_range(gpu_mesh.vertex_count) : std::nullopt;
    if (!first || !second)
    {
        if (first)
        {
            state.free_range(*first, gpu_mesh.vertex_count);
        }
        return false;
    }
    // A playback instance for texture playback (none left: the character is evaluated).
    std::uint32_t instance = NO_INSTANCE;
    if (!state.free_instances.empty())
    {
        instance = state.free_instances.back();
        state.free_instances.pop_back();
    }
    else if (const std::optional<std::uint32_t> added = state.playback.add_instance())
    {
        instance = *added;
    }
    state.characters[index] = {.registered = true,
                               .mesh = mesh_index,
                               .first_vertex = {*first, *second},
                               .vertex_count = gpu_mesh.vertex_count,
                               .skin = state.library->mesh_skin(mesh),
                               .instance = instance};
    return true;
}

void
GpuAnimationResolver::release_character(CharacterHandle character) noexcept
{
    State& state = *m_state;
    const std::uint32_t index = character.index(handle_key());
    if (index < state.characters.size() && state.characters[index].registered)
    {
        State::CharacterEntry& entry = state.characters[index];
        state.free_range(entry.first_vertex[0], entry.vertex_count);
        state.free_range(entry.first_vertex[1], entry.vertex_count);
        state.free_histories(entry);
        if (entry.adapt_slot != 0xFFFFFFFFU)
        {
            state.free_adapt_slots.push_back(entry.adapt_slot);
        }
        if (entry.ragdoll_first != NO_RAGDOLL)
        {
            give_range(state.free_feed_ranges, entry.ragdoll_first, static_cast<std::uint32_t>(entry.ragdoll_parts.size()));
        }
        if (entry.instance != NO_INSTANCE)
        {
            state.playback.set(entry.instance, {});
            state.free_instances.push_back(entry.instance);
        }
        entry = {};
    }
}

void
GpuAnimationResolver::begin_update(const FrameContext& frame) noexcept
{
    // This frame's region: the work list, the palettes, the morph weights (sized when made: these never throw).
    State& state = *m_state;
    state.frame_number = frame.frame;
    state.frame.begin_frame(frame.frame);

    // Playback time: seconds since the epoch, the epoch moved forward (start times with it) to keep floats precise.
    if (!state.epoch_set)
    {
        state.epoch = frame.time;
        state.epoch_set = true;
    }
    while (frame.time - state.epoch > EPOCH_STEP)
    {
        state.epoch += EPOCH_STEP;
        for (std::uint32_t instance = 0; instance < state.playback.size(); ++instance)
        {
            PlaybackInstance moved = state.playback.instance(instance);
            if (moved.frame_count != 0)
            {
                moved.start_time = static_cast<float>(static_cast<double>(moved.start_time) - EPOCH_STEP);
                state.playback.set(instance, moved);
            }
        }
    }
    state.now = static_cast<float>(frame.time - state.epoch);
    state.work = state.frame.allocate(std::uint64_t{state.description.maximum_characters} * ITEM_WORDS * 4, 16);
    state.palettes = state.frame.allocate(std::uint64_t{state.description.maximum_palette_entries} * 48, 16);
    state.weights = state.frame.allocate(std::max<std::uint64_t>(std::uint64_t{state.description.maximum_morph_weights} * 4, 16), 16);
    state.jobs = state.frame.allocate(std::uint64_t{state.description.maximum_characters} * JOB_WORDS * 4, 16);
    {
        // The ADAPT outputs this region's jobs got frames ago (the GPU is done with them: FrameTimeline::begin_frame() waited).
        std::vector<std::uint32_t>& characters = state.job_characters[frame.frame % state.description.frames_in_flight];
        for (std::uint32_t job = 0; job < characters.size() && characters[job] != 0xFFFFFFFFU; ++job)
        {
            const std::uint32_t index = characters[job];
            characters[job] = 0xFFFFFFFFU;
            if (index < state.characters.size() && !state.characters[index].muscles.empty())
            {
                // An active ragdoll's report (job word 15).
                std::uint32_t report = 0;
                std::memcpy(&report, state.jobs.memory.data() + (std::size_t{job} * JOB_WORDS + 15) * 4, 4);
                if ((report & 0x80000000U) != 0)
                {
                    state.characters[index].ragdoll_report = {.valid = true,
                                                              .fallen = (report & 1U) != 0,
                                                              .reset = (report & 2U) != 0,
                                                              .clamped = (report >> 2U) & 63U,
                                                              .saturated = (report >> 8U) & 63U};
                }
            }
            if (index >= state.characters.size() || state.characters[index].adapt_slot == 0xFFFFFFFFU)
            {
                continue;
            }
            std::array<std::uint32_t, 8> words{};
            std::memcpy(words.data(), state.jobs.memory.data() + (std::size_t{job} * JOB_WORDS + 16) * 4, sizeof(words));
            const float stair = std::bit_cast<float>(words[1]);
            state.characters[index].adapt_output = {.pelvis_offset = std::bit_cast<float>(words[0]),
                                                    .stair = stair > 1.5F ? StairState::DOWN : stair > 0.5F ? StairState::UP : StairState::NONE,
                                                    .step_height = std::bit_cast<float>(words[2]),
                                                    .balance_shift = {.x = std::bit_cast<float>(words[3]), .y = std::bit_cast<float>(words[4]), .z = std::bit_cast<float>(words[5])},
                                                    .feet_planted = words[6],
                                                    .feet_on_ground = words[7]};
            state.characters[index].adapt_output_valid = true;
        }
    }
    state.adapted.store(0, std::memory_order_relaxed);
    state.ragdolls.store(0, std::memory_order_relaxed);
    state.active_ragdolls.store(0, std::memory_order_relaxed);
    state.evaluation = state.frame.allocate(std::max<std::uint64_t>(std::uint64_t{state.description.evaluation_words} * 4, 16), 16);
    state.job_count.store(0, std::memory_order_relaxed);
    state.evaluation_used.store(0, std::memory_order_relaxed);
    state.scratch_used.store(0, std::memory_order_relaxed);
    // A reload replaced clips: evaluated on the CPU until prepare() made their blobs again.
    if (state.library->generation() != state.library_generation)
    {
        state.clips_stale = true;
    }
    state.item_count.store(0, std::memory_order_relaxed);
    state.palette_used.store(0, std::memory_order_relaxed);
    state.weights_used.store(0, std::memory_order_relaxed);
    state.palettes_received.store(0, std::memory_order_relaxed);
    state.refused.store(0, std::memory_order_relaxed);
    state.texture_played.store(0, std::memory_order_relaxed);
    state.playback_writes.store(0, std::memory_order_relaxed);
}

auto
GpuAnimationResolver::submit(CharacterHandle character,
                             SkinningPath path,
                             std::span<const AffineMatrix> palette,
                             std::span<const float> morph_weights) noexcept -> bool
{
    // Room in the frame's arrays (atomic bumps: the system's jobs call this from any thread, each character once).
    State& state = *m_state;
    const std::uint32_t index = character.index(handle_key());
    if (index >= state.characters.size() || !state.characters[index].registered)
    {
        return false;
    }
    State::CharacterEntry& entry = state.characters[index];
    const auto joints = static_cast<std::uint32_t>(palette.size());
    const std::uint32_t palette_first = state.palette_used.fetch_add(joints, std::memory_order_relaxed);
    if (palette_first + joints > state.description.maximum_palette_entries)
    {
        state.refused.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    std::memcpy(state.palettes.memory.data() + std::size_t{palette_first} * 48, palette.data(), palette.size_bytes());
    entry.palette_first = static_cast<std::uint32_t>(state.palettes.offset / 4) + palette_first * 12U;
    entry.palette_joints = joints;
    entry.palette_frame = state.frame_number;
    state.palettes_received.fetch_add(1, std::memory_order_relaxed);
    if (path != SkinningPath::GPU_COMPUTE)
    {
        return true;
    }

    return add_work_item(&entry, entry.palette_first, joints, morph_weights);
}

auto
GpuAnimationResolver::add_work_item(const void* character_entry,
                                    std::uint32_t palette,
                                    std::uint32_t entries,
                                    std::span<const float> morph_weights) noexcept -> bool
{
    // A work item: the mesh, the palette (or the playback instance), the weights, this frame's output range.
    State& state = *m_state;
    const State::CharacterEntry& entry = *static_cast<const State::CharacterEntry*>(character_entry);
    std::uint32_t weights_first = NO_MORPH_WEIGHTS;
    const State::GpuMesh& mesh = *state.meshes[entry.mesh];
    const std::span<const float> weights = morph_weights.first(std::min<std::size_t>(morph_weights.size(), mesh.morph_targets));
    if (mesh.morph_targets > 0 && weights.size() == mesh.morph_targets && std::ranges::any_of(weights, [](float weight) { return weight != 0.0F; }))
    {
        const std::uint32_t first = state.weights_used.fetch_add(mesh.morph_targets, std::memory_order_relaxed);
        if (first + mesh.morph_targets <= state.description.maximum_morph_weights)
        {
            std::memcpy(state.weights.memory.data() + std::size_t{first} * 4, morph_weights.data(), std::size_t{mesh.morph_targets} * 4);
            weights_first = static_cast<std::uint32_t>(state.weights.offset / 4) + first;
        }
    }
    const std::uint32_t item = state.item_count.fetch_add(1, std::memory_order_relaxed);
    if (item >= state.description.maximum_characters)
    {
        state.refused.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const std::array<std::uint32_t, ITEM_WORDS> words{mesh.buffer->bindless_index().value(),
                                                       palette,
                                                       weights_first,
                                                       entry.first_vertex[state.frame_number % 2],
                                                       0U,
                                                       mesh.vertex_count,
                                                       mesh.influences,
                                                       entries};
    std::memcpy(state.work.memory.data() + std::size_t{item} * ITEM_WORDS * 4, words.data(), sizeof(words));
    return true;
}

void
GpuAnimationResolver::end_update() noexcept
{
    // Each item's first workgroup: the prefix of the vertex counts over the workgroup size, in item order.
    State& state = *m_state;
    state.items = std::min(state.item_count.load(std::memory_order_relaxed), state.description.maximum_characters);
    std::uint32_t workgroups = 0;
    std::uint32_t vertices = 0;
    for (std::uint32_t item = 0; item < state.items; ++item)
    {
        std::byte* words = state.work.memory.data() + std::size_t{item} * ITEM_WORDS * 4;
        std::uint32_t count = 0;
        std::memcpy(&count, words + 5 * 4, 4);
        std::memcpy(words + 4 * 4, &workgroups, 4);
        workgroups += (count + WORKGROUP_SIZE - 1) / WORKGROUP_SIZE;
        vertices += count;
    }
    state.workgroups = workgroups;
    state.evaluations = std::min(state.job_count.load(std::memory_order_relaxed), state.description.maximum_characters);
    state.statistics.characters_evaluated = state.evaluations;
    state.statistics.characters_adapted = state.adapted.load(std::memory_order_relaxed);
    state.statistics.ragdolls_driven = state.ragdolls.load(std::memory_order_relaxed);
    state.statistics.ragdolls_active = state.active_ragdolls.load(std::memory_order_relaxed);
    state.playback.begin_frame(state.frame_number);
    state.statistics.characters_skinned = state.items;
    state.statistics.vertices_skinned = vertices;
    state.statistics.workgroups = workgroups;
    state.statistics.palettes = state.palettes_received.load(std::memory_order_relaxed);
    state.statistics.refused = state.refused.load(std::memory_order_relaxed);
    state.statistics.texture_played = state.texture_played.load(std::memory_order_relaxed);
    state.statistics.playback_writes = state.playback_writes.load(std::memory_order_relaxed);
}

template<QueueType Q>
void
GpuAnimationResolver::prepare_on(Recorder<Q>& recorder)
{
    // Meshes made since the last call copied from their staging buffers; staging released once no frame in flight reads it.
    PROFILE_SCOPE("Animation GPU: prepare");
    State& state = *m_state;
    state.statistics.meshes_uploaded = 0;
    for (const std::uint32_t index : state.pending_uploads)
    {
        State::GpuMesh& mesh = *state.meshes[index];
        const std::array start{buffer_barrier(mesh.buffer->handle(), ResourceState::UNDEFINED, ResourceState::TRANSFER_DESTINATION)};
        recorder.barrier({.buffer_barriers = start});
        const std::array region{BufferCopyRegion{.size = mesh.buffer->size()}};
        recorder.copy_buffer(mesh.staging->handle(), mesh.buffer->handle(), region);
        const std::array finish{buffer_barrier(mesh.buffer->handle(), ResourceState::TRANSFER_DESTINATION, ResourceState::COMPUTE_SHADER_STORAGE_READ)};
        recorder.barrier({.buffer_barriers = finish});
        mesh.uploaded = true;
        mesh.staged_frame = state.frame_number;
        ++state.statistics.meshes_uploaded;
    }
    state.pending_uploads.clear();

    // Clips made again after a reload (the old buffers kept while frames in flight read them), then the blobs made since.
    if (state.clips_stale)
    {
        for (std::unique_ptr<State::GpuBlob>& blob : state.clips)
        {
            if (blob != nullptr)
            {
                const ClipHandle clip = blob->clip;
                const std::uint32_t joints = blob->joints;
                state.retired.emplace_back(state.frame_number, std::move(blob->buffer));
                if (blob->staging != nullptr)
                {
                    state.retired.emplace_back(state.frame_number, std::move(blob->staging));
                }
                std::erase(state.pending_blobs, blob.get());
                const ClipView view = state.library->clip(clip);
                blob = state.make_blob(clip_words(view, joints), std::format("clip '{}'", view.name()));
                blob->clip = clip;
                blob->joints = joints;
            }
        }
        state.library_generation = state.library->generation();
        state.clips_stale = false;
    }
    state.statistics.blobs_uploaded = static_cast<std::uint32_t>(state.pending_blobs.size());
    for (State::GpuBlob* blob : state.pending_blobs)
    {
        const std::array start{buffer_barrier(blob->buffer->handle(), ResourceState::UNDEFINED, ResourceState::TRANSFER_DESTINATION)};
        recorder.barrier({.buffer_barriers = start});
        const std::array region{BufferCopyRegion{.size = blob->buffer->size()}};
        recorder.copy_buffer(blob->staging->handle(), blob->buffer->handle(), region);
        const std::array finish{buffer_barrier(blob->buffer->handle(), ResourceState::TRANSFER_DESTINATION, ResourceState::COMPUTE_SHADER_STORAGE_READ)};
        recorder.barrier({.buffer_barriers = finish});
        blob->uploaded = true;
        blob->staged_frame = state.frame_number;
    }
    state.pending_blobs.clear();
    for (std::vector<std::unique_ptr<State::GpuBlob>>* blobs : {&state.skeletons, &state.skins, &state.clips})
    {
        for (const std::unique_ptr<State::GpuBlob>& blob : *blobs)
        {
            if (blob != nullptr && blob->uploaded && blob->staging != nullptr && state.frame_number > blob->staged_frame + state.description.frames_in_flight)
            {
                blob->staging.reset();
            }
        }
    }
    std::erase_if(state.retired, [&](const auto& retired) { return state.frame_number > retired.first + state.description.frames_in_flight; });
    state.statistics.textures_uploaded = static_cast<std::uint32_t>(state.pending_textures.size());
    for (BoneTexture* texture : state.pending_textures)
    {
        texture->record_upload(recorder);
    }
    state.pending_textures.clear();
    for (const std::unique_ptr<State::GpuMesh>& mesh : state.meshes)
    {
        if (mesh != nullptr && mesh->uploaded && mesh->staging != nullptr && state.frame_number > mesh->staged_frame + state.description.frames_in_flight)
        {
            mesh->staging.reset();
        }
    }
}

template<QueueType Q>
void
GpuAnimationResolver::record_on(Recorder<Q>& recorder)
{
    // One dispatch over the work list, between the barriers ordering it with the outputs' readers.
    PROFILE_SCOPE("Animation GPU: record");
    State& state = *m_state;
    if (state.items == 0 && state.evaluations == 0)
    {
        return;
    }
    if (state.probe_requests != nullptr && state.probes_connected && state.evaluations > 0)
    {
        // This frame's requests from scratch (answered: flags set by the ADAPT commands), the count word; new slots' state.
        const std::uint32_t requests = state.description.adaptive_characters * ADAPT_PROBES;
        recorder.fill_buffer(state.probe_requests->handle(), 0, state.probe_requests->size(), 0);
        recorder.barrier({.memory_barriers = std::span{&TRANSFER_ORDER, 1}});
        recorder.fill_buffer(state.probe_requests->handle(), 0, 4, requests);
        for (const std::uint32_t slot : state.clear_adapt_slots)
        {
            recorder.fill_buffer(state.adapt_state->handle(), std::uint64_t{slot} * ADAPT_STATE_FLOATS * 4, ADAPT_STATE_FLOATS * 4, 0);
        }
        state.clear_adapt_slots.clear();
        if (!state.probes_cleared)
        {
            recorder.fill_buffer(state.probe_results->handle(), 0, state.probe_results->size(), 0);
            state.probes_cleared = true;
        }
        recorder.barrier({.memory_barriers = std::span{&TRANSFER_TO_PASS, 1}});
    }
    if (state.feed_entries != nullptr && state.evaluations > 0)
    {
        // This frame's feed entries from scratch: those the ragdolls' characters write name their bodies, the rest none (a
        // slot past every body; the count word past the capacity: every entry read).
        recorder.fill_buffer(state.feed_entries->handle(), 0, state.feed_entries->size(), 0xFFFFFFFFU);
        if (!state.feed_cleared)
        {
            recorder.fill_buffer(state.feed_states->handle(), 0, state.feed_states->size(), 0);
            recorder.fill_buffer(state.ragdoll_state->handle(), 0, state.ragdoll_state->size(), 0);
            state.feed_cleared = true;
            state.clear_ragdoll_states.clear();
        }
        for (const auto& [first, count] : state.clear_ragdoll_states)
        {
            recorder.fill_buffer(state.ragdoll_state->handle(), std::uint64_t{first} * MUSCLE_STATE_FLOATS * 4, std::uint64_t{count} * MUSCLE_STATE_FLOATS * 4, 0);
        }
        state.clear_ragdoll_states.clear();
        recorder.barrier({.memory_barriers = std::span{&TRANSFER_TO_PASS, 1}});
    }
    const std::array before{READERS_TO_PASS, EVALUATION_ORDER};
    recorder.barrier({.memory_barriers = before});
    if (state.evaluations > 0)
    {
        // The pose programs, one workgroup each: palettes written where the skinning pass reads them.
        recorder.bind_pipeline(state.evaluation_pipeline->handle());
        recorder.push_constants(EvaluationPush{.frame_buffer = state.jobs.buffer_index.value(),
                                               .jobs_first = static_cast<std::uint32_t>(state.jobs.offset / 4),
                                               .job_count = state.evaluations,
                                               .scratch_buffer = state.scratch->bindless_index().value(),
                                               .history_buffer = state.histories->bindless_index().value(),
                                               .adapt_state_buffer = state.adapt_state != nullptr ? state.adapt_state->bindless_index().value() : 0U,
                                               .probe_requests = state.probe_requests != nullptr ? state.probe_requests->bindless_index().value() : 0U,
                                               .probe_results = state.probe_results != nullptr ? state.probe_results->bindless_index().value() : 0U,
                                               .feed_entries = state.feed_entries != nullptr ? state.feed_entries->bindless_index().value() : 0U,
                                               .feed_states = state.feed_states != nullptr ? state.feed_states->bindless_index().value() : 0U,
                                               .ragdoll_state = state.ragdoll_state != nullptr ? state.ragdoll_state->bindless_index().value() : 0U});
        recorder.dispatch(state.evaluations);
        recorder.barrier({.memory_barriers = std::span{&EVALUATION_ORDER, 1}});
    }
    if (state.items == 0)
    {
        const std::array after{PASS_TO_READERS, PASS_TO_HOST};
        recorder.barrier({.memory_barriers = after});
        return;
    }
    recorder.bind_pipeline(state.pipeline->handle());
    recorder.push_constants(Push{.frame_buffer = state.work.buffer_index.value(),
                                 .work_first = static_cast<std::uint32_t>(state.work.offset / 4),
                                 .work_count = state.items,
                                 .output_buffer = state.outputs->bindless_index().value(),
                                 .playback_buffer = state.playback.buffer_index().value(),
                                 .playback_first = state.playback.first_word(),
                                 .now = state.now});
    recorder.dispatch(state.workgroups);
    const std::array after{PASS_TO_READERS, PASS_TO_HOST};
    recorder.barrier({.memory_barriers = after});
}

void
GpuAnimationResolver::prepare(ComputeRecorder& recorder)
{
    prepare_on(recorder);
}

void
GpuAnimationResolver::prepare(GraphicsRecorder& recorder)
{
    prepare_on(recorder);
}

void
GpuAnimationResolver::record(ComputeRecorder& recorder)
{
    record_on(recorder);
}

void
GpuAnimationResolver::record(GraphicsRecorder& recorder)
{
    record_on(recorder);
}

auto
GpuAnimationResolver::output_of(CharacterHandle character) const noexcept -> SkinnedOutput
{
    const State& state = *m_state;
    const std::uint32_t index = character.index(handle_key());
    if (index >= state.characters.size() || !state.characters[index].registered)
    {
        return {};
    }
    const State::CharacterEntry& entry = state.characters[index];
    return {.buffer = state.outputs->handle(),
            .buffer_index = state.outputs->bindless_index(),
            .first_vertex = entry.first_vertex[state.frame_number % 2],
            .previous_first_vertex = entry.first_vertex[(state.frame_number + 1) % 2],
            .vertex_count = entry.vertex_count};
}

auto
GpuAnimationResolver::bake_clip(SkeletonHandle skeleton,
                                ClipHandle clip,
                                SkinnedMeshHandle mesh,
                                const BakeDescription& description) -> const BoneTexture&
{
    // Once per clip and skin; uploaded by the next prepare().
    PROFILE_SCOPE("Animation GPU: bake a clip");
    State& state = *m_state;
    const SkinHandle skin = state.library->mesh_skin(mesh);
    std::unique_ptr<BoneTexture>& texture = state.textures[{clip, skin}];
    if (texture == nullptr)
    {
        texture = std::make_unique<BoneTexture>(*state.device, state.library->clip(clip), state.library->skeleton(skeleton), state.library->skin(skin),
                                                description);
        state.pending_textures.push_back(texture.get());
    }
    return *texture;
}

auto
GpuAnimationResolver::bone_texture(ClipHandle clip,
                                   SkinnedMeshHandle mesh) const noexcept -> const BoneTexture*
{
    const State& state = *m_state;
    const auto found = state.textures.find({clip, state.library->mesh_skin(mesh)});
    return found == state.textures.end() ? nullptr : found->second.get();
}

auto
GpuAnimationResolver::can_play(CharacterHandle character,
                               std::span<const ClipHandle> clips) const noexcept -> bool
{
    // Registered, with an instance, and every clip it may play baked for its skin.
    const State& state = *m_state;
    const std::uint32_t index = character.index(handle_key());
    if (index >= state.characters.size() || !state.characters[index].registered || state.characters[index].instance == NO_INSTANCE)
    {
        return false;
    }
    const SkinHandle skin = state.characters[index].skin;
    return std::ranges::all_of(clips, [&](ClipHandle clip) { return state.textures.contains({clip, skin}); });
}

auto
GpuAnimationResolver::submit_playback(CharacterHandle character,
                                      SkinningPath path,
                                      ClipHandle clip,
                                      float clip_time,
                                      float rate,
                                      std::span<const float> morph_weights) noexcept -> bool
{
    // The character's instance kept while it shows the clip time the system's graph reached; rewritten when the clip, the rate
    // or the phase changed (a rate of 0 freezes the clip: the instance is rewritten every frame at rate 1).
    State& state = *m_state;
    const std::uint32_t index = character.index(handle_key());
    if (index >= state.characters.size() || !state.characters[index].registered || state.characters[index].instance == NO_INSTANCE)
    {
        return false;
    }
    State::CharacterEntry& entry = state.characters[index];
    const auto found = state.textures.find({clip, entry.skin});
    if (found == state.textures.end())
    {
        return false;
    }
    const BoneTexture& texture = *found->second;
    const bool frozen = std::abs(rate) < 1.0e-6F;
    const float played_rate = frozen ? 1.0F : rate;
    const PlaybackInstance& current = state.playback.instance(entry.instance);
    const float wanted = std::clamp(clip_time * texture.sample_rate(), 0.0F, static_cast<float>(texture.frame_count() - 1));
    bool rewrite = frozen || entry.playing != clip || current.rate != played_rate || current.frame_count == 0;
    if (!rewrite)
    {
        const float shown = texture.frame_at(state.now, current.start_time, current.rate);
        const auto frames = static_cast<float>(texture.frame_count() - 1);
        const float difference = std::abs(shown - wanted);
        rewrite = std::min(difference, frames - difference) > PHASE_TOLERANCE;
    }
    if (rewrite)
    {
        state.playback.set(entry.instance, {.image = texture.image_index().value(),
                                            .sampler = texture.sampler_index().value(),
                                            .frame_count = texture.frame_count(),
                                            .sample_rate = texture.sample_rate(),
                                            .start_time = state.now - clip_time / played_rate,
                                            .rate = played_rate,
                                            .looping = texture.looping() ? 1U : 0U,
                                            .joint_count = texture.joint_count()});
        state.playback_writes.fetch_add(1, std::memory_order_relaxed);
    }
    entry.playing = clip;
    entry.texture = &texture;
    entry.playback_frame = state.frame_number;
    state.texture_played.fetch_add(1, std::memory_order_relaxed);
    if (path != SkinningPath::GPU_COMPUTE)
    {
        return true;
    }
    return add_work_item(&entry, entry.instance, texture.joint_count() | TEXTURE_PALETTE, morph_weights);
}

auto
GpuAnimationResolver::register_evaluation(CharacterHandle character,
                                          SkeletonHandle skeleton,
                                          std::span<const ClipHandle> clips,
                                          std::uint32_t state_machines) -> bool
{
    // Its skeleton, skin and clips as blobs (made once each, uploaded by the next prepare()).
    State& state = *m_state;
    const std::uint32_t index = character.index(handle_key());
    if (index >= state.characters.size() || !state.characters[index].registered)
    {
        return false;
    }
    State::CharacterEntry& entry = state.characters[index];
    const SkeletonView skeleton_view = state.library->skeleton(skeleton);
    const SkinView skin_view = state.library->skin(entry.skin);
    if (skeleton_view.joint_count() == 0 || skeleton_view.joint_count() > MAXIMUM_JOINTS || skin_view.size() > MAXIMUM_JOINTS
        || state_machines > MAXIMUM_POSE_MACHINES)
    {
        return false;
    }
    // Its state machines' histories (kept from frame to frame), started over.
    state.free_histories(entry);
    const std::uint32_t history_floats = state_machines * skeleton_view.joint_count() * HISTORY_FLOATS;
    std::optional<std::uint32_t> history_first = history_floats > 0 ? take_range(state.free_history_ranges, history_floats) : std::optional<std::uint32_t>{0U};
    if (!history_first)
    {
        entry.evaluable = false;
        return false;
    }
    const std::uint32_t skeleton_index = skeleton.index(handle_key());
    if (state.skeletons.size() <= skeleton_index)
    {
        state.skeletons.resize(skeleton_index + 1U);
    }
    if (state.skeletons[skeleton_index] == nullptr)
    {
        state.skeletons[skeleton_index] = state.make_blob(skeleton_words(skeleton_view), std::format("skeleton '{}'", skeleton_view.name()));
        state.skeletons[skeleton_index]->joints = skeleton_view.joint_count();
    }
    const std::uint32_t skin_index = entry.skin.index(handle_key());
    if (state.skins.size() <= skin_index)
    {
        state.skins.resize(skin_index + 1U);
    }
    if (state.skins[skin_index] == nullptr)
    {
        state.skins[skin_index] = state.make_blob(skin_words(skin_view), std::format("skin '{}'", skin_view.parts().name));
    }
    std::vector<std::uint32_t> clip_blobs;
    for (const ClipHandle clip : clips)
    {
        clip_blobs.push_back(clip.is_valid() ? state.clip_blob(clip, clip.index(handle_key()), skeleton_view.joint_count()) : NO_BLOB);
    }
    entry.evaluable = true;
    entry.skeleton = skeleton_index;
    entry.joint_count = skeleton_view.joint_count();
    entry.skin_entries = skin_view.size();
    entry.skin_blob = skin_index;
    entry.history_first = *history_first;
    entry.history_floats = history_floats;
    entry.state_machines = state_machines;
    entry.clips = std::move(clip_blobs);
    return true;
}

auto
GpuAnimationResolver::submit_program(CharacterHandle character,
                                     SkinningPath path,
                                     const PoseProgram& program,
                                     std::span<const float> morph_weights) noexcept -> bool
{
    // Room in the frame for the job, the program and its operands, the registers and the palette (atomic bumps).
    State& state = *m_state;
    const std::uint32_t index = character.index(handle_key());
    if (index >= state.characters.size() || !state.characters[index].evaluable || state.clips_stale
        || (path != SkinningPath::GPU_COMPUTE && path != SkinningPath::GPU_VERTEX))
    {
        return false;
    }
    State::CharacterEntry& entry = state.characters[index];
    const std::span<const PoseCommand> commands = std::span{program.commands}.first(program.command_count);
    for (const PoseCommand& command : commands)
    {
        if (command.kind == PoseCommandKind::SAMPLE && (command.operand >= entry.clips.size() || entry.clips[command.operand] == NO_BLOB))
        {
            return false; // a slot without a clip
        }
    }
    const std::uint32_t joints = entry.joint_count;
    const bool snapshot = !program.snapshot.empty();
    const std::uint32_t register_words = (program.weight_count + 3U) / 4U;
    const std::uint32_t ragdoll_words =
        entry.ragdoll_first != NO_RAGDOLL ? RAGDOLL_HEADER_WORDS + RAGDOLL_PART_WORDS * static_cast<std::uint32_t>(entry.ragdoll_parts.size()) : 0U;
    const std::uint32_t words = program.command_count * 4U + program.weight_count + register_words + program.mask_count * joints + (snapshot ? joints * 10U : 0U)
                                + static_cast<std::uint32_t>(entry.clips.size()) + ragdoll_words;
    const std::uint32_t first = state.evaluation_used.fetch_add(words, std::memory_order_relaxed);
    const std::uint32_t registers = std::max(1U, program.registers) * 10U * joints;
    const std::uint32_t scratch = state.scratch_used.fetch_add(registers, std::memory_order_relaxed);
    const std::uint32_t palette_first = state.palette_used.fetch_add(entry.skin_entries, std::memory_order_relaxed);
    if (first + words > state.description.evaluation_words || scratch + registers > state.description.evaluation_registers
        || palette_first + entry.skin_entries > state.description.maximum_palette_entries)
    {
        state.refused.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // An ADAPT command: a slot for its state and probes (taken on first use, cleared before the pass), probes connected.
    const auto adapt = std::ranges::find(commands, PoseCommandKind::ADAPT, &PoseCommand::kind);
    if (adapt != commands.end() && entry.adapt_slot == 0xFFFFFFFFU)
    {
        if (!state.probes_connected || state.free_adapt_slots.empty())
        {
            state.refused.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        entry.adapt_slot = state.free_adapt_slots.back();
        state.free_adapt_slots.pop_back();
        state.clear_adapt_slots.push_back(entry.adapt_slot);
        entry.adapt_frames = 0;
    }
    const std::uint32_t job = state.job_count.fetch_add(1, std::memory_order_relaxed);
    if (job >= state.description.maximum_characters)
    {
        state.refused.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    state.job_characters[state.frame_number % state.description.frames_in_flight][job] = index;

    // The program and its operands, word after word (word indices in the frame buffer).
    std::byte* const data = state.evaluation.memory.data();
    const std::uint32_t base = static_cast<std::uint32_t>(state.evaluation.offset / 4) + first;
    std::uint32_t at = 0;
    const auto write = [&](const void* source, std::size_t bytes) {
        std::memcpy(data + (std::size_t{first} + at) * 4, source, bytes);
        at += static_cast<std::uint32_t>((bytes + 3) / 4);
    };
    const std::uint32_t program_word = base + at;
    write(commands.data(), commands.size_bytes());
    const std::uint32_t weights_word = base + at;
    write(program.weights.data(), std::size_t{program.weight_count} * 4);
    if (adapt != commands.end())
    {
        // The operands the resolver knows: probe slots, the filter (as float bits), the group, the state slot, results ready.
        const std::array<float, 8> filled{static_cast<float>(entry.adapt_slot * ADAPT_PROBES),
                                          std::bit_cast<float>(state.probe_filter[0]),
                                          std::bit_cast<float>(state.probe_filter[1]),
                                          std::bit_cast<float>(state.probe_filter[2]),
                                          std::bit_cast<float>(state.probe_filter[3]),
                                          std::bit_cast<float>(state.probe_group),
                                          static_cast<float>(entry.adapt_slot),
                                          entry.adapt_frames > 0 ? 1.0F : 0.0F};
        std::memcpy(data + (std::size_t{first} + (weights_word - base) + adapt->operand + ADAPT_FILLED) * 4, filled.data(), sizeof(filled));
        ++entry.adapt_frames;
        state.adapted.fetch_add(1, std::memory_order_relaxed);
    }
    const std::uint32_t registers_word = base + at;
    std::array<std::uint32_t, MAXIMUM_POSE_WEIGHTS / 4> register_bytes{};
    std::memcpy(register_bytes.data(), program.blend_registers.data(), program.weight_count);
    write(register_bytes.data(), std::size_t{register_words} * 4);
    const std::uint32_t masks_word = base + at;
    for (std::uint32_t mask = 0; mask < program.mask_count; ++mask)
    {
        for (std::uint32_t joint = 0; joint < joints; ++joint)
        {
            const float weight = program.masks[mask]->weight(static_cast<JointIndex>(joint));
            write(&weight, 4);
        }
    }
    const std::uint32_t snapshot_word = snapshot ? base + at : NO_BLOB;
    if (snapshot)
    {
        for (std::uint32_t joint = 0; joint < joints; ++joint)
        {
            const JointTransform value = soa_joint(program.snapshot[joint / SOA_JOINTS], joint % SOA_JOINTS);
            const std::array floats{value.translation.x, value.translation.y, value.translation.z, value.rotation.x, value.rotation.y, value.rotation.z,
                                    value.rotation.w, value.scale.x, value.scale.y, value.scale.z};
            write(floats.data(), sizeof(floats));
        }
    }
    const std::uint32_t clips_word = base + at;
    for (const std::uint32_t clip : entry.clips)
    {
        const std::uint32_t buffer = clip == NO_BLOB ? NO_BLOB : state.clips[clip]->buffer->bindless_index().value();
        write(&buffer, 4);
    }
    const std::uint32_t ragdoll_word = entry.ragdoll_first != NO_RAGDOLL ? base + at : NO_RAGDOLL;
    if (entry.ragdoll_first != NO_RAGDOLL)
    {
        // The ragdoll: following (kinematic bodies: centers at their origins) or simulated, its states read once a step
        // exported them; the character's world transform; each part.
        const auto part_count = static_cast<std::uint32_t>(entry.ragdoll_parts.size());
        const bool active = entry.muscles.size() == part_count;
        const GpuMuscleFrame& muscles = entry.muscle_frame;
        const std::uint32_t flags = (entry.ragdoll_simulated ? 0U : RAGDOLL_FOLLOW) | (entry.ragdoll_frames > 0 ? RAGDOLL_READ : 0U)
                                    | (active && entry.ragdoll_frames > 0 ? RAGDOLL_ACTIVE : 0U) | (active && muscles.recover ? RAGDOLL_RECOVER : 0U)
                                    | (active && muscles.muscles ? RAGDOLL_MUSCLES : 0U);
        const std::array<std::uint32_t, 4> header{part_count, entry.ragdoll_first, flags, std::bit_cast<std::uint32_t>(entry.ragdoll_weight)};
        write(header.data(), sizeof(header));
        const Transform& world = program.world;
        const std::array<float, 7> transform{world.position.x,    world.position.y,    world.position.z,   world.orientation.x,
                                             world.orientation.y, world.orientation.z, world.orientation.w};
        write(transform.data(), sizeof(transform));
        const std::array<float, 16> settings{muscles.seconds,
                                             muscles.root_assist_force,
                                             muscles.root_assist_torque,
                                             muscles.root_position_frequency,
                                             muscles.root_orientation_frequency,
                                             muscles.gravity.x,
                                             muscles.gravity.y,
                                             muscles.gravity.z,
                                             muscles.muscle_frequency_limit,
                                             muscles.maximum_angular_speed,
                                             muscles.separation_limit,
                                             static_cast<float>(muscles.separation_steps),
                                             muscles.fall_tilt,
                                             muscles.fall_height,
                                             0.0F,
                                             0.0F};
        write(settings.data(), sizeof(settings));
        for (std::uint32_t part = 0; part < part_count; ++part)
        {
            const GpuRagdollPart& value = entry.ragdoll_parts[part];
            const Vector3 center = entry.ragdoll_simulated ? value.center_of_mass : Vector3{};
            const GpuMusclePart muscle = active ? entry.muscles[part] : GpuMusclePart{};
            const Matrix3& inertia = muscle.inertia;
            const std::array<std::uint32_t, RAGDOLL_PART_WORDS> part_words{value.joint,
                                                                      value.body_slot,
                                                                      std::bit_cast<std::uint32_t>(center.x),
                                                                      std::bit_cast<std::uint32_t>(center.y),
                                                                      std::bit_cast<std::uint32_t>(center.z),
                                                                      std::bit_cast<std::uint32_t>(entry.ragdoll_part_weights[part]),
                                                                      std::bit_cast<std::uint32_t>(muscle.mass),
                                                                      std::bit_cast<std::uint32_t>(muscle.center_of_mass.x),
                                                                      std::bit_cast<std::uint32_t>(muscle.center_of_mass.y),
                                                                      std::bit_cast<std::uint32_t>(muscle.center_of_mass.z),
                                                                      std::bit_cast<std::uint32_t>(inertia.columns[0].x),
                                                                      std::bit_cast<std::uint32_t>(inertia.columns[1].y),
                                                                      std::bit_cast<std::uint32_t>(inertia.columns[2].z),
                                                                      std::bit_cast<std::uint32_t>(inertia.columns[1].x),
                                                                      std::bit_cast<std::uint32_t>(inertia.columns[2].x),
                                                                      std::bit_cast<std::uint32_t>(inertia.columns[2].y),
                                                                      muscle.parent,
                                                                      entry.connections[part],
                                                                      std::bit_cast<std::uint32_t>(muscle.frequency),
                                                                      std::bit_cast<std::uint32_t>(muscle.damping_ratio),
                                                                      std::bit_cast<std::uint32_t>(muscle.strength)};
            write(part_words.data(), sizeof(part_words));
        }
        if (active)
        {
            entry.muscle_frame.recover = false;
            state.active_ragdolls.fetch_add(1, std::memory_order_relaxed);
        }
        ++entry.ragdoll_frames;
        state.ragdolls.fetch_add(1, std::memory_order_relaxed);
    }

    // The palette's place, the job, then the skinning work.
    entry.palette_first = static_cast<std::uint32_t>(state.palettes.offset / 4) + palette_first * 12U;
    entry.palette_joints = entry.skin_entries;
    entry.palette_frame = state.frame_number;
    std::array<std::uint32_t, JOB_WORDS> job_words{state.skeletons[entry.skeleton]->buffer->bindless_index().value(),
                                                         state.skins[entry.skin_blob]->buffer->bindless_index().value(),
                                                         program_word,
                                                         program.command_count,
                                                         weights_word,
                                                         registers_word,
                                                         masks_word,
                                                         snapshot_word,
                                                         clips_word,
                                                         entry.palette_first,
                                                         scratch,
                                                         program.registers,
                                                         entry.history_first,
                                                         entry.state_machines};
    job_words[14] = ragdoll_word;
    std::memcpy(state.jobs.memory.data() + std::size_t{job} * JOB_WORDS * 4, job_words.data(), sizeof(job_words));
    if (path != SkinningPath::GPU_COMPUTE)
    {
        return true;
    }
    return add_work_item(&entry, entry.palette_first, entry.skin_entries, morph_weights);
}

auto
GpuAnimationResolver::probe_buffers() const noexcept -> GpuProbeBuffers
{
    const State& state = *m_state;
    if (state.probe_requests == nullptr)
    {
        return {};
    }
    return {.requests = state.probe_requests.get(), .results = state.probe_results.get(), .capacity = state.description.adaptive_characters * ADAPT_PROBES};
}

void
GpuAnimationResolver::connect_probes(std::array<std::uint32_t, 4> filter_words,
                                     std::int32_t group) noexcept
{
    State& state = *m_state;
    state.probe_filter = filter_words;
    state.probe_group = group;
    state.probes_connected = state.probe_requests != nullptr;
}

void
GpuAnimationResolver::disconnect_probes() noexcept
{
    m_state->probes_connected = false;
}

auto
GpuAnimationResolver::feed_buffers() const noexcept -> GpuFeedBuffers
{
    const State& state = *m_state;
    if (state.feed_entries == nullptr)
    {
        return {};
    }
    return {.entries = state.feed_entries.get(), .states = state.feed_states.get(), .capacity = state.description.ragdoll_parts};
}

auto
GpuAnimationResolver::register_ragdoll(CharacterHandle character,
                                       std::span<const GpuRagdollPart> parts) -> bool
{
    // Checked as a whole, then entries taken (first fit).
    State& state = *m_state;
    const std::uint32_t index = character.index(handle_key());
    std::vector<std::string> problems;
    if (index >= state.characters.size() || !state.characters[index].evaluable)
    {
        problems.emplace_back("the character cannot be evaluated by the resolver (made with the resolver attached, its clips and skin on the GPU)");
    }
    if (parts.empty() || parts.size() > MAXIMUM_RAGDOLL_PARTS)
    {
        problems.push_back(std::format("{} parts: a ragdoll has 1 to {}", parts.size(), MAXIMUM_RAGDOLL_PARTS));
    }
    else if (problems.empty())
    {
        for (std::size_t part = 0; part < parts.size(); ++part)
        {
            if (parts[part].joint >= state.characters[index].joint_count)
            {
                problems.push_back(std::format("part {}: joint {} is past the skeleton's {} joints", part, parts[part].joint, state.characters[index].joint_count));
            }
        }
    }
    if (!problems.empty())
    {
        throw AnimationError({.subsystem = AnimationSubsystem::RAGDOLL,
                              .operation = "GpuAnimationResolver::register_ragdoll",
                              .problems = std::move(problems),
                              .suggestion = "register a GPU-evaluable character's ragdoll (RagdollInstance's parts, parents first)"});
    }
    release_ragdoll(character);
    if (state.feed_entries == nullptr)
    {
        return false;
    }
    const std::optional<std::uint32_t> first = take_range(state.free_feed_ranges, static_cast<std::uint32_t>(parts.size()));
    if (!first)
    {
        return false;
    }
    State::CharacterEntry& entry = state.characters[index];
    entry.ragdoll_first = *first;
    entry.ragdoll_parts.assign(parts.begin(), parts.end());
    entry.ragdoll_part_weights.fill(1.0F);
    entry.ragdoll_weight = 0.0F;
    entry.ragdoll_simulated = false;
    entry.ragdoll_frames = 0;
    entry.muscles.clear();
    entry.ragdoll_report = {};
    state.clear_ragdoll_states.emplace_back(*first, static_cast<std::uint32_t>(parts.size()));
    return true;
}

void
GpuAnimationResolver::release_ragdoll(CharacterHandle character) noexcept
{
    State& state = *m_state;
    const std::uint32_t index = character.index(handle_key());
    if (index >= state.characters.size() || state.characters[index].ragdoll_first == NO_RAGDOLL)
    {
        return;
    }
    State::CharacterEntry& entry = state.characters[index];
    give_range(state.free_feed_ranges, entry.ragdoll_first, static_cast<std::uint32_t>(entry.ragdoll_parts.size()));
    entry.ragdoll_first = NO_RAGDOLL;
    entry.ragdoll_parts.clear();
    entry.ragdoll_frames = 0;
    entry.muscles.clear();
    entry.ragdoll_report = {};
}

void
GpuAnimationResolver::set_ragdoll_muscles(CharacterHandle character,
                                          const GpuMuscleFrame& frame) noexcept
{
    // The parts kept (and the muscles meeting at each counted) when they change; the settings every time.
    State& state = *m_state;
    const std::uint32_t index = character.index(handle_key());
    if (index >= state.characters.size() || state.characters[index].ragdoll_first == NO_RAGDOLL)
    {
        return;
    }
    State::CharacterEntry& entry = state.characters[index];
    const bool recover = entry.muscle_frame.recover || frame.recover;
    entry.muscle_frame = frame;
    entry.muscle_frame.recover = recover;
    entry.muscle_frame.parts = {};
    if (frame.parts.size() != entry.ragdoll_parts.size())
    {
        entry.muscles.clear();
        return;
    }
    entry.muscles.assign(frame.parts.begin(), frame.parts.end());
    entry.connections.fill(0);
    for (std::size_t part = 0; part < entry.muscles.size(); ++part)
    {
        const std::uint32_t parent = entry.muscles[part].parent;
        if (parent < entry.muscles.size())
        {
            ++entry.connections[part];
            ++entry.connections[parent];
        }
    }
    for (std::uint32_t& connections : entry.connections)
    {
        connections = std::max(connections, 1U);
    }
}

auto
GpuAnimationResolver::ragdoll_report(CharacterHandle character) const noexcept -> GpuRagdollReport
{
    const State& state = *m_state;
    const std::uint32_t index = character.index(handle_key());
    return index < state.characters.size() ? state.characters[index].ragdoll_report : GpuRagdollReport{};
}

void
GpuAnimationResolver::set_ragdoll_simulated(CharacterHandle character,
                                            bool simulated) noexcept
{
    State& state = *m_state;
    const std::uint32_t index = character.index(handle_key());
    if (index < state.characters.size() && state.characters[index].ragdoll_first != NO_RAGDOLL)
    {
        state.characters[index].ragdoll_simulated = simulated;
    }
}

void
GpuAnimationResolver::set_ragdoll_blend(CharacterHandle character,
                                        float weight,
                                        std::span<const float> part_weights) noexcept
{
    State& state = *m_state;
    const std::uint32_t index = character.index(handle_key());
    if (index >= state.characters.size() || state.characters[index].ragdoll_first == NO_RAGDOLL)
    {
        return;
    }
    State::CharacterEntry& entry = state.characters[index];
    entry.ragdoll_weight = std::clamp(weight, 0.0F, 1.0F);
    for (std::size_t part = 0; part < entry.ragdoll_parts.size(); ++part)
    {
        entry.ragdoll_part_weights[part] = part < part_weights.size() ? std::clamp(part_weights[part], 0.0F, 1.0F) : 1.0F;
    }
}

auto
GpuAnimationResolver::adapts_on_gpu() const noexcept -> bool
{
    return m_state->probes_connected;
}

auto
GpuAnimationResolver::procedural_output(CharacterHandle character) const noexcept -> std::optional<ProceduralOutput>
{
    const State& state = *m_state;
    const std::uint32_t index = character.index(handle_key());
    if (index >= state.characters.size() || !state.characters[index].adapt_output_valid)
    {
        return std::nullopt;
    }
    return state.characters[index].adapt_output;
}

auto
GpuAnimationResolver::playback_of(CharacterHandle character) const noexcept -> PlaybackLocation
{
    const State& state = *m_state;
    const std::uint32_t index = character.index(handle_key());
    if (index >= state.characters.size() || state.characters[index].playback_frame != state.frame_number)
    {
        return {};
    }
    const State::CharacterEntry& entry = state.characters[index];
    const PlaybackInstance& instance = state.playback.instance(entry.instance);
    return {.buffer_index = state.playback.buffer_index(),
            .first_word = state.playback.first_word(),
            .instance = entry.instance,
            .now = state.now,
            .start_time = instance.start_time,
            .rate = instance.rate,
            .texture = entry.texture,
            .playing = true};
}

auto
GpuAnimationResolver::output_buffer() const noexcept -> const Buffer&
{
    return *m_state->outputs;
}

auto
GpuAnimationResolver::palette_of(CharacterHandle character) const noexcept -> PaletteLocation
{
    const State& state = *m_state;
    const std::uint32_t index = character.index(handle_key());
    if (index >= state.characters.size() || state.characters[index].palette_frame != state.frame_number)
    {
        return {};
    }
    return {.buffer_index = state.palettes.buffer_index, .first_float = state.characters[index].palette_first, .joint_count = state.characters[index].palette_joints};
}

auto
GpuAnimationResolver::statistics() const noexcept -> GpuAnimationStatistics
{
    return m_state->statistics;
}

} // namespace gfx::animation
