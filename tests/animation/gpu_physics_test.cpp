// Adaptive movement on the GPU (AG4), on every GPU of the machine with the Vulkan validation layers: a character adapted to
// the ground by the GPU resolver's evaluation pass — its probes written from its final pose, answered by a GPU XPBD world's
// query batch at the end of the next step, read by the next pass — against a character adapted on the CPU over the same
// world (its probes cast by the world's own queries between steps): the same palettes within rounding while they walk over a
// step, a ramp and the floor, the same outputs read back frames later; refusals without a GPU world.
#include "gpu_test_support.hpp"

import gfx.animation.physics;
import gfx.animation.gpu_physics;
import gfx.physics;
import gfx.physics.gpu_xpbd;
import gfx.tests.animation_physics_shaders;

namespace
{

using namespace gfx;
using namespace gfx::animation;
using namespace gfx::animation::literals;
namespace physics = gfx::physics;

constexpr float STEP = 1.0F / 60.0F;

/// The humanoid's rig: the pelvis, the lean joint, both legs.
constexpr ProceduralRig HUMANOID_RIG{.pelvis = 0,
                                     .feet = {FootDescription{.thigh = 14, .calf = 15, .foot = 16}, FootDescription{.thigh = 18, .calf = 19, .foot = 20}},
                                     .foot_count = 2,
                                     .lean = 2};

/// Palettes of characters the adaptive layers changed: transcendental functions (exponential springs, the feet's tilt, the legs'
/// two-bone IK) on top of the rest — typically within ADAPT_TYPICAL; nearly straight legs make the two-bone solver's arc cosine
/// amplify a difference of 1e-7 to a few 1e-4 on some frames (ADAPT_TOLERANCE).
constexpr float ADAPT_TYPICAL = 1.0e-5F;
constexpr float ADAPT_TOLERANCE = 1.0e-3F;

class GpuAdaptiveTest : public gfx::tests::AnimationGpuTest
{
protected:
    void release_device_objects() override
    {
        m_probes.reset();
        m_characters.clear();
        m_system.reset();
        m_world_colliders.clear();
        m_world_bodies.clear();
        m_world.reset();
        m_copy_pipeline.reset();
        m_copy_module.reset();
        m_frame_commands.reset();
        m_frame_pool.reset();
        m_frames.reset();
        m_resolver.reset();
    }

    /// A GPU world on the test's device: the floor (top at 0), a step 0.15 m high and a ramp along the walk (+z).
    void make_world()
    {
        m_world = physics::gpu_xpbd::create_physics_world({}, *m_device);
        const auto add = [&](const Transform& pose, Vector3 half) {
            m_world_bodies.push_back(m_world->create_rigid_body({.kind = physics::BodyKind::STATIC, .pose = pose}));
            m_world_colliders.push_back(m_world_bodies.back()->add_collider({.shape = physics::make_shape(physics::BoxShape{.half_extents = half})}));
        };
        add({.position = {.y = -0.5F}}, {.x = 30.0F, .y = 0.5F, .z = 30.0F});
        add({.position = {.y = 0.075F - 0.5F, .z = 2.5F}}, {.x = 2.0F, .y = 0.5F, .z = 0.7F});
        add({.position = {.y = -0.2F, .z = 5.5F}, .orientation = Quaternion::from_axis_angle({.x = 1.0F}, -0.12F)}, {.x = 2.0F, .y = 0.3F, .z = 1.5F});
        m_world->step(STEP); // the shape table and the trees exist before the first batch
    }

