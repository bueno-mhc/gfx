// The GPU resolver on every GPU of the machine, with the Vulkan validation layers: characters skinned by the compute pass give
// the CPU reference's positions bit for bit and its normals and tangents within one step of their 16-bit encoding (4 and 8
// influences, morph targets), in alternating output ranges; palettes for GPU_VERTEX characters; capacities refused by the
// device or exceeded in a frame fall back to the CPU; a measurement of a crowd (printed, not judged).
#include "vulkan_test.hpp"

import std;
import gfx;
import gfx.animation;
import gfx.animation.gpu;
import gfx.tests.animation_support;
import gfx.tests.animation_shaders;

namespace
{

std::atomic<bool> g_counting{false};
std::atomic<std::uint64_t> g_allocations{0};

} // namespace

// Global allocation functions of this executable: counted while g_counting is set (the Vulkan layers and drivers allocate
// through their own runtimes). Never inlined, like the deletes: an optimized caller would otherwise pair malloc() with operator
// delete (-Wmismatched-new-delete in Release builds).
[[gnu::noinline]] auto
operator new(std::size_t size) -> void*
{
    if (g_counting.load(std::memory_order_relaxed))
    {
        g_allocations.fetch_add(1, std::memory_order_relaxed);
    }
    if (void* memory = std::malloc(size == 0 ? 1 : size); memory != nullptr)
    {
        return memory;
    }
    throw std::bad_alloc{};
}

[[gnu::noinline]] auto
operator new[](std::size_t size) -> void*
{
    return operator new(size);
}

[[gnu::noinline]] void
operator delete(void* memory) noexcept
{
    std::free(memory);
}

[[gnu::noinline]] void
operator delete[](void* memory) noexcept
{
    std::free(memory);
}

[[gnu::noinline]] void
operator delete(void* memory,
                std::size_t) noexcept
{
    std::free(memory);
}

[[gnu::noinline]] void
operator delete[](void* memory,
                  std::size_t) noexcept
{
    std::free(memory);
}

