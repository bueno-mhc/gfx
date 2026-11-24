// The animation runtime's per-frame paths allocate nothing: this executable counts every operator new while poses are
// reset, posed and turned into model space, masks are made, joints are looked up, and assets are parsed and their skeletons
// read in place. (Later phases add sampling, blending, graphs, IK, probes and ragdolls to the counted frames.)
#include <gtest/gtest.h>

import std;
import gfx.animation;
import gfx.tests.animation_support;

namespace
{

std::atomic<bool> g_counting{false};
std::atomic<std::uint64_t> g_allocations{0};

} // namespace

// Global allocation functions of this executable: counted while g_counting is set. Never inlined, like the deletes: an
// optimized caller would otherwise pair malloc() with operator delete (-Wmismatched-new-delete in Release builds).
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

// Never inlined: an optimized caller would otherwise see free() release memory from operator new
// (-Wmismatched-new-delete in Release builds).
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

/// Counts the allocations @p work makes.
template<class Work>
auto
allocations_of(Work&& work) -> std::uint64_t
{
    g_allocations = 0;
    g_counting = true;
    std::forward<Work>(work)();
    g_counting = false;
    return g_allocations.load();
}

TEST(AnimationAllocationTest, PosesMasksLookupsAndAssetReadsAllocateNothing)
{
    // Storage made before counting: a skeleton, an asset of it, poses, matrices.
    const Skeleton skeleton = gfx::tests::humanoid();
    AnimationAssetWriter writer;
    writer.add_skeleton(skeleton);
    const std::vector<std::byte> blob = writer.write();
    std::mt19937 generator{4};
    std::vector<std::vector<SoaJointTransform>> poses;
    for (int frame = 0; frame < 60; ++frame)
    {
        poses.push_back(gfx::tests::random_pose(skeleton, generator));
    }
    LocalPoseBuffer pose{skeleton};
    std::vector<AffineMatrix> model(skeleton.joint_count());
    float checksum = 0.0F;

    // 60 frames: everything A0 offers per frame.
    const std::uint64_t allocations = allocations_of([&] {
        for (const std::vector<SoaJointTransform>& random : poses)
        {
            const std::expected<AnimationAssetView, AssetReadError> view = AnimationAssetView::parse(blob);
            const SkeletonView read = view->skeleton(0);
            copy_rest_pose(read, pose.groups());
            local_to_model(read, pose.groups(), model);
            local_to_model(skeleton, random, model);
            set_pose_joint(pose.groups(), 3, pose_joint(random, 3));
            const JointMask mask = JointMask::from_joints(read, std::array{"thigh_l"_joint, "spine_02"_joint});
            const JointIndex foot = *read.find_joint("foot_l"_joint);
            checksum += model[foot].rows[1].w + mask.weight(foot) + static_cast<float>(view->find_skeleton("humanoid").value_or(9));
        }
    });
    EXPECT_EQ(allocations, 0U);
    EXPECT_TRUE(std::isfinite(checksum));
}

