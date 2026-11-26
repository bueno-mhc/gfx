// AnimationLibrary (aligned asset copies, objects built in code, graphs), the default policy, the CPU resolver, characters
// and the AnimationSystem's update: releases, choices (overrides, the policy, intervals, the CPU budget), the characters'
// work on the job scheduler, events merged in slot order, the frame report. Profiler scopes "Animation: ...".
module;

#define GFX_PROFILE_CATEGORY ::gfx::profiler::ProfilerCategory::ANIMATION
#include <gfx/profiler.hpp>

module gfx.animation.system;

import std;
import gfx.core.handles;
import gfx.core.jobs;
import gfx.core.log;
import gfx.core.math;
import gfx.profiler;
import gfx.animation.enums;
import gfx.animation.handles;
import gfx.animation.errors;
import gfx.animation.runtime;
import gfx.animation.format;
import gfx.animation.graph;
import gfx.animation.inverse_kinematics;

namespace gfx::animation
{

namespace
{

/// Releases storage allocated with ANIMATION_ASSET_ALIGNMENT.
struct AlignedDelete
{
    void operator()(std::byte* bytes) const noexcept
    {
        ::operator delete(bytes, std::align_val_t{ANIMATION_ASSET_ALIGNMENT});
    }
};

/// An asset's bytes, aligned for reading in place.
struct AlignedBlob
{
    std::unique_ptr<std::byte, AlignedDelete> bytes{};
    std::size_t size = 0;
};

[[noreturn]] void
throw_bad_handle(std::string_view operation,
                 std::string_view kind)
{
    throw AnimationError({.subsystem = AnimationSubsystem::ASSETS,
                          .operation = std::string{operation},
                          .problems = {std::format("the handle names no {} of this library", kind)},
                          .suggestion = "use handles the library returned when the object was added"});
}

} // namespace

// ================================================================================================= AnimationLibrary

struct AnimationLibrary::Storage
{
    std::vector<AlignedBlob> blobs{};
    std::vector<std::unique_ptr<Skeleton>> owned_skeletons{};
    std::vector<std::unique_ptr<AnimationClip>> owned_clips{};
    std::vector<std::unique_ptr<Skin>> owned_skins{};
    std::vector<std::unique_ptr<SkinnedMesh>> owned_meshes{};
    std::vector<SkeletonView> skeletons{};
    std::vector<ClipView> clips{};
    std::vector<SkinView> skins{};
    std::vector<SkinnedMeshView> meshes{};
    std::vector<SkinHandle> mesh_skins{};
    std::vector<std::unique_ptr<AnimationGraph>> graphs{};

