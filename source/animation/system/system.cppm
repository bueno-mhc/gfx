/// @file system.cppm
/// @brief Characters and their update: the AnimationLibrary holds what characters play (assets read in place, objects built
///        in code, graphs); the AnimationSystem makes characters, asks its policy each frame where each character's joints
///        and vertices come from (ExecutionChoice), runs the chosen work on the job scheduler (graph evaluation, model
///        pose, palette, CPU skinning: the CpuAnimationResolver), merges the characters' events in a deterministic order and
///        reports the frame. Every buffer a character uses is made when it is created: updates allocate nothing, and give
///        the same bits whatever the number of threads.
/// @code
/// gfx::animation::AnimationLibrary library;
/// const auto asset = library.add_asset(gfx::animation::load_asset_file("hero.gfxanim"));
/// const auto graph = library.add_graph(gfx::animation::AnimationGraph{LOCOMOTION});
/// gfx::animation::AnimationSystem system{library, {.scheduler = &jobs}};
/// const std::array clips{gfx::animation::ClipSlotBinding{"walk"_clip_slot, *library.find_clip("walk")}, ...};
/// gfx::animation::Character hero = system.create_character({.graph = graph, .skeleton = asset.skeletons[0], .clips = clips});
/// hero.set_parameter("speed"_parameter, 1.4F);            // before each update
/// const auto& report = system.update({.delta_seconds = 1.0F / 60.0F, .frame = frame});
/// const std::span<const gfx::animation::AffineMatrix> palette = hero.palette();
/// @endcode
export module gfx.animation.system;

import std;
import gfx.core.handles;
import gfx.core.jobs;
import gfx.core.math;
import gfx.animation.enums;
import gfx.animation.handles;
import gfx.animation.errors;
import gfx.animation.runtime;
import gfx.animation.format;
import gfx.animation.graph;
import gfx.animation.procedural;
import gfx.animation.inverse_kinematics;

export namespace gfx::animation
{

// ================================================================================================= Library

/// @brief What an asset added to a library holds.
struct AssetContents
{
    std::vector<SkeletonHandle> skeletons{};  ///< In the asset's order.
    std::vector<ClipHandle> clips{};          ///< In the asset's order.
    std::vector<SkinHandle> skins{};          ///< In the asset's order.
    std::vector<SkinnedMeshHandle> meshes{};  ///< In the asset's order.
};

/// @brief What AnimationLibrary::poll_changes() did with one changed asset file.
struct AssetReload
{
    std::filesystem::path path{};                            ///< The file.
    AssetReloadResult result = AssetReloadResult::RELOADED;  ///< Reloaded, refused (incompatible) or unreadable.
    std::uint32_t clips = 0;                                 ///< Clips replaced behind their handles.
    std::string message{};                                   ///< Why it was refused or failed, or what was not reloaded.
};

/// @brief The contents of the `.gfxanim` file @p path, in storage aligned for reading in place.
/// @throws AnimationError when the file cannot be read.
[[nodiscard]] auto load_asset_file(const std::filesystem::path& path) -> std::vector<std::byte>;

/// @brief What characters play: skeletons, clips, skins, meshes (from assets or built in code) and graphs, by handle.
class AnimationLibrary : private HandleIssuer
{
public:
    AnimationLibrary();
    ~AnimationLibrary();
    AnimationLibrary(const AnimationLibrary&) = delete;
    auto operator=(const AnimationLibrary&) -> AnimationLibrary& = delete;

    /// @brief Adds the asset in @p blob (validated; the library keeps an aligned copy).
    /// @throws AnimationError describing why the blob is not a valid asset.
    auto add_asset(std::span<const std::byte> blob) -> AssetContents;

    /// @brief Adds the asset in the file @p path and remembers the file for poll_changes().
    /// @throws AnimationError when the file cannot be read or is not a valid asset.
    auto add_asset_file(const std::filesystem::path& path) -> AssetContents;

