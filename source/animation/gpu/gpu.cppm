/// @file gpu.cppm
/// @brief The GPU resolver (`import gfx.animation.gpu;`, target gfx::animation_gpu): characters whose ExecutionChoice says
///        GPU_COMPUTE are skinned on the GPU by one fused compute pass (morph deltas, then linear blend skinning with 4 or
///        8 influences, in the CPU reference's order: positions equal the CPU's bit for bit), GPU_VERTEX characters get their
///        palette where the application's vertex shaders read it (gfx/animation/skinning.glsl). Attached to an
///        AnimationSystem, it receives each character's palette from the system's jobs into this frame's transient region;
///        the application records the pass (record()) into its own command buffer — the resolver never submits.
///        TEXTURE_PLAYBACK characters (clips baked by bake_clip()) cost no joint work: the system hands over their dominant
///        clip and its time, the resolver keeps one TexturePlayback instance per character (rewritten only when the clip, the
///        rate or the phase changes), and the pass loads their palette from the bone texture at the frame it computes itself.
///        GPU_EVALUATION characters (AG0) cost their graph's control only: the system hands over their pose program
///        (AnimationGraphInstance::emit_program()), the resolver writes it with its operands into the frame region, and an
///        evaluation pass before the skinning pass runs it — one workgroup per character over the skeleton, skin and clips
///        it uploaded once (prepare()) — and writes the palette where the skinning pass and GPU_VERTEX shaders read it.
/// @code
/// gfx::animation::GpuAnimationResolver gpu{device, library, {.frames_in_flight = 2}};
/// system.attach_gpu_resolver(&gpu);
/// // each frame, after FrameTimeline::begin_frame():
/// system.update(frame);                    // palettes and the work list written
/// gpu.prepare(recorder);                   // meshes made since the last frame uploaded
/// gpu.record(recorder);                    // the pass and the barrier to vertex input
/// const gfx::animation::SkinnedOutput output = gpu.output_of(hero.handle()); // bindless buffer + first vertex for the draw
/// @endcode
export module gfx.animation.gpu;

import std;
import gfx.enums;
import gfx.errors;
import gfx.handles;
import gfx.interface;
import gfx.core.handles;
import gfx.animation;
export import :textures;

