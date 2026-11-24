// The GPU resolver: meshes uploaded once (a header and their streams in one device-local buffer each, staged and copied by
// prepare()), an output pool with two ranges per character (this frame's and the last), per frame one transient region
// holding the work list, the palettes and the morph weights the system's jobs submit, bone textures baked per clip and skin,
// and one playback instance per character; record() dispatches skinning.comp over the work list. Profiler scopes
// "Animation GPU: ...".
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
    std::uint32_t items = 0;
    std::uint32_t workgroups = 0;
    GpuAnimationStatistics statistics{};

    /// Vertices [first, first + count) of the output pool, first fit (nullopt: no room).
    auto allocate_range(std::uint32_t count) -> std::optional<std::uint32_t>
    {
        for (auto& [first, size] : free_ranges)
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

    void free_range(std::uint32_t first,
                    std::uint32_t count)
    {
        free_ranges.emplace_back(first, count);
        std::ranges::sort(free_ranges);
        std::vector<std::pair<std::uint32_t, std::uint32_t>> merged;
        for (const auto& range : free_ranges)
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
        free_ranges = std::move(merged);
    }
};

GpuAnimationResolver::GpuAnimationResolver(Device& device,
                                           const AnimationLibrary& library,
                                           GpuAnimationResolverDescription description)
{
    // The capacities checked against the device; the frame region holds the work list, palettes and weights.
    description.frames_in_flight = std::max(1U, description.frames_in_flight);
    const std::uint64_t bytes_per_frame = std::uint64_t{description.maximum_characters} * ITEM_WORDS * 4
                                          + std::uint64_t{description.maximum_palette_entries} * 48 + std::uint64_t{description.maximum_morph_weights} * 4 + 1024;
    const std::uint64_t output_bytes = std::uint64_t{description.output_vertices} * VERTEX_WORDS * 4;
    const std::uint64_t range = device.physical_device().properties().limits.maximum_storage_buffer_range;
    if (bytes_per_frame * description.frames_in_flight > range || output_bytes > range)
    {
        throw BackendCapabilityError({.backend = AnimationSubsystem::GPU_RESOLVER,
                                      .operation = "GpuAnimationResolver::GpuAnimationResolver",
                                      .capability = std::format("storage buffers of {} bytes", std::max(bytes_per_frame * description.frames_in_flight, output_bytes)),
                                      .reason = std::format("'{}' lets shaders address {} bytes of a storage buffer", device.physical_device().properties().name, range),
                                      .suggestion = "lower the description's capacities (characters, palette entries, morph weights, output vertices)"});
    }
    // The pass's workgroups: 256 invocations, the palette in 12 KiB of shared memory, one workgroup per 256 output vertices.
    const DeviceLimits& limits = device.physical_device().properties().limits;
    const std::uint32_t workgroups = (description.output_vertices + WORKGROUP_SIZE - 1) / WORKGROUP_SIZE;
    if (limits.maximum_compute_workgroup_invocations < WORKGROUP_SIZE || limits.maximum_compute_workgroup_size[0] < WORKGROUP_SIZE
        || limits.maximum_compute_shared_memory_size < PALETTE_CACHE_BYTES || limits.maximum_compute_workgroup_count[0] < workgroups)
    {
        throw BackendCapabilityError({.backend = AnimationSubsystem::GPU_RESOLVER,
                                      .operation = "GpuAnimationResolver::GpuAnimationResolver",
                                      .capability = std::format("compute workgroups of {} invocations with {} bytes of shared memory, {} workgroups per dispatch",
                                                                WORKGROUP_SIZE, PALETTE_CACHE_BYTES, workgroups),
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
    if (state.items == 0)
    {
        return;
    }
    recorder.barrier({.memory_barriers = std::span{&READERS_TO_PASS, 1}});
    recorder.bind_pipeline(state.pipeline->handle());
    recorder.push_constants(Push{.frame_buffer = state.work.buffer_index.value(),
                                 .work_first = static_cast<std::uint32_t>(state.work.offset / 4),
                                 .work_count = state.items,
                                 .output_buffer = state.outputs->bindless_index().value(),
                                 .playback_buffer = state.playback.buffer_index().value(),
                                 .playback_first = state.playback.first_word(),
                                 .now = state.now});
    recorder.dispatch(state.workgroups);
    recorder.barrier({.memory_barriers = std::span{&PASS_TO_READERS, 1}});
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