    /// @brief Debug builds: reloads every file added with add_asset_file() that changed since it was read — its clips replaced
    ///        behind the same handles (matched by name, each animating the same skeleton; new clips get new handles, added to
    ///        the file's contents), the old data kept alive (views stay valid); a skeleton that changed refuses the file;
    ///        skins and meshes are not reloaded (reported). Characters of an AnimationSystem rebind their clips at its next
    ///        update. Call it outside update(). Release builds return {} without looking at the files (as shaders).
    auto poll_changes() -> std::vector<AssetReload>;

    /// @brief Changes whenever poll_changes() replaced clips.
    [[nodiscard]] auto generation() const noexcept -> std::uint64_t;

    /// @brief What the file @p path held when last read by add_asset_file() or poll_changes() (null: not watched).
    [[nodiscard]] auto watched_contents(const std::filesystem::path& path) const noexcept -> const AssetContents*;

    /// @brief Adds @p skeleton.
    auto add_skeleton(Skeleton skeleton) -> SkeletonHandle;

    /// @brief Adds @p clip.
    auto add_clip(AnimationClip clip) -> ClipHandle;

    /// @brief Adds @p skin.
    auto add_skin(Skin skin) -> SkinHandle;

    /// @brief Adds @p mesh, bound with @p skin (null for a static mesh).
    auto add_mesh(SkinnedMesh mesh,
                  SkinHandle skin) -> SkinnedMeshHandle;

    /// @brief Adds @p graph.
    auto add_graph(AnimationGraph graph) -> AnimationGraphHandle;

    /// @brief Skeleton @p handle. @throws AnimationError for a handle of no skeleton of this library.
    [[nodiscard]] auto skeleton(SkeletonHandle handle) const -> SkeletonView;

    /// @brief Clip @p handle. @throws AnimationError for a handle of no clip of this library.
    [[nodiscard]] auto clip(ClipHandle handle) const -> ClipView;

    /// @brief Skin @p handle. @throws AnimationError for a handle of no skin of this library.
    [[nodiscard]] auto skin(SkinHandle handle) const -> SkinView;

    /// @brief Mesh @p handle. @throws AnimationError for a handle of no mesh of this library.
    [[nodiscard]] auto mesh(SkinnedMeshHandle handle) const -> SkinnedMeshView;

    /// @brief The skin mesh @p handle is bound with (null for a static mesh).
    [[nodiscard]] auto mesh_skin(SkinnedMeshHandle handle) const -> SkinHandle;

    /// @brief Graph @p handle. @throws AnimationError for a handle of no graph of this library.
    [[nodiscard]] auto graph(AnimationGraphHandle handle) const -> const AnimationGraph&;

    /// @brief The first clip named @p name, or nullopt.
    [[nodiscard]] auto find_clip(std::string_view name) const noexcept -> std::optional<ClipHandle>;

    /// @brief The first skeleton named @p name, or nullopt.
    [[nodiscard]] auto find_skeleton(std::string_view name) const noexcept -> std::optional<SkeletonHandle>;

private:
    struct Storage;
    std::unique_ptr<Storage> m_storage;
};

// ================================================================================================= The policy

/// @brief What a frame is about.
struct FrameContext
{
    double time = 0.0;               ///< Seconds since the application's epoch.
    float delta_seconds = 0.0F;      ///< Since the last update.
    std::uint64_t frame = 0;         ///< The frame's number.
    Vector3 camera_position{};       ///< Where the camera is (distances, screen coverage).
    float projection_scale = 1.0F;   ///< Viewport height / (2 tan(vertical field of view / 2)): coverage = radius × scale / distance.
};

/// @brief Where a character's joints and vertices come from this frame.
struct ExecutionChoice
{
    JointSource joints = JointSource::CPU_EVALUATION; ///< Evaluated, played from a texture, kept, or skipped.
    SkinningPath skinning = SkinningPath::GPU_COMPUTE; ///< Where its vertices are skinned.
    std::uint8_t update_interval = 1;                 ///< Evaluated every N frames (1: every frame).