    /// A file added with add_asset_file(): what it held when last read and when it was written.
    struct WatchedFile
    {
        std::filesystem::path path{};
        std::filesystem::file_time_type written{};
        AssetContents contents{};
    };
    std::vector<WatchedFile> watched{};
    std::uint64_t generation = 0;
};

AnimationLibrary::AnimationLibrary()
    : m_storage{std::make_unique<Storage>()}
{
}

AnimationLibrary::~AnimationLibrary() = default;

auto
load_asset_file(const std::filesystem::path& path) -> std::vector<std::byte>
{
    std::ifstream file{path, std::ios::binary};
    if (!file)
    {
        throw AnimationError({.subsystem = AnimationSubsystem::ASSETS,
                              .operation = "load_asset_file",
                              .problems = {std::format("'{}' cannot be opened", path.string())},
                              .suggestion = "check the path (assets are made by gfx_add_animation_assets() or gfx_animation_importer)"});
    }
    std::vector<char> characters{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
    std::vector<std::byte> bytes(characters.size());
    std::ranges::transform(characters, bytes.begin(), [](char character) { return static_cast<std::byte>(character); });
    return bytes;
}

auto
AnimationLibrary::add_asset(std::span<const std::byte> blob) -> AssetContents
{
    // An aligned copy, validated, its contents registered.
    AlignedBlob copy{.bytes = std::unique_ptr<std::byte, AlignedDelete>{static_cast<std::byte*>(::operator new(std::max<std::size_t>(blob.size(), 1),
                                                                                                              std::align_val_t{ANIMATION_ASSET_ALIGNMENT}))},
                     .size = blob.size()};
    std::ranges::copy(blob, copy.bytes.get());
    const std::span<const std::byte> bytes{copy.bytes.get(), copy.size};
    const std::expected<AnimationAssetView, AssetReadError> view = AnimationAssetView::parse(bytes);
    if (!view)
    {
        throw AnimationError({.subsystem = AnimationSubsystem::ASSETS,
                              .operation = "AnimationLibrary::add_asset",
                              .problems = {describe_asset_error(view.error())},
                              .suggestion = "import the sources again (gfx_animation_importer)"});
    }
    Storage& storage = *m_storage;
    AssetContents contents;
    const std::size_t first_skin = storage.skins.size();
    for (std::uint32_t index = 0; index < view->skeleton_count(); ++index)
    {
        contents.skeletons.push_back(SkeletonHandle::create(handle_key(), static_cast<std::uint32_t>(storage.skeletons.size()), 1));
        storage.skeletons.push_back(view->skeleton(index));
    }
    for (std::uint32_t index = 0; index < view->clip_count(); ++index)
    {
        contents.clips.push_back(ClipHandle::create(handle_key(), static_cast<std::uint32_t>(storage.clips.size()), 1));
        storage.clips.push_back(view->clip(index));
    }
    for (std::uint32_t index = 0; index < view->skin_count(); ++index)
    {
        contents.skins.push_back(SkinHandle::create(handle_key(), static_cast<std::uint32_t>(storage.skins.size()), 1));
        storage.skins.push_back(view->skin(index));
    }
    for (std::uint32_t index = 0; index < view->mesh_count(); ++index)
    {
        contents.meshes.push_back(SkinnedMeshHandle::create(handle_key(), static_cast<std::uint32_t>(storage.meshes.size()), 1));
        storage.meshes.push_back(view->mesh(index));
        const std::uint32_t skin = view->mesh_skin(index);
        storage.mesh_skins.push_back(skin == NO_SKIN ? SkinHandle{} : SkinHandle::create(handle_key(), static_cast<std::uint32_t>(first_skin + skin), 1));
    }
    storage.blobs.push_back(std::move(copy));
    return contents;
}

auto
AnimationLibrary::add_asset_file(const std::filesystem::path& path) -> AssetContents
{
    // Read, added, remembered with its time of writing.
    const std::vector<std::byte> bytes = load_asset_file(path);
    AssetContents contents = add_asset(bytes);
    std::error_code error;
    const std::filesystem::file_time_type written = std::filesystem::last_write_time(path, error);
    m_storage->watched.push_back({.path = path, .written = error ? std::filesystem::file_time_type{} : written, .contents = contents});
    return contents;
}

auto
AnimationLibrary::poll_changes() -> std::vector<AssetReload>
{
    std::vector<AssetReload> reloads;
    if constexpr (!DEBUG_BUILD)
    {
        return reloads;
    }
    Storage& storage = *m_storage;
    for (Storage::WatchedFile& file : storage.watched)
    {
        // Only files written since they were read.
        std::error_code error;
        const std::filesystem::file_time_type written = std::filesystem::last_write_time(file.path, error);
        if (error || written == file.written)
        {
            continue;
        }
        file.written = written;
        AssetReload& reload = reloads.emplace_back(AssetReload{.path = file.path});

        // Read and validated in an aligned copy.
        std::vector<std::byte> bytes;
        try
        {
            bytes = load_asset_file(file.path);
        }
        catch (const AnimationError& failure)
        {
            reload.result = AssetReloadResult::UNREADABLE;
            reload.message = failure.what();
            log_message(LogSeverity::WARNING, "gfx::animation::ASSETS", "{} not reloaded: unreadable", file.path.string());
            continue;
        }
        AlignedBlob copy{.bytes = std::unique_ptr<std::byte, AlignedDelete>{static_cast<std::byte*>(::operator new(std::max<std::size_t>(bytes.size(), 1),
                                                                                                                  std::align_val_t{ANIMATION_ASSET_ALIGNMENT}))},
                         .size = bytes.size()};
        std::ranges::copy(bytes, copy.bytes.get());
        const std::expected<AnimationAssetView, AssetReadError> view = AnimationAssetView::parse(std::span<const std::byte>{copy.bytes.get(), copy.size});
        if (!view)
        {
            reload.result = AssetReloadResult::UNREADABLE;
            reload.message = describe_asset_error(view.error());
            log_message(LogSeverity::WARNING, "gfx::animation::ASSETS", "{} not reloaded: {}", file.path.string(), reload.message);
            continue;
        }

        // The same skeletons, or nothing is replaced.
        bool same_skeletons = view->skeleton_count() == file.contents.skeletons.size();
        for (std::uint32_t index = 0; same_skeletons && index < view->skeleton_count(); ++index)
        {
            same_skeletons = view->skeleton(index).hash() == storage.skeletons[file.contents.skeletons[index].index(handle_key())].hash();
        }
        if (!same_skeletons)
        {
            reload.result = AssetReloadResult::REFUSED;
            reload.message = "its skeletons changed: create the characters again with a library holding the new asset";
            log_message(LogSeverity::WARNING, "gfx::animation::ASSETS", "{} not reloaded: its skeletons changed", file.path.string());
            continue;
        }

        // Clips matched by name and skeleton replaced behind their handles; new ones added.
        for (std::uint32_t index = 0; index < view->clip_count(); ++index)
        {
            const ClipView clip = view->clip(index);
            const auto old = std::ranges::find_if(file.contents.clips, [&](ClipHandle handle) {
                return storage.clips[handle.index(handle_key())].name() == clip.name();
            });
            if (old != file.contents.clips.end() && storage.clips[old->index(handle_key())].skeleton_hash() == clip.skeleton_hash())
            {
                storage.clips[old->index(handle_key())] = clip;
                ++reload.clips;
            }
            else if (old == file.contents.clips.end())
            {
                file.contents.clips.push_back(ClipHandle::create(handle_key(), static_cast<std::uint32_t>(storage.clips.size()), 1));
                storage.clips.push_back(clip);
            }
        }
        if (view->skin_count() != 0 || view->mesh_count() != 0)
        {
            reload.message = "skins and meshes are not reloaded";
        }
        storage.blobs.push_back(std::move(copy));
        ++storage.generation;
        log_message(LogSeverity::INFORMATION, "gfx::animation::ASSETS", "{} reloaded: {} clips replaced", file.path.string(), reload.clips);
    }
    return reloads;
}

auto
AnimationLibrary::generation() const noexcept -> std::uint64_t
{
    return m_storage->generation;
}

auto
AnimationLibrary::watched_contents(const std::filesystem::path& path) const noexcept -> const AssetContents*
{
    const auto found = std::ranges::find(m_storage->watched, path, &Storage::WatchedFile::path);
    return found == m_storage->watched.end() ? nullptr : &found->contents;
}

auto
AnimationLibrary::add_skeleton(Skeleton skeleton) -> SkeletonHandle
{
    Storage& storage = *m_storage;
    storage.owned_skeletons.push_back(std::make_unique<Skeleton>(std::move(skeleton)));
    storage.skeletons.push_back(storage.owned_skeletons.back()->view());
    return SkeletonHandle::create(handle_key(), static_cast<std::uint32_t>(storage.skeletons.size() - 1), 1);
}

auto
AnimationLibrary::add_clip(AnimationClip clip) -> ClipHandle
{
    Storage& storage = *m_storage;
    storage.owned_clips.push_back(std::make_unique<AnimationClip>(std::move(clip)));
    storage.clips.push_back(storage.owned_clips.back()->view());
    return ClipHandle::create(handle_key(), static_cast<std::uint32_t>(storage.clips.size() - 1), 1);
}

auto
AnimationLibrary::add_skin(Skin skin) -> SkinHandle
{
    Storage& storage = *m_storage;
    storage.owned_skins.push_back(std::make_unique<Skin>(std::move(skin)));
    storage.skins.push_back(storage.owned_skins.back()->view());
    return SkinHandle::create(handle_key(), static_cast<std::uint32_t>(storage.skins.size() - 1), 1);
}

auto
AnimationLibrary::add_mesh(SkinnedMesh mesh,
                           SkinHandle skin) -> SkinnedMeshHandle
{
    Storage& storage = *m_storage;
    if (skin.is_valid())
    {
        static_cast<void>(this->skin(skin));
    }
    storage.owned_meshes.push_back(std::make_unique<SkinnedMesh>(std::move(mesh)));
    storage.meshes.push_back(storage.owned_meshes.back()->view());
    storage.mesh_skins.push_back(skin);
    return SkinnedMeshHandle::create(handle_key(), static_cast<std::uint32_t>(storage.meshes.size() - 1), 1);
}

auto
AnimationLibrary::add_graph(AnimationGraph graph) -> AnimationGraphHandle
{
    Storage& storage = *m_storage;
    storage.graphs.push_back(std::make_unique<AnimationGraph>(std::move(graph)));
    return AnimationGraphHandle::create(handle_key(), static_cast<std::uint32_t>(storage.graphs.size() - 1), 1);
}

auto
AnimationLibrary::skeleton(SkeletonHandle handle) const -> SkeletonView
{
    if (!handle.is_valid() || handle.index(handle_key()) >= m_storage->skeletons.size())
    {
        throw_bad_handle("AnimationLibrary::skeleton", "skeleton");
    }
    return m_storage->skeletons[handle.index(handle_key())];
}

auto
AnimationLibrary::clip(ClipHandle handle) const -> ClipView
{
    if (!handle.is_valid() || handle.index(handle_key()) >= m_storage->clips.size())
    {
        throw_bad_handle("AnimationLibrary::clip", "clip");
    }
    return m_storage->clips[handle.index(handle_key())];
}

auto
AnimationLibrary::skin(SkinHandle handle) const -> SkinView
{
    if (!handle.is_valid() || handle.index(handle_key()) >= m_storage->skins.size())
    {
        throw_bad_handle("AnimationLibrary::skin", "skin");
    }
    return m_storage->skins[handle.index(handle_key())];
}

auto
AnimationLibrary::mesh(SkinnedMeshHandle handle) const -> SkinnedMeshView
{
    if (!handle.is_valid() || handle.index(handle_key()) >= m_storage->meshes.size())
    {
        throw_bad_handle("AnimationLibrary::mesh", "mesh");
    }
    return m_storage->meshes[handle.index(handle_key())];
}

auto
AnimationLibrary::mesh_skin(SkinnedMeshHandle handle) const -> SkinHandle
{
    static_cast<void>(mesh(handle));
    return m_storage->mesh_skins[handle.index(handle_key())];
}

auto
AnimationLibrary::graph(AnimationGraphHandle handle) const -> const AnimationGraph&
{
    if (!handle.is_valid() || handle.index(handle_key()) >= m_storage->graphs.size())
    {
        throw_bad_handle("AnimationLibrary::graph", "graph");
    }
    return *m_storage->graphs[handle.index(handle_key())];
}

auto
AnimationLibrary::find_clip(std::string_view name) const noexcept -> std::optional<ClipHandle>
{
    for (std::size_t index = 0; index < m_storage->clips.size(); ++index)
    {
        if (m_storage->clips[index].name() == name)
        {
            return ClipHandle::create(handle_key(), static_cast<std::uint32_t>(index), 1);
        }
    }
    return std::nullopt;
}

auto
AnimationLibrary::find_skeleton(std::string_view name) const noexcept -> std::optional<SkeletonHandle>
{
    for (std::size_t index = 0; index < m_storage->skeletons.size(); ++index)
    {
        if (m_storage->skeletons[index].name() == name)
        {
            return SkeletonHandle::create(handle_key(), static_cast<std::uint32_t>(index), 1);
        }
    }
    return std::nullopt;
}

// ================================================================================================= Policy and resolver

auto
DefaultExecutionPolicy::choose_path(const CharacterView& character,
                                    const FrameContext&) const noexcept -> ExecutionChoice
{
    const SkinningPath skinning = character.has_mesh ? m_description.skinning : SkinningPath::NONE;
    // Evaluated on the GPU every frame where the bands evaluate (its CPU work is the graph's control only).
    const bool gpu = m_description.gpu_evaluation && character.gpu_evaluation && !character.needs_cpu_pose
                     && (skinning == SkinningPath::GPU_COMPUTE || skinning == SkinningPath::GPU_VERTEX);
    const auto evaluated = [&](std::uint8_t interval) -> ExecutionChoice {
        return gpu ? ExecutionChoice{.joints = JointSource::GPU_EVALUATION, .skinning = skinning, .update_interval = 1}
                   : ExecutionChoice{.joints = JointSource::CPU_EVALUATION, .skinning = skinning, .update_interval = interval};
    };
    if (character.needs_cpu_pose || character.screen_coverage >= m_description.full_rate_coverage)
    {
        return evaluated(1);
    }
    if (character.screen_coverage >= m_description.half_rate_coverage)
    {
        return evaluated(2);
    }
    if (character.screen_coverage >= m_description.quarter_rate_coverage)
    {
        return evaluated(4);
    }
    return {.joints = JointSource::SKIPPED, .skinning = SkinningPath::NONE, .update_interval = 1};
}

void
CpuAnimationResolver::resolve(std::span<const ResolveItem> items,
                              const FrameContext&) noexcept
{
    for (const ResolveItem& item : items)
    {
        local_to_model(item.skeleton, item.local_pose, item.model_pose);
        if (item.skin.size() > 0)
        {
            skinning_matrices(item.model_pose, item.skin, item.palette);
        }
        if (item.skinning == SkinningPath::CPU && item.mesh.vertex_count() > 0)
        {
            skin_vertices(item.mesh, item.palette, item.morph_weights, 0, item.vertices);
        }
    }
}

// ================================================================================================= AnimationSystem

struct AnimationSystem::CharacterState
{
    explicit CharacterState(std::uint32_t event_capacity)
        : events{event_capacity}
    {
    }

    std::uint32_t generation = 0;
    bool alive = false;
    bool ever_evaluated = false;
    std::unique_ptr<AnimationGraphInstance> instance{};
    SkeletonView skeleton{};
    SkinView skin{};
    SkinnedMeshView mesh{};
    std::vector<AffineMatrix> model{};
    std::vector<AffineMatrix> palette{};
    std::vector<SkinnedVertex> vertices{};
    std::vector<float> morph_weights{};
    SkinnedMeshHandle mesh_handle{};
    const ProceduralPosePipeline* procedural = nullptr;
    std::unique_ptr<ProceduralState> procedural_state{};
    std::vector<SoaJointTransform> adapted{};
    CharacterMotion motion{};
    ProceduralOutput procedural_output{};
    std::vector<ClipHandle> slot_clips{};
    std::vector<ClipSlotBinding> clip_bindings{}; ///< What it was created with (rebound after a hot reload).
    SkeletonHandle skeleton_handle{};
    bool gpu_registered = false;
    bool gpu_evaluable = false;                 ///< The GPU resolver can evaluate its pose.
    bool needs_cpu_pose = false;                ///< Its pose is read on the CPU: never GPU_EVALUATION.
    bool gpu_evaluated = false;                 ///< This update's pose was evaluated on the GPU.
    bool evaluation_refused = false;            ///< GPU_EVALUATION this update, evaluated on the CPU instead.
    std::unique_ptr<PoseProgram> program{};     ///< Its pose program (GPU_EVALUATION), made when registered.
    std::vector<InverseKinematicsChain> chains{}; ///< Its inverse kinematics chains.
    std::array<EffectorTarget, MAXIMUM_CHARACTER_CHAINS> ik_targets{}; ///< Their targets (model space).
    std::array<float, MAXIMUM_CHARACTER_CHAINS> ik_weights{};          ///< Their weights (0: off).
    bool cpu_chains_only = false;               ///< A chain the GPU cannot solve (a FABRIK collision check).
    bool texture_played = false;
    AnimationEventQueue events;
    Transform world{};
    float bounding_radius = 1.0F;
    std::uint32_t priority = 0;
    bool wants_events = true;
    std::optional<ExecutionChoice> override_choice{};
    ExecutionChoice choice{};
    Transform root_motion{};
    GraphUpdateResult result{};
    bool cpu_skinned = false;
    bool gpu_skinned = false;
    bool gpu_refused = false;
};

struct AnimationSystem::State
{
    const AnimationLibrary* library = nullptr;
    AnimationSystemDescription description{};
    DefaultExecutionPolicy default_policy{};
    const AnimationExecutionPolicy* policy = nullptr;
    std::optional<ExecutionChoice> global_override{};
    std::vector<std::unique_ptr<CharacterState>> slots{};
    std::vector<std::uint32_t> free_slots{};
    std::vector<std::uint32_t> releases{};
    std::vector<std::uint32_t> active{};
    std::vector<std::uint32_t> adaptive{};
    float last_delta = 1.0F / 60.0F;
    std::uint32_t probes_cast = 0;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> budget_order{};
    std::vector<std::uint32_t> cpu_work{};      ///< This update's characters worked on the scheduler.
    std::vector<std::uint32_t> gpu_work{};      ///< This update's GPU_EVALUATION characters (the calling thread).
    AnimationEventQueue events;
    AnimationFrameReport report{};
    CpuAnimationResolver resolver{};
    GpuSkinningConnection* gpu = nullptr;
    std::uint32_t alive = 0;
    std::uint64_t library_generation = 0;           ///< The library's generation the characters' clips were bound in.
    AnimationFrameProblem last_problems = AnimationFrameProblem::NONE; ///< Logged when they start.
    std::vector<ClipBinding> rebind_scratch{};

    explicit State(std::uint32_t event_capacity)
        : events{event_capacity}
    {
    }
};

AnimationSystem::AnimationSystem(const AnimationLibrary& library,
                                 AnimationSystemDescription description)
    : m_state{std::make_unique<State>(description.event_capacity)}
{
    m_state->library = &library;
    m_state->library_generation = library.generation();
    m_state->description = description;
    m_state->description.characters_per_job = std::max(1U, description.characters_per_job);
}

AnimationSystem::~AnimationSystem() = default;

auto
AnimationSystem::create_character(const CharacterDescription& description) -> Character
{
    // What it plays, checked: the library's handles, a clip for every slot, a skin of its skeleton.
    State& state = *m_state;
    const AnimationLibrary& library = *state.library;
    const AnimationGraph& graph = library.graph(description.graph);
    const SkeletonView skeleton = library.skeleton(description.skeleton);
    std::vector<ClipBinding> bindings;
    for (const ClipSlotBinding& binding : description.clips)
    {
        bindings.push_back({.slot = binding.slot, .clip = library.clip(binding.clip)});
    }
    auto character = std::make_unique<CharacterState>(state.description.events_per_character);
    character->instance = std::make_unique<AnimationGraphInstance>(graph, skeleton, bindings);
    character->clip_bindings.assign(description.clips.begin(), description.clips.end());
    // The clip of each of the graph's slots (texture playback names the heaviest one).
    for (const ClipSlotName& slot_name : graph.clip_slots())
    {
        const auto bound = std::ranges::find(description.clips, slot_name, &ClipSlotBinding::slot);
        character->slot_clips.push_back(bound == description.clips.end() ? ClipHandle{} : bound->clip);
    }
    character->skeleton = skeleton;
    character->skeleton_handle = description.skeleton;
    character->needs_cpu_pose = description.needs_cpu_pose;
    character->model.assign(skeleton.joint_count(), AffineMatrix{});
    if (description.mesh.is_valid())
    {
        const SkinHandle skin = library.mesh_skin(description.mesh);
        if (!skin.is_valid() || library.skin(skin).parts().skeleton_hash != skeleton.hash())
        {
            throw AnimationError({.subsystem = AnimationSubsystem::CPU_RESOLVER,
                                  .operation = "AnimationSystem::create_character",
                                  .problems = {std::format("the mesh is {} skeleton '{}'", skin.is_valid() ? "skinned to another skeleton than" : "static, not skinned to",
                                                           skeleton.name())},
                                  .suggestion = "give characters meshes bound with a skin of their skeleton"});
        }
        character->skin = library.skin(skin);
        character->mesh = library.mesh(description.mesh);
        character->palette.assign(character->skin.size(), AffineMatrix{});
        character->vertices.assign(character->mesh.vertex_count(), SkinnedVertex{});
        character->morph_weights.assign(character->mesh.parts().morph_target_count, 0.0F);
        character->mesh_handle = description.mesh;
    }
    if (!description.inverse_kinematics.empty())
    {
        // The chains' joints must be the skeleton's; the adapted pose (where they are solved) allocated now.
        std::vector<std::string> problems;
        if (description.inverse_kinematics.size() > MAXIMUM_CHARACTER_CHAINS)
        {
            problems.push_back(std::format("{} inverse kinematics chains: at most {}", description.inverse_kinematics.size(), MAXIMUM_CHARACTER_CHAINS));
        }
        const auto check = [&](JointIndex joint, std::size_t chain) {
            if (joint >= skeleton.joint_count())
            {
                problems.push_back(std::format("inverse kinematics chain {} names joint {}; '{}' has {}", chain, joint, skeleton.name(), skeleton.joint_count()));
            }
        };
        for (std::size_t chain = 0; chain < description.inverse_kinematics.size(); ++chain)
        {
            std::visit(
                [&](const auto& value) {
                    using Chain = std::remove_cvref_t<decltype(value)>;
                    if constexpr (std::is_same_v<Chain, TwoBoneDescription>)
                    {
                        check(value.root, chain);
                        check(value.middle, chain);
                        check(value.end, chain);
                    }
                    else
                    {
                        const std::uint32_t limit = std::is_same_v<Chain, FabrikDescription> ? MAXIMUM_FABRIK_JOINTS : MAXIMUM_LOOK_AT_JOINTS;
                        if (value.joint_count == 0 || value.joint_count > limit)
                        {
                            problems.push_back(std::format("inverse kinematics chain {} has {} joints: 1 to {}", chain, value.joint_count, limit));
                        }
                        for (std::uint32_t joint = 0; joint < std::min(value.joint_count, limit); ++joint)
                        {
                            check(value.joints[joint], chain);
                        }
                        if constexpr (std::is_same_v<Chain, FabrikDescription>)
                        {
                            character->cpu_chains_only = character->cpu_chains_only || value.collision != nullptr;
                        }
                    }
                },
                description.inverse_kinematics[chain]);
        }
        if (!problems.empty())
        {
            throw AnimationError({.subsystem = AnimationSubsystem::INVERSE_KINEMATICS,
                                  .operation = "AnimationSystem::create_character",
                                  .problems = std::move(problems),
                                  .suggestion = "make the chains from this skeleton's joints"});
        }
        character->chains.assign(description.inverse_kinematics.begin(), description.inverse_kinematics.end());
        character->adapted.assign(skeleton.rest_pose().begin(), skeleton.rest_pose().end());
    }
    if (description.procedural != nullptr)
    {
        // The rig's joints must be the skeleton's; its state and the adapted pose allocated now.
        const ProceduralRig& rig = description.procedural->rig();
        std::vector<std::string> problems;
        const auto check = [&](JointIndex joint, std::string_view what) {
            if (joint >= skeleton.joint_count())
            {
                problems.push_back(std::format("the procedural rig's {} is joint {}; '{}' has {}", what, joint, skeleton.name(), skeleton.joint_count()));
            }
        };
        check(rig.pelvis, "pelvis");
        if (rig.lean != NO_PARENT_JOINT)
        {
            check(rig.lean, "lean joint");
        }
        if (rig.foot_count == 0 || rig.foot_count > MAXIMUM_FEET)
        {
            problems.push_back(std::format("the procedural rig has {} feet: 1 to {}", rig.foot_count, MAXIMUM_FEET));
        }
        for (std::uint32_t foot = 0; foot < std::min(rig.foot_count, MAXIMUM_FEET); ++foot)
        {
            check(rig.feet[foot].thigh, "thigh");
            check(rig.feet[foot].calf, "calf");
            check(rig.feet[foot].foot, "foot");
        }
        if (!problems.empty())
        {
            throw AnimationError({.subsystem = AnimationSubsystem::ADAPTIVE_MOVEMENT,
                                  .operation = "AnimationSystem::create_character",
                                  .problems = std::move(problems),
                                  .suggestion = "make the ProceduralRig from this skeleton's joints"});
        }
        character->procedural = description.procedural;
        character->procedural_state = std::make_unique<ProceduralState>();
        character->adapted.assign(skeleton.rest_pose().begin(), skeleton.rest_pose().end());
    }
    character->world = description.world;
    character->bounding_radius = description.bounding_radius;
    character->priority = description.priority;
    character->wants_events = description.wants_events;
    character->alive = true;

    // A slot, reused or new; the per-update lists reserved for every slot.
    std::uint32_t slot = 0;
    if (!state.free_slots.empty())
    {
        slot = state.free_slots.back();
        state.free_slots.pop_back();
        character->generation = state.slots[slot]->generation % 255U + 1U;
        state.slots[slot] = std::move(character);
    }
    else
    {
        slot = static_cast<std::uint32_t>(state.slots.size());
        character->generation = 1;
        state.slots.push_back(std::move(character));
    }
    state.releases.reserve(state.slots.size());
    state.free_slots.reserve(state.slots.size());
    state.active.reserve(state.slots.size());
    state.adaptive.reserve(state.slots.size());
    state.budget_order.reserve(state.slots.size());
    state.cpu_work.reserve(state.slots.size());
    state.gpu_work.reserve(state.slots.size());
    ++state.alive;
    const CharacterHandle handle = CharacterHandle::create(handle_key(), slot, state.slots[slot]->generation);
    if (state.gpu != nullptr && state.slots[slot]->mesh_handle.is_valid())
    {
        register_with_gpu(*state.gpu, handle, *state.slots[slot]);
    }
    return Character{*this, handle};
}

void
AnimationSystem::solve_chains(CharacterState& character) noexcept
{
    // Each chain with a weight, in order, by its CPU solver.
    for (std::size_t chain = 0; chain < character.chains.size(); ++chain)
    {
        const float weight = character.ik_weights[chain];
        if (weight <= 0.0F)
        {
            continue;
        }
        const std::span<const EffectorTarget> targets{&character.ik_targets[chain], 1};
        std::visit(
            [&](const auto& description) {
                using Chain = std::remove_cvref_t<decltype(description)>;
                if constexpr (std::is_same_v<Chain, TwoBoneDescription>)
                {
                    static_cast<void>(TwoBoneSolver{description}.solve(character.skeleton, character.adapted, targets, weight));
                }
                else if constexpr (std::is_same_v<Chain, FabrikDescription>)
                {
                    static_cast<void>(FabrikSolver{description}.solve(character.skeleton, character.adapted, targets, weight));
                }
                else
                {
                    static_cast<void>(LookAtSolver{description}.solve(character.skeleton, character.adapted, targets, weight));
                }
            },
            character.chains[chain]);
    }
}

auto
AnimationSystem::append_chains(PoseProgram& program,
                               const CharacterState& character) noexcept -> bool
{
    // Each chain with a weight as a command whose operands (its description and target) are weights of the program.
    for (std::size_t chain = 0; chain < character.chains.size(); ++chain)
    {
        const float weight = character.ik_weights[chain];
        if (weight <= 0.0F)
        {
            continue;
        }
        const EffectorTarget& target = character.ik_targets[chain];
        std::array<float, 14 + 8 * MAXIMUM_FABRIK_JOINTS> operands{};
        std::size_t count = 0;
        const auto push = [&](std::initializer_list<float> values) {
            for (const float value : values)
            {
                operands[count++] = value;
            }
        };
        const bool has_orientation = target.orientation.has_value() && target.orientation_weight > 0.0F;
        const Quaternion orientation = target.orientation.value_or(Quaternion{});
        PoseCommandKind kind = PoseCommandKind::TWO_BONE;
        std::visit(
            [&](const auto& description) {
                using Chain = std::remove_cvref_t<decltype(description)>;
                if constexpr (std::is_same_v<Chain, TwoBoneDescription>)
                {
                    kind = PoseCommandKind::TWO_BONE;
                    const Vector3 pole = description.pole.value_or(Vector3{});
                    push({static_cast<float>(description.root), static_cast<float>(description.middle), static_cast<float>(description.end),
                          description.pole ? 1.0F : 0.0F, pole.x, pole.y, pole.z, description.minimum_bend, description.maximum_bend, description.softness,
                          target.position.x, target.position.y, target.position.z, target.position_weight, has_orientation ? 1.0F : 0.0F, orientation.x,
                          orientation.y, orientation.z, orientation.w, target.orientation_weight, weight});
                }
                else if constexpr (std::is_same_v<Chain, FabrikDescription>)
                {
                    kind = PoseCommandKind::FABRIK;
                    push({static_cast<float>(description.joint_count), static_cast<float>(description.iterations), description.tolerance, target.position.x,
                          target.position.y, target.position.z, target.position_weight, has_orientation ? 1.0F : 0.0F, orientation.x, orientation.y,
                          orientation.z, orientation.w, target.orientation_weight, weight});
                    for (std::uint32_t joint = 0; joint < description.joint_count; ++joint)
                    {
                        const JointLimit& limit = description.limits[joint];
                        push({static_cast<float>(description.joints[joint]), static_cast<float>(std::to_underlying(limit.kind)), limit.axis.x, limit.axis.y,
                              limit.axis.z, limit.minimum, limit.maximum, limit.swing});
                    }
                }
                else
                {
                    kind = PoseCommandKind::LOOK_AT;
                    push({static_cast<float>(description.joint_count), description.maximum_angle, description.forward.x, description.forward.y,
                          description.forward.z, target.position.x, target.position.y, target.position.z, target.position_weight, weight});
                    for (std::uint32_t joint = 0; joint < description.joint_count; ++joint)
                    {
                        push({static_cast<float>(description.joints[joint]), description.weights[joint]});
                    }
                }
            },
            character.chains[chain]);
        if (program.weight_count + count > MAXIMUM_POSE_WEIGHTS || program.command_count >= MAXIMUM_POSE_COMMANDS)
        {
            return false;
        }
        const auto first = static_cast<std::uint16_t>(program.weight_count);
        for (std::size_t index = 0; index < count; ++index)
        {
            program.weights[program.weight_count] = operands[index];
            program.blend_registers[program.weight_count] = 0;
            ++program.weight_count;
        }
        program.commands[program.command_count++] = {.kind = kind, .operand = first};
    }
    return true;
}

auto
AnimationSystem::append_adaptive(PoseProgram& program,
                                 const CharacterState& character,
                                 float seconds) noexcept -> bool
{
    // The rig, the settings, the world transform, the motion and the seconds as weights (pose_evaluation.comp's ADAPT
    // operands), then 8 the resolver fills (its probe slots, filter, state slot, whether results exist).
    if (character.procedural == nullptr)
    {
        return true;
    }
    constexpr std::size_t OPERANDS = 3 + 6 * MAXIMUM_FEET + 20 + 11 + 8;
    if (program.weight_count + OPERANDS > MAXIMUM_POSE_WEIGHTS || program.command_count >= MAXIMUM_POSE_COMMANDS)
    {
        return false;
    }
    const ProceduralRig& rig = character.procedural->rig();
    const AdaptiveSettings& settings = character.procedural->settings();
    const auto first = static_cast<std::uint16_t>(program.weight_count);
    const auto push = [&](float value) {
        program.weights[program.weight_count] = value;
        program.blend_registers[program.weight_count] = 0;
        ++program.weight_count;
    };
    push(static_cast<float>(rig.pelvis));
    push(static_cast<float>(rig.lean));
    push(static_cast<float>(std::min(rig.foot_count, MAXIMUM_FEET)));
    for (const FootDescription& foot : rig.feet)
    {
        for (const float value : {static_cast<float>(foot.thigh), static_cast<float>(foot.calf), static_cast<float>(foot.foot), foot.ankle_height, foot.sole_length,
                                  foot.sole_width})
        {
            push(value);
        }
    }
    for (const float value : {settings.place_feet ? 1.0F : 0.0F, settings.align_to_slopes ? 1.0F : 0.0F, settings.adapt_to_stairs ? 1.0F : 0.0F,
                              settings.keep_balance ? 1.0F : 0.0F, settings.probe_height, settings.maximum_step_down, settings.maximum_step_up,
                              settings.maximum_pelvis_drop, settings.pelvis_half_life, settings.planted_speed, settings.release_distance,
                              settings.maximum_foot_tilt, settings.slope_lean, settings.maximum_lean, settings.minimum_step_height, settings.maximum_step_height,
                              settings.stair_probe_distance, settings.balance_margin, settings.maximum_balance_shift, settings.gravity})
    {
        push(value);
    }
    const Transform& world = character.world;
    for (const float value : {world.position.x, world.position.y, world.position.z, world.orientation.x, world.orientation.y, world.orientation.z,
                              world.orientation.w, character.motion.velocity.x, character.motion.velocity.y, character.motion.velocity.z, seconds})
    {
        push(value);
    }
    for (int filled = 0; filled < 8; ++filled)
    {
        push(0.0F);
    }
    program.commands[program.command_count++] = {.kind = PoseCommandKind::ADAPT, .operand = first};
    return true;
}

void
AnimationSystem::register_with_gpu(GpuSkinningConnection& connection,
                                   CharacterHandle handle,
                                   CharacterState& character)
{
    // Skinned there, then (when it can) evaluated there: its program's storage made now (updates allocate nothing).
    character.gpu_registered = connection.register_character(handle, character.mesh_handle);
    character.gpu_evaluable = character.gpu_registered
                              && connection.register_evaluation(handle, character.skeleton_handle, character.slot_clips, character.instance->state_machine_count());
    if (character.gpu_evaluable && character.program == nullptr)
    {
        character.program = std::make_unique<PoseProgram>();
    }
}

void
AnimationSystem::set_policy(const AnimationExecutionPolicy* policy) noexcept
{
    m_state->policy = policy;
}

void
AnimationSystem::set_global_override(std::optional<ExecutionChoice> choice) noexcept
{
    m_state->global_override = choice;
}

void
AnimationSystem::attach_gpu_resolver(GpuSkinningConnection* connection)
{
    // Characters released from the previous connection, registered with the new one.
    State& state = *m_state;
    for (std::uint32_t slot = 0; slot < state.slots.size(); ++slot)
    {
        CharacterState& character = *state.slots[slot];
        if (!character.alive || !character.mesh_handle.is_valid())
        {
            continue;
        }
        const CharacterHandle handle = CharacterHandle::create(handle_key(), slot, character.generation);
        if (state.gpu != nullptr && character.gpu_registered)
        {
            state.gpu->release_character(handle);
        }
        character.gpu_registered = false;
        character.gpu_evaluable = false;
        if (connection != nullptr)
        {
            register_with_gpu(*connection, handle, character);
        }
    }
    state.gpu = connection;
}

auto
AnimationSystem::events() const noexcept -> const AnimationEventQueue&
{
    return m_state->events;
}

auto
AnimationSystem::character_count() const noexcept -> std::uint32_t
{
    return m_state->alive;
}

auto
AnimationSystem::update(const FrameContext& frame) noexcept -> const AnimationFrameReport&
{
    PROFILE_SCOPE("Animation: update");
    const auto start = std::chrono::steady_clock::now();
    State& state = *m_state;
    AnimationFrameReport& report = state.report;
    report = {.frame = frame.frame};

    // Characters destroyed since the last update are released; the others listed in slot order.
    for (const std::uint32_t slot : state.releases)
    {
        CharacterState& character = *state.slots[slot];
        if (state.gpu != nullptr && character.gpu_registered)
        {
            state.gpu->release_character(CharacterHandle::create(handle_key(), slot, character.generation));
            character.gpu_registered = false;
        }
        character.alive = false;
        character.instance.reset();
        state.free_slots.push_back(slot);
        --state.alive;
    }
    state.releases.clear();
    state.active.clear();
    for (std::uint32_t slot = 0; slot < state.slots.size(); ++slot)
    {
        if (state.slots[slot]->alive)
        {
            state.active.push_back(slot);
        }
    }
    report.characters = static_cast<std::uint32_t>(state.active.size());

    // After a hot reload the characters play the library's new clips (reload frames only: this allocates).
    if (state.library->generation() != state.library_generation)
    {
        state.library_generation = state.library->generation();
        for (const std::uint32_t slot : state.active)
        {
            CharacterState& character = *state.slots[slot];
            state.rebind_scratch.clear();
            try
            {
                for (const ClipSlotBinding& binding : character.clip_bindings)
                {
                    state.rebind_scratch.push_back({.slot = binding.slot, .clip = state.library->clip(binding.clip)});
                }
                report.rebound += character.instance->rebind_clips(state.rebind_scratch) ? 1U : 0U;
            }
            catch (...)
            {
                // A handle the library no longer knows or no memory: the character keeps its clips.
            }
        }
        log_message(LogSeverity::INFORMATION, "gfx::animation::CPU_RESOLVER", "{} characters rebound their clips after a reload", report.rebound);
    }

    // Choices: the character's override, the global one, else the policy; what cannot be honored falls back; intervals; the
    // budget demotes the lowest priorities (the highest slots first among equals).
    {
        PROFILE_SCOPE("Animation: choose paths");
        const AnimationExecutionPolicy& policy = state.policy != nullptr ? *state.policy : state.default_policy;
        std::uint32_t evaluating = 0;
        for (const std::uint32_t slot : state.active)
        {
            CharacterState& character = *state.slots[slot];
            const float distance = length(character.world.position - frame.camera_position);
            const CharacterView view{.character = CharacterHandle::create(handle_key(), slot, character.generation),
                                     .screen_coverage = distance > 1.0e-4F ? character.bounding_radius * frame.projection_scale / distance
                                                                           : std::numeric_limits<float>::max(),
                                     .distance = distance,
                                     .needs_cpu_pose = (character.procedural != nullptr && (state.gpu == nullptr || !state.gpu->adapts_on_gpu()))
                                                       || character.needs_cpu_pose || character.cpu_chains_only,
                                     .has_mesh = character.mesh.vertex_count() > 0,
                                     .gpu_evaluation = state.gpu != nullptr && character.gpu_evaluable,
                                     .joint_count = character.skeleton.joint_count(),
                                     .vertex_count = character.mesh.vertex_count(),
                                     .priority = character.priority};
            ExecutionChoice choice = character.override_choice ? *character.override_choice
                                     : state.global_override ? *state.global_override
                                                             : policy.choose_path(view, frame);
            if (choice.joints == JointSource::TEXTURE_PLAYBACK
                && (state.gpu == nullptr || !character.gpu_registered || (choice.skinning != SkinningPath::GPU_COMPUTE && choice.skinning != SkinningPath::GPU_VERTEX)
                    || !state.gpu->can_play(CharacterHandle::create(handle_key(), slot, character.generation), character.slot_clips)))
            {
                // Played from textures only by a GPU resolver holding every clip of the character, skinned on the GPU.
                choice.joints = JointSource::CPU_EVALUATION;
                ++report.fallbacks;
            }
            if ((choice.skinning == SkinningPath::GPU_COMPUTE || choice.skinning == SkinningPath::GPU_VERTEX) && (state.gpu == nullptr || !character.gpu_registered))
            {
                // No GPU resolver for this character: palettes are made; vertices are skinned on the CPU.
                choice.skinning = view.has_mesh ? SkinningPath::CPU : SkinningPath::NONE;
                report.fallbacks += view.has_mesh ? 1U : 0U;
            }
            if (!view.has_mesh)
            {
                choice.skinning = SkinningPath::NONE;
            }
            if (choice.joints == JointSource::GPU_EVALUATION
                && (!view.gpu_evaluation || view.needs_cpu_pose || (choice.skinning != SkinningPath::GPU_COMPUTE && choice.skinning != SkinningPath::GPU_VERTEX)))
            {
                // Evaluated on the GPU only by a resolver holding its skeleton and clips, skinned there, its pose not read here.
                choice.joints = JointSource::CPU_EVALUATION;
                ++report.fallbacks;
            }
            const std::uint32_t interval = std::max<std::uint32_t>(1, choice.update_interval);
            if ((choice.joints == JointSource::CPU_EVALUATION || choice.joints == JointSource::GPU_EVALUATION) && character.ever_evaluated
                && (frame.frame + slot) % interval != 0)
            {
                choice.joints = JointSource::PREVIOUS_POSE;
            }
            if (choice.joints == JointSource::CPU_EVALUATION)
            {
                ++evaluating;
            }
            character.choice = choice;
        }
        const std::uint32_t budget = state.description.cpu_evaluation_budget;
        if (budget > 0 && evaluating > budget)
        {
            state.budget_order.clear();
            for (const std::uint32_t slot : state.active)
            {
                const CharacterState& character = *state.slots[slot];
                if (character.choice.joints == JointSource::CPU_EVALUATION && character.ever_evaluated)
                {
                    state.budget_order.emplace_back(character.priority, slot);
                }
            }
            std::ranges::sort(state.budget_order, [](const auto& first, const auto& second) {
                return first.first != second.first ? first.first < second.first : first.second > second.second;
            });
            const std::size_t demote = std::min<std::size_t>(evaluating - budget, state.budget_order.size());
            for (std::size_t index = 0; index < demote; ++index)
            {
                state.slots[state.budget_order[index].second]->choice.joints = JointSource::PREVIOUS_POSE;
            }
            report.demoted = static_cast<std::uint32_t>(demote);
        }
    }

    // The characters' work, in ranges on the scheduler: each touches its own state only (the GPU resolver takes palettes from
    // any thread).
    if (state.gpu != nullptr)
    {
        state.gpu->begin_update(frame);
    }
    {
        PROFILE_SCOPE("Animation: characters");
        const auto work_on = [&](std::uint32_t slot) {
            {
                CharacterState& character = *state.slots[slot];
                character.events.clear();
                character.cpu_skinned = false;
                character.gpu_skinned = false;
                character.gpu_refused = false;
                character.texture_played = false;
                character.gpu_evaluated = false;
                character.evaluation_refused = false;
                AnimationEventQueue* events = character.wants_events ? &character.events : nullptr;
                const bool gpu_evaluation = character.choice.joints == JointSource::GPU_EVALUATION;
                const bool evaluate = character.choice.joints == JointSource::CPU_EVALUATION;
                character.result = gpu_evaluation ? character.instance->update_for_program(frame.delta_seconds, events, slot)
                                                  : character.instance->update(frame.delta_seconds, events, slot, evaluate);
                character.root_motion = character.result.root_motion;
                if (gpu_evaluation)
                {
                    // The graph's evaluation as a program for the GPU resolver: no pose here.
                    character.program->world = character.world;
                    character.gpu_evaluated =
                        character.instance->emit_program(*character.program) && append_adaptive(*character.program, character, frame.delta_seconds)
                        && append_chains(*character.program, character)
                        && state.gpu->submit_program(CharacterHandle::create(handle_key(), slot, character.generation), character.choice.skinning,
                                                     *character.program, character.morph_weights);
                    if (character.gpu_evaluated)
                    {
                        character.instance->program_accepted(*character.program);
                        character.ever_evaluated = true;
                        character.gpu_skinned = true;
                        return;
                    }
                    // Not this time (a program past its limits, a full frame, clips being made again): evaluated on the CPU.
                    character.evaluation_refused = true;
                    character.result.clips_sampled += character.instance->evaluate_pose();
                }
                if (character.choice.joints == JointSource::TEXTURE_PLAYBACK)
                {
                    // The graph's heaviest clip, its time and rate to the GPU resolver: no joint work here.
                    const AnimationGraphDefinition& definition = character.instance->graph().definition();
                    GraphIndex heaviest = NO_GRAPH_NODE;
                    float weight = 0.0F;
                    for (std::uint32_t node = 0; node < definition.node_count; ++node)
                    {
                        const auto clip_node = static_cast<GraphIndex>(node);
                        if (definition.nodes[node].kind == GraphNodeKind::CLIP && character.instance->node_weight(clip_node) > weight)
                        {
                            weight = character.instance->node_weight(clip_node);
                            heaviest = clip_node;
                        }
                    }
                    character.texture_played =
                        heaviest != NO_GRAPH_NODE
                        && state.gpu->submit_playback(CharacterHandle::create(handle_key(), slot, character.generation), character.choice.skinning,
                                                      character.slot_clips[character.instance->graph().slot_of(heaviest)], character.instance->clip_time(heaviest),
                                                      definition.nodes[heaviest].speed, character.morph_weights);
                    character.gpu_refused = !character.texture_played;
                    character.gpu_skinned = character.texture_played;
                    return;
                }
                if (!evaluate && !gpu_evaluation)
                {
                    return;
                }
                character.ever_evaluated = true;
                std::span<const SoaJointTransform> local = character.instance->pose();
                if (character.procedural != nullptr)
                {
                    // The adaptive layers on a copy of the graph's pose (the graph keeps its own for transitions).
                    std::ranges::copy(local, character.adapted.begin());
                    character.procedural_output = character.procedural->apply(*character.procedural_state, character.skeleton, character.adapted, character.world,
                                                                              character.motion, frame.delta_seconds);
                    local = character.adapted;
                }
                if (!character.chains.empty())
                {
                    // The chains on the adapted pose (a copy of the graph's when no adaptive layer made one).
                    if (character.procedural == nullptr)
                    {
                        std::ranges::copy(local, character.adapted.begin());
                    }
                    solve_chains(character);
                    local = character.adapted;
                }
                // Palettes on the CPU; vertices on the GPU when the resolver takes the palette, else on the CPU.
                const bool gpu_path = character.choice.skinning == SkinningPath::GPU_COMPUTE || character.choice.skinning == SkinningPath::GPU_VERTEX;
                ResolveItem item{.skeleton = character.skeleton,
                                 .local_pose = local,
                                 .model_pose = character.model,
                                 .skin = character.skin,
                                 .palette = character.palette,
                                 .mesh = character.mesh,
                                 .morph_weights = character.morph_weights,
                                 .vertices = character.vertices,
                                 .skinning = gpu_path ? SkinningPath::NONE : character.choice.skinning};
                state.resolver.resolve(std::span{&item, 1}, frame);
                if (gpu_path)
                {
                    character.gpu_skinned = state.gpu->submit(CharacterHandle::create(handle_key(), slot, character.generation), character.choice.skinning,
                                                              character.palette, character.morph_weights);
                    if (!character.gpu_skinned)
                    {
                        character.gpu_refused = true;
                        item.skinning = SkinningPath::CPU;
                        skin_vertices(character.mesh, character.palette, character.morph_weights, 0, character.vertices);
                    }
                }
                character.cpu_skinned = item.skinning == SkinningPath::CPU || character.gpu_refused;
            }
        };
        // GPU_EVALUATION characters on the calling thread (their control only: no worker threads), the others in ranges.
        state.cpu_work.clear();
        state.gpu_work.clear();
        for (const std::uint32_t slot : state.active)
        {
            (state.slots[slot]->choice.joints == JointSource::GPU_EVALUATION ? state.gpu_work : state.cpu_work).push_back(slot);
        }
        {
            PROFILE_SCOPE("Animation: GPU-evaluated characters");
            for (const std::uint32_t slot : state.gpu_work)
            {
                work_on(slot);
            }
        }
        const auto work = [&](std::uint32_t begin, std::uint32_t end) {
            for (std::uint32_t index = begin; index < end; ++index)
            {
                work_on(state.cpu_work[index]);
            }
        };
        if (!state.cpu_work.empty())
        {
            for_each_range(state.description.scheduler, state.cpu_work.size(), state.description.characters_per_job, work);
        }
    }
    if (state.gpu != nullptr)
    {
        state.gpu->end_update();
    }

    // Events in slot order; counts.
    {
        PROFILE_SCOPE("Animation: events");
        state.events.clear();
        for (const std::uint32_t slot : state.active)
        {
            CharacterState& character = *state.slots[slot];
            for (const FiredEvent& event : character.events.events())
            {
                state.events.push(event);
            }
            report.events_dropped += character.events.dropped();
            report.transitions += character.result.transitions_started;
            report.clips_sampled += character.result.clips_sampled;
            switch (character.choice.joints)
            {
                case JointSource::CPU_EVALUATION: ++report.evaluated; break;
                case JointSource::PREVIOUS_POSE: ++report.previous_pose; break;
                case JointSource::SKIPPED: ++report.skipped; break;
                case JointSource::TEXTURE_PLAYBACK: report.texture_played += character.texture_played ? 1U : 0U; break;
                case JointSource::GPU_EVALUATION:
                    report.gpu_evaluated += character.gpu_evaluated ? 1U : 0U;
                    report.evaluated += character.evaluation_refused ? 1U : 0U;
                    report.fallbacks += character.evaluation_refused ? 1U : 0U;
                    break;
            }
            report.cpu_skinned += character.cpu_skinned ? 1U : 0U;
            report.gpu_skinned += character.gpu_skinned ? 1U : 0U;
            report.fallbacks += character.gpu_refused ? 1U : 0U;
        }
        report.events = static_cast<std::uint32_t>(state.events.events().size());
        report.events_dropped += state.events.dropped();
    }
    for (const std::uint32_t slot : state.active)
    {
        const CharacterState& adapted = *state.slots[slot];
        report.adapted += adapted.procedural != nullptr
                                  && (adapted.choice.joints == JointSource::CPU_EVALUATION || (adapted.choice.joints == JointSource::GPU_EVALUATION && adapted.gpu_evaluated))
                              ? 1U
                              : 0U;
    }
    report.probes_cast = state.probes_cast;
    state.last_delta = frame.delta_seconds > 0.0F ? frame.delta_seconds : state.last_delta;

    // What went wrong, logged when it starts (not every frame it lasts).
    report.problems = (report.events_dropped > 0 ? AnimationFrameProblem::EVENTS_DROPPED : AnimationFrameProblem::NONE)
                      | (report.demoted > 0 ? AnimationFrameProblem::BUDGET_DEMOTIONS : AnimationFrameProblem::NONE)
                      | (report.fallbacks > 0 ? AnimationFrameProblem::FALLBACKS : AnimationFrameProblem::NONE)
                      | (report.rebound > 0 ? AnimationFrameProblem::CLIPS_REBOUND : AnimationFrameProblem::NONE);
    const AnimationFrameProblem started = report.problems & ~state.last_problems;
    state.last_problems = report.problems;
    if ((started & AnimationFrameProblem::EVENTS_DROPPED) != AnimationFrameProblem::NONE)
    {
        log_message(LogSeverity::WARNING, "gfx::animation::CPU_RESOLVER", "{} events dropped: a queue is full (raise events_per_character or event_capacity)",
                    report.events_dropped);
    }
    if ((started & AnimationFrameProblem::BUDGET_DEMOTIONS) != AnimationFrameProblem::NONE)
    {
        log_message(LogSeverity::INFORMATION, "gfx::animation::CPU_RESOLVER", "the CPU budget kept {} characters at their previous pose", report.demoted);
    }
    if ((started & AnimationFrameProblem::FALLBACKS) != AnimationFrameProblem::NONE)
    {
        log_message(LogSeverity::WARNING, "gfx::animation::CPU_RESOLVER",
                    "{} characters' choices could not be honored (no GPU resolver able to, or refused): they are evaluated and skinned on the CPU",
                    report.fallbacks);
    }
    report.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    PROFILE_COUNTER("Animation: characters evaluated", report.evaluated);
    return report;
}

// ================================================================================================= Character

namespace
{

/// The state of @p handle's slot in @p state's slots.
template<class State>
auto
slot_of(State& state,
        std::uint32_t index) -> decltype(*state.slots[index])
{
    return *state.slots[index];
}

} // namespace

Character::Character(Character&& other) noexcept
    : m_system{std::exchange(other.m_system, nullptr)}
    , m_handle{std::exchange(other.m_handle, CharacterHandle{})}
{
}

auto
Character::operator=(Character&& other) noexcept -> Character&
{
    if (this != &other)
    {
        Character released{std::move(*this)};
        m_system = std::exchange(other.m_system, nullptr);
        m_handle = std::exchange(other.m_handle, CharacterHandle{});
    }
    return *this;
}

Character::~Character()
{
    if (m_system != nullptr)
    {
        m_system->m_state->releases.push_back(m_handle.index(AnimationSystem::handle_key()));
    }
}

auto
Character::find_parameter(ParameterName name) const noexcept -> std::optional<GraphIndex>
{
    return graph_instance().graph().find_parameter(name);
}

void
Character::set_parameter(GraphIndex parameter,
                         float value) noexcept
{
    slot_of(*m_system->m_state, m_handle.index(AnimationSystem::handle_key())).instance->set_parameter(parameter, value);
}

void
Character::set_parameter(ParameterName name,
                         float value)
{
    slot_of(*m_system->m_state, m_handle.index(AnimationSystem::handle_key())).instance->set_parameter(name, value);
}

void
Character::fire(ParameterName name)
{
    slot_of(*m_system->m_state, m_handle.index(AnimationSystem::handle_key())).instance->fire(name);
}

void
Character::set_world_transform(const Transform& world) noexcept
{
    slot_of(*m_system->m_state, m_handle.index(AnimationSystem::handle_key())).world = world;
}

auto
Character::world_transform() const noexcept -> Transform
{
    return slot_of(*m_system->m_state, m_handle.index(AnimationSystem::handle_key())).world;
}

void
Character::set_override(std::optional<ExecutionChoice> choice) noexcept
{
    slot_of(*m_system->m_state, m_handle.index(AnimationSystem::handle_key())).override_choice = choice;
}

void
AnimationSystem::run_probes(const GroundProbe* probe) noexcept
{
    // The adaptive characters' probes from their last poses (the rest pose before their first), cast per character on the
    // scheduler: each touches its own state.
    PROFILE_SCOPE("Animation: probes");
    State& state = *m_state;
    state.adaptive.clear();
    for (std::uint32_t slot = 0; slot < state.slots.size(); ++slot)
    {
        const CharacterState& character = *state.slots[slot];
        const bool on_gpu = character.choice.joints == JointSource::GPU_EVALUATION && state.gpu != nullptr && state.gpu->adapts_on_gpu();
        if (character.alive && character.procedural != nullptr && !on_gpu)
        {
            state.adaptive.push_back(slot);
        }
    }
    std::atomic<std::uint32_t> cast{0};
    const auto work = [&](std::uint32_t begin, std::uint32_t end) {
        for (std::uint32_t index = begin; index < end; ++index)
        {
            CharacterState& character = *state.slots[state.adaptive[index]];
            character.procedural->gather_probes(*character.procedural_state, character.skeleton, character.adapted, character.world, character.motion,
                                                state.last_delta);
            ProceduralPosePipeline::cast_probes(*character.procedural_state, probe);
            cast.fetch_add(character.procedural_state->probes_cast, std::memory_order_relaxed);
        }
    };
    for_each_range(state.description.scheduler, state.adaptive.size(), state.description.characters_per_job, work);
    state.probes_cast = cast.load(std::memory_order_relaxed);
}

void
Character::set_ik_target(std::uint32_t chain,
                         const EffectorTarget& target,
                         float weight) noexcept
{
    AnimationSystem::CharacterState& character = slot_of(*m_system->m_state, m_handle.index(AnimationSystem::handle_key()));
    if (chain < character.chains.size())
    {
        character.ik_targets[chain] = target;
        character.ik_weights[chain] = weight;
    }
}

void
Character::set_needs_cpu_pose(bool needed) noexcept
{
    slot_of(*m_system->m_state, m_handle.index(AnimationSystem::handle_key())).needs_cpu_pose = needed;
}

void
Character::set_motion(const CharacterMotion& motion) noexcept
{
    slot_of(*m_system->m_state, m_handle.index(AnimationSystem::handle_key())).motion = motion;
}

auto
Character::procedural_output() const noexcept -> ProceduralOutput
{
    const AnimationSystem::State& state = *m_system->m_state;
    const AnimationSystem::CharacterState& character = slot_of(state, m_handle.index(AnimationSystem::handle_key()));
    if (character.choice.joints == JointSource::GPU_EVALUATION && state.gpu != nullptr)
    {
        if (const std::optional<ProceduralOutput> output = state.gpu->procedural_output(m_handle))
        {
            return *output;
        }
    }
    return character.procedural_output;
}

void
Character::set_morph_weights(std::span<const float> weights) noexcept
{
    std::vector<float>& stored = slot_of(*m_system->m_state, m_handle.index(AnimationSystem::handle_key())).morph_weights;
    for (std::size_t index = 0; index < stored.size(); ++index)
    {
        stored[index] = index < weights.size() ? weights[index] : 0.0F;
    }
}

void
Character::store_pose_snapshot(std::span<const SoaJointTransform> pose) noexcept
{
    slot_of(*m_system->m_state, m_handle.index(AnimationSystem::handle_key())).instance->store_pose_snapshot(pose);
}

auto
Character::root_motion() const noexcept -> Transform
{
    return slot_of(*m_system->m_state, m_handle.index(AnimationSystem::handle_key())).root_motion;
}

auto
Character::local_pose() const noexcept -> std::span<const SoaJointTransform>
{
    const auto& character = slot_of(*m_system->m_state, m_handle.index(AnimationSystem::handle_key()));
    return character.procedural != nullptr || !character.chains.empty() ? std::span<const SoaJointTransform>{character.adapted}
                                                                        : character.instance->pose();
}

auto
Character::model_pose() const noexcept -> std::span<const AffineMatrix>
{
    return slot_of(*m_system->m_state, m_handle.index(AnimationSystem::handle_key())).model;
}

auto
Character::palette() const noexcept -> std::span<const AffineMatrix>
{
    return slot_of(*m_system->m_state, m_handle.index(AnimationSystem::handle_key())).palette;
}

auto
Character::skinned_vertices() const noexcept -> std::span<const SkinnedVertex>
{
    const auto& character = slot_of(*m_system->m_state, m_handle.index(AnimationSystem::handle_key()));
    return character.cpu_skinned ? std::span<const SkinnedVertex>{character.vertices} : std::span<const SkinnedVertex>{};
}

auto
Character::last_choice() const noexcept -> ExecutionChoice
{
    return slot_of(*m_system->m_state, m_handle.index(AnimationSystem::handle_key())).choice;
}

auto
Character::graph_instance() const noexcept -> const AnimationGraphInstance&
{
    return *slot_of(*m_system->m_state, m_handle.index(AnimationSystem::handle_key())).instance;
}

} // namespace gfx::animation
