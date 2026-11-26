// GPU pose evaluation (AG0) on every GPU of the machine, with the Vulkan validation layers: characters whose graphs are
// evaluated by the GPU resolver's evaluation pass — clips sampled (exact, quantized, step, linear, cubic, additive), blend
// spaces in one and two dimensions, masked override layers, additive layers and nodes, crossfades, pose snapshots,
// inertialization from the state machines' histories kept on the GPU (AG1) — give the CPU reference's palettes within a
// measured tolerance (the GPU's square roots, divisions and transcendental functions are not correctly rounded), and their
// vertices skinned by the skinning pass the CPU's within the same; clips reloaded from disk are made again; the default policy
// chooses the GPU unless the pose is read on the CPU; a measurement of a crowd (printed, not judged).
#include "gpu_test_support.hpp"

import gfx.core.jobs;
import gfx.tests.animation_shaders;

namespace
{

using namespace gfx;
using namespace gfx::animation;
using namespace gfx::animation::literals;

/// Every node kind the evaluation pass runs, in a state machine: moving (a 1D blend space with a masked override layer and an
/// additive layer, under an additive node) crossfades into a 2D blend space, which crossfades into a pose snapshot; back to
/// moving by inertialization.
constexpr AnimationGraphDefinition EVERY_NODE = make_animation_graph([](GraphBuilder& graph) {
    const GraphIndex speed = graph.float_parameter("speed");
    const GraphIndex aim = graph.float_parameter("aim");
    const GraphIndex lean = graph.float_parameter("lean");
    const GraphIndex x = graph.float_parameter("x");
    const GraphIndex y = graph.float_parameter("y");
    const GraphIndex go = graph.trigger_parameter("go");
    const GraphIndex back = graph.trigger_parameter("back");
    const GraphIndex upper = graph.mask("upper", {{.joint = "spine_02", .weight = 0.7F}});
    const GraphIndex move = graph.blend_space_1d(speed, {{0.0F, graph.clip("slow")}, {1.0F, graph.clip("fast")}, {2.0F, graph.clip("exact")}});
    const GraphIndex layered = graph.layers(move, {{.node = graph.clip("aim"), .parameter = aim, .mask = upper},
                                                   {.node = graph.clip("delta"), .weight = 0.6F, .mode = LayerBlendMode::ADDITIVE}});
    const GraphIndex leaning = graph.additive(layered, graph.clip("lean"), lean);
    const GraphIndex plane =
        graph.blend_space_2d(x, y, {{0.0F, 0.0F, graph.clip("plane_a")}, {1.0F, 0.0F, graph.clip("plane_b")}, {0.0F, 1.0F, graph.clip("plane_c")}});
    const std::array on_go{when_triggered(go)};
    const std::array on_back{when_triggered(back)};
    return graph.state_machine("root", {{"moving", leaning}, {"plane", plane}, {"still", graph.pose_snapshot()}},
                               {{.from = "moving", .to = "plane", .conditions = on_go, .duration = 0.5F},
                                {.from = "plane", .to = "still", .conditions = on_go, .duration = 0.4F, .curve = BlendCurve::LINEAR},
                                {.from = "still", .to = "moving", .conditions = on_back, .duration = 0.3F, .blend = TransitionBlend::INERTIALIZATION}});
});
static_assert(graph_problems(EVERY_NODE, std::span<GraphProblemRecord>{}) == 0);

/// A clip with keys at uneven times: translations (linear), a scale (step), rotations (step, linear and cubic) stored as
/// @p encoding says (cubic tracks stay exact).
auto
keyed_clip(const SkeletonView& skeleton,
           std::string_view name,
           float duration,
           KeyEncoding encoding,
           float phase) -> AnimationClip
{
    constexpr int KEYS = 7;
    std::vector<float> times;
    std::vector<float> pelvis;
    std::vector<float> thigh;
    std::vector<float> head_scale;
    std::vector<float> stepped;
    std::vector<float> linear;
    std::vector<float> cubic;
    for (int key = 0; key < KEYS; ++key)
    {
        const float fraction = std::pow(static_cast<float>(key) / static_cast<float>(KEYS - 1), 1.3F);
        const float angle = fraction * 6.2831853F + phase;
        times.push_back(fraction * duration);
        pelvis.insert(pelvis.end(), {0.1F * std::sin(angle), 1.0F + 0.05F * std::cos(angle), 0.02F * static_cast<float>(key)});
        thigh.insert(thigh.end(), {0.1F + 0.03F * std::sin(2.0F * angle), -0.05F, 0.01F * std::cos(angle)});
        head_scale.insert(head_scale.end(), {1.0F + 0.1F * static_cast<float>(key % 3), 1.0F, 1.0F - 0.05F * static_cast<float>(key % 2)});
        const auto rotation = [&](Vector3 axis, float size) {
            const Quaternion value = Quaternion::from_axis_angle(normalized(axis), size * std::sin(angle));
            return std::array{value.x, value.y, value.z, value.w};
        };
        const std::array step_value = rotation({.x = 1.0F, .y = 0.2F}, 0.4F);
        stepped.insert(stepped.end(), step_value.begin(), step_value.end());
        const std::array linear_value = rotation({.x = 0.3F, .y = 1.0F, .z = 0.5F}, 1.1F);
        linear.insert(linear.end(), linear_value.begin(), linear_value.end());
        const std::array cubic_value = rotation({.x = 0.4F, .z = 1.0F}, 0.8F);
        const std::array in_tangent{0.05F * std::cos(angle), -0.1F, 0.02F, 0.01F};
        const std::array out_tangent{-0.03F, 0.08F * std::sin(angle), 0.04F, -0.02F};
        cubic.insert(cubic.end(), in_tangent.begin(), in_tangent.end());
        cubic.insert(cubic.end(), cubic_value.begin(), cubic_value.end());
        cubic.insert(cubic.end(), out_tangent.begin(), out_tangent.end());
    }
    const std::array tracks{
        ClipTrackDescription{.target = TrackTarget::TRANSLATION, .target_index = 0, .times = times, .values = pelvis},
        ClipTrackDescription{.target = TrackTarget::TRANSLATION, .target_index = 14, .times = times, .values = thigh},
        ClipTrackDescription{.target = TrackTarget::SCALE, .target_index = 5, .interpolation = Interpolation::STEP, .times = times, .values = head_scale},
        ClipTrackDescription{.target = TrackTarget::ROTATION, .target_index = 2, .interpolation = Interpolation::STEP, .times = times, .values = stepped},
        ClipTrackDescription{.target = TrackTarget::ROTATION, .target_index = 11, .times = times, .values = linear},
        ClipTrackDescription{.target = TrackTarget::ROTATION, .target_index = 7, .interpolation = Interpolation::CUBIC_SPLINE, .times = times, .values = cubic},
    };
    return AnimationClip{skeleton, {.name = name, .duration = duration, .tracks = tracks, .encoding = encoding}};
}

class GpuEvaluationTest : public gfx::tests::AnimationGpuTest
{
protected:
    /// The library of AnimationGpuTest plus the clips and graph of EVERY_NODE.
    void make_every_node_library()
    {
        make_library(300);
        const SkeletonView skeleton = m_library.skeleton(m_skeleton);
        const ClipHandle exact = m_library.add_clip(keyed_clip(skeleton, "exact", 1.1F, KeyEncoding::EXACT, 0.0F));
        const ClipHandle quantized = m_library.add_clip(keyed_clip(skeleton, "quantized", 0.9F, KeyEncoding::QUANTIZED, 1.0F));
        const ClipHandle aim = m_library.add_clip(keyed_clip(skeleton, "aim", 1.7F, KeyEncoding::QUANTIZED, 2.0F));
        const AnimationClip swing = gfx::tests::swinging_clip(skeleton, "swing", 0.8F);
        const ClipHandle delta = m_library.add_clip(make_additive_clip(swing.view(), skeleton, skeleton.rest_pose()));
        const AnimationClip tilt = keyed_clip(skeleton, "tilt", 1.3F, KeyEncoding::EXACT, 0.5F);
        const ClipHandle lean = m_library.add_clip(make_additive_clip(tilt.view(), skeleton, skeleton.rest_pose()));
        m_every_clips = {ClipSlotBinding{.slot = "slow"_clip_slot, .clip = m_slow},     ClipSlotBinding{.slot = "fast"_clip_slot, .clip = m_fast},
                         ClipSlotBinding{.slot = "exact"_clip_slot, .clip = exact},     ClipSlotBinding{.slot = "aim"_clip_slot, .clip = aim},
                         ClipSlotBinding{.slot = "delta"_clip_slot, .clip = delta},     ClipSlotBinding{.slot = "lean"_clip_slot, .clip = lean},
                         ClipSlotBinding{.slot = "plane_a"_clip_slot, .clip = quantized}, ClipSlotBinding{.slot = "plane_b"_clip_slot, .clip = exact},
                         ClipSlotBinding{.slot = "plane_c"_clip_slot, .clip = m_fast}};
        m_every_graph = m_library.add_graph(AnimationGraph{EVERY_NODE});
        m_copy_module = m_device->create_shader_module(gfx::tests::animation_shaders::copy_words_comp);
        m_copy_pipeline = m_device->create_compute_pipeline({.shader = m_copy_module->handle(), .debug_name = "copy words"});
    }