    /// @brief Equal members.
    [[nodiscard]] constexpr auto operator==(const ExecutionChoice&) const noexcept -> bool = default;
};

/// @brief What a policy may look at (no pointer into the character).
struct CharacterView
{
    CharacterHandle character{};     ///< Which.
    float screen_coverage = 0.0F;    ///< Its bounding radius on screen, in viewport heights.
    float distance = 0.0F;           ///< From the camera, meters.
    bool needs_cpu_pose = false;     ///< Its pose is read on the CPU this frame (events wanted, a snapshot asked).
    bool has_mesh = false;           ///< It has vertices to skin.
    bool has_texture_playback = false; ///< Baked textures exist for what it plays.
    bool gpu_evaluation = false;     ///< The GPU resolver can evaluate its pose (JointSource::GPU_EVALUATION).
    std::uint32_t joint_count = 0;   ///< Its skeleton's joints.
    std::uint32_t vertex_count = 0;  ///< Its mesh's vertices.
    std::uint32_t priority = 0;      ///< Larger: demoted last when the budget is exceeded.
};

/// @brief Chooses each character's ExecutionChoice; runs on any thread, allocates nothing.
class AnimationExecutionPolicy
{
public:
    virtual ~AnimationExecutionPolicy() = default;

    /// @brief The choice for @p character this @p frame.
    [[nodiscard]] virtual auto choose_path(const CharacterView& character,
                                           const FrameContext& frame) const noexcept -> ExecutionChoice = 0;
};

/// @brief Bands of screen coverage of the default policy.
struct DefaultExecutionPolicyDescription
{
    float full_rate_coverage = 0.05F;    ///< At least this coverage: evaluated every frame.
    float half_rate_coverage = 0.02F;    ///< At least this: every second frame.
    float quarter_rate_coverage = 0.005F; ///< At least this: every fourth frame; below, SKIPPED.
    SkinningPath skinning = SkinningPath::GPU_COMPUTE; ///< The path asked for characters with meshes.
    bool gpu_evaluation = true; ///< Characters the GPU resolver can evaluate, skinned on the GPU and whose pose no CPU code
                                ///< reads, are GPU_EVALUATION every frame where the bands say CPU_EVALUATION (their CPU
                                ///< work is their graph's control only).
};

/// @brief Bands of screen coverage: the update interval falls with the coverage, characters below the last band are
///        skipped (their times and events go on), characters whose pose is read on the CPU are evaluated every frame;
///        characters the GPU resolver can evaluate are GPU_EVALUATION every frame (DefaultExecutionPolicyDescription::
///        gpu_evaluation).
class DefaultExecutionPolicy final : public AnimationExecutionPolicy
{
public:
    /// @brief A policy of @p description's bands.
    explicit DefaultExecutionPolicy(DefaultExecutionPolicyDescription description = {}) noexcept
        : m_description{description}
    {
    }

    [[nodiscard]] auto choose_path(const CharacterView& character,
                                   const FrameContext& frame) const noexcept -> ExecutionChoice override;

private:
    DefaultExecutionPolicyDescription m_description{};
};

// ================================================================================================= The CPU resolver

/// @brief A character's work for a resolver.
struct ResolveItem
{
    SkeletonView skeleton{};                          ///< Its skeleton.
    std::span<const SoaJointTransform> local_pose{};  ///< The evaluated local pose.
    std::span<AffineMatrix> model_pose{};             ///< Receives the model-space joints.
    SkinView skin{};                                  ///< Its skin (empty: none).
    std::span<AffineMatrix> palette{};                ///< Receives the skinning matrices (skin.size()).
    SkinnedMeshView mesh{};                           ///< Its mesh (empty: none).
    std::span<const float> morph_weights{};           ///< The mesh's morph weights.
    std::span<SkinnedVertex> vertices{};              ///< Receives the skinned vertices (CPU skinning).
    SkinningPath skinning = SkinningPath::NONE;       ///< CPU: skin the vertices; otherwise palettes only.
};

/// @brief Turns evaluated poses into skinning data.
class AnimationResolver
{
public:
    virtual ~AnimationResolver() = default;

