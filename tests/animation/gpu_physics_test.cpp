// Adaptive movement (AG4) and ragdolls (AG5) on the GPU, on every GPU of the machine with the Vulkan validation layers: a
// character adapted to the ground by the GPU resolver's evaluation pass — its probes written from its final pose, answered by
// a GPU XPBD world's query batch at the end of the next step, read by the next pass — against a character adapted on the CPU
// over the same world (its probes cast by the world's own queries between steps): the same palettes within rounding while
// they walk over a step, a ramp and the floor, the same outputs read back frames later; refusals without a GPU world. A
// ragdoll driven through the world's body feed — kinematic bodies following the GPU-evaluated pose, then dynamic where they
// are, their states blended into the shown pose — against a ragdoll driven by the CPU's code over the same world. An active
// ragdoll's muscles run by the evaluation pass (AG6) against ActiveRagdollController computing from the same bodies' states;
// random hits never break a GPU active ragdoll.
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

/// Kinematic ragdoll bodies following the same animation through the CPU's edits and through the GPU's feed (the same targets
/// within rounding, 12 m apart), and palettes of a GPU ragdoll's shown pose against the CPU's reconstruction from its bodies'
/// states (exported on the GPU, read back on the CPU: origins from centers on either side).
constexpr float FOLLOW_TOLERANCE = 1.0e-4F;
constexpr float RAGDOLL_TOLERANCE = 1.0e-4F;

/// Muscle torques and forces of the GPU's active ragdolls against ActiveRagdollController's from the same states: GPU inverses,
/// arc tangents and square roots in the gains and errors, relative to the larger of the torque and 1 N·m.
constexpr float MUSCLE_TOLERANCE = 2.0e-3F;

/// The active ragdolls' settings of the tests: muscles at 3 Hz, the root assist carrying and turning the body.
constexpr ActiveRagdollDescription ACTIVE_DESCRIPTION{.root_assist_force = 1500.0F, .root_assist_torque = 400.0F};

/// The test humanoid's twelve ragdoll parts.
auto
humanoid_parts() -> std::vector<RagdollPartDescription>
{
    return humanoid_ragdoll_parts(0, 1, 3, 5, {7, 8, 9}, {11, 12, 13}, {14, 15, 16}, {18, 19, 20});
}