export namespace gfx::animation
{

/// @brief Capacities of a GpuAnimationResolver.
struct GpuAnimationResolverDescription
{
    std::uint32_t frames_in_flight = 2;            ///< Frames the GPU may be behind (transient regions).
    std::uint32_t maximum_characters = 1024;       ///< Characters skinned or given palettes per frame, at most.
    std::uint32_t maximum_palette_entries = 65536; ///< Palette entries (joints of every character) per frame, at most.
    std::uint32_t maximum_morph_weights = 65536;   ///< Morph weights per frame, at most.
    std::uint32_t output_vertices = 1U << 20;      ///< Skinned vertices of the output pool (two ranges per character).
    std::uint32_t evaluation_words = 1U << 20;     ///< Words of pose programs and their operands (weights, masks, snapshots,
                                                   ///< clip tables) per frame, at most (GPU_EVALUATION).
    std::uint32_t evaluation_registers = 1U << 22; ///< Floats of pose registers of a frame's GPU_EVALUATION characters (10 per
                                                   ///< joint per register; a device-local scratch buffer).
    std::uint32_t adaptive_characters = 0;         ///< GPU_EVALUATION characters adapted to the ground on the GPU at most (their
                                                   ///< probe slots and adaptive state; 0: adaptive characters are evaluated on the
                                                   ///< CPU). Their probes are answered once connect_probes() was called.
    std::uint32_t evaluation_histories = 1U << 22; ///< Floats of the state machines' pose histories and inertialization offsets
                                                   ///< of the GPU_EVALUATION characters (38 per joint per state machine; kept
                                                   ///< from frame to frame in a device-local buffer).
    std::uint32_t ragdoll_parts = 0;               ///< Bodies of GPU ragdolls at most (register_ragdoll(): their entries in the
                                                   ///< body feed and their states; 0: none).
    std::string_view debug_name = "animation";     ///< Names its buffers.
};

/// @brief Where a character's skinned vertices are (SkinnedVertex: 20 bytes each).
struct SkinnedOutput
{
    BufferHandle buffer{};                ///< The output pool.
    StorageBufferIndex buffer_index{};    ///< Its bindless index.
    std::uint32_t first_vertex = 0;       ///< This frame's vertices start here (in vertices).
    std::uint32_t previous_first_vertex = 0; ///< Last frame's (motion vectors).
    std::uint32_t vertex_count = 0;       ///< Its mesh's vertices (0: the character is not skinned on the GPU).
};

/// @brief Where a character's palette is this frame (GPU_VERTEX: the application's vertex shader skins).
struct PaletteLocation
{
    StorageBufferIndex buffer_index{}; ///< The frame's transient buffer.
    std::uint32_t first_float = 0;     ///< Its first float (12 per joint: three rows).
    std::uint32_t joint_count = 0;     ///< Entries (0: none this frame).
};

/// @brief Where a texture-played character's playback instance is (GPU_VERTEX: the application's vertex shader reads it with
///        gfx/animation/bone_texture.glsl's gfx_bone_texture_frame() and gfx_bone_texture_point()).
struct PlaybackLocation
{
    StorageBufferIndex buffer_index{}; ///< The playback buffer.
    std::uint32_t first_word = 0;      ///< This frame's region (the instance is at first_word + 8 × instance).
    std::uint32_t instance = 0;        ///< The character's instance.
    float now = 0.0F;                  ///< The time to pass as `now` this frame (seconds since the resolver's epoch).
    float start_time = 0.0F;           ///< The instance's start (same epoch).
    float rate = 1.0F;                 ///< The instance's rate.
    const BoneTexture* texture = nullptr; ///< The clip's bone texture.
    bool playing = false;              ///< The character is texture-played this frame.
};

/// @brief The ground probes of the GPU-adapted characters (GpuAnimationResolverDescription::adaptive_characters): the
///        buffers a GPU physics world's query batch answers (gfx.physics.gpu_xpbd's GpuQueryBatchDescription layout: a count
///        word in a 16-byte header, then 64 bytes per request; 48 bytes per result), both SharingMode::CONCURRENT.
struct GpuProbeBuffers
{
    const Buffer* requests = nullptr; ///< Written by the evaluation pass (from offset 0).
    const Buffer* results = nullptr;  ///< Read by the next frames' evaluation passes (from offset 0).
    std::uint32_t capacity = 0;       ///< Requests (8 per adaptive character).
};

/// @brief A part of a ragdoll driven by the evaluation pass (register_ragdoll()).
struct GpuRagdollPart
{
    JointIndex joint = 0;        ///< The skeleton joint its body carries (the body's frame is the joint's).
    std::uint32_t body_slot = 0; ///< The body's slot in the GPU physics world (gpu_xpbd::GpuWorldServices::body_slot()).
    Vector3 center_of_mass{};    ///< In the body's frame, as a dynamic body (RagdollInstance::part_center_of_mass()).
};

/// @brief The body feed of the GPU ragdolls (GpuAnimationResolverDescription::ragdoll_parts): the buffers a GPU physics world's
///        body feed reads and writes (gfx.physics.gpu_xpbd's GpuBodyFeedDescription layout: a count word in a 16-byte header,
///        then 128 bytes per entry; 64 bytes per state), both SharingMode::CONCURRENT.
struct GpuFeedBuffers
{
    const Buffer* entries = nullptr; ///< Written by the evaluation pass (from offset 0).
    const Buffer* states = nullptr;  ///< Read by the next frames' evaluation passes (from offset 0).
    std::uint32_t capacity = 0;      ///< Entries (one per part).
};

/// @brief A part of an active GPU ragdoll (set_ragdoll_muscles()): its body's mass properties and its muscle.
struct GpuMusclePart
{
    float mass = 0.0F;                      ///< Kilograms.
    Vector3 center_of_mass{};               ///< In its body's frame.
    Matrix3 inertia{};                      ///< About its center of mass, in its body's frame.
    std::uint32_t parent = NO_RAGDOLL_PART; ///< The part its muscle pulls against (its joint's nearest ancestor carried by a part).
    float frequency = 6.0F;                 ///< Hertz (at most the frame's muscle_frequency_limit of the step rate).
    float damping_ratio = 1.0F;             ///< 1: critical.
    float strength = 400.0F;                ///< The largest torque (N·m) now: a hit's weakening included.
};

/// @brief An active GPU ragdoll's settings this frame (ActiveRagdollDescription's, as the evaluation pass uses them).
struct GpuMuscleFrame
{
    bool muscles = true;                     ///< ACTIVE (false: limp, PASSIVE: clamps and guards only).
    bool recover = false;                    ///< Forget a fall (ActiveRagdollController::recover()).
    float seconds = 1.0F / 60.0F;            ///< The next step's.
    float root_assist_force = 0.0F;          ///< Newtons (0: none).
    float root_assist_torque = 0.0F;         ///< N·m (0: none).
    float root_position_frequency = 2.0F;    ///< Hertz.
    float root_orientation_frequency = 4.0F; ///< Hertz.
    Vector3 gravity{.y = -9.80665F};         ///< The world's.
    float muscle_frequency_limit = 0.05F;    ///< Of the step rate.
    float maximum_angular_speed = 40.0F;     ///< rad/s.
    float separation_limit = 0.1F;           ///< Meters.
    std::uint32_t separation_steps = 10;     ///< Steps separated in a row before a reset.
    float fall_tilt = 1.0F;                  ///< Radians.
    float fall_height = 0.5F;                ///< Of the standing height.
    std::span<const GpuMusclePart> parts{};  ///< One per ragdoll part (empty: not an active ragdoll).
};

/// @brief What an active GPU ragdoll's last read-back frame did (frames_in_flight frames late).
struct GpuRagdollReport
{
    bool valid = false;          ///< A frame of its muscles was read back.
    bool fallen = false;         ///< The fall was detected (limp until recovered).
    bool reset = false;          ///< Its bodies were reset to the evaluated pose that frame.
    std::uint32_t clamped = 0;   ///< Parts whose speeds were clamped.
    std::uint32_t saturated = 0; ///< Muscles at their largest torque.
};

/// @brief What the resolver did in its last frame.
struct GpuAnimationStatistics
{
    std::uint32_t characters_skinned = 0; ///< Work items of the pass.
    std::uint32_t vertices_skinned = 0;   ///< Vertices the pass wrote.
    std::uint32_t workgroups = 0;         ///< Workgroups dispatched.
    std::uint32_t palettes = 0;           ///< Palettes received (both paths).
    std::uint32_t refused = 0;            ///< Submissions past a capacity (those characters were skinned on the CPU).
    std::uint32_t meshes_uploaded = 0;    ///< Meshes uploaded by the last prepare().
    std::uint32_t textures_uploaded = 0;  ///< Bone textures uploaded by the last prepare().
    std::uint32_t texture_played = 0;     ///< Characters played from bone textures.
    std::uint32_t characters_evaluated = 0; ///< Pose programs the evaluation pass ran (GPU_EVALUATION characters).
    std::uint32_t characters_adapted = 0; ///< Of them, adapted to the ground on the GPU (ADAPT commands).
    std::uint32_t ragdolls_driven = 0;    ///< Of them, driving a GPU ragdoll (register_ragdoll()).
    std::uint32_t ragdolls_active = 0;    ///< Of them, active ragdolls (set_ragdoll_muscles()).
    std::uint32_t blobs_uploaded = 0;     ///< Skeletons, skins and clips uploaded by the last prepare() (GPU_EVALUATION).
    std::uint32_t playback_writes = 0;    ///< Playback instances rewritten (clip, rate or phase changed).
};

/// @brief Skins characters on the GPU (see the file's description).
class GpuAnimationResolver final : public GpuSkinningConnection, private HandleIssuer
{
public:
    /// @brief A resolver on @p device for the meshes of @p library (both must outlive it).
    /// @throws BackendCapabilityError when the device cannot hold @p description's capacities (storage buffer range).
    GpuAnimationResolver(Device& device,
                         const AnimationLibrary& library,
                         GpuAnimationResolverDescription description = {});
    ~GpuAnimationResolver() override;
    GpuAnimationResolver(const GpuAnimationResolver&) = delete;
    auto operator=(const GpuAnimationResolver&) -> GpuAnimationResolver& = delete;