    /// @brief Resolves @p items (each touched by one call only; calls may run on several threads).
    virtual void resolve(std::span<const ResolveItem> items,
                         const FrameContext& frame) noexcept = 0;
};

/// @brief A GPU resolver as the system sees it (gfx.animation.gpu implements it; the system itself needs no graphics).
class GpuSkinningConnection
{
public:
    virtual ~GpuSkinningConnection() = default;

    /// @brief Called by create_character() (and when the connection is attached) for a character with @p mesh: its data
    ///        and output made ready. @return Whether the connection will skin it (false: the CPU will).
    virtual auto register_character(CharacterHandle character,
                                    SkinnedMeshHandle mesh) -> bool = 0;

    /// @brief Called when a registered character is released (or the connection detached).
    virtual void release_character(CharacterHandle character) noexcept = 0;

    /// @brief Called by update() before the characters' work.
    virtual void begin_update(const FrameContext& frame) noexcept = 0;

    /// @brief Called from the characters' work (any thread, each character at most once per update): @p character's palette
    ///        and morph weights for @p path (GPU_COMPUTE or GPU_VERTEX). @return false when the connection cannot take them
    ///        (the system skins the character on the CPU).
    virtual auto submit(CharacterHandle character,
                        SkinningPath path,
                        std::span<const AffineMatrix> palette,
                        std::span<const float> morph_weights) noexcept -> bool = 0;

    /// @brief Called by update() after the characters' work.
    virtual void end_update() noexcept = 0;

    /// @brief Called after register_character() returned true, with what @p character plays: @p skeleton, @p clips (the
    ///        clips bound to its graph's slots, in slot order; null handles for unbound slots) and its graph's
    ///        @p state_machines (each keeps a pose history and inertialization offsets where the pose is evaluated).
    ///        @return Whether the connection can evaluate its pose (JointSource::GPU_EVALUATION): by default false.
    virtual auto register_evaluation([[maybe_unused]] CharacterHandle character,
                                     [[maybe_unused]] SkeletonHandle skeleton,
                                     [[maybe_unused]] std::span<const ClipHandle> clips,
                                     [[maybe_unused]] std::uint32_t state_machines) -> bool
    {
        return false;
    }

    /// @brief Called by update() on its calling thread for a GPU_EVALUATION character: its graph's pose evaluation as
    ///        @p program (AnimationGraphInstance::emit_program()), skinned by @p path (GPU_COMPUTE or GPU_VERTEX). @return
    ///        false when the connection cannot take it (the system evaluates the character on the CPU this frame, counted as
    ///        a fallback): by default false.
    virtual auto submit_program([[maybe_unused]] CharacterHandle character,
                                [[maybe_unused]] SkinningPath path,
                                [[maybe_unused]] const PoseProgram& program,
                                [[maybe_unused]] std::span<const float> morph_weights) noexcept -> bool
    {
        return false;
    }

    /// @brief Whether the connection adapts GPU_EVALUATION characters to the ground on the GPU (their adaptive layers as a
    ///        program command, their probes answered by a GPU physics world): by default false (adaptive characters are then
    ///        evaluated on the CPU).
    [[nodiscard]] virtual auto adapts_on_gpu() const noexcept -> bool
    {
        return false;
    }

    /// @brief What @p character's adaptive layers did on the GPU, as last read back (frames late), or nothing: by default
    ///        nothing.
    [[nodiscard]] virtual auto procedural_output([[maybe_unused]] CharacterHandle character) const noexcept -> std::optional<ProceduralOutput>
    {
        return std::nullopt;
    }

    /// @brief Whether registered @p character can be played from bone textures whichever of @p clips (the clips bound to its
    ///        graph's slots) it shows: called by update() while choosing paths (false: it is evaluated on the CPU instead).
    [[nodiscard]] virtual auto can_play(CharacterHandle character,
                                        std::span<const ClipHandle> clips) const noexcept -> bool = 0;