    /// A character of EVERY_NODE with @p mesh.
    auto add_every_node_character(SkinnedMeshHandle mesh) -> Character&
    {
        m_characters.push_back(m_system->create_character(
            {.graph = m_every_graph, .skeleton = m_skeleton, .clips = m_every_clips, .mesh = mesh, .world = {.position = {.z = 2.0F}}}));
        return m_characters.back();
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

    void release_device_objects() override
    {
        m_copy_pipeline.reset();
        m_copy_module.reset();
        AnimationGpuTest::release_device_objects();
    }

    std::vector<ClipSlotBinding> m_every_clips{};
    AnimationGraphHandle m_every_graph{};
    std::unique_ptr<ShaderModule> m_copy_module{};
    std::shared_ptr<ComputePipeline> m_copy_pipeline{};
};

/// The largest difference between two palettes' elements, and how many elements are equal bit for bit.
struct PaletteDifference
{
    float largest = 0.0F;
    std::size_t equal = 0;
    std::size_t total = 0;
};

auto
palette_difference(std::span<const AffineMatrix> gpu,
                   std::span<const AffineMatrix> cpu) -> PaletteDifference
{
    PaletteDifference difference;
    for (std::size_t entry = 0; entry < std::min(gpu.size(), cpu.size()); ++entry)
    {
        for (std::size_t row = 0; row < 3; ++row)
        {
            const std::array first{gpu[entry].rows[row].x, gpu[entry].rows[row].y, gpu[entry].rows[row].z, gpu[entry].rows[row].w};
            const std::array second{cpu[entry].rows[row].x, cpu[entry].rows[row].y, cpu[entry].rows[row].z, cpu[entry].rows[row].w};
            for (std::size_t element = 0; element < 4; ++element)
            {
                difference.largest = std::max(difference.largest, std::abs(first[element] - second[element]));
                difference.equal += std::bit_cast<std::uint32_t>(first[element]) == std::bit_cast<std::uint32_t>(second[element]) ? 1U : 0U;
                ++difference.total;
            }
        }
    }
    return difference;
}

/// Elements of palettes (meters for translations) and positions skinned from them: what the GPU's evaluation may differ by.
constexpr float PALETTE_TOLERANCE = 2.0e-5F;
constexpr float POSITION_TOLERANCE = 5.0e-5F;

/// Palettes of poses the closed-form solvers (two-bone, look-at) changed: transcendental functions on top of the rest.
constexpr float TWO_BONE_TOLERANCE = 1.0e-4F;

/// Palettes of poses FABRIK changed: its iterations stop on a distance threshold, which the GPU's rounding may cross an
/// iteration earlier or later than the CPU's, and its refinement solves in single precision (the CPU in double).
constexpr float IK_TOLERANCE = 1.0e-3F;

TEST_P(GpuEvaluationTest, PosesOfEveryNodeKindAreTheCpusWithinRounding)
{
    // A CPU reference and two GPU-evaluated characters (a palette for vertex shaders, vertices skinned by the pass) played the
    // same way: blend spaces moving, a crossfade into the 2D blend space, a crossfade into a snapshot, an inertializing
    // transition back (its offsets taken from the history the GPU kept).
    make_every_node_library();
    m_resolver = std::make_unique<GpuAnimationResolver>(*m_device, m_library, GpuAnimationResolverDescription{.maximum_characters = 16});
    m_system = std::make_unique<AnimationSystem>(m_library);
    m_system->attach_gpu_resolver(m_resolver.get());
    Character& reference = add_every_node_character(m_four);
    Character& palette_only = add_every_node_character(m_four);
    Character& skinned = add_every_node_character(m_four);
    reference.set_override(ExecutionChoice{.joints = JointSource::CPU_EVALUATION, .skinning = SkinningPath::GPU_VERTEX});
    palette_only.set_override(ExecutionChoice{.joints = JointSource::GPU_EVALUATION, .skinning = SkinningPath::GPU_VERTEX});
    skinned.set_override(ExecutionChoice{.joints = JointSource::GPU_EVALUATION, .skinning = SkinningPath::GPU_COMPUTE});
    const std::array morph_weights{0.3F};
    std::vector<SoaJointTransform> snapshot;
    PaletteDifference worst;
    float worst_position = 0.0F;
    std::uint32_t compared = 0;
    std::uint32_t fallbacks = 0;
    for (std::uint64_t number = 0; number < 110; ++number)
    {
        const float time = static_cast<float>(number) / 30.0F;
        for (Character* character : {&reference, &palette_only, &skinned})
        {
            character->set_parameter("speed"_parameter, 1.0F + std::sin(time * 1.3F));
            character->set_parameter("aim"_parameter, 0.5F + 0.5F * std::sin(time * 2.1F));
            character->set_parameter("lean"_parameter, 0.5F + 0.4F * std::cos(time * 0.7F));
            character->set_parameter("x"_parameter, 0.5F + 0.5F * std::sin(time * 1.7F));
            character->set_parameter("y"_parameter, 0.5F + 0.5F * std::cos(time * 1.1F));
            character->set_morph_weights(morph_weights);
            if (number == 10 || number == 40)
            {
                character->fire("go"_parameter);
            }
            if (number == 80)
            {
                character->fire("back"_parameter);
            }
            if (number == 38)
            {
                character->store_pose_snapshot(snapshot);
            }
        }
        const AnimationFrameReport report = frame(number, static_cast<double>(time));
        if (number == 37)
        {
            snapshot.assign(reference.local_pose().begin(), reference.local_pose().end());
        }
        fallbacks += report.fallbacks;
        ASSERT_EQ(report.gpu_evaluated, 2U) << "frame " << number;
        EXPECT_EQ(report.evaluated, 1U);
        EXPECT_EQ(m_resolver->statistics().characters_evaluated, 2U);
        EXPECT_EQ(m_resolver->statistics().characters_skinned, 1U);
        const std::vector<AffineMatrix> gpu = gpu_palette(m_resolver->palette_of(palette_only.handle()));
        ASSERT_EQ(gpu.size(), reference.palette().size());
        const PaletteDifference difference = palette_difference(gpu, reference.palette());
        ASSERT_LE(difference.largest, PALETTE_TOLERANCE) << "frame " << number;
        worst.largest = std::max(worst.largest, difference.largest);
        worst.equal += difference.equal;
        worst.total += difference.total;
        const std::vector<SkinnedVertex> outputs = read_buffer<SkinnedVertex>(m_resolver->output_buffer(), m_resolver->output_buffer().size() / sizeof(SkinnedVertex),
                                                                              ResourceState::SHADER_STORAGE_READ);
        const SkinnedOutput output = m_resolver->output_of(skinned.handle());
        const std::vector<SkinnedVertex> expected = expected_vertices(reference.palette(), m_four, morph_weights);
        for (std::size_t vertex = 0; vertex < expected.size(); ++vertex)
        {
            const Vector3 gpu_position = outputs[output.first_vertex + vertex].position;
            const float distance = length(gpu_position - expected[vertex].position);
            worst_position = std::max(worst_position, distance);
            ASSERT_LE(distance, POSITION_TOLERANCE) << "frame " << number << ", vertex " << vertex;
        }
        ++compared;
    }
    EXPECT_EQ(fallbacks, 0U);
    EXPECT_EQ(compared, 110U);
    std::println("{}: {} frames compared, palettes within {:.3g} ({:.1f} % of elements equal bit for bit), positions within {:.3g} m",
                 physical_device().properties().name, compared, worst.largest, 100.0 * static_cast<double>(worst.equal) / static_cast<double>(worst.total),
                 worst_position);
}

TEST_P(GpuEvaluationTest, InverseKinematicsChainsAreTheCpusWithinRounding)
{
    // A CPU reference and a GPU-evaluated character with the same chains (two-bone arm toward a pole, a FABRIK spine with
    // swing-and-twist and hinge limits, a look-at neck and head) and moving targets — reached, out of reach, behind.
    make_every_node_library();
    m_resolver = std::make_unique<GpuAnimationResolver>(*m_device, m_library, GpuAnimationResolverDescription{.maximum_characters = 4});
    m_system = std::make_unique<AnimationSystem>(m_library);
    m_system->attach_gpu_resolver(m_resolver.get());
    FabrikDescription spine{.joints = {0, 1, 2, 3, 4}, .joint_count = 5, .iterations = 12};
    spine.limits[1] = {.kind = JointLimitKind::SWING_TWIST, .axis = {.y = 1.0F}, .minimum = -0.3F, .maximum = 0.3F, .swing = 0.5F};
    spine.limits[3] = {.kind = JointLimitKind::HINGE, .axis = {.x = 1.0F}, .minimum = -0.6F, .maximum = 0.6F};
    const std::array chains{
        InverseKinematicsChain{TwoBoneDescription{.root = 7, .middle = 8, .end = 9, .pole = Vector3{.x = 0.4F, .y = 1.0F, .z = -0.6F}, .softness = 0.03F}},
        InverseKinematicsChain{spine},
        InverseKinematicsChain{LookAtDescription{.joints = {4, 5}, .weights = {0.4F, 1.0F}, .joint_count = 2, .maximum_angle = 1.1F}},
    };
    for (int index = 0; index < 2; ++index)
    {
        m_characters.push_back(m_system->create_character({.graph = m_graph, .skeleton = m_skeleton, .clips = m_clips, .mesh = m_four,
                                                           .world = {.position = {.z = 2.0F}}, .inverse_kinematics = chains}));
        m_characters.back().set_parameter("speed"_parameter, 0.4F);
    }
    Character& reference = m_characters[0];
    Character& evaluated = m_characters[1];
    reference.set_override(ExecutionChoice{.joints = JointSource::CPU_EVALUATION, .skinning = SkinningPath::GPU_VERTEX});
    evaluated.set_override(ExecutionChoice{.joints = JointSource::GPU_EVALUATION, .skinning = SkinningPath::GPU_VERTEX});
    // Each chain alone (its own tolerance), then all three.
    constexpr std::array<std::string_view, 4> NAMES{"two-bone", "FABRIK", "look-at", "all three"};
    constexpr std::array<float, 4> TOLERANCES{TWO_BONE_TOLERANCE, IK_TOLERANCE, TWO_BONE_TOLERANCE, IK_TOLERANCE};
    std::array<float, 4> worst{};
    std::uint32_t different_paths = 0;
    const SkeletonView view = m_library.skeleton(m_skeleton);
    std::vector<AffineMatrix> rest_model(view.joint_count());
    local_to_model(view, view.rest_pose(), rest_model);
    for (std::uint64_t number = 0; number < 4 * 45; ++number)
    {
        const std::size_t active = number / 45;
        const auto chain_weight = [&](std::size_t chain, float weight) { return active == 3 || active == chain ? weight : 0.0F; };
        const float time = static_cast<float>(number) / 30.0F;
        const EffectorTarget hand{.position = {.x = 0.5F + 0.2F * std::cos(time * 2.0F), .y = 1.3F + 0.25F * std::sin(time * 3.0F), .z = 0.3F},
                                  .orientation = Quaternion::from_axis_angle({.y = 1.0F}, 0.4F),
                                  .orientation_weight = 0.5F};
        const EffectorTarget head_target{.position = {.x = 0.3F * std::sin(time), .y = 1.75F + 0.4F * std::cos(time * 1.3F), .z = 0.25F + (number % 20 < 10 ? 0.0F : 0.6F)}};
        const EffectorTarget look{.position = {.x = 2.0F * std::sin(time * 1.5F), .y = 1.6F, .z = 2.0F * std::cos(time * 1.5F)}};
        for (Character* character : {&reference, &evaluated})
        {
            character->set_ik_target(0, hand, chain_weight(0, 0.5F + 0.5F * std::sin(time)));
            character->set_ik_target(1, head_target, chain_weight(1, 1.0F));
            character->set_ik_target(2, look, chain_weight(2, 0.8F));
        }
        const AnimationFrameReport report = frame(number, static_cast<double>(time));
        ASSERT_EQ(report.gpu_evaluated, 1U);
        const std::vector<AffineMatrix> gpu = gpu_palette(m_resolver->palette_of(evaluated.handle()));
        const PaletteDifference difference = palette_difference(gpu, reference.palette());
        worst[active] = std::max(worst[active], difference.largest);
        if (active == 0 || active == 2)
        {
            ASSERT_LE(difference.largest, TOLERANCES[active]) << NAMES[active] << ", frame " << number;
            continue;
        }
        // FABRIK: the effector as far from the target on both (within the solver's tolerance); the poses the same but on frames
        // where the iterations crossed the reach threshold a step apart (two poses that reach equally well).
        const Vector3 at = translation_of(rest_model[4]);
        const float cpu_distance = length(transform_point(reference.palette()[4], at) - head_target.position);
        const float gpu_distance = length(transform_point(gpu[4], at) - head_target.position);
        ASSERT_NEAR(gpu_distance, cpu_distance, 1.0e-3F) << NAMES[active] << ", frame " << number;
        different_paths += difference.largest > IK_TOLERANCE ? 1U : 0U;
    }
    for (std::size_t active = 0; active < 4; ++active)
    {
        std::println("{}: {} on the GPU within {:.3g} of the CPU's palettes", physical_device().properties().name, NAMES[active], worst[active]);
    }
    std::println("{}: FABRIK took another path to an equally good pose on {} of 90 frames", physical_device().properties().name, different_paths);
    EXPECT_LE(different_paths, 9U) << "the poses agree but where the iterations cross the reach threshold apart";
}

TEST_P(GpuEvaluationTest, ClipsReloadedFromDiskAreEvaluatedFromTheirNewData)
{
    // Debug builds reload changed asset files (Release builds do not look at them): the frame a reload is seen, GPU-evaluated
    // characters are evaluated on the CPU (their clips' blobs are stale); prepare() makes the blobs again and the next frames
    // evaluate the new clip on the GPU — the CPU reference's palettes again.
    if constexpr (!DEBUG_BUILD)
    {
        GTEST_SKIP() << "hot reload is a Debug feature";
    }
    constexpr AnimationGraphDefinition SWING_ONLY = make_animation_graph([](GraphBuilder& graph) {
        return graph.clip("swing");
    });
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / "gfx_animation_gpu_reload_test";
    std::filesystem::create_directories(directory);
    const std::filesystem::path path = directory / std::format("hero_{}.gfxanim", GetParam());
    const Skeleton humanoid = gfx::tests::humanoid();
    const auto write = [&](float phase, std::chrono::seconds later) {
        AnimationAssetWriter writer;
        const AnimationClip clip = keyed_clip(humanoid.view(), "swing", 1.0F, KeyEncoding::QUANTIZED, phase);
        writer.add_clip(writer.add_skeleton(humanoid.view()), clip.view());
        const std::vector<std::byte> bytes = writer.write();
        {
            std::ofstream file{path, std::ios::binary | std::ios::trunc};
            file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        }
        std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now() + later);
    };
    write(0.0F, std::chrono::seconds{0});
    const AssetContents contents = m_library.add_asset_file(path);
    ASSERT_EQ(contents.clips.size(), 1U);
    const SkeletonView skeleton = m_library.skeleton(contents.skeletons[0]);
    std::vector<AffineMatrix> model(skeleton.joint_count());
    local_to_model(skeleton, skeleton.rest_pose(), model);
    std::vector<SkinJoint> joints;
    for (std::uint32_t joint = 0; joint < skeleton.joint_count(); ++joint)
    {
        joints.push_back({.joint = static_cast<JointIndex>(joint), .inverse_bind = inverse(model[joint])});
    }
    const SkinHandle skin = m_library.add_skin(Skin{skeleton, "body", joints});
    const SkinnedMeshHandle mesh = m_library.add_mesh(gfx::tests::random_mesh(skeleton, 64, 4, 5), skin);
    const AnimationGraphHandle graph = m_library.add_graph(AnimationGraph{SWING_ONLY});
    m_copy_module = m_device->create_shader_module(gfx::tests::animation_shaders::copy_words_comp);
    m_copy_pipeline = m_device->create_compute_pipeline({.shader = m_copy_module->handle(), .debug_name = "copy words"});
    m_resolver = std::make_unique<GpuAnimationResolver>(*m_device, m_library, GpuAnimationResolverDescription{.maximum_characters = 4});
    m_system = std::make_unique<AnimationSystem>(m_library);
    m_system->attach_gpu_resolver(m_resolver.get());
    const std::array clips{ClipSlotBinding{.slot = "swing"_clip_slot, .clip = contents.clips[0]}};
    m_characters.push_back(m_system->create_character({.graph = graph, .skeleton = contents.skeletons[0], .clips = clips, .mesh = mesh}));
    m_characters.push_back(m_system->create_character({.graph = graph, .skeleton = contents.skeletons[0], .clips = clips, .mesh = mesh}));
    Character& reference = m_characters[0];
    Character& evaluated = m_characters[1];
    reference.set_override(ExecutionChoice{.joints = JointSource::CPU_EVALUATION, .skinning = SkinningPath::GPU_VERTEX});
    evaluated.set_override(ExecutionChoice{.joints = JointSource::GPU_EVALUATION, .skinning = SkinningPath::GPU_VERTEX});
    std::uint64_t number = 0;
    const auto compare = [&]() {
        const AnimationFrameReport report = frame(number, static_cast<double>(number) / 30.0);
        ++number;
        const std::vector<AffineMatrix> gpu = gpu_palette(m_resolver->palette_of(evaluated.handle()));
        EXPECT_LE(palette_difference(gpu, reference.palette()).largest, PALETTE_TOLERANCE) << "frame " << number;
        return report;
    };
    for (int count = 0; count < 3; ++count)
    {
        EXPECT_EQ(compare().gpu_evaluated, 1U);
    }