TEST(AnimationAllocationTest, SamplingBlendingSkinningEventsAndRootMotionAllocateNothing)
{
    // A clip of every interpolation and encoding with events and root motion, a skin, a morphed mesh; storage made first.
    const Skeleton skeleton = gfx::tests::humanoid();
    const std::array times{0.0F, 0.5F, 1.0F, 2.0F};
    const std::array translations{0.0F, 1.0F, 0.0F, 0.1F, 1.0F, 0.5F, 0.0F, 1.0F, 1.0F, 0.2F, 1.0F, 2.0F};
    const std::array rotations{0.0F, 0.0F, 0.0F, 1.0F, 0.0F, 0.38268343F, 0.0F, 0.92387953F, 0.0F, 0.70710678F, 0.0F, 0.70710678F, 0.0F, 1.0F, 0.0F, 0.0F};
    std::vector<float> cubic(times.size() * 9, 0.0F);
    for (std::size_t key = 0; key < times.size(); ++key)
    {
        cubic[key * 9 + 3] = static_cast<float>(key);
    }
    const std::array tracks{ClipTrackDescription{.target = TrackTarget::TRANSLATION, .target_index = 0, .times = times, .values = translations},
                            ClipTrackDescription{.target = TrackTarget::ROTATION, .target_index = 0, .times = times, .values = rotations},
                            ClipTrackDescription{.target = TrackTarget::ROTATION, .target_index = 5, .interpolation = Interpolation::STEP, .times = times,
                                                 .values = rotations},
                            ClipTrackDescription{.target = TrackTarget::TRANSLATION, .target_index = 9, .interpolation = Interpolation::CUBIC_SPLINE,
                                                 .times = times, .values = cubic}};
    const std::array events{ClipEventDescription{.time = 0.25F, .name = "left"}, ClipEventDescription{.time = 1.25F, .name = "right"}};
    const AnimationClip clip{skeleton, {.name = "walk", .duration = 2.0F, .tracks = tracks, .events = events, .root_motion = RootMotionMode::TRANSLATION_AND_YAW}};
    std::vector<SkinJoint> joints;
    for (std::uint32_t joint = 0; joint < skeleton.joint_count(); ++joint)
    {
        joints.push_back({.joint = static_cast<JointIndex>(joint)});
    }
    const Skin skin{skeleton, "body", joints};
    std::vector<Vector3> positions(500, Vector3{.y = 1.0F});
    std::vector<Vector3> normals(500, Vector3{.z = 1.0F});
    std::vector<std::uint8_t> vertex_joints(500 * 4);
    std::vector<float> weights(500 * 4, 0.25F);
    for (std::size_t slot = 0; slot < vertex_joints.size(); ++slot)
    {
        vertex_joints[slot] = static_cast<std::uint8_t>(slot % skeleton.joint_count());
    }
    std::vector<Vector3> deltas(500, Vector3{.x = 0.1F});
    const std::array morphs{MorphTargetDescription{.positions = deltas}};
    const SkinnedMesh mesh{{.name = "body", .palette_size = skin.view().size(), .positions = positions, .normals = normals, .joints = vertex_joints,
                            .weights = weights, .morph_targets = morphs}};
    std::vector<std::uint32_t> cursor(clip.view().track_count());
    std::vector<SoaJointTransform> sampled(soa_group_count(skeleton.joint_count()));
    std::vector<SoaJointTransform> blended(sampled.size());
    std::vector<AffineMatrix> model(skeleton.joint_count());
    std::vector<AffineMatrix> palette(skin.view().size());
    std::vector<SkinnedVertex> vertices(500);
    AnimationEventQueue queue{64};
    const JointMask mask = JointMask::from_joints(skeleton, std::array{gfx::animation::JointName::from_name("spine_01")});
    const std::array morph_weights{0.5F};
    float time = 0.0F;
    Transform travelled{};

    // 60 frames of a character's whole CPU path.
    const std::uint64_t allocations = allocations_of([&] {
        for (int frame = 0; frame < 60; ++frame)
        {
            const ClipTime next = advance_time(clip, time, 1.0F / 30.0F);
            sample_clip(clip, skeleton, next.time, cursor, sampled);
            const std::array layers{BlendLayer{.pose = skeleton.view().rest_pose()}, BlendLayer{.pose = sampled, .weight = 0.7F, .mask = &mask}};
            blend_poses(skeleton, layers, blended);
            local_to_model(skeleton, blended, model);
            skinning_matrices(model, skin, palette);
            skin_vertices(mesh, palette, morph_weights, 0, vertices);
            queue.clear();
            collect_events(clip, time, next.time, next.wraps, 1.0F, 0, queue);
            travelled = travelled * root_motion_delta(clip, time, next.time, next.wraps);
            time = next.time;
        }
    });
    EXPECT_EQ(allocations, 0U);
    EXPECT_GT(length(travelled.position), 1.0F) << "two seconds of a walk moving 2 m per cycle";
    EXPECT_GT(queue.capacity(), 0U);
}