    /// @brief Called from the characters' work for a TEXTURE_PLAYBACK character: its graph's heaviest clip @p clip at
    ///        @p clip_time, advancing at @p rate (clip seconds per second), skinned by @p path (GPU_COMPUTE or GPU_VERTEX).
    ///        @return false when the connection cannot (the character keeps its previous pose this frame, counted as a
    ///        fallback).
    virtual auto submit_playback(CharacterHandle character,
                                 SkinningPath path,
                                 ClipHandle clip,
                                 float clip_time,
                                 float rate,
                                 std::span<const float> morph_weights) noexcept -> bool = 0;
};

/// @brief Model poses, palettes and CPU skinning.
class CpuAnimationResolver final : public AnimationResolver
{
public:
    void resolve(std::span<const ResolveItem> items,
                 const FrameContext& frame) noexcept override;
};

// ================================================================================================= Characters

/// @brief A clip bound to a slot of a character's graph, by handle.
struct ClipSlotBinding
{
    ClipSlotName slot{}; ///< The graph's slot.
    ClipHandle clip{};   ///< A clip of the library (of the character's skeleton).
};

/// @brief An inverse kinematics chain the system solves for a character every update, after its graph's pose and its
///        adaptive layers, toward the target Character::set_ik_target() gives (on the CPU by its solver; for GPU_EVALUATION
///        by the GPU resolver's evaluation pass). A FABRIK chain with a collision check is solved on the CPU only.
using InverseKinematicsChain = std::variant<TwoBoneDescription, FabrikDescription, LookAtDescription>;

/// @brief What a character plays.
struct CharacterDescription
{
    AnimationGraphHandle graph{};            ///< Its graph.
    SkeletonHandle skeleton{};               ///< Its skeleton.
    std::span<const ClipSlotBinding> clips{}; ///< A clip for every slot of the graph.
    SkinnedMeshHandle mesh{};                ///< Its mesh (null: joints only), skinned with the library's skin of it.
    Transform world{};                       ///< Where it stands.
    float bounding_radius = 1.0F;            ///< Meters (screen coverage).
    std::uint32_t priority = 0;              ///< Larger: demoted last when the budget is exceeded.
    bool wants_events = true;                ///< Its events are collected (and its pose evaluated when skipped).
    const ProceduralPosePipeline* procedural = nullptr; ///< Adapts its pose to the ground after its graph (shared by the
                                                        ///< characters of a rig; outlives them). Evaluated every frame.
    bool needs_cpu_pose = false;             ///< Its pose (local_pose(), model_pose(), palette()) is read on the CPU: never
                                             ///< GPU_EVALUATION (whose pose exists on the GPU only).
    std::span<const InverseKinematicsChain> inverse_kinematics{}; ///< Chains solved after its pose, in order (at most
                                                                  ///< MAXIMUM_CHARACTER_CHAINS; copied).
};

/// @brief What an update did.
struct AnimationFrameReport
{
    std::uint64_t frame = 0;              ///< The frame's number.
    std::uint32_t characters = 0;         ///< Characters alive.
    std::uint32_t evaluated = 0;          ///< Graphs evaluated on the CPU.
    std::uint32_t gpu_evaluated = 0;      ///< Graphs whose pose the GPU resolver evaluated (their CPU work: the graph's control).
    std::uint32_t previous_pose = 0;      ///< Characters keeping their last pose (update interval, budget).
    std::uint32_t skipped = 0;            ///< Characters only advanced.
    std::uint32_t texture_played = 0;     ///< Characters played from bone textures by the GPU resolver (no joint work).
    std::uint32_t cpu_skinned = 0;        ///< Characters skinned on the CPU.
    std::uint32_t gpu_skinned = 0;        ///< Characters whose palette went to the GPU resolver (compute or vertex path).
    std::uint32_t demoted = 0;            ///< Characters the CPU budget moved to their previous pose.
    std::uint32_t fallbacks = 0;          ///< Choices that could not be honored (texture playback or GPU skinning without a resolver able to, or refused).
    std::uint32_t transitions = 0;        ///< Transitions that started.
    std::uint32_t clips_sampled = 0;      ///< CLIP nodes sampled.
    std::uint32_t events = 0;             ///< Events collected.
    std::uint32_t events_dropped = 0;     ///< Events a full queue dropped.
    std::uint32_t adapted = 0;            ///< Characters whose pose the adaptive layers adapted.
    std::uint32_t probes_cast = 0;        ///< Probes the last run_probes() cast (the others reused).
    std::uint32_t rebound = 0;            ///< Characters that rebound their clips after a hot reload.
    AnimationFrameProblem problems = AnimationFrameProblem::NONE; ///< What went wrong (also logged when it starts).
    double seconds = 0.0;                 ///< The update's wall time.
};

/// @brief How an AnimationSystem runs.
struct AnimationSystemDescription
{
    JobScheduler* scheduler = nullptr;       ///< Runs the characters' work (null: the caller's thread).
    std::uint32_t characters_per_job = 4;    ///< Characters per range of the scheduler's loops, at least.
    std::uint32_t events_per_character = 32; ///< A character's events per update, at most.
    std::uint32_t event_capacity = 4096;     ///< The system's events per update, at most.
    std::uint32_t cpu_evaluation_budget = 0; ///< Graphs evaluated per update, at most (0: no limit).
};

class AnimationSystem;

/// @brief A character: move-only; destroying it releases it at the next update. Parameters are written before update().
class Character
{
public:
    /// @brief No character.
    Character() noexcept = default;
    Character(const Character&) = delete;
    auto operator=(const Character&) -> Character& = delete;
    Character(Character&& other) noexcept;
    auto operator=(Character&& other) noexcept -> Character&;
    ~Character();