class GpuAdaptiveTest : public gfx::tests::AnimationGpuTest
{
protected:
    void release_device_objects() override
    {
        m_probes.reset();
        m_feed.reset();
        m_reference_ragdoll.reset();
        m_driven_ragdoll.reset();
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

    /// Words [@p first, @p first + @p count) of bindless storage buffer @p buffer.
    auto read_words(std::uint32_t buffer,
                    std::uint32_t first,
                    std::uint32_t count) -> std::vector<std::uint32_t>
    {
        std::unique_ptr<Buffer> copy = m_device->create_buffer(
            {.size = std::uint64_t{count} * 4, .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_SOURCE, .debug_name = "words copy"});
        struct CopyPush
        {
            std::uint32_t source = 0;
            std::uint32_t source_first = 0;
            std::uint32_t destination = 0;
            std::uint32_t count = 0;
        };
        run<QueueType::COMPUTE>([&](ComputeRecorder& recorder) {
            recorder.bind_pipeline(m_copy_pipeline->handle());
            recorder.push_constants(CopyPush{.source = buffer, .source_first = first, .destination = copy->bindless_index().value(), .count = count});
            recorder.dispatch((count + 63U) / 64U);
        });
        return read_buffer<std::uint32_t>(*copy, count, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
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

    /// One frame as an application makes it (the CPU-adapted characters' probes cast before): the update, then submit_frame().
    auto adaptive_frame(std::uint64_t number) -> AnimationFrameReport
    {
        const AnimationFrameReport report = update(number);
        submit_frame();
        return report;
    }

    /// The system's update of frame @p number.
    auto update(std::uint64_t number) -> AnimationFrameReport
    {
        return m_system->update({.time = static_cast<double>(number) * STEP, .delta_seconds = STEP, .frame = number});
    }

    /// The resolver's pass on the graphics queue (waiting for the world's last step, signaling the frame), the world's step
    /// waiting for the frame.
    void submit_frame()
    {
        m_frame_pool->reset();
        {
            GraphicsRecorder recorder{*m_frame_commands};
            m_resolver->prepare(recorder);
            m_resolver->record(recorder);
        }
        ++m_frame_value;
        const std::array command_buffers{m_frame_commands->handle()};
        const std::array waits{m_probes != nullptr ? m_probes->results_ready() : m_feed != nullptr ? m_feed->results_ready() : TimelineSemaphoreWait{}};
        const std::array signals{TimelineSemaphoreSignal{.semaphore = m_frames->handle(), .value = m_frame_value}};
        const std::array batches{SubmitDescription{.command_buffers = command_buffers,
                                                   .timeline_waits = std::span{waits}.first(waits[0].value > 0 ? 1U : 0U),
                                                   .timeline_signals = signals}};
        m_device->queue(QueueType::GRAPHICS).submit(batches);
        EXPECT_EQ(m_frames->wait(m_frame_value), WaitStatus::SIGNALED);
        if (m_probes != nullptr)
        {
            m_probes->before_step(m_frames->handle(), m_frame_value);
        }
        if (m_feed != nullptr)
        {
            m_feed->before_step(m_frames->handle(), m_frame_value);
        }
        m_world->step(STEP);
    }

    /// The largest difference of two palettes' elements.
    static auto largest_difference(std::span<const AffineMatrix> first,
                                   std::span<const AffineMatrix> second) -> float
    {
        float largest = 0.0F;
        for (std::size_t entry = 0; entry < first.size(); ++entry)
        {
            for (std::size_t row = 0; row < 3; ++row)
            {
                const Vector4 difference = first[entry].rows[row] - second[entry].rows[row];
                largest = std::max({largest, std::abs(difference.x), std::abs(difference.y), std::abs(difference.z), std::abs(difference.w)});
            }
        }
        return largest;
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
    std::unique_ptr<GpuRagdollFeed> m_feed{};
    std::optional<RagdollInstance> m_reference_ragdoll{};
    std::optional<RagdollInstance> m_driven_ragdoll{};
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

TEST_P(GpuAdaptiveTest, RagdollsFollowTheGpuPoseAndAreShownFromTheirBodies)
{
    // Two characters playing the same graph 12 m apart: the reference evaluated on the CPU, its ragdoll driven by the CPU's code
    // (RagdollInstance::follow(), activate(), read_pose(), RagdollBlendController::blend()); the other evaluated on the GPU, its
    // ragdoll driven through the feed. While they follow: the same bodies' poses (12 m apart). Activated at ACTIVATION, the
    // GPU-evaluated character's shown pose is the CPU's reconstruction from its bodies' states within rounding every frame;
    // both ragdolls fall to the floor.
    constexpr std::uint64_t ACTIVATION = 30;
    constexpr std::uint64_t FRAMES = 200;
    make_library(64);
    make_world();
    make_frames();
    m_resolver = std::make_unique<GpuAnimationResolver>(*m_device, m_library, GpuAnimationResolverDescription{.maximum_characters = 8, .ragdoll_parts = 32});
    m_system = std::make_unique<AnimationSystem>(m_library);
    m_system->attach_gpu_resolver(m_resolver.get());
    m_feed = std::make_unique<GpuRagdollFeed>(*m_resolver, *m_world);
    const Transform reference_world{.position = {.x = -6.0F}};
    const Transform driven_world{.position = {.x = 6.0F}};
    for (const Transform& world : {reference_world, driven_world})
    {
        m_characters.push_back(m_system->create_character({.graph = m_graph, .skeleton = m_skeleton, .clips = m_clips, .mesh = m_four, .world = world}));
        m_characters.back().set_parameter("speed"_parameter, 0.5F);
    }
    Character& reference = m_characters[0];
    Character& driven = m_characters[1];
    reference.set_override(ExecutionChoice{.joints = JointSource::CPU_EVALUATION, .skinning = SkinningPath::GPU_VERTEX});
    driven.set_override(ExecutionChoice{.joints = JointSource::GPU_EVALUATION, .skinning = SkinningPath::GPU_VERTEX});

    // The ragdolls at the rest pose, kinematic.
    const SkeletonView skeleton = m_library.skeleton(m_skeleton);
    const SkinView skin = m_library.skin(m_skin);
    const std::vector<RagdollPartDescription> parts = humanoid_parts();
    const RagdollProfile profile{.parts = parts};
    m_reference_ragdoll.emplace(RagdollBuilder::build(*m_world, skeleton, profile, skeleton.rest_pose(), reference_world));
    m_driven_ragdoll.emplace(RagdollBuilder::build(*m_world, skeleton, profile, skeleton.rest_pose(), driven_world));
    ASSERT_TRUE(m_feed->add(driven.handle(), *m_driven_ragdoll));
    RagdollBlendController reference_blend;
    RagdollBlendController driven_blend;
    std::vector<SoaJointTransform> previous(skeleton.rest_pose().begin(), skeleton.rest_pose().end());
    std::vector<SoaJointTransform> ragdoll_pose(previous.size());
    std::vector<SoaJointTransform> shown(previous.size());
    std::vector<AffineMatrix> model(skeleton.joint_count());
    float worst_follow = 0.0F;
    float worst_shown = 0.0F;
    float standing = 0.0F;
    std::uint32_t shown_compared = 0;
    for (std::uint64_t number = 0; number < FRAMES; ++number)
    {
        if (number == ACTIVATION)
        {
            // Both dynamic: the CPU's at the pose and velocity of the animation's last frame, the GPU-driven where the feed
            // moved its bodies (the same pose), moving as they moved.
            standing = m_driven_ragdoll->body(0).state().pose.position.y;
            m_reference_ragdoll->activate(skeleton, previous, reference_world, reference.local_pose(), reference_world, STEP);
            m_feed->activate(driven.handle(), *m_driven_ragdoll);
            reference_blend.activate();
            driven_blend.activate();
        }
        reference_blend.update(STEP);
        driven_blend.update(STEP);
        m_feed->set_blend(driven.handle(), *m_driven_ragdoll, driven_blend);
        if (number > 0)
        {
            previous.assign(reference.local_pose().begin(), reference.local_pose().end());
        }
        const AnimationFrameReport report = update(number);
        ASSERT_EQ(report.gpu_evaluated, 1U) << "frame " << number;
        const std::span<const SoaJointTransform> animated = reference.local_pose();
        if (!m_reference_ragdoll->simulated())
        {
            m_reference_ragdoll->follow(skeleton, animated, reference_world, STEP);
        }

        // What the GPU shows this frame: the evaluated pose (the reference's within rounding) moved toward the driven ragdoll's
        // bodies as the last step left them.
        std::ranges::copy(animated, ragdoll_pose.begin());
        m_driven_ragdoll->read_pose(skeleton, ragdoll_pose, driven_world);
        driven_blend.blend(skeleton, animated, ragdoll_pose, shown);
        local_to_model(skeleton, shown, model);
        std::vector<AffineMatrix> expected(reference.palette().size());
        skinning_matrices(model, skin, expected);
        submit_frame();
        EXPECT_EQ(m_resolver->statistics().ragdolls_driven, 1U);
        if (number > 0)
        {
            const std::vector<AffineMatrix> gpu = gpu_palette(m_resolver->palette_of(driven.handle()));
            ASSERT_EQ(gpu.size(), expected.size());
            const float largest = largest_difference(gpu, expected);
            worst_shown = std::max(worst_shown, largest);
            ++shown_compared;
            ASSERT_LE(largest, RAGDOLL_TOLERANCE) << "frame " << number << ", blend weight " << driven_blend.weight();
        }

        // Following, the bodies moved by the CPU's edits and by the feed are where the animation put them, 12 m apart.
        if (number < ACTIVATION)
        {
            for (std::uint32_t part = 0; part < m_driven_ragdoll->part_count(); ++part)
            {
                const Transform first = m_reference_ragdoll->body(part).state().pose;
                const Transform second = m_driven_ragdoll->body(part).state().pose;
                const Vector3 offset = second.position - first.position - Vector3{.x = 12.0F};
                const float sign = dot(first.orientation, second.orientation) < 0.0F ? -1.0F : 1.0F;
                const float largest = std::max({std::abs(offset.x), std::abs(offset.y), std::abs(offset.z),
                                                std::abs(first.orientation.x - second.orientation.x * sign), std::abs(first.orientation.y - second.orientation.y * sign),
                                                std::abs(first.orientation.z - second.orientation.z * sign), std::abs(first.orientation.w - second.orientation.w * sign)});
                worst_follow = std::max(worst_follow, largest);
                ASSERT_LE(largest, FOLLOW_TOLERANCE) << "frame " << number << ", part " << part;
            }
        }
    }
    const float reference_lying = m_reference_ragdoll->body(0).state().pose.position.y;
    const float driven_lying = m_driven_ragdoll->body(0).state().pose.position.y;
    EXPECT_LT(driven_lying, standing - 0.3F) << "the GPU-driven ragdoll fell";
    EXPECT_LT(reference_lying, standing - 0.3F) << "the CPU-driven ragdoll fell";
    EXPECT_GT(driven_lying, 0.0F) << "on the floor";
    std::println("{}: ragdolls followed within {:.3g}, shown within {:.3g} over {} frames; pelvis from {:.2f} m to {:.2f} m (CPU-driven {:.2f} m)",
                 physical_device().properties().name, worst_follow, worst_shown, shown_compared, standing, driven_lying, reference_lying);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(GpuAdaptiveTest, GpuRagdollsNeedAGpuWorldAndRoomInTheFeed)
{
    // A CPU world and a resolver without ragdoll parts are refused; a feed too small for a ragdoll says so; the parts are checked.
    make_library(64);
    make_world();
    m_resolver = std::make_unique<GpuAnimationResolver>(*m_device, m_library, GpuAnimationResolverDescription{.maximum_characters = 4, .ragdoll_parts = 8});
    m_system = std::make_unique<AnimationSystem>(m_library);
    m_system->attach_gpu_resolver(m_resolver.get());
    const std::unique_ptr<physics::PhysicsWorld> cpu_world = physics::create_physics_world({}, physics::PhysicsBackendKind::REFERENCE);
    EXPECT_THROW(GpuRagdollFeed(*m_resolver, *cpu_world), AnimationError);
    GpuAnimationResolver without{*m_device, m_library, {.maximum_characters = 4}};
    EXPECT_THROW(GpuRagdollFeed(without, *m_world), AnimationError);
    m_characters.push_back(m_system->create_character({.graph = m_graph, .skeleton = m_skeleton, .clips = m_clips, .mesh = m_four}));
    m_feed = std::make_unique<GpuRagdollFeed>(*m_resolver, *m_world);
    const SkeletonView skeleton = m_library.skeleton(m_skeleton);
    const std::vector<RagdollPartDescription> parts = humanoid_parts();
    m_driven_ragdoll.emplace(RagdollBuilder::build(*m_world, skeleton, {.parts = parts}, skeleton.rest_pose(), {}));
    EXPECT_FALSE(m_feed->add(m_characters[0].handle(), *m_driven_ragdoll)) << "12 parts, room for 8";
    const std::array too_far{GpuRagdollPart{.joint = static_cast<JointIndex>(skeleton.joint_count())}};
    EXPECT_THROW(static_cast<void>(m_resolver->register_ragdoll(m_characters[0].handle(), too_far)), AnimationError);
    const std::array fits{GpuRagdollPart{.joint = 0}, GpuRagdollPart{.joint = 1}};
    EXPECT_TRUE(m_resolver->register_ragdoll(m_characters[0].handle(), fits));
}

TEST_P(GpuAdaptiveTest, ActiveRagdollMusclesAreTheControllersFromTheSameStates)
{
    // One GPU-evaluated character's ragdoll made active on the GPU at ACTIVATION, its torques and forces (the feed's entries)
    // compared every frame with an ActiveRagdollController computing on the CPU from the same bodies' states after the last
    // step and the same animated poses (a CPU-evaluated character playing the same graph); it stays up (the root assist).
    constexpr std::uint64_t ACTIVATION = 10;
    constexpr std::uint64_t FRAMES = 150;
    make_library(64);
    make_world();
    make_frames();
    m_resolver = std::make_unique<GpuAnimationResolver>(*m_device, m_library, GpuAnimationResolverDescription{.maximum_characters = 8, .ragdoll_parts = 32});
    m_system = std::make_unique<AnimationSystem>(m_library);
    m_system->attach_gpu_resolver(m_resolver.get());
    m_feed = std::make_unique<GpuRagdollFeed>(*m_resolver, *m_world);
    const Transform world{.position = {.x = 6.0F}};
    for (int index = 0; index < 2; ++index)
    {
        m_characters.push_back(m_system->create_character({.graph = m_graph, .skeleton = m_skeleton, .clips = m_clips, .mesh = m_four, .world = world}));
        m_characters.back().set_parameter("speed"_parameter, 0.5F);
    }
    Character& reference = m_characters[0];
    Character& driven = m_characters[1];
    reference.set_override(ExecutionChoice{.joints = JointSource::CPU_EVALUATION, .skinning = SkinningPath::GPU_VERTEX});
    driven.set_override(ExecutionChoice{.joints = JointSource::GPU_EVALUATION, .skinning = SkinningPath::GPU_VERTEX});
    const SkeletonView skeleton = m_library.skeleton(m_skeleton);
    const std::vector<RagdollPartDescription> parts = humanoid_parts();
    m_driven_ragdoll.emplace(RagdollBuilder::build(*m_world, skeleton, {.parts = parts}, skeleton.rest_pose(), world));
    ASSERT_TRUE(m_feed->add(driven.handle(), *m_driven_ragdoll));
    GpuActiveRagdoll active{*m_feed, driven.handle(), *m_driven_ragdoll, skeleton, ACTIVE_DESCRIPTION};
    ActiveRagdollController controller{*m_driven_ragdoll, skeleton, ACTIVE_DESCRIPTION};
    std::vector<SoaJointTransform> previous(skeleton.rest_pose().begin(), skeleton.rest_pose().end());
    const std::uint32_t entries = m_resolver->feed_buffers().entries->bindless_index().value();
    const std::uint32_t part_count = m_driven_ragdoll->part_count();
    float worst = 0.0F;
    float largest_torque = 0.0F;
    std::uint32_t compared = 0;
    for (std::uint64_t number = 0; number < FRAMES; ++number)
    {
        if (number == ACTIVATION)
        {
            m_feed->activate(driven.handle(), *m_driven_ragdoll);
        }
        active.update(STEP);
        if (number > 0)
        {
            previous.assign(reference.local_pose().begin(), reference.local_pose().end());
        }
        const AnimationFrameReport report = update(number);
        ASSERT_EQ(report.gpu_evaluated, 1U) << "frame " << number;
        // The controller from the states the GPU reads this frame (after the last step), not applied.
        const bool simulated_before = m_driven_ragdoll->simulated() && number > ACTIVATION;
        if (simulated_before)
        {
            controller.compute(previous, reference.local_pose(), world, STEP);
        }
        submit_frame();
        if (!simulated_before)
        {
            continue;
        }
        EXPECT_EQ(m_resolver->statistics().ragdolls_active, 1U);
        const std::vector<std::uint32_t> words = read_words(entries, 4, part_count * 32U);
        for (std::uint32_t part = 0; part < part_count; ++part)
        {
            const std::uint32_t* entry = words.data() + std::size_t{part} * 32U;
            const bool forces = (entry[1] & 2U) != 0;
            const Vector3 gpu_force = forces ? Vector3{std::bit_cast<float>(entry[16]), std::bit_cast<float>(entry[17]), std::bit_cast<float>(entry[18])} : Vector3{};
            const Vector3 gpu_torque = forces ? Vector3{std::bit_cast<float>(entry[20]), std::bit_cast<float>(entry[21]), std::bit_cast<float>(entry[22])} : Vector3{};
            const Vector3 cpu_torque = controller.torque(part);
            const Vector3 cpu_force = controller.force(part);
            const float torque_error = length(gpu_torque - cpu_torque) / std::max(length(cpu_torque), 1.0F);
            const float force_error = length(gpu_force - cpu_force) / std::max(length(cpu_force), 1.0F);
            worst = std::max({worst, torque_error, force_error});
            largest_torque = std::max(largest_torque, length(cpu_torque));
            ASSERT_LE(torque_error, MUSCLE_TOLERANCE) << "frame " << number << ", part " << part << ": GPU " << gpu_torque.x << ' ' << gpu_torque.y << ' '
                                                      << gpu_torque.z << ", CPU " << cpu_torque.x << ' ' << cpu_torque.y << ' ' << cpu_torque.z;
            ASSERT_LE(force_error, MUSCLE_TOLERANCE) << "frame " << number << ", part " << part;
        }
        ++compared;
    }
    const float pelvis = m_driven_ragdoll->body(0).state().pose.position.y;
    EXPECT_GT(compared, 100U);
    EXPECT_GT(largest_torque, 1.0F) << "the muscles worked";
    EXPECT_GT(pelvis, 0.6F) << "the root assist kept it up";
    EXPECT_TRUE(active.report().valid);
    EXPECT_FALSE(active.report().fallen);
    std::println("{}: GPU muscles within {:.3g} (relative) of the controller's over {} frames (torques up to {:.1f} N·m); pelvis at {:.2f} m",
                 physical_device().properties().name, worst, compared, largest_torque, pelvis);
    EXPECT_TRUE(take_validation_messages().empty());
}

TEST_P(GpuAdaptiveTest, RandomHitsNeverBreakAGpuActiveRagdoll)
{
    // An active ragdoll on the GPU hit every 12 frames by 40 to 160 N·s on random parts for 4 s (as the CPU's test): its bodies
    // stay finite, above the floor, never reset, and between hits spin no faster than three times the clamp (the step a hit lands
    // in moves as the impulse makes it; the guard slows parts from the next).
    constexpr std::uint64_t FRAMES = 240;
    make_library(64);
    make_world();
    make_frames();
    m_resolver = std::make_unique<GpuAnimationResolver>(*m_device, m_library, GpuAnimationResolverDescription{.maximum_characters = 8, .ragdoll_parts = 32});
    m_system = std::make_unique<AnimationSystem>(m_library);
    m_system->attach_gpu_resolver(m_resolver.get());
    m_feed = std::make_unique<GpuRagdollFeed>(*m_resolver, *m_world);
    const Transform world{.position = {.x = 6.0F}};
    m_characters.push_back(m_system->create_character({.graph = m_graph, .skeleton = m_skeleton, .clips = m_clips, .mesh = m_four, .world = world}));
    Character& driven = m_characters[0];
    driven.set_override(ExecutionChoice{.joints = JointSource::GPU_EVALUATION, .skinning = SkinningPath::GPU_VERTEX});
    const SkeletonView skeleton = m_library.skeleton(m_skeleton);
    const std::vector<RagdollPartDescription> parts = humanoid_parts();
    m_driven_ragdoll.emplace(RagdollBuilder::build(*m_world, skeleton, {.parts = parts}, skeleton.rest_pose(), world));
    ASSERT_TRUE(m_feed->add(driven.handle(), *m_driven_ragdoll));
    GpuActiveRagdoll active{*m_feed, driven.handle(), *m_driven_ragdoll, skeleton, ACTIVE_DESCRIPTION};
    std::mt19937 generator{17};
    std::uniform_int_distribution<std::uint32_t> part_of{0, m_driven_ragdoll->part_count() - 1};
    std::uniform_real_distribution<float> unit{-1.0F, 1.0F};
    std::uniform_real_distribution<float> strength{40.0F, 160.0F};
    float fastest = 0.0F;
    std::uint32_t hits = 0;
    bool reset = false;
    for (std::uint64_t number = 0; number < FRAMES; ++number)
    {
        if (number == 5)
        {
            m_feed->activate(driven.handle(), *m_driven_ragdoll);
        }
        if (number > 10 && number % 12 == 0)
        {
            const std::uint32_t part = part_of(generator);
            const Vector3 direction = normalized(Vector3{unit(generator), unit(generator) * 0.3F, unit(generator)});
            const Vector3 point = m_driven_ragdoll->body(part).state().pose.position;
            static_cast<void>(active.hit(part, point, direction * strength(generator)));
            ++hits;
        }
        active.update(STEP);
        static_cast<void>(update(number));
        submit_frame();
        reset = reset || active.report().reset;
        for (std::uint32_t part = 0; part < m_driven_ragdoll->part_count(); ++part)
        {
            const physics::RigidBodyState state = m_driven_ragdoll->body(part).state();
            ASSERT_TRUE(std::isfinite(state.pose.position.x) && std::isfinite(state.pose.position.y) && std::isfinite(state.pose.position.z))
                << "frame " << number << ", part " << part;
            if (number % 12 != 0)
            {
                fastest = std::max(fastest, length(state.angular_velocity));
            }
            ASSERT_GT(state.pose.position.y, -0.5F) << "frame " << number << ", part " << part << " fell through the floor";
        }
    }
    EXPECT_GT(hits, 15U);
    EXPECT_FALSE(reset) << "a guard reset the ragdoll";
    EXPECT_LT(fastest, (ACTIVE_DESCRIPTION.maximum_angular_speed + 1.0F) * 3.0F);
    std::println("{}: {} hits, fastest part {:.1f} rad/s, {}", physical_device().properties().name, hits, fastest,
                 active.mode() == RagdollMode::PASSIVE ? "fell (limp)" : "standing");
    EXPECT_TRUE(take_validation_messages().empty());
}

INSTANTIATE_TEST_SUITE_P(Gpu, GpuAdaptiveTest, testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

} // namespace