    /// @brief Bakes @p clip of @p skeleton for @p mesh's skin into a bone texture (once per clip and skin; uploaded by the
    ///        next prepare()): characters of that mesh may then be TEXTURE_PLAYBACK while they play it.
    /// @throws BackendCapabilityError when the texture does not fit the device's images.
    auto bake_clip(SkeletonHandle skeleton,
                   ClipHandle clip,
                   SkinnedMeshHandle mesh,
                   const BakeDescription& description = {}) -> const BoneTexture&;

    /// @brief The bone texture of @p clip for @p mesh's skin (null: not baked).
    [[nodiscard]] auto bone_texture(ClipHandle clip,
                                    SkinnedMeshHandle mesh) const noexcept -> const BoneTexture*;

    /// @brief The ground probes' buffers (empty without adaptive_characters).
    [[nodiscard]] auto probe_buffers() const noexcept -> GpuProbeBuffers;

    /// @brief From now on GPU_EVALUATION characters with adaptive layers are adapted on the GPU: their probes, with the filter
    ///        @p filter_words (category low and high, mask low and high) and @p group, are answered by what reads
    ///        probe_buffers() (a GPU physics world's query batch). Without adaptive_characters: nothing changes.
    void connect_probes(std::array<std::uint32_t, 4> filter_words,
                        std::int32_t group) noexcept;

