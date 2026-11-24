// Texture-based animation on every GPU of the machine, with the Vulkan validation layers: bone, vertex-animation and
// morph-target textures read by a shader (gfx/animation/bone_texture.glsl) give the CPU's values bit for bit; playback
// instances find the CPU's frame and are written only when they change; characters played from bone textures through the
// AnimationSystem are skinned by the resolver's pass with the CPU reference's positions, switch to evaluation and back, and fall
// back when a clip is not baked; textures past the device are refused; a crowd of 10 000 playbacks measured (printed).
#include "gpu_test_support.hpp"

import gfx.tests.animation_shaders;

namespace
{

using namespace gfx;
using namespace gfx::animation;
using namespace gfx::animation::literals;
using gfx::tests::PositionBits;

/// A query of texture_sampling.comp.
struct Query
{
    float frame = 0.0F;
    std::uint32_t index = 0;
    std::uint32_t row = 0;
    std::uint32_t unused = 0;
};

/// texture_sampling.comp's push constants.
struct SamplingPush
{
    std::uint32_t image = 0;
    std::uint32_t sampler_index = 0;
    std::uint32_t frame_count = 0;
    std::uint32_t mode = 0;
    std::uint32_t queries = 0;
    std::uint32_t results = 0;
    std::uint32_t count = 0;
    std::uint32_t width = 0;
    std::uint32_t rows_per_frame = 0;
    std::uint32_t playback = 0;
    std::uint32_t playback_first = 0;
};

/// A vector's bits.
using VectorBits = std::array<std::uint32_t, 4>;

auto
bits(const Vector4& vector) -> VectorBits
{
    return std::bit_cast<VectorBits>(vector);
}

class TextureAnimationTest : public gfx::tests::AnimationGpuTest
{
protected:
    void release_device_objects() override
    {
        m_pipeline.reset();
        m_module.reset();
        AnimationGpuTest::release_device_objects();
    }