    // The file rewritten with other keys: one frame on the CPU, then the GPU with the new clip.
    write(1.5F, std::chrono::seconds{2});
    const std::vector<AssetReload> reloads = m_library.poll_changes();
    ASSERT_EQ(reloads.size(), 1U);
    ASSERT_EQ(reloads[0].result, AssetReloadResult::RELOADED) << reloads[0].message;
    const AnimationFrameReport stale = compare();
    EXPECT_EQ(stale.gpu_evaluated, 0U);
    EXPECT_EQ(stale.fallbacks, 1U);
    EXPECT_EQ(m_resolver->statistics().blobs_uploaded, 1U) << "the clip made again";
    for (int count = 0; count < 3; ++count)
    {
        EXPECT_EQ(compare().gpu_evaluated, 1U);
    }
    m_characters.clear();
    m_system.reset();
    m_resolver.reset();
    std::filesystem::remove(path);
}

TEST_P(GpuEvaluationTest, ThePolicyChoosesTheGpuUnlessThePoseIsReadOnTheCpu)
{
    // No overrides: with a GPU resolver attached, a near character is GPU_EVALUATION; one whose pose is read on the CPU, or a
    // character without a resolver, is evaluated on the CPU.
    make_every_node_library();
    m_resolver = std::make_unique<GpuAnimationResolver>(*m_device, m_library, GpuAnimationResolverDescription{.maximum_characters = 16});
    m_system = std::make_unique<AnimationSystem>(m_library);
    m_system->attach_gpu_resolver(m_resolver.get());
    Character& gpu = add_every_node_character(m_four);
    Character& read = add_every_node_character(m_eight);
    read.set_needs_cpu_pose(true);
    AnimationFrameReport report = frame(0);
    EXPECT_EQ(report.gpu_evaluated, 1U);
    EXPECT_EQ(report.evaluated, 1U);
    EXPECT_EQ(gpu.last_choice().joints, JointSource::GPU_EVALUATION);
    EXPECT_EQ(read.last_choice().joints, JointSource::CPU_EVALUATION);
    EXPECT_EQ(report.fallbacks, 0U);
    read.set_needs_cpu_pose(false);
    report = frame(1);
    EXPECT_EQ(report.gpu_evaluated, 2U);
    EXPECT_EQ(m_resolver->statistics().characters_skinned, 2U);

    // Forced GPU_EVALUATION without a resolver: evaluated on the CPU, counted as a fallback.
    m_system->attach_gpu_resolver(nullptr);
    gpu.set_override(ExecutionChoice{.joints = JointSource::GPU_EVALUATION, .skinning = SkinningPath::GPU_COMPUTE});
    report = m_system->update({.delta_seconds = 1.0F / 30.0F, .frame = 2});
    EXPECT_EQ(report.gpu_evaluated, 0U);
    EXPECT_EQ(report.evaluated, 2U);
    EXPECT_GE(report.fallbacks, 1U);
}

TEST_P(GpuEvaluationTest, MeasurementOfAGpuEvaluatedCrowd)
{
    // The A4 crowd (500 characters, 5 000 vertices) evaluated on the CPU's jobs and on the GPU, without and with inverse
    // kinematics (two-bone legs, a look-at head): the system's update (CPU) and the resolver's passes between GPU timestamps.
    if (physical_device().properties().limits.timestamp_period_nanoseconds <= 0.0)
    {
        GTEST_SKIP() << "no timestamps";
    }
    constexpr std::uint32_t CHARACTERS = 500;
    constexpr std::uint32_t VERTICES = 5000;
    make_library(VERTICES);
    m_resolver = std::make_unique<GpuAnimationResolver>(
        *m_device, m_library, GpuAnimationResolverDescription{.maximum_characters = 512, .output_vertices = 2 * CHARACTERS * VERTICES + 1024});
    gfx::ThreadJobScheduler scheduler{6};
    m_system = std::make_unique<AnimationSystem>(m_library, AnimationSystemDescription{.scheduler = &scheduler});
    m_system->attach_gpu_resolver(m_resolver.get());
    // Each with two-bone legs and a look-at head (solved in the last two runs).
    const std::array chains{
        InverseKinematicsChain{TwoBoneDescription{.root = 14, .middle = 15, .end = 16, .pole = Vector3{.x = 0.1F, .y = 0.5F, .z = 1.0F}, .softness = 0.02F}},
        InverseKinematicsChain{TwoBoneDescription{.root = 18, .middle = 19, .end = 20, .pole = Vector3{.x = -0.1F, .y = 0.5F, .z = 1.0F}, .softness = 0.02F}},
        InverseKinematicsChain{LookAtDescription{.joints = {4, 5}, .weights = {0.4F, 1.0F}, .joint_count = 2}},
    };
    for (std::uint32_t index = 0; index < CHARACTERS; ++index)
    {
        m_characters.push_back(m_system->create_character(
            {.graph = m_graph, .skeleton = m_skeleton, .clips = m_clips, .mesh = m_four, .world = {.position = {.z = 2.0F}}, .inverse_kinematics = chains}));
        m_characters.back().set_parameter("speed"_parameter, static_cast<float>(index % 10) / 10.0F);
    }
    std::unique_ptr<QueryPool> timestamps = m_device->create_query_pool({.type = QueryType::TIMESTAMP, .count = 2});
    std::uint64_t number = 0;
    for (std::uint32_t pass = 0; pass < 4; ++pass)
    {
        const JointSource source = pass % 2 == 0 ? JointSource::CPU_EVALUATION : JointSource::GPU_EVALUATION;
        const bool solved = pass >= 2;
        for (Character& character : m_characters)
        {
            character.set_ik_target(0, {.position = {.x = 0.1F, .y = 0.15F, .z = 0.1F}}, solved ? 1.0F : 0.0F);
            character.set_ik_target(1, {.position = {.x = -0.1F, .y = 0.1F, .z = -0.05F}}, solved ? 1.0F : 0.0F);
            character.set_ik_target(2, {.position = {.x = 1.0F, .y = 1.7F, .z = 2.0F}}, solved ? 1.0F : 0.0F);
        }
        m_system->set_global_override(ExecutionChoice{.joints = source, .skinning = SkinningPath::GPU_COMPUTE});
        std::vector<double> update_times;
        std::vector<double> pass_times;
        for (std::uint32_t frame = 0; frame < 25; ++frame, ++number)
        {
            const auto start = std::chrono::steady_clock::now();
            const AnimationFrameReport report = m_system->update({.delta_seconds = 1.0F / 60.0F, .frame = number});
            const auto updated = std::chrono::steady_clock::now();
            ASSERT_EQ(source == JointSource::GPU_EVALUATION ? report.gpu_evaluated : report.evaluated, CHARACTERS);
            run<QueueType::COMPUTE>([&](ComputeRecorder& recorder) {
                m_resolver->prepare(recorder);
                recorder.reset_query_pool(timestamps->handle(), 0, 2);
                recorder.write_timestamp(timestamps->handle(), PipelineStage::ALL_COMMANDS, 0);
                m_resolver->record(recorder);
                recorder.write_timestamp(timestamps->handle(), PipelineStage::ALL_COMMANDS, 1);
            });
            std::array<std::uint64_t, 2> ticks{};
            ASSERT_TRUE(timestamps->results(0, ticks, true));
            if (frame >= 5)
            {
                update_times.push_back(std::chrono::duration<double, std::milli>(updated - start).count());
                pass_times.push_back(static_cast<double>(ticks[1] - ticks[0]) * physical_device().properties().limits.timestamp_period_nanoseconds * 1.0e-6);
            }
        }
        const auto median = [](std::vector<double>& values) {
            std::ranges::sort(values);
            return values[values.size() / 2];
        };
        std::println("{}: {} characters × {} vertices, {}{}: update {:.3f} ms ({}), GPU passes {:.3f} ms (medians, {})", physical_device().properties().name,
                     CHARACTERS, VERTICES, source, solved ? " with two-bone legs and a look-at" : "", median(update_times),
                     source == JointSource::GPU_EVALUATION ? "the graphs' control on the calling thread" : "graphs and palettes on 6 worker threads",
                     median(pass_times), DEBUG_BUILD ? "Debug with validation" : "Release");
    }
    m_characters.clear();
    m_system.reset(); // before the scheduler it uses
}

INSTANTIATE_TEST_SUITE_P(Gpu, GpuEvaluationTest, testing::ValuesIn(gfx::tests::usable_physical_devices()),
                         [](const testing::TestParamInfo<std::size_t>& information) { return std::format("Device{}", information.param); });

} // namespace
