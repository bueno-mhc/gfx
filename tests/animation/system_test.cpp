// The animation system: a library of objects built in code, characters made, evaluated, skinned on the CPU and released;
// the default policy's bands and intervals; the CPU budget demoting the lowest priorities; overrides; the same bits and the
// same events whatever the number of threads; events merged in character slot order.
#include <gtest/gtest.h>

import std;
import gfx.core.jobs;
import gfx.core.math;
import gfx.animation;
import gfx.tests.animation_support;

namespace
{

using namespace gfx;
using namespace gfx::animation;
using namespace gfx::animation::literals;

constexpr AnimationGraphDefinition WALKER = make_animation_graph([](GraphBuilder& graph) {
    const GraphIndex speed = graph.float_parameter("speed");
    const GraphIndex wave = graph.trigger_parameter("wave");
    const GraphIndex move = graph.blend_space_1d(speed, {{0.0F, graph.clip("idle")}, {1.0F, graph.clip("walk", {.sync_group = "feet"})},
                                                         {3.0F, graph.clip("run", {.sync_group = "feet"})}});
    const std::array to_wave{when_triggered(wave)};
    const std::array back{when_state_ends()};
    return graph.state_machine("root", {{"move", move}, {"wave", graph.clip("wave", {.loop = LoopMode::ONCE})}},
                               {{.from = "move", .to = "wave", .conditions = to_wave, .duration = 0.2F, .blend = TransitionBlend::INERTIALIZATION},
                                {.from = "wave", .to = "move", .conditions = back, .duration = 0.3F}});
});

/// A clip of the humanoid swinging joint @p joint about +x by @p amplitude over @p duration, with an event at its middle.
auto
swinging_clip(const SkeletonView& skeleton,
              std::string_view name,
              JointIndex joint,
              float amplitude,
              float duration) -> AnimationClip
{
    std::vector<float> times;
    std::vector<float> rotations;
    for (int key = 0; key <= 8; ++key)
    {
        const float fraction = static_cast<float>(key) / 8.0F;
        times.push_back(fraction * duration);
        const Quaternion rotation = Quaternion::from_axis_angle({.x = 1.0F}, amplitude * std::sin(fraction * 6.2831853F));
        rotations.insert(rotations.end(), {rotation.x, rotation.y, rotation.z, rotation.w});
    }
    const std::array tracks{ClipTrackDescription{.target = TrackTarget::ROTATION, .target_index = joint, .times = times, .values = rotations}};
    const std::array events{ClipEventDescription{.time = duration * 0.5F, .name = name, .payload = joint}};
    return AnimationClip{skeleton, {.name = name, .duration = duration, .tracks = tracks, .events = events}};
}

/// A library holding the humanoid, five clips, a skin of every joint, a small mesh and the walker graph.
struct Fixture
{
    AnimationLibrary library{};
    SkeletonHandle skeleton{};
    SkinnedMeshHandle mesh{};
    AnimationGraphHandle graph{};
    std::vector<ClipSlotBinding> clips{};

    Fixture()
    {
        Skeleton humanoid = gfx::tests::humanoid();
        const SkeletonView view = humanoid.view();
        std::vector<AffineMatrix> model(view.joint_count());
        local_to_model(view, view.rest_pose(), model);
        std::vector<SkinJoint> joints;
        for (std::uint32_t joint = 0; joint < view.joint_count(); ++joint)
        {
            joints.push_back({.joint = static_cast<JointIndex>(joint), .inverse_bind = inverse(model[joint])});
        }
        const std::array<std::tuple<std::string_view, JointIndex, float, float>, 5> sources{{{"idle", 3, 0.05F, 2.0F},
                                                                                             {"walk", 14, 0.5F, 1.0F},
                                                                                             {"run", 14, 0.9F, 0.6F},
                                                                                             {"wave", 7, 1.2F, 0.8F},
                                                                                             {"spare", 5, 0.1F, 1.0F}}};
        for (const auto& [name, joint, amplitude, duration] : sources)
        {
            const ClipHandle clip = library.add_clip(swinging_clip(view, name, joint, amplitude, duration));
            if (name != "spare")
            {
                clips.push_back({.slot = ClipSlotName::from_name(name), .clip = clip});
            }
        }
        const SkinHandle skin = library.add_skin(Skin{view, "body", joints});
        std::vector<Vector3> positions;
        std::vector<Vector3> normals;
        std::vector<std::uint8_t> vertex_joints;
        std::vector<float> weights;
        for (std::uint32_t joint = 0; joint < view.joint_count(); ++joint)
        {
            const Vector3 at = translation_of(model[joint]);
            positions.push_back(at + Vector3{.z = 0.05F});
            normals.push_back({.z = 1.0F});
            vertex_joints.insert(vertex_joints.end(), {static_cast<std::uint8_t>(joint), static_cast<std::uint8_t>(view.parents()[joint] == NO_PARENT_JOINT ? joint : view.parents()[joint]), 0, 0});
            weights.insert(weights.end(), {0.75F, 0.25F, 0.0F, 0.0F});
        }
        mesh = library.add_mesh(SkinnedMesh{{.name = "body", .palette_size = static_cast<std::uint32_t>(joints.size()), .positions = positions, .normals = normals,
                                             .joints = vertex_joints, .weights = weights}},
                                skin);
        skeleton = library.add_skeleton(std::move(humanoid));
        graph = library.add_graph(AnimationGraph{WALKER});
    }