    /// @brief Its handle.
    [[nodiscard]] auto handle() const noexcept -> CharacterHandle
    {
        return m_handle;
    }

    /// @brief The parameter named @p name of its graph, or nullopt.
    [[nodiscard]] auto find_parameter(ParameterName name) const noexcept -> std::optional<GraphIndex>;

    /// @brief Sets parameter @p parameter (an index from find_parameter()).
    void set_parameter(GraphIndex parameter,
                       float value) noexcept;

    /// @brief Sets parameter @p name. @throws AnimationError for an unknown name or a trigger.
    void set_parameter(ParameterName name,
                       float value);

    /// @brief Fires trigger @p name. @throws AnimationError for an unknown name or a parameter that is not a trigger.
    void fire(ParameterName name);

    /// @brief Moves it.
    void set_world_transform(const Transform& world) noexcept;

    /// @brief Where it stands.
    [[nodiscard]] auto world_transform() const noexcept -> Transform;

    /// @brief Forces its ExecutionChoice (nullopt: the policy's).
    void set_override(std::optional<ExecutionChoice> choice) noexcept;

    /// @brief Its mesh's morph weights from now on (one per morph target; extra values ignored, missing ones 0).
    void set_morph_weights(std::span<const float> weights) noexcept;

    /// @brief Inverse kinematics chain @p chain (an index of CharacterDescription::inverse_kinematics) reaches @p target (model
    ///        space) by @p weight from the next update on (0: not solved).
    void set_ik_target(std::uint32_t chain,
                       const EffectorTarget& target,
                       float weight) noexcept;

    /// @brief How the game's controller moves it (the adaptive layers: predicted feet, stairs ahead, balance).
    void set_motion(const CharacterMotion& motion) noexcept;

    /// @brief What its adaptive layers did in the last update (nothing without a pipeline; GPU_EVALUATION: what the GPU
    ///        resolver read back, frames late).
    [[nodiscard]] auto procedural_output() const noexcept -> ProceduralOutput;

    /// @brief Stores @p pose (local, its skeleton's groups) as its graph's POSE_SNAPSHOT pose.
    void store_pose_snapshot(std::span<const SoaJointTransform> pose) noexcept;

    /// @brief Whether its pose is read on the CPU (CharacterDescription::needs_cpu_pose): never GPU_EVALUATION while true.
    void set_needs_cpu_pose(bool needed) noexcept;

    /// @brief The root motion of the last update (in its frame).
    [[nodiscard]] auto root_motion() const noexcept -> Transform;