TEST(AnimationAllocationTest, SystemUpdatesAllocateNothing)
{
    // Twelve characters on four threads playing a state machine (blend space with a sync group, a ONCE state entered by
    // inertialization and left by a crossfade), skinned on the CPU, with events: 120 frames counted after 30.
    constexpr AnimationGraphDefinition GRAPH = make_animation_graph([](GraphBuilder& graph) {
        const GraphIndex speed = graph.float_parameter("speed");
        const GraphIndex hop = graph.trigger_parameter("hop");
        const GraphIndex move = graph.blend_space_1d(speed, {{0.0F, graph.clip("slow", {.sync_group = "feet"})}, {2.0F, graph.clip("fast", {.sync_group = "feet"})}});
        const std::array to_hop{when_triggered(hop)};
        const std::array back{when_state_ends()};
        return graph.state_machine("root", {{"move", move}, {"hop", graph.clip("hop", {.loop = LoopMode::ONCE})}},
                                   {{.from = "move", .to = "hop", .conditions = to_hop, .duration = 0.2F, .blend = TransitionBlend::INERTIALIZATION},
                                    {.from = "hop", .to = "move", .conditions = back, .duration = 0.2F}});
    });
    const Skeleton humanoid = gfx::tests::humanoid();
    const SkeletonView view = humanoid.view();
    AnimationLibrary library;
    std::vector<ClipSlotBinding> bindings;
    const std::array<std::pair<std::string_view, float>, 3> clips{{{"slow", 1.2F}, {"fast", 0.7F}, {"hop", 0.5F}}};
    for (const auto& [name, duration] : clips)
    {
        // Three joints swinging about +x over the clip (five keys each).
        std::vector<float> times;
        std::vector<float> rotations;
        for (int key = 0; key <= 4; ++key)
        {
            times.push_back(duration * static_cast<float>(key) / 4.0F);
            const Quaternion rotation = Quaternion::from_axis_angle({.x = 1.0F}, 0.4F * std::sin(static_cast<float>(key) * 1.5707963F));
            rotations.insert(rotations.end(), {rotation.x, rotation.y, rotation.z, rotation.w});
        }
        const std::array tracks{ClipTrackDescription{.target = TrackTarget::ROTATION, .target_index = 3, .times = times, .values = rotations},
                                ClipTrackDescription{.target = TrackTarget::ROTATION, .target_index = 7, .times = times, .values = rotations},
                                ClipTrackDescription{.target = TrackTarget::ROTATION, .target_index = 14, .times = times, .values = rotations}};
        const std::array events{ClipEventDescription{.time = duration * 0.5F, .name = name}};
        bindings.push_back({.slot = ClipSlotName::from_name(name),
                            .clip = library.add_clip(AnimationClip{view, {.name = name, .duration = duration, .tracks = tracks, .events = events}})});
    }
    std::vector<SkinJoint> joints;
    for (std::uint32_t joint = 0; joint < view.joint_count(); ++joint)
    {
        joints.push_back({.joint = static_cast<JointIndex>(joint)});
    }
    const SkinHandle skin = library.add_skin(Skin{view, "body", joints});
    std::vector<Vector3> positions(200, Vector3{.y = 1.0F});
    std::vector<Vector3> normals(200, Vector3{.z = 1.0F});
    std::vector<std::uint8_t> vertex_joints(200 * 4);
    std::vector<float> weights(200 * 4, 0.25F);
    for (std::size_t slot = 0; slot < vertex_joints.size(); ++slot)
    {
        vertex_joints[slot] = static_cast<std::uint8_t>(slot % view.joint_count());
    }
    const SkinnedMeshHandle mesh = library.add_mesh(SkinnedMesh{{.name = "body", .palette_size = view.joint_count(), .positions = positions, .normals = normals,
                                                                 .joints = vertex_joints, .weights = weights}},
                                                    skin);
    const SkeletonHandle skeleton = library.add_skeleton(gfx::tests::humanoid());
    const AnimationGraphHandle graph = library.add_graph(AnimationGraph{GRAPH});
    ThreadJobScheduler threads{4};
    AnimationSystem system{library, {.scheduler = &threads, .characters_per_job = 2}};
    std::vector<Character> crowd;
    for (int index = 0; index < 12; ++index)
    {
        crowd.push_back(system.create_character({.graph = graph, .skeleton = skeleton, .clips = bindings, .mesh = mesh,
                                                 .world = {.position = {.z = 2.0F + static_cast<float>(index)}}}));
        crowd.back().set_parameter("speed"_parameter, 0.15F * static_cast<float>(index));
    }
    const auto frame = [&](std::uint64_t number) {
        if (number % 11 == 0)
        {
            crowd[number % crowd.size()].fire("hop"_parameter);
        }
        system.update({.delta_seconds = 1.0F / 60.0F, .frame = number});
    };
    for (std::uint64_t number = 0; number < 30; ++number)
    {
        frame(number);
    }
    const std::uint64_t allocations = allocations_of([&] {
        for (std::uint64_t number = 30; number < 150; ++number)
        {
            frame(number);
        }
    });
    EXPECT_EQ(allocations, 0U);
    EXPECT_GT(system.events().capacity(), 0U);
}