    [[nodiscard]] auto describe(Vector3 position,
                                bool with_mesh = true,
                                std::uint32_t priority = 0) const -> CharacterDescription
    {
        return {.graph = graph, .skeleton = skeleton, .clips = clips, .mesh = with_mesh ? mesh : SkinnedMeshHandle{},
                .world = {.position = position}, .priority = priority};
    }
};

TEST(AnimationSystemTest, CharactersAreEvaluatedSkinnedAndReleased)
{
    Fixture fixture;
    AnimationSystem system{fixture.library};
    Character first = system.create_character(fixture.describe({.z = 2.0F}));
    Character second = system.create_character(fixture.describe({.z = 3.0F}, false));
    first.set_parameter("speed"_parameter, 1.0F);
    const AnimationFrameReport& report = system.update({.delta_seconds = 0.25F, .frame = 0});
    EXPECT_EQ(report.characters, 2U);
    EXPECT_EQ(report.evaluated, 2U);
    EXPECT_EQ(report.cpu_skinned, 1U) << "GPU skinning asked, no GPU resolver: the CPU skins";
    EXPECT_EQ(report.fallbacks, 1U);

    // The palette is the skin's of the model pose; the skinned vertices those of skin_vertices().
    const SkinView skin = fixture.library.skin(fixture.library.mesh_skin(fixture.mesh));
    std::vector<AffineMatrix> palette(skin.size());
    skinning_matrices(first.model_pose(), skin, palette);
    ASSERT_EQ(first.palette().size(), palette.size());
    EXPECT_TRUE(std::ranges::equal(first.palette(), palette));
    std::vector<SkinnedVertex> vertices(fixture.library.mesh(fixture.mesh).vertex_count());
    skin_vertices(fixture.library.mesh(fixture.mesh), palette, {}, 0, vertices);
    ASSERT_EQ(first.skinned_vertices().size(), vertices.size());
    EXPECT_EQ(std::memcmp(first.skinned_vertices().data(), vertices.data(), vertices.size() * sizeof(SkinnedVertex)), 0);
    EXPECT_TRUE(second.palette().empty());
    EXPECT_EQ(second.model_pose().size(), 23U);

    // Released at the next update; the slot reused with a new generation.
    const CharacterHandle old_handle = second.handle();
    second = Character{};
    EXPECT_EQ(system.character_count(), 2U) << "until the next update";
    system.update({.delta_seconds = 0.1F, .frame = 1});
    EXPECT_EQ(system.character_count(), 1U);
    Character third = system.create_character(fixture.describe({.z = 3.0F}));
    EXPECT_NE(third.handle(), old_handle);
    EXPECT_EQ(system.update({.delta_seconds = 0.1F, .frame = 2}).characters, 2U);

    // Unknown names and unbound slots are refused.
    EXPECT_THROW(first.set_parameter("nothing"_parameter, 1.0F), AnimationError);
    EXPECT_THROW(first.fire("speed"_parameter), AnimationError);
    CharacterDescription unbound = fixture.describe({});
    unbound.clips = std::span{fixture.clips}.first(2);
    EXPECT_THROW(static_cast<void>(system.create_character(unbound)), AnimationError);
}

TEST(AnimationSystemTest, ThePolicySetsIntervalsByCoverageAndTheBudgetDemotesTheLowestPriorities)
{
    Fixture fixture;
    AnimationSystem system{fixture.library, {.cpu_evaluation_budget = 2}};
    // Coverage = radius 1 × scale 1 / distance: 0.5 (every frame), 0.033 (every second), 0.01 (every fourth), 0.001 (skipped).
    std::vector<Character> characters;
    for (const float distance : {2.0F, 30.0F, 100.0F, 1000.0F})
    {
        characters.push_back(system.create_character(fixture.describe({.z = distance}, false)));
    }
    system.update({.delta_seconds = 0.01F, .frame = 0});
    EXPECT_EQ(characters[0].last_choice().update_interval, 1U);
    EXPECT_EQ(characters[1].last_choice().update_interval, 2U);
    EXPECT_EQ(characters[2].last_choice().update_interval, 4U);
    EXPECT_EQ(characters[3].last_choice().joints, JointSource::SKIPPED);
    std::array<std::uint32_t, 4> evaluated{};
    for (std::uint64_t frame = 1; frame <= 8; ++frame)
    {
        system.update({.delta_seconds = 0.01F, .frame = frame});
        for (std::size_t index = 0; index < characters.size(); ++index)
        {
            evaluated[index] += characters[index].last_choice().joints == JointSource::CPU_EVALUATION ? 1U : 0U;
        }
    }
    EXPECT_EQ(evaluated, (std::array<std::uint32_t, 4>{8, 4, 2, 0}));

    // Five characters close by, a budget of two: the three lowest priorities keep their previous pose.
    AnimationSystem budgeted{fixture.library, {.cpu_evaluation_budget = 2}};
    std::vector<Character> crowd;
    for (std::uint32_t priority = 0; priority < 5; ++priority)
    {
        crowd.push_back(budgeted.create_character(fixture.describe({.z = 2.0F}, false, priority)));
    }
    budgeted.update({.delta_seconds = 0.01F, .frame = 0});
    const AnimationFrameReport& report = budgeted.update({.delta_seconds = 0.01F, .frame = 1});
    EXPECT_EQ(report.evaluated, 2U);
    EXPECT_EQ(report.demoted, 3U);
    EXPECT_EQ(crowd[4].last_choice().joints, JointSource::CPU_EVALUATION);
    EXPECT_EQ(crowd[3].last_choice().joints, JointSource::CPU_EVALUATION);
    EXPECT_EQ(crowd[0].last_choice().joints, JointSource::PREVIOUS_POSE);

    // Overrides win over the policy, the character's over the global one.
    budgeted.set_global_override(ExecutionChoice{.joints = JointSource::SKIPPED, .skinning = SkinningPath::NONE});
    crowd[0].set_override(ExecutionChoice{.joints = JointSource::CPU_EVALUATION, .skinning = SkinningPath::NONE});
    budgeted.update({.delta_seconds = 0.01F, .frame = 2});
    EXPECT_EQ(crowd[0].last_choice().joints, JointSource::CPU_EVALUATION);
    EXPECT_EQ(crowd[1].last_choice().joints, JointSource::SKIPPED);
}

/// 48 characters with different speeds, waving now and then, over 90 frames on @p scheduler: every model pose and every
/// event, in order.
auto
run_crowd(JobScheduler* scheduler) -> std::pair<std::vector<AffineMatrix>, std::vector<FiredEvent>>
{
    Fixture fixture;
    AnimationSystem system{fixture.library, {.scheduler = scheduler, .characters_per_job = 2}};
    std::vector<Character> crowd;
    for (int index = 0; index < 48; ++index)
    {
        crowd.push_back(system.create_character(fixture.describe({.x = static_cast<float>(index % 8), .z = 2.0F + static_cast<float>(index / 8)}, index % 2 == 0)));
        crowd.back().set_parameter("speed"_parameter, 0.1F * static_cast<float>(index % 31));
    }
    std::vector<AffineMatrix> poses;
    std::vector<FiredEvent> events;
    for (std::uint64_t frame = 0; frame < 90; ++frame)
    {
        if (frame % 17 == 0)
        {
            crowd[frame % crowd.size()].fire("wave"_parameter);
        }
        system.update({.delta_seconds = 1.0F / 60.0F, .frame = frame});
        events.insert(events.end(), system.events().events().begin(), system.events().events().end());
    }
    for (const Character& character : crowd)
    {
        poses.insert(poses.end(), character.model_pose().begin(), character.model_pose().end());
        poses.insert(poses.end(), character.palette().begin(), character.palette().end());
    }
    return {poses, events};
}

TEST(AnimationSystemTest, UpdatesGiveTheSameBitsAndEventsOnAnyNumberOfThreads)
{
    const auto [single_poses, single_events] = run_crowd(nullptr);
    ThreadJobScheduler threads{8};
    const auto [threaded_poses, threaded_events] = run_crowd(&threads);
    ASSERT_EQ(single_poses.size(), threaded_poses.size());
    EXPECT_EQ(std::memcmp(single_poses.data(), threaded_poses.data(), single_poses.size() * sizeof(AffineMatrix)), 0);
    ASSERT_EQ(single_events.size(), threaded_events.size());
    EXPECT_GT(single_events.size(), 40U);
    for (std::size_t index = 0; index < single_events.size(); ++index)
    {
        EXPECT_EQ(single_events[index].source, threaded_events[index].source) << index;
        EXPECT_EQ(single_events[index].event, threaded_events[index].event) << index;
        EXPECT_EQ(single_events[index].time, threaded_events[index].time) << index;
    }
}

} // namespace