    /// @brief Adaptive characters are evaluated on the CPU again.
    void disconnect_probes() noexcept;

    /// @brief The GPU ragdolls' body feed (empty without ragdoll_parts).
    [[nodiscard]] auto feed_buffers() const noexcept -> GpuFeedBuffers;

    /// @brief From the next update on, the evaluation pass of GPU_EVALUATION @p character drives the ragdoll of @p parts (parents
    ///        first; at most MAXIMUM_RAGDOLL_PARTS): each frame each part's feed entry — while kinematic (set_ragdoll_simulated()
    ///        false, at first) its body's target, the joint's world transform from the evaluated pose (RagdollInstance::follow()),
    ///        else its body alone —, and once a step exported its bodies' states, the shown pose moved toward theirs by the blend
    ///        weight (RagdollInstance::read_pose() then RagdollBlendController::blend()). A frame @p character is evaluated on
    ///        the CPU its ragdoll is not driven (kinematic bodies keep their velocities). @return false when the feed has no room
    ///        for @p parts. @throws AnimationError when @p character is not GPU-evaluable, or for parts past the limit or joints
    ///        past its skeleton.
    auto register_ragdoll(CharacterHandle character,
                          std::span<const GpuRagdollPart> parts) -> bool;

    /// @brief @p character no longer drives a ragdoll (its entries given back).
    void release_ragdoll(CharacterHandle character) noexcept;

    /// @brief Whether @p character's ragdoll bodies are dynamic (their entries name them only) or kinematic (following its pose).
    void set_ragdoll_simulated(CharacterHandle character,
                               bool simulated) noexcept;

    /// @brief How far @p character's shown pose moves toward its bodies' (RagdollBlendController::weight()), each part by
    ///        @p part_weights too (its joint's weight; missing ones 1).
    void set_ragdoll_blend(CharacterHandle character,
                           float weight,
                           std::span<const float> part_weights = {}) noexcept;