    /// The palette the GPU wrote where @p location says.
    auto gpu_palette(const PaletteLocation& location) -> std::vector<AffineMatrix>
    {
        const std::uint32_t words = location.joint_count * 12U;
        std::unique_ptr<Buffer> copy = m_device->create_buffer(
            {.size = std::uint64_t{words} * 4, .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_SOURCE, .debug_name = "palette copy"});
        struct CopyPush
        {
            std::uint32_t source = 0;
            std::uint32_t source_first = 0;
            std::uint32_t destination = 0;
            std::uint32_t count = 0;
        };
        run<QueueType::COMPUTE>([&](ComputeRecorder& recorder) {
            recorder.bind_pipeline(m_copy_pipeline->handle());
            recorder.push_constants(
                CopyPush{.source = location.buffer_index.value(), .source_first = location.first_float, .destination = copy->bindless_index().value(), .count = words});
            recorder.dispatch((words + 63U) / 64U);
        });
        return read_buffer<AffineMatrix>(*copy, location.joint_count, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
    }

    /// One frame as an application makes it (the CPU-adapted characters' probes cast before): the update, the resolver's pass
    /// on the graphics queue (waiting for the world's last step, signaling the frame), the world's step waiting for the frame.
    auto adaptive_frame(std::uint64_t number) -> AnimationFrameReport
    {
        const AnimationFrameReport report = m_system->update({.time = static_cast<double>(number) * STEP, .delta_seconds = STEP, .frame = number});
        m_frame_pool->reset();
        {
            GraphicsRecorder recorder{*m_frame_commands};
            m_resolver->prepare(recorder);
            m_resolver->record(recorder);
        }
        ++m_frame_value;
        const std::array command_buffers{m_frame_commands->handle()};
        const std::array waits{m_probes != nullptr ? m_probes->results_ready() : TimelineSemaphoreWait{}};
        const std::array signals{TimelineSemaphoreSignal{.semaphore = m_frames->handle(), .value = m_frame_value}};
        const std::array batches{SubmitDescription{.command_buffers = command_buffers,
                                                   .timeline_waits = std::span{waits}.first(m_probes != nullptr && waits[0].value > 0 ? 1U : 0U),
                                                   .timeline_signals = signals}};
        m_device->queue(QueueType::GRAPHICS).submit(batches);
        EXPECT_EQ(m_frames->wait(m_frame_value), WaitStatus::SIGNALED);
        if (m_probes != nullptr)
        {
            m_probes->before_step(m_frames->handle(), m_frame_value);
        }
        m_world->step(STEP);
        return report;
    }

    void make_frames()
    {
        m_frames = m_device->create_timeline_semaphore({.debug_name = "frames"});
        m_frame_pool = m_device->create_command_pool({.queue_type = QueueType::GRAPHICS, .debug_name = "frames"});
        m_frame_commands = m_frame_pool->allocate(CommandBufferLevel::PRIMARY, "frame");
        m_copy_module = m_device->create_shader_module(gfx::tests::animation_physics_shaders::copy_words_comp);
        m_copy_pipeline = m_device->create_compute_pipeline({.shader = m_copy_module->handle(), .debug_name = "copy words"});
    }

    std::unique_ptr<physics::PhysicsWorld> m_world{};
    std::vector<std::unique_ptr<physics::RigidBody>> m_world_bodies{};
    std::vector<std::unique_ptr<physics::Collider>> m_world_colliders{};
    std::unique_ptr<GpuGroundProbes> m_probes{};
    std::unique_ptr<TimelineSemaphore> m_frames{};
    std::unique_ptr<CommandPool> m_frame_pool{};
    std::unique_ptr<CommandBuffer> m_frame_commands{};
    std::unique_ptr<ShaderModule> m_copy_module{};
    std::shared_ptr<ComputePipeline> m_copy_pipeline{};
    std::uint64_t m_frame_value = 0;
};

TEST_P(GpuAdaptiveTest, CharactersAdaptedOnTheGpuAreTheCpusWithinRounding)
{
    // Both walk at 1 m/s along +z over the floor, a step and a ramp, with the same graph, rig and settings (results never
    // reused: every probe cast each frame on both sides).
    make_library(200);
    make_world();
    make_frames();
    m_resolver = std::make_unique<GpuAnimationResolver>(*m_device, m_library, GpuAnimationResolverDescription{.maximum_characters = 8, .adaptive_characters = 4});
    m_system = std::make_unique<AnimationSystem>(m_library);
    m_system->attach_gpu_resolver(m_resolver.get());
    m_probes = std::make_unique<GpuGroundProbes>(*m_resolver, *m_world);
    EXPECT_TRUE(m_resolver->adapts_on_gpu());
    const ProceduralPosePipeline pipeline{HUMANOID_RIG, {.reuse_distance = 0.0F}};
    for (int index = 0; index < 2; ++index)
    {
        m_characters.push_back(m_system->create_character({.graph = m_graph, .skeleton = m_skeleton, .clips = m_clips, .mesh = m_four, .procedural = &pipeline}));
        m_characters.back().set_parameter("speed"_parameter, 0.5F);
    }
    Character& reference = m_characters[0];
    Character& adapted = m_characters[1];
    reference.set_override(ExecutionChoice{.joints = JointSource::CPU_EVALUATION, .skinning = SkinningPath::GPU_VERTEX});
    adapted.set_override(ExecutionChoice{.joints = JointSource::GPU_EVALUATION, .skinning = SkinningPath::GPU_VERTEX});
    const PhysicsGroundProbe cpu_probe{*m_world, {.engine = physics::QueryEngine::BACKEND}};
    float worst = 0.0F;
    std::uint32_t sensitive = 0;
    std::vector<ProceduralOutput> reference_outputs;
    std::uint32_t outputs_compared = 0;
    std::uint32_t grounded = 0;
    for (std::uint64_t number = 0; number < 240; ++number)
    {
        // The CPU's probes from where the characters stood last frame (the GPU wrote its own then), then the characters moved.
        if (number > 0)
        {
            m_system->run_probes(&cpu_probe);
        }
        const Transform world{.position = {.z = static_cast<float>(number) * STEP}};
        for (Character* character : {&reference, &adapted})
        {
            character->set_world_transform(world);
            character->set_motion({.velocity = {.z = 1.0F}});
        }
        const AnimationFrameReport report = adaptive_frame(number);
        ASSERT_EQ(report.gpu_evaluated, 1U) << "frame " << number;
        EXPECT_EQ(report.adapted, 2U);
        EXPECT_EQ(m_resolver->statistics().characters_adapted, 1U);
        const std::vector<AffineMatrix> gpu = gpu_palette(m_resolver->palette_of(adapted.handle()));
        ASSERT_EQ(gpu.size(), reference.palette().size());
        float largest = 0.0F;
        for (std::size_t entry = 0; entry < gpu.size(); ++entry)
        {
            for (std::size_t row = 0; row < 3; ++row)
            {
                const Vector4 difference = gpu[entry].rows[row] - reference.palette()[entry].rows[row];
                largest = std::max({largest, std::abs(difference.x), std::abs(difference.y), std::abs(difference.z), std::abs(difference.w)});
            }
        }
        worst = std::max(worst, largest);
        sensitive += largest > ADAPT_TYPICAL ? 1U : 0U;
        ASSERT_LE(largest, ADAPT_TOLERANCE) << "frame " << number;

        // What the GPU's adaptive layers did, read back two frames later (two frames in flight), as the CPU's did.
        reference_outputs.push_back(reference.procedural_output());
        if (number >= 2)
        {
            const ProceduralOutput gpu_output = adapted.procedural_output();
            const ProceduralOutput& cpu_output = reference_outputs[number - 2];
            EXPECT_NEAR(gpu_output.pelvis_offset, cpu_output.pelvis_offset, 1.0e-4F) << "frame " << number;
            EXPECT_EQ(gpu_output.feet_on_ground, cpu_output.feet_on_ground) << "frame " << number;
            EXPECT_EQ(gpu_output.feet_planted, cpu_output.feet_planted) << "frame " << number;
            EXPECT_EQ(gpu_output.stair, cpu_output.stair) << "frame " << number;
            grounded += gpu_output.feet_on_ground == 2 ? 1U : 0U;
            ++outputs_compared;
        }
    }
    EXPECT_GT(grounded, 200U) << "both feet found the ground";
    EXPECT_LE(sensitive, 12U) << "frames past " << ADAPT_TYPICAL << " (nearly straight legs)";
    std::println("{}: adapted on the GPU within {:.3g} of the CPU's palettes over 240 frames ({} past {:.0e}; {} outputs compared)",
                 physical_device().properties().name, worst, sensitive, ADAPT_TYPICAL, outputs_compared);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(GpuAdaptiveTest, WithoutAGpuWorldAdaptiveCharactersStayOnTheCpu)
{
    // No probes connected: an adaptive character is evaluated on the CPU (its pose is needed there); a CPU world is refused.
    make_library(64);
    m_resolver = std::make_unique<GpuAnimationResolver>(*m_device, m_library, GpuAnimationResolverDescription{.maximum_characters = 4, .adaptive_characters = 2});
    m_system = std::make_unique<AnimationSystem>(m_library);
    m_system->attach_gpu_resolver(m_resolver.get());
    const ProceduralPosePipeline pipeline{HUMANOID_RIG};
    m_characters.push_back(m_system->create_character({.graph = m_graph, .skeleton = m_skeleton, .clips = m_clips, .mesh = m_four, .procedural = &pipeline}));
    EXPECT_FALSE(m_resolver->adapts_on_gpu());
    const AnimationFrameReport report = frame(0);
    EXPECT_EQ(report.gpu_evaluated, 0U);
    EXPECT_EQ(report.evaluated, 1U);
    const std::unique_ptr<physics::PhysicsWorld> cpu_world = physics::create_physics_world({}, physics::PhysicsBackendKind::REFERENCE);
    EXPECT_THROW(GpuGroundProbes(*m_resolver, *cpu_world), AnimationError);
    GpuAnimationResolver without{*m_device, m_library, {.maximum_characters = 4}};
    make_world();
    EXPECT_THROW(GpuGroundProbes(without, *m_world), AnimationError);
}

INSTANTIATE_TEST_SUITE_P(Gpu, GpuAdaptiveTest, testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

} // namespace