TEST(AnimationAllocationTest, InverseKinematicsAllocatesNothing)
{
    // A leg by two-bone IK, the spine to the head by FABRIK with limits, both arms and the spine by the full-body solver: 60
    // solves each, targets moving.
    const Skeleton humanoid = gfx::tests::humanoid();
    const SkeletonView skeleton = humanoid.view();
    std::vector<SoaJointTransform> pose(skeleton.rest_pose().begin(), skeleton.rest_pose().end());
    const TwoBoneSolver leg{{.root = 14, .middle = 15, .end = 16, .pole = Vector3{.x = 0.1F, .y = 0.5F, .z = 1.0F}}};
    FabrikDescription spine{.joint_count = 5};
    spine.joints = {1, 2, 3, 4, 5};
    for (std::uint32_t joint = 0; joint < 5; ++joint)
    {
        spine.limits[joint] = {.kind = JointLimitKind::SWING_TWIST, .axis = {.y = 1.0F}, .minimum = -0.3F, .maximum = 0.3F, .swing = 0.5F};
    }
    const FabrikSolver neck{spine};
    FullBodyDescription body{.joint_count = 9, .effector_count = 2};
    body.joints = {1, 2, 3, 6, 7, 8, 10, 11, 12};
    body.effectors = {9, 13};
    const FullBodySolver arms{body};
    WeightSpring weight{0.1F};
    const std::uint64_t allocations = allocations_of([&] {
        for (int frame = 0; frame < 60; ++frame)
        {
            const float phase = static_cast<float>(frame) * 0.05F;
            std::ranges::copy(skeleton.rest_pose(), pose.begin());
            const EffectorTarget foot{.position = {.x = 0.1F + 0.1F * std::sin(phase), .y = 0.2F, .z = 0.2F * std::cos(phase)}};
            static_cast<void>(leg.solve(skeleton, pose, std::span{&foot, 1}, weight.update(1.0F, 1.0F / 60.0F)));
            const EffectorTarget head{.position = {.x = 0.1F * std::sin(phase), .y = 1.6F, .z = 0.1F}};
            static_cast<void>(neck.solve(skeleton, pose, std::span{&head, 1}, 1.0F));
            const std::array hands{EffectorTarget{.position = {.x = 0.5F, .y = 1.3F + 0.1F * std::sin(phase), .z = 0.3F}},
                                   EffectorTarget{.position = {.x = -0.5F, .y = 1.3F, .z = 0.3F + 0.1F * std::cos(phase)}}};
            static_cast<void>(arms.solve(skeleton, pose, hands, 1.0F));
        }
    });
    EXPECT_EQ(allocations, 0U);
}

/// Ground with a step at x > 0 (the adaptive layers' allocation test): rays down only.
class SteppedFloor final : public GroundProbe
{
public:
    void cast(std::span<const ProbeRequest> requests,
              std::span<ProbeResult> results) const noexcept override
    {
        for (std::size_t index = 0; index < requests.size(); ++index)
        {
            const ProbeRequest& request = requests[index];
            const float ground = request.origin.x > 0.0F ? 0.1F : 0.0F;
            const float distance = request.origin.y - ground;
            results[index] = distance >= 0.0F && distance <= request.length && request.direction.y < -0.99F
                                 ? ProbeResult{.hit = true, .point = {.x = request.origin.x, .y = ground, .z = request.origin.z}, .distance = distance}
                                 : ProbeResult{};
        }
    }
};

TEST(AnimationAllocationTest, AdaptiveCharactersAllocateNothing)
{
    // Eight walking characters with the adaptive layers on 4 threads: probes run and updates (graph, feet, pelvis, balance,
    // two-bone legs, palettes) for 120 frames after 30.
    AnimationLibrary library;
    Skeleton humanoid = gfx::tests::humanoid();
    const SkeletonView view = humanoid.view();
    const ClipHandle idle = library.add_clip(AnimationClip{view, {.name = "idle", .duration = 1.0F}});
    const SkeletonHandle skeleton = library.add_skeleton(std::move(humanoid));
    static constexpr AnimationGraphDefinition STANDING = make_animation_graph([](GraphBuilder& graph) { return graph.clip("idle"); });
    const AnimationGraphHandle graph = library.add_graph(AnimationGraph{STANDING});
    ProceduralRig rig{.pelvis = 0, .foot_count = 2, .lean = 2};
    rig.feet[0] = {.thigh = 14, .calf = 15, .foot = 16};
    rig.feet[1] = {.thigh = 18, .calf = 19, .foot = 20};
    const ProceduralPosePipeline pipeline{rig};
    ThreadJobScheduler scheduler{4};
    AnimationSystem system{library, {.scheduler = &scheduler, .characters_per_job = 2}};
    const std::array clips{ClipSlotBinding{.slot = ClipSlotName::from_name("idle"), .clip = idle}};
    std::vector<Character> characters;
    for (int index = 0; index < 8; ++index)
    {
        characters.push_back(system.create_character({.graph = graph, .skeleton = skeleton, .clips = clips, .procedural = &pipeline}));
    }
    const SteppedFloor ground;
    const auto frame = [&](std::uint64_t number) {
        for (std::size_t index = 0; index < characters.size(); ++index)
        {
            const float x = std::sin(static_cast<float>(number) * 0.02F + static_cast<float>(index)) * 0.5F;
            characters[index].set_world_transform({.position = {.x = x, .z = static_cast<float>(index)}});
            characters[index].set_motion({.velocity = {.x = 0.6F}});
        }
        system.run_probes(&ground);
        static_cast<void>(system.update({.delta_seconds = 1.0F / 60.0F, .frame = number}));
    };
    for (std::uint64_t number = 0; number < 30; ++number)
    {
        frame(number);
    }
    const std::uint64_t allocations = allocations_of([&] {
        for (std::uint64_t number = 30; number < 150; ++number)
        {
            frame(number);
        }
    });
    EXPECT_EQ(allocations, 0U);
    EXPECT_EQ(characters[0].procedural_output().feet_on_ground, 2U);
}

} // namespace