    /// Runs texture_sampling.comp over @p queries (or @p count invocations) with @p push (buffers filled in): the results.
    auto sample(SamplingPush push,
                std::span<const Query> queries,
                std::uint32_t count,
                const BakedTexture* upload = nullptr,
                double* gpu_milliseconds = nullptr) -> std::vector<Vector4>
    {
        if (m_pipeline == nullptr)
        {
            m_module = m_device->create_shader_module(gfx::tests::animation_shaders::texture_sampling_comp);
            m_pipeline = m_device->create_compute_pipeline({.shader = m_module->handle(), .debug_name = "texture sampling"});
        }
        const std::span<const std::byte> bytes = std::as_bytes(queries);
        std::unique_ptr<Buffer> input =
            m_device->create_buffer({.size = std::max<std::uint64_t>(bytes.size(), 16), .usage = BufferUsage::STORAGE, .location = MemoryLocation::HOST_UPLOAD,
                                     .debug_name = "queries"});
        std::ranges::copy(bytes, input->mapped_memory().begin());
        input->flush_mapped_range();
        std::unique_ptr<Buffer> output = m_device->create_buffer(
            {.size = std::uint64_t{count} * 16, .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_SOURCE, .debug_name = "results"});
        push.queries = input->bindless_index().value();
        push.results = output->bindless_index().value();
        push.count = count;
        std::unique_ptr<QueryPool> timestamps = m_device->create_query_pool({.type = QueryType::TIMESTAMP, .count = 2});
        run<QueueType::COMPUTE>([&](ComputeRecorder& recorder) {
            if (upload != nullptr)
            {
                const_cast<BakedTexture*>(upload)->record_upload(recorder);
            }
            recorder.reset_query_pool(timestamps->handle(), 0, 2);
            recorder.write_timestamp(timestamps->handle(), PipelineStage::ALL_COMMANDS, 0);
            recorder.bind_pipeline(m_pipeline->handle());
            recorder.push_constants(push);
            recorder.dispatch((count + 63) / 64);
            recorder.write_timestamp(timestamps->handle(), PipelineStage::ALL_COMMANDS, 1);
        });
        if (gpu_milliseconds != nullptr)
        {
            std::array<std::uint64_t, 2> ticks{};
            EXPECT_TRUE(timestamps->results(0, ticks, true));
            *gpu_milliseconds = static_cast<double>(ticks[1] - ticks[0]) * physical_device().properties().limits.timestamp_period_nanoseconds * 1.0e-6;
        }
        const std::vector<float> floats = read_buffer<float>(*output, std::size_t{count} * 4, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
        std::vector<Vector4> results(count);
        for (std::size_t index = 0; index < results.size(); ++index)
        {
            results[index] = {.x = floats[index * 4], .y = floats[index * 4 + 1], .z = floats[index * 4 + 2], .w = floats[index * 4 + 3]};
        }
        return results;
    }

    /// The palette of @p clip at @p time (the CPU's evaluation).
    auto palette_at(ClipHandle clip,
                    float time) -> std::vector<AffineMatrix>
    {
        const SkeletonView skeleton = m_library.skeleton(m_skeleton);
        std::vector<std::uint32_t> cursor(m_library.clip(clip).track_count());
        std::vector<SoaJointTransform> pose(soa_group_count(skeleton.joint_count()));
        std::vector<AffineMatrix> model(skeleton.joint_count());
        std::vector<AffineMatrix> palette(m_library.skin(m_skin).size());
        sample_clip(m_library.clip(clip), skeleton, time, cursor, pose);
        local_to_model(skeleton, pose, model);
        skinning_matrices(model, m_library.skin(m_skin), palette);
        return palette;
    }

    std::unique_ptr<ShaderModule> m_module{};
    std::shared_ptr<ComputePipeline> m_pipeline{};
};

TEST_P(TextureAnimationTest, BoneTexturesGiveTheCpusRowsBitForBit)
{
    make_library(64);
    BoneTexture texture{*m_device, m_library.clip(m_slow), m_library.skeleton(m_skeleton), m_library.skin(m_skin), {.sample_rate = 30.0F}};
    EXPECT_EQ(texture.width(), texture.joint_count() * 3);
    EXPECT_EQ(texture.frame_count(), 40U) << "1.3 s at 30 frames a second, the last at the clip's end";

    // Each integer frame holds the CPU's palette at frame / rate.
    for (std::uint32_t frame = 0; frame < texture.frame_count(); ++frame)
    {
        const std::vector<AffineMatrix> palette = palette_at(m_slow, std::min(static_cast<float>(frame) / texture.sample_rate(), 1.3F));
        for (std::uint32_t joint = 0; joint < texture.joint_count(); ++joint)
        {
            for (std::uint32_t row = 0; row < 3; ++row)
            {
                ASSERT_EQ(bits(texture.row(static_cast<float>(frame), joint, row)), bits(palette[joint].rows[row])) << frame << " " << joint << " " << row;
            }
        }
    }

    // The shader's rows, at integer and fractional frames and past both ends, equal row()'s bit for bit.
    std::vector<Query> queries;
    for (const float frame : {0.0F, 0.25F, 1.5F, 7.75F, 38.999F, 39.0F, 42.0F, -2.0F})
    {
        for (std::uint32_t joint = 0; joint < texture.joint_count(); ++joint)
        {
            for (std::uint32_t row = 0; row < 3; ++row)
            {
                queries.push_back({.frame = frame, .index = joint, .row = row});
            }
        }
    }
    const std::vector<Vector4> rows = sample({.image = texture.image_index().value(), .sampler_index = texture.sampler_index().value(),
                                              .frame_count = texture.frame_count(), .mode = 0},
                                             queries, static_cast<std::uint32_t>(queries.size()), &texture);
    for (std::size_t index = 0; index < queries.size(); ++index)
    {
        ASSERT_EQ(bits(rows[index]), bits(texture.row(queries[index].frame, queries[index].index, queries[index].row))) << "query " << index;
    }
}

TEST_P(TextureAnimationTest, VertexAnimationTexturesHoldTheCpusSkinnedVertices)
{
    // 64 vertices wrapped at 16 a row: 4 rows per frame.
    make_library(64);
    VertexAnimationTexture texture{*m_device, m_library.mesh(m_four), m_library.clip(m_fast), m_library.skeleton(m_skeleton), m_library.skin(m_skin),
                                   {.sample_rate = 20.0F, .maximum_width = 16}};
    EXPECT_EQ(texture.width(), 16U);
    EXPECT_EQ(texture.rows_per_frame(), 4U);
    const float rate = static_cast<float>(texture.frame_count() - 1) / 0.7F;
    std::vector<Query> queries;
    for (const float frame : {0.0F, 3.0F, 2.5F, static_cast<float>(texture.frame_count() - 1)})
    {
        for (std::uint32_t vertex = 0; vertex < 64; ++vertex)
        {
            queries.push_back({.frame = frame, .index = vertex});
        }
    }
    const std::vector<Vector4> results = sample({.image = texture.image_index().value(), .sampler_index = texture.sampler_index().value(),
                                                 .frame_count = texture.frame_count(), .mode = 1, .width = texture.width(),
                                                 .rows_per_frame = texture.rows_per_frame()},
                                                queries, static_cast<std::uint32_t>(queries.size()), &texture);
    const std::span<const float> texels = texture.texels();
    const auto texel = [&](std::uint32_t frame, std::uint32_t vertex, std::uint32_t component) {
        return texels[((std::size_t{frame} * texture.rows_per_frame() + vertex / 16) * 16 + vertex % 16) * 4 + component];
    };
    for (std::size_t index = 0; index < queries.size(); ++index)
    {
        const float frame = queries[index].frame;
        const std::uint32_t vertex = queries[index].index;
        const auto first = static_cast<std::uint32_t>(std::floor(frame));
        const std::uint32_t second = std::min(first + 1, texture.frame_count() - 1);
        const float fraction = frame - static_cast<float>(first);
        // As the shader blends: a + (b − a) × t.
        Vector3 expected{};
        for (std::uint32_t component = 0; component < 3; ++component)
        {
            const float difference = texel(second, vertex, component) - texel(first, vertex, component);
            const float scaled = difference * fraction;
            (component == 0 ? expected.x : component == 1 ? expected.y : expected.z) = texel(first, vertex, component) + scaled;
        }
        const Vector3 gpu{.x = results[index].x, .y = results[index].y, .z = results[index].z};
        ASSERT_EQ(std::bit_cast<PositionBits>(gpu), std::bit_cast<PositionBits>(expected)) << "query " << index;
        // The encoded normal kept its bits through the texture.
        ASSERT_EQ(std::bit_cast<std::uint32_t>(results[index].w), std::bit_cast<std::uint32_t>(texel(first, vertex, 3))) << "query " << index;
        if (fraction == 0.0F)
        {
            // An integer frame is the CPU's skinning of the clip's palette there.
            const std::vector<SkinnedVertex> vertices = expected_vertices(palette_at(m_fast, std::min(frame / rate, 0.7F)), m_four, std::span<const float>{});
            ASSERT_EQ(std::bit_cast<PositionBits>(gpu), std::bit_cast<PositionBits>(vertices[vertex].position)) << "query " << index;
            ASSERT_EQ(std::bit_cast<std::uint32_t>(results[index].w), vertices[vertex].normal) << "query " << index;
        }
    }
}

TEST_P(TextureAnimationTest, MorphTargetTexturesHoldEveryDelta)
{
    // One target (an array of one layer), 64 vertices wrapped at 20: the deltas where the mesh has them, 0 elsewhere.
    make_library(64);
    MorphTargetTexture texture{*m_device, m_library.mesh(m_four), {.maximum_width = 20}};
    EXPECT_EQ(texture.layers(), 1U);
    std::vector<Query> queries;
    for (std::uint32_t vertex = 0; vertex < 64; ++vertex)
    {
        queries.push_back({.index = vertex, .row = 0});
    }
    const std::vector<Vector4> deltas = sample({.image = texture.image_index().value(), .sampler_index = texture.sampler_index().value(), .mode = 2,
                                                .width = texture.width()},
                                               queries, 64, &texture);
    const SkinnedMeshView mesh = m_library.mesh(m_four);
    const SkinnedMeshView::Parts& parts = mesh.parts();
    std::uint32_t with_delta = 0;
    for (std::uint32_t vertex = 0; vertex < 64; ++vertex)
    {
        Vector3 expected{};
        for (std::uint32_t entry = parts.morph_offsets[vertex]; entry < parts.morph_offsets[vertex + 1]; ++entry)
        {
            expected = parts.morph_deltas[entry].position;
            ++with_delta;
        }
        const Vector3 gpu{.x = deltas[vertex].x, .y = deltas[vertex].y, .z = deltas[vertex].z};
        ASSERT_EQ(std::bit_cast<PositionBits>(gpu), std::bit_cast<PositionBits>(expected)) << "vertex " << vertex;
    }
    EXPECT_GT(with_delta, 30U);
}

TEST_P(TextureAnimationTest, PlaybackInstancesFindTheCpusFrameAndOnlyChangesAreWritten)
{
    make_library(64);
    BoneTexture slow{*m_device, m_library.clip(m_slow), m_library.skeleton(m_skeleton), m_library.skin(m_skin)};
    TexturePlayback playback{*m_device, 4, 2};
    ASSERT_EQ(playback.add(slow, 0.0F), 0U);
    ASSERT_EQ(playback.add(slow, 0.37F, 1.7F), 1U);
    ASSERT_EQ(playback.add(slow, -2.0F, -0.6F), 2U);

    // Each region receives what changed since it was last written.
    playback.begin_frame(0);
    EXPECT_EQ(playback.written(), 3U);
    playback.begin_frame(1);
    EXPECT_EQ(playback.written(), 3U) << "the second region was never written";
    playback.begin_frame(2);
    EXPECT_EQ(playback.written(), 0U);
    PlaybackInstance changed = playback.instance(1);
    changed.rate = 0.8F;
    playback.set(1, changed);
    playback.begin_frame(3);
    EXPECT_EQ(playback.written(), 1U);
    playback.begin_frame(4);
    EXPECT_EQ(playback.written(), 1U);
    playback.begin_frame(5);
    EXPECT_EQ(playback.written(), 0U);

    // The shader's frame (wrapped, either direction) and its row equal frame_at() and row() bit for bit.
    std::vector<Query> queries;
    for (const float now : {0.0F, 0.5F, 1.29F, 3.3F, 17.123F, 250.75F})
    {
        for (std::uint32_t instance = 0; instance < 3; ++instance)
        {
            queries.push_back({.frame = now, .index = instance, .row = 7});
        }
    }
    const std::vector<Vector4> results = sample({.mode = 3, .playback = playback.buffer_index().value(), .playback_first = playback.first_word()}, queries,
                                                static_cast<std::uint32_t>(queries.size()), &slow);
    for (std::size_t index = 0; index < queries.size(); ++index)
    {
        const PlaybackInstance& instance = playback.instance(queries[index].index);
        const float frame = slow.frame_at(queries[index].frame, instance.start_time, instance.rate);
        ASSERT_EQ(std::bit_cast<std::uint32_t>(results[index].x), std::bit_cast<std::uint32_t>(frame)) << "query " << index;
        ASSERT_GE(frame, 0.0F);
        ASSERT_LT(frame, static_cast<float>(slow.frame_count() - 1));
        const Vector4 row = slow.row(frame, 7, 0);
        const Vector3 gpu{.x = results[index].y, .y = results[index].z, .z = results[index].w};
        ASSERT_EQ(std::bit_cast<PositionBits>(gpu), std::bit_cast<PositionBits>(Vector3{.x = row.x, .y = row.y, .z = row.z})) << "query " << index;
    }
}

TEST_P(TextureAnimationTest, CharactersPlayedFromTexturesAreSkinnedLikeTheCpu)
{
    make_library(300);
    m_resolver = std::make_unique<GpuAnimationResolver>(*m_device, m_library, GpuAnimationResolverDescription{.maximum_characters = 16});
    m_system = std::make_unique<AnimationSystem>(m_library);
    m_system->attach_gpu_resolver(m_resolver.get());
    const ExecutionChoice played{.joints = JointSource::TEXTURE_PLAYBACK, .skinning = SkinningPath::GPU_COMPUTE};
    Character& slow = add_character(m_four, 0.0F);
    Character& fast = add_character(m_eight, 1.0F);
    Character& evaluated = add_character(m_four, 0.5F);
    slow.set_override(played);
    fast.set_override(played);
    evaluated.set_override(ExecutionChoice{.joints = JointSource::CPU_EVALUATION, .skinning = SkinningPath::GPU_COMPUTE});

    // Before the clips are baked, texture playback falls back to evaluation.
    AnimationFrameReport report = frame(0, 0.0);
    EXPECT_EQ(report.texture_played, 0U);
    EXPECT_EQ(report.fallbacks, 2U);
    EXPECT_EQ(report.evaluated, 3U);

    // Baked: two characters cost no joint work; their vertices are the CPU's skinning of the texture's rows at the frame the
    // pass computes.
    m_resolver->bake_clip(m_skeleton, m_slow, m_four);
    m_resolver->bake_clip(m_skeleton, m_fast, m_four);
    std::uint32_t rewrites_after_the_first = 0;
    for (std::uint64_t number = 1; number <= 40; ++number)
    {
        if (number == 20)
        {
            fast.set_override(ExecutionChoice{.joints = JointSource::CPU_EVALUATION, .skinning = SkinningPath::GPU_COMPUTE});
        }
        if (number == 25)
        {
            fast.set_override(played);
        }
        report = frame(number, static_cast<double>(number) / 30.0);
        const bool fast_played = number < 20 || number >= 25;
        EXPECT_EQ(report.texture_played, fast_played ? 2U : 1U) << number;
        EXPECT_EQ(report.evaluated, fast_played ? 1U : 2U) << number;
        EXPECT_EQ(report.fallbacks, 0U) << number;
        if (number > 1 && number != 25)
        {
            rewrites_after_the_first += m_resolver->statistics().playback_writes;
        }
        const std::vector<SkinnedVertex> outputs =
            read_buffer<SkinnedVertex>(m_resolver->output_buffer(), m_resolver->output_buffer().size() / sizeof(SkinnedVertex), ResourceState::SHADER_STORAGE_READ);
        for (Character* character : {&slow, &fast})
        {
            const SkinnedMeshHandle mesh = character == &slow ? m_four : m_eight;
            const PlaybackLocation location = m_resolver->playback_of(character->handle());
            if (character == &fast && !fast_played)
            {
                EXPECT_FALSE(location.playing);
                continue;
            }
            ASSERT_TRUE(location.playing) << number;
            ASSERT_NE(location.texture, nullptr);
            const BoneTexture& texture = *location.texture;
            const float played_frame = texture.frame_at(location.now, location.start_time, location.rate);
            std::vector<AffineMatrix> palette(texture.joint_count());
            for (std::uint32_t joint = 0; joint < texture.joint_count(); ++joint)
            {
                for (std::uint32_t row = 0; row < 3; ++row)
                {
                    palette[joint].rows[row] = texture.row(played_frame, joint, row);
                }
            }
            const std::vector<SkinnedVertex> expected = expected_vertices(palette, mesh, std::span<const float>{});
            const SkinnedOutput output = m_resolver->output_of(character->handle());
            for (std::size_t vertex = 0; vertex < expected.size(); ++vertex)
            {
                ASSERT_EQ(std::bit_cast<PositionBits>(outputs[output.first_vertex + vertex].position), std::bit_cast<PositionBits>(expected[vertex].position))
                    << "frame " << number << ", vertex " << vertex;
            }
            // The frame shown follows the graph's clip time: slow's clip (1.3 s, looping) advanced by every update, frame 0's
            // included.
            if (character == &slow)
            {
                const float wanted = std::fmod(static_cast<float>(number + 1) / 30.0F, 1.3F) * texture.sample_rate();
                EXPECT_NEAR(std::min(std::abs(played_frame - wanted), static_cast<float>(texture.frame_count() - 1) - std::abs(played_frame - wanted)), 0.0F, 0.02F)
                    << number;
            }
        }
    }
    EXPECT_EQ(rewrites_after_the_first, 0U) << "instances rewritten while their phase matched";
    EXPECT_EQ(m_resolver->statistics().textures_uploaded, 0U);
}

TEST_P(TextureAnimationTest, TexturesPastTheDeviceAreRefused)
{
    make_library(64);
    EXPECT_THROW(BoneTexture(*m_device, m_library.clip(m_slow), m_library.skeleton(m_skeleton), m_library.skin(m_skin), {.sample_rate = 100000.0F}),
                 BackendCapabilityError);
    const float rows_past_the_limit = static_cast<float>(physical_device().properties().limits.maximum_image_dimension / 64 + 10) / 1.3F;
    EXPECT_THROW(VertexAnimationTexture(*m_device, m_library.mesh(m_four), m_library.clip(m_slow), m_library.skeleton(m_skeleton), m_library.skin(m_skin),
                                        {.sample_rate = rows_past_the_limit, .maximum_width = 1}),
                 BackendCapabilityError)
        << "64 rows per frame, more frames than the device's largest image holds";
}

TEST_P(TextureAnimationTest, MeasurementOfTenThousandPlaybacks)
{
    // 10 000 instances of two clips: the CPU writing the instances that changed (1 % a frame), and the GPU evaluating every
    // instance's palette (the frame, then 23 joints × 3 rows from the texture) — the work a texture-played crowd costs.
    if (physical_device().properties().limits.timestamp_period_nanoseconds <= 0.0)
    {
        GTEST_SKIP() << "no timestamps";
    }
    make_library(64);
    BoneTexture slow{*m_device, m_library.clip(m_slow), m_library.skeleton(m_skeleton), m_library.skin(m_skin)};
    BoneTexture fast{*m_device, m_library.clip(m_fast), m_library.skeleton(m_skeleton), m_library.skin(m_skin)};
    constexpr std::uint32_t INSTANCES = 10000;
    TexturePlayback playback{*m_device, INSTANCES, 2};
    for (std::uint32_t index = 0; index < INSTANCES; ++index)
    {
        ASSERT_TRUE(playback.add(index % 2 == 0 ? slow : fast, -static_cast<float>(index) * 0.001F, 1.0F + static_cast<float>(index % 7) * 0.1F));
    }
    playback.begin_frame(0);
    playback.begin_frame(1);
    std::vector<double> cpu_times;
    for (std::uint32_t frame = 2; frame < 22; ++frame)
    {
        const auto start = std::chrono::steady_clock::now();
        for (std::uint32_t index = frame; index < INSTANCES; index += 100)
        {
            PlaybackInstance instance = playback.instance(index);
            instance.start_time += 0.5F;
            playback.set(index, instance);
        }
        playback.begin_frame(frame);
        cpu_times.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        // This frame's region receives this frame's changes and those the other region received last frame.
        EXPECT_EQ(playback.written(), frame == 2 ? 100U : 200U);
    }
    const std::uint32_t joints = slow.joint_count();
    const std::array queries{Query{.frame = 12.5F}};
    double gpu_milliseconds = 0.0;
    run<QueueType::COMPUTE>([&](ComputeRecorder& recorder) {
        slow.record_upload(recorder);
        fast.record_upload(recorder);
    });
    std::vector<double> gpu_times;
    for (int round = 0; round < 5; ++round)
    {
        const std::vector<Vector4> rows = sample({.mode = 4, .width = joints, .playback = playback.buffer_index().value(), .playback_first = playback.first_word()},
                                                 queries, INSTANCES * joints * 3, nullptr, &gpu_milliseconds);
        gpu_times.push_back(gpu_milliseconds);
        const PlaybackInstance& instance = playback.instance(4321);
        const BoneTexture& texture = 4321 % 2 == 0 ? slow : fast;
        EXPECT_EQ(bits(rows[std::size_t{4321} * joints * 3 + 5]), bits(texture.row(texture.frame_at(12.5F, instance.start_time, instance.rate), 1, 2)));
    }
    std::ranges::sort(cpu_times);
    std::ranges::sort(gpu_times);
    std::println("{}: {} playbacks: instances written (1 % changed) {:.4f} ms on the CPU, every palette ({} rows) evaluated in {:.3f} ms on the GPU (medians, {})",
                 physical_device().properties().name, INSTANCES, cpu_times[cpu_times.size() / 2], INSTANCES * joints * 3, gpu_times[gpu_times.size() / 2],
                 DEBUG_BUILD ? "Debug with validation" : "Release");
}

INSTANTIATE_TEST_SUITE_P(Gpu, TextureAnimationTest, testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

} // namespace