namespace
{

using namespace gfx;
using namespace gfx::animation;
using namespace gfx::animation::literals;

constexpr AnimationGraphDefinition SWING = make_animation_graph([](GraphBuilder& graph) {
    return graph.blend(graph.clip("slow"), graph.clip("fast"), graph.float_parameter("speed"));
});

/// A clip of the humanoid swinging a few joints about axes of their own.
auto
swinging_clip(const SkeletonView& skeleton,
              std::string_view name,
              float duration) -> AnimationClip
{
    std::vector<float> times;
    std::vector<std::vector<float>> values(4);
    for (int key = 0; key <= 8; ++key)
    {
        const float fraction = static_cast<float>(key) / 8.0F;
        times.push_back(fraction * duration);
        for (std::size_t track = 0; track < values.size(); ++track)
        {
            const Quaternion rotation = Quaternion::from_axis_angle(normalized(Vector3{.x = 1.0F, .y = static_cast<float>(track), .z = 0.5F}),
                                                                    0.6F * std::sin(fraction * 6.2831853F + static_cast<float>(track)));
            values[track].insert(values[track].end(), {rotation.x, rotation.y, rotation.z, rotation.w});
        }
    }
    const std::array<JointIndex, 4> joints{3, 7, 14, 19};
    std::vector<ClipTrackDescription> tracks;
    for (std::size_t track = 0; track < joints.size(); ++track)
    {
        tracks.push_back({.target = TrackTarget::ROTATION, .target_index = joints[track], .times = times, .values = values[track]});
    }
    return AnimationClip{skeleton, {.name = name, .duration = duration, .tracks = tracks}};
}

/// A mesh of @p vertices around the humanoid with @p influences random influences and one morph target.
auto
random_mesh(const SkeletonView& skeleton,
            std::uint32_t vertices,
            std::uint32_t influences,
            std::uint32_t seed) -> SkinnedMesh
{
    std::mt19937 generator{seed};
    std::uniform_real_distribution<float> unit{-1.0F, 1.0F};
    std::uniform_int_distribution<std::uint32_t> joint{0, skeleton.joint_count() - 1};
    std::vector<Vector3> positions;
    std::vector<Vector3> normals;
    std::vector<Vector4> tangents;
    std::vector<std::uint8_t> joints;
    std::vector<float> weights;
    std::vector<Vector3> deltas;
    for (std::uint32_t vertex = 0; vertex < vertices; ++vertex)
    {
        positions.push_back({.x = unit(generator) * 0.5F, .y = 1.0F + unit(generator), .z = unit(generator) * 0.3F});
        const Vector3 normal = normalized(Vector3{.x = unit(generator), .y = unit(generator), .z = unit(generator) + 0.1F});
        normals.push_back(normal);
        const Vector3 tangent = normalized(cross(normal, Vector3{.x = 0.3F, .y = 1.0F, .z = 0.2F}));
        tangents.push_back({.x = tangent.x, .y = tangent.y, .z = tangent.z, .w = vertex % 3 == 0 ? -1.0F : 1.0F});
        for (std::uint32_t slot = 0; slot < influences; ++slot)
        {
            joints.push_back(static_cast<std::uint8_t>(joint(generator)));
            weights.push_back(slot == 0 ? 1.0F : std::abs(unit(generator)) * 0.5F);
        }
        deltas.push_back(vertex % 4 == 0 ? Vector3{} : Vector3{.x = unit(generator) * 0.05F, .y = unit(generator) * 0.05F});
    }
    const std::array morphs{MorphTargetDescription{.positions = deltas}};
    return SkinnedMesh{{.name = influences == 8 ? "eight" : "four", .influences = influences, .palette_size = skeleton.joint_count(), .positions = positions,
                        .normals = normals, .tangents = tangents, .joints = joints, .weights = weights, .morph_targets = morphs}};
}

/// A position's bits.
using PositionBits = std::array<std::uint32_t, 3>;

/// Whether two encoded directions are within one step in each 16-bit field (the top bit, a tangent's sign, equal).
auto
within_one_step(std::uint32_t first,
                std::uint32_t second) -> bool
{
    const auto low = [](std::uint32_t bits) { return static_cast<std::int32_t>(static_cast<std::int16_t>(bits & 0xFFFFU)); };
    const auto high = [](std::uint32_t bits) { return static_cast<std::int32_t>((bits >> 16U) & 0x7FFFU); };
    return std::abs(low(first) - low(second)) <= 1 && std::abs(high(first) - high(second)) <= 1 && (first & 0x80000000U) == (second & 0x80000000U);
}

class GpuSkinningTest : public gfx::tests::VulkanDeviceTest,
                        public testing::WithParamInterface<std::size_t>
{
protected:
    [[nodiscard]] auto physical_device() -> PhysicalDevice& override
    {
        return m_instance->physical_device(GetParam());
    }

    void release_device_objects() override
    {
        m_characters.clear();
        m_system.reset();
        m_resolver.reset();
    }

    /// The library: the humanoid, two clips, a skin of its rest pose, a mesh of 4 and one of 8 influences, the graph.
    void make_library(std::uint32_t vertices)
    {
        // Characters are referred to by reference while more are made: their vector never reallocates.
        m_characters.reserve(256);
        Skeleton humanoid = gfx::tests::humanoid();
        const SkeletonView view = humanoid.view();
        std::vector<AffineMatrix> model(view.joint_count());
        local_to_model(view, view.rest_pose(), model);
        std::vector<SkinJoint> joints;
        for (std::uint32_t joint = 0; joint < view.joint_count(); ++joint)
        {
            joints.push_back({.joint = static_cast<JointIndex>(joint), .inverse_bind = inverse(model[joint])});
        }
        m_clips = {ClipSlotBinding{.slot = "slow"_clip_slot, .clip = m_library.add_clip(swinging_clip(view, "slow", 1.3F))},
                   ClipSlotBinding{.slot = "fast"_clip_slot, .clip = m_library.add_clip(swinging_clip(view, "fast", 0.7F))}};
        const SkinHandle skin = m_library.add_skin(Skin{view, "body", joints});
        m_four = m_library.add_mesh(random_mesh(view, vertices, 4, 11), skin);
        m_eight = m_library.add_mesh(random_mesh(view, vertices + 37, 8, 12), skin);
        m_skeleton = m_library.add_skeleton(std::move(humanoid));
        m_graph = m_library.add_graph(AnimationGraph{SWING});
    }

    /// A character with @p mesh at speed @p speed.
    auto add_character(SkinnedMeshHandle mesh,
                       float speed) -> Character&
    {
        m_characters.push_back(m_system->create_character({.graph = m_graph, .skeleton = m_skeleton, .clips = m_clips, .mesh = mesh,
                                                           .world = {.position = {.z = 2.0F}}}));
        m_characters.back().set_parameter("speed"_parameter, speed);
        return m_characters.back();
    }

    /// One frame: the system's update, then the resolver's uploads and pass on the compute queue.
    auto frame(std::uint64_t number) -> AnimationFrameReport
    {
        const AnimationFrameReport report = m_system->update({.delta_seconds = 1.0F / 30.0F, .frame = number});
        run<QueueType::COMPUTE>([&](ComputeRecorder& recorder) {
            m_resolver->prepare(recorder);
            m_resolver->record(recorder);
        });
        return report;
    }

    /// The CPU reference of @p character's vertices with its palette and morph weights.
    auto expected_vertices(const Character& character,
                           SkinnedMeshHandle mesh,
                           std::span<const float> morph_weights) -> std::vector<SkinnedVertex>
    {
        std::vector<SkinnedVertex> vertices(m_library.mesh(mesh).vertex_count());
        skin_vertices(m_library.mesh(mesh), character.palette(), morph_weights, 0, vertices);
        return vertices;
    }

    AnimationLibrary m_library{};
    SkeletonHandle m_skeleton{};
    AnimationGraphHandle m_graph{};
    SkinnedMeshHandle m_four{};
    SkinnedMeshHandle m_eight{};
    std::vector<ClipSlotBinding> m_clips{};
    std::unique_ptr<GpuAnimationResolver> m_resolver{};
    std::unique_ptr<AnimationSystem> m_system{};
    std::vector<Character> m_characters{};
};

TEST_P(GpuSkinningTest, ComputeSkinningGivesTheCpusPositionsBitForBit)
{
    make_library(500);
    m_resolver = std::make_unique<GpuAnimationResolver>(*m_device, m_library, GpuAnimationResolverDescription{.maximum_characters = 16});
    m_system = std::make_unique<AnimationSystem>(m_library);
    m_system->attach_gpu_resolver(m_resolver.get());
    m_system->set_global_override(ExecutionChoice{.joints = JointSource::CPU_EVALUATION, .skinning = SkinningPath::GPU_COMPUTE});
    const std::array morph_weights{0.7F};
    for (int index = 0; index < 5; ++index)
    {
        Character& character = add_character(index < 3 ? m_four : m_eight, 0.2F * static_cast<float>(index));
        character.set_morph_weights(morph_weights);
    }
    for (std::uint64_t number = 0; number < 3; ++number)
    {
        const AnimationFrameReport report = frame(number);
        EXPECT_EQ(report.cpu_skinned, 0U);
        EXPECT_EQ(report.fallbacks, 0U);
        EXPECT_EQ(m_resolver->statistics().characters_skinned, 5U);
        const std::vector<SkinnedVertex> outputs = read_buffer<SkinnedVertex>(m_resolver->output_buffer(), m_resolver->output_buffer().size() / sizeof(SkinnedVertex),
                                                                              ResourceState::SHADER_STORAGE_READ);
        std::size_t normals_off = 0;
        for (std::size_t index = 0; index < m_characters.size(); ++index)
        {
            const SkinnedMeshHandle mesh = index < 3 ? m_four : m_eight;
            const SkinnedOutput output = m_resolver->output_of(m_characters[index].handle());
            ASSERT_EQ(output.vertex_count, m_library.mesh(mesh).vertex_count());
            EXPECT_NE(output.first_vertex, output.previous_first_vertex);
            const std::vector<SkinnedVertex> expected = expected_vertices(m_characters[index], mesh, morph_weights);
            for (std::size_t vertex = 0; vertex < expected.size(); ++vertex)
            {
                const SkinnedVertex& gpu = outputs[output.first_vertex + vertex];
                ASSERT_EQ(std::bit_cast<PositionBits>(gpu.position), std::bit_cast<PositionBits>(expected[vertex].position))
                    << "character " << index << ", vertex " << vertex << ", frame " << number;
                EXPECT_TRUE(within_one_step(gpu.normal, expected[vertex].normal)) << index << " " << vertex;
                EXPECT_TRUE(within_one_step(gpu.tangent, expected[vertex].tangent)) << index << " " << vertex;
                normals_off += gpu.normal != expected[vertex].normal || gpu.tangent != expected[vertex].tangent ? 1U : 0U;
            }
        }
        std::println("{}: frame {}: {} of {} normals or tangents one step from the CPU's", physical_device().properties().name, number, normals_off,
                     3 * 500 + 2 * 537);
    }
}

TEST_P(GpuSkinningTest, VertexPathPalettesAndFallbacksToTheCpu)
{
    // A palette capacity for one character and a half: the first character's palette fits, the second's does not (skinned on
    // the CPU); a GPU_VERTEX character's palette is where palette_of() says.
    make_library(64);
    m_resolver = std::make_unique<GpuAnimationResolver>(*m_device, m_library, GpuAnimationResolverDescription{.maximum_characters = 4, .maximum_palette_entries = 35});
    m_system = std::make_unique<AnimationSystem>(m_library);
    m_system->attach_gpu_resolver(m_resolver.get());
    Character& first = add_character(m_four, 0.3F);
    Character& second = add_character(m_four, 0.6F);
    first.set_override(ExecutionChoice{.joints = JointSource::CPU_EVALUATION, .skinning = SkinningPath::GPU_VERTEX});
    second.set_override(ExecutionChoice{.joints = JointSource::CPU_EVALUATION, .skinning = SkinningPath::GPU_COMPUTE});
    const AnimationFrameReport report = frame(0);
    EXPECT_EQ(report.cpu_skinned, 1U) << "the second's palette did not fit";
    EXPECT_EQ(m_resolver->statistics().refused, 1U);
    const PaletteLocation palette = m_resolver->palette_of(first.handle());
    EXPECT_EQ(palette.joint_count, 23U);
    EXPECT_TRUE(second.skinned_vertices().size() == 64U);
    EXPECT_EQ(m_resolver->palette_of(second.handle()).joint_count, 0U);

    // The vertex path: gfx_skin_position() reading that palette, as a vertex shader would, gives the CPU's positions bit for bit.
    {
        const SkinnedMeshView mesh = m_library.mesh(m_four);
        const SkinnedMeshView::Parts& parts = mesh.parts();
        std::vector<std::uint32_t> words;
        for (std::uint32_t vertex = 0; vertex < parts.vertex_count; ++vertex)
        {
            const Vector3& position = parts.positions[vertex];
            words.insert(words.end(), {std::bit_cast<std::uint32_t>(position.x), std::bit_cast<std::uint32_t>(position.y), std::bit_cast<std::uint32_t>(position.z)});
            std::uint32_t packed = 0;
            for (std::uint32_t slot = 0; slot < 4; ++slot)
            {
                packed |= std::uint32_t{parts.joints[vertex * 4 + slot]} << (8U * slot);
            }
            words.push_back(packed);
            for (std::uint32_t slot = 0; slot < 4; ++slot)
            {
                words.push_back(std::bit_cast<std::uint32_t>(static_cast<float>(parts.weights[vertex * 4 + slot]) * (1.0F / 65535.0F)));
            }
        }
        std::unique_ptr<Buffer> input = m_device->create_buffer(
            {.size = words.size() * 4, .usage = BufferUsage::STORAGE, .location = MemoryLocation::HOST_UPLOAD, .debug_name = "test vertices"});
        std::memcpy(input->mapped_memory().data(), words.data(), words.size() * 4);
        input->flush_mapped_range();
        std::unique_ptr<Buffer> results = m_device->create_buffer(
            {.size = std::uint64_t{parts.vertex_count} * 16, .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_SOURCE, .debug_name = "test results"});
        const std::unique_ptr<ShaderModule> module = m_device->create_shader_module(gfx::tests::animation_shaders::vertex_skinning_comp);
        const auto pipeline = m_device->create_compute_pipeline({.shader = module->handle(), .debug_name = "vertex skinning"});
        struct VertexPush
        {
            std::uint32_t palette_buffer = 0;
            std::uint32_t palette_first = 0;
            std::uint32_t vertices = 0;
            std::uint32_t results = 0;
            std::uint32_t count = 0;
        };
        run<QueueType::COMPUTE>([&](ComputeRecorder& recorder) {
            recorder.bind_pipeline(pipeline->handle());
            recorder.push_constants(VertexPush{.palette_buffer = palette.buffer_index.value(),
                                               .palette_first = palette.first_float,
                                               .vertices = input->bindless_index().value(),
                                               .results = results->bindless_index().value(),
                                               .count = parts.vertex_count});
            recorder.dispatch((parts.vertex_count + 63) / 64);
        });
        const std::vector<float> skinned = read_buffer<float>(*results, std::size_t{parts.vertex_count} * 4, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
        std::vector<SkinnedVertex> expected(parts.vertex_count);
        skin_vertices(mesh, first.palette(), {}, 0, expected);
        for (std::uint32_t vertex = 0; vertex < parts.vertex_count; ++vertex)
        {
            const Vector3 gpu{.x = skinned[vertex * 4], .y = skinned[vertex * 4 + 1], .z = skinned[vertex * 4 + 2]};
            ASSERT_EQ(std::bit_cast<PositionBits>(gpu), std::bit_cast<PositionBits>(expected[vertex].position)) << "vertex " << vertex;
        }
    }

    // Capacities past what the device addresses are refused, naming the limit.
    EXPECT_THROW(GpuAnimationResolver(*m_device, m_library, {.output_vertices = 0x7FFFFFFFU}), BackendCapabilityError);

    // Detached, every character is skinned on the CPU again.
    m_system->attach_gpu_resolver(nullptr);
    first.set_override(std::nullopt);
    second.set_override(std::nullopt);
    m_system->set_global_override(ExecutionChoice{.joints = JointSource::CPU_EVALUATION, .skinning = SkinningPath::GPU_COMPUTE});
    EXPECT_EQ(m_system->update({.delta_seconds = 0.01F, .frame = 1}).cpu_skinned, 2U);
}

TEST_P(GpuSkinningTest, FramesAllocateNothingAfterTheFirst)
{
    // Ten morphing characters on both GPU paths: after ten frames, the system's update (palettes and work items submitted from
    // its jobs) and the resolver's prepare() and record() allocate nothing.
    make_library(256);
    m_resolver = std::make_unique<GpuAnimationResolver>(*m_device, m_library, GpuAnimationResolverDescription{.maximum_characters = 16});
    m_system = std::make_unique<AnimationSystem>(m_library);
    m_system->attach_gpu_resolver(m_resolver.get());
    const std::array morph_weights{0.4F};
    for (int index = 0; index < 10; ++index)
    {
        Character& character = add_character(index % 2 == 0 ? m_four : m_eight, 0.1F * static_cast<float>(index));
        character.set_override(ExecutionChoice{.joints = JointSource::CPU_EVALUATION, .skinning = index < 7 ? SkinningPath::GPU_COMPUTE : SkinningPath::GPU_VERTEX});
        character.set_morph_weights(morph_weights);
    }
    // One command buffer reused frame after frame, as an application's frame pools do (a fresh one grows its storage).
    std::unique_ptr<CommandPool> pool = m_device->create_command_pool({.queue_type = QueueType::COMPUTE, .debug_name = "frames"});
    std::unique_ptr<CommandBuffer> commands = pool->allocate(CommandBufferLevel::PRIMARY, "frame");
    std::uint64_t allocations = 0;
    for (std::uint64_t number = 0; number < 40; ++number)
    {
        const bool counted = number >= 10;
        g_allocations = 0;
        g_counting = counted;
        static_cast<void>(m_system->update({.delta_seconds = 1.0F / 60.0F, .frame = number}));
        pool->reset();
        {
            ComputeRecorder recorder{*commands};
            m_resolver->prepare(recorder);
            m_resolver->record(recorder);
        }
        g_counting = false;
        allocations += g_allocations.load();
        submit_and_wait(m_device->queue(QueueType::COMPUTE), commands->handle());
    }
    EXPECT_EQ(allocations, 0U) << "allocations in 30 frames";
    EXPECT_EQ(m_resolver->statistics().characters_skinned, 7U);
    EXPECT_EQ(m_resolver->statistics().palettes, 10U);
}

TEST_P(GpuSkinningTest, MeasurementOfACrowd)
{
    // The budget's crowd (design §6.1): 500 characters of 5 000 vertices with 4 influences skinned on the GPU — the system's
    // update (palettes and work items), the resolver's recording, and the pass between GPU timestamps —, then the same crowd
    // morphing (a target on three vertices in four).
    if (physical_device().properties().limits.timestamp_period_nanoseconds <= 0.0)
    {
        GTEST_SKIP() << "no timestamps";
    }
    constexpr std::uint32_t CHARACTERS = 500;
    constexpr std::uint32_t VERTICES = 5000;
    make_library(VERTICES);
    m_resolver = std::make_unique<GpuAnimationResolver>(
        *m_device, m_library, GpuAnimationResolverDescription{.maximum_characters = 512, .output_vertices = 2 * CHARACTERS * VERTICES + 1024});
    m_system = std::make_unique<AnimationSystem>(m_library);
    m_system->attach_gpu_resolver(m_resolver.get());
    m_system->set_global_override(ExecutionChoice{.joints = JointSource::CPU_EVALUATION, .skinning = SkinningPath::GPU_COMPUTE});
    for (std::uint32_t index = 0; index < CHARACTERS; ++index)
    {
        add_character(m_four, static_cast<float>(index % 10) / 10.0F);
    }
    std::unique_ptr<QueryPool> timestamps = m_device->create_query_pool({.type = QueryType::TIMESTAMP, .count = 2});
    std::uint64_t number = 0;
    for (const float morph_weight : {0.0F, 0.5F})
    {
        const std::array morph_weights{morph_weight};
        for (Character& character : m_characters)
        {
            character.set_morph_weights(morph_weights);
        }
        std::vector<double> update_times;
        std::vector<double> record_times;
        std::vector<double> pass_times;
        for (std::uint32_t frame = 0; frame < 25; ++frame, ++number)
        {
            const auto start = std::chrono::steady_clock::now();
            static_cast<void>(m_system->update({.delta_seconds = 1.0F / 60.0F, .frame = number}));
            const auto updated = std::chrono::steady_clock::now();
            double recorded = 0.0;
            run<QueueType::COMPUTE>([&](ComputeRecorder& recorder) {
                m_resolver->prepare(recorder);
                recorder.reset_query_pool(timestamps->handle(), 0, 2);
                recorder.write_timestamp(timestamps->handle(), PipelineStage::ALL_COMMANDS, 0);
                const auto before = std::chrono::steady_clock::now();
                m_resolver->record(recorder);
                recorded = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - before).count();
                recorder.write_timestamp(timestamps->handle(), PipelineStage::ALL_COMMANDS, 1);
            });
            std::array<std::uint64_t, 2> ticks{};
            ASSERT_TRUE(timestamps->results(0, ticks, true));
            if (frame >= 5)
            {
                update_times.push_back(std::chrono::duration<double, std::milli>(updated - start).count());
                record_times.push_back(recorded);
                pass_times.push_back(static_cast<double>(ticks[1] - ticks[0]) * physical_device().properties().limits.timestamp_period_nanoseconds * 1.0e-6);
            }
        }
        const auto median = [](std::vector<double>& values) {
            std::ranges::sort(values);
            return values[values.size() / 2];
        };
        std::println("{}: {} characters × {} vertices (4 influences{}): GPU pass {:.3f} ms, update {:.3f} ms, record {:.4f} ms (medians, {}), {} workgroups",
                     physical_device().properties().name, CHARACTERS, VERTICES, morph_weight != 0.0F ? ", morphing" : "", median(pass_times),
                     median(update_times), median(record_times), DEBUG_BUILD ? "Debug with validation" : "Release", m_resolver->statistics().workgroups);
        EXPECT_EQ(m_resolver->statistics().vertices_skinned, CHARACTERS * VERTICES);
    }
}

INSTANTIATE_TEST_SUITE_P(Gpu, GpuSkinningTest, testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

} // namespace