    /// @brief @p character's ragdoll is active from its next frame on: while simulated the evaluation pass drives its bodies
    ///        toward the evaluated pose by muscles (ActiveRagdollController on the GPU: guards, fall, stable PD muscles, root
    ///        assist; their forces, torques, clamps and resets as the parts' feed entries). Parts past @p frame's are kept;
    ///        no part: passive again.
    void set_ragdoll_muscles(CharacterHandle character,
                             const GpuMuscleFrame& frame) noexcept;

    /// @brief What @p character's active ragdoll did, as last read back.
    [[nodiscard]] auto ragdoll_report(CharacterHandle character) const noexcept -> GpuRagdollReport;

    /// @brief Records the uploads of the meshes registered and the clips baked since the last call (before record()).
    void prepare(ComputeRecorder& recorder);

    /// @brief Records the uploads of the meshes registered since the last call (before record()).
    void prepare(GraphicsRecorder& recorder);

    /// @brief Records the skinning pass of this frame's work list, and the barrier making its writes visible to vertex
    ///        input and shaders.
    void record(ComputeRecorder& recorder);

    /// @brief Records the skinning pass (on a graphics queue).
    void record(GraphicsRecorder& recorder);

    /// @brief Where @p character's skinned vertices are.
    [[nodiscard]] auto output_of(CharacterHandle character) const noexcept -> SkinnedOutput;

    /// @brief The output pool (bound as a vertex or storage buffer by the application's draws).
    [[nodiscard]] auto output_buffer() const noexcept -> const Buffer&;

    /// @brief Where @p character's palette is this frame.
    [[nodiscard]] auto palette_of(CharacterHandle character) const noexcept -> PaletteLocation;

    /// @brief Where @p character's playback instance is (playing false: not texture-played this frame).
    [[nodiscard]] auto playback_of(CharacterHandle character) const noexcept -> PlaybackLocation;

    /// @brief The state the outputs are in after record() (for a render graph).
    [[nodiscard]] static constexpr auto output_state() noexcept -> ResourceState
    {
        return ResourceState::SHADER_STORAGE_READ;
    }

    /// @brief What the last frame did.
    [[nodiscard]] auto statistics() const noexcept -> GpuAnimationStatistics;

    // GpuSkinningConnection (called by the AnimationSystem).
    auto register_character(CharacterHandle character,
                            SkinnedMeshHandle mesh) -> bool override;
    void release_character(CharacterHandle character) noexcept override;
    void begin_update(const FrameContext& frame) noexcept override;
    auto submit(CharacterHandle character,
                SkinningPath path,
                std::span<const AffineMatrix> palette,
                std::span<const float> morph_weights) noexcept -> bool override;
    [[nodiscard]] auto can_play(CharacterHandle character,
                                std::span<const ClipHandle> clips) const noexcept -> bool override;
    auto submit_playback(CharacterHandle character,
                         SkinningPath path,
                         ClipHandle clip,
                         float clip_time,
                         float rate,
                         std::span<const float> morph_weights) noexcept -> bool override;
    auto register_evaluation(CharacterHandle character,
                             SkeletonHandle skeleton,
                             std::span<const ClipHandle> clips,
                             std::uint32_t state_machines) -> bool override;
    auto submit_program(CharacterHandle character,
                        SkinningPath path,
                        const PoseProgram& program,
                        std::span<const float> morph_weights) noexcept -> bool override;
    void end_update() noexcept override;
    [[nodiscard]] auto adapts_on_gpu() const noexcept -> bool override;
    [[nodiscard]] auto procedural_output(CharacterHandle character) const noexcept -> std::optional<ProceduralOutput> override;

private:
    struct State;
    template<QueueType Q>
    void prepare_on(Recorder<Q>& recorder);
    auto add_work_item(const void* character_entry,
                       std::uint32_t palette,
                       std::uint32_t entries,
                       std::span<const float> morph_weights) noexcept -> bool;
    template<QueueType Q>
    void record_on(Recorder<Q>& recorder);

    std::unique_ptr<State> m_state;
};

} // namespace gfx::animation