    /// @brief Its local pose after the last evaluation on the CPU (not updated while it is GPU_EVALUATION).
    [[nodiscard]] auto local_pose() const noexcept -> std::span<const SoaJointTransform>;

    /// @brief Its model-space joints after the last evaluation on the CPU (not updated while it is GPU_EVALUATION).
    [[nodiscard]] auto model_pose() const noexcept -> std::span<const AffineMatrix>;

    /// @brief Its skinning matrices after the last evaluation on the CPU (empty without a mesh; not updated while it is
    ///        GPU_EVALUATION: GpuAnimationResolver::palette_of() tells where the GPU wrote them).
    [[nodiscard]] auto palette() const noexcept -> std::span<const AffineMatrix>;

    /// @brief Its vertices skinned on the CPU (empty unless the last choice skinned it on the CPU).
    [[nodiscard]] auto skinned_vertices() const noexcept -> std::span<const SkinnedVertex>;

    /// @brief The choice of the last update.
    [[nodiscard]] auto last_choice() const noexcept -> ExecutionChoice;

    /// @brief Its graph's state (state machines, clip times, weights).
    [[nodiscard]] auto graph_instance() const noexcept -> const AnimationGraphInstance&;

private:
    friend class AnimationSystem;
    Character(AnimationSystem& system,
              CharacterHandle handle) noexcept
        : m_system{&system}
        , m_handle{handle}
    {
    }

    AnimationSystem* m_system = nullptr;
    CharacterHandle m_handle{};
};

/// @brief Characters and their update.
class AnimationSystem : private HandleIssuer
{
public:
    /// @brief A system playing what @p library holds (which must outlive it).
    explicit AnimationSystem(const AnimationLibrary& library,
                             AnimationSystemDescription description = {});
    ~AnimationSystem();
    AnimationSystem(const AnimationSystem&) = delete;
    auto operator=(const AnimationSystem&) -> AnimationSystem& = delete;

    /// @brief A character playing what @p description says (its buffers allocated now).
    /// @throws AnimationError naming what does not fit: an unknown handle, an unbound slot, a clip or mesh of another skeleton.
    [[nodiscard]] auto create_character(const CharacterDescription& description) -> Character;

    /// @brief The policy (null: a DefaultExecutionPolicy); it must outlive the system or be replaced.
    void set_policy(const AnimationExecutionPolicy* policy) noexcept;

    /// @brief Forces every character's choice (after its own override; nullopt: none).
    void set_global_override(std::optional<ExecutionChoice> choice) noexcept;

    /// @brief Skins characters asking GPU paths through @p connection (null: on the CPU), which must outlive the system or be
    ///        detached; the characters with meshes are registered with it (and released from the previous one).
    void attach_gpu_resolver(GpuSkinningConnection* connection);

    /// @brief Advances every character by @p frame's delta: releases, choices, the characters' work on the scheduler,
    ///        events merged by character slot. Allocates nothing.
    auto update(const FrameContext& frame) noexcept -> const AnimationFrameReport&;

    /// @brief Gathers the probes of the characters with an adaptive pipeline (from their last poses and motions) and casts
    ///        them through @p probe (null: nothing hits), on the job scheduler; the next update() adapts with their results.
    ///        Call between physics steps (a world's queries are refused during a step), before update().
    void run_probes(const GroundProbe* probe) noexcept;

    /// @brief The events of the last update, in character slot order.
    [[nodiscard]] auto events() const noexcept -> const AnimationEventQueue&;

    /// @brief Characters alive.
    [[nodiscard]] auto character_count() const noexcept -> std::uint32_t;

private:
    friend class Character;
    struct State;
    struct CharacterState;
    static void register_with_gpu(GpuSkinningConnection& connection,
                                  CharacterHandle handle,
                                  CharacterState& character);
    static void solve_chains(CharacterState& character) noexcept;
    static auto append_chains(PoseProgram& program,
                              const CharacterState& character) noexcept -> bool;
    static auto append_adaptive(PoseProgram& program,
                                const CharacterState& character,
                                float seconds) noexcept -> bool;
    std::unique_ptr<State> m_state;
};

} // namespace gfx::animation
