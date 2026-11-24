// Helpers of the GPU resolver's tests (gpu_test.cpp, texture_test.cpp): a clip swinging a few joints of the test humanoid, a
// random skinned mesh, a comparison of encoded directions, and the device fixture with an animation library.
#pragma once

#include "vulkan_test.hpp"

import std;
import gfx;
import gfx.animation;
import gfx.animation.gpu;
import gfx.tests.animation_support;

namespace gfx::tests
{

/// A position's bits.
using PositionBits = std::array<std::uint32_t, 3>;

/// The test graph: two clips blended by "speed".
inline constexpr animation::AnimationGraphDefinition SWING_GRAPH = animation::make_animation_graph([](animation::GraphBuilder& graph) {
    return graph.blend(graph.clip("slow"), graph.clip("fast"), graph.float_parameter("speed"));
});

/// A clip of the humanoid swinging a few joints about axes of their own.
inline auto
swinging_clip(const animation::SkeletonView& skeleton,
              std::string_view name,
              float duration) -> animation::AnimationClip
{
    using namespace gfx::animation;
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
inline auto
random_mesh(const animation::SkeletonView& skeleton,
            std::uint32_t vertices,
            std::uint32_t influences,
            std::uint32_t seed) -> animation::SkinnedMesh
{
    using namespace gfx::animation;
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

/// Whether two encoded directions are within one step in each 16-bit field (the top bit, a tangent's sign, equal).
inline auto
within_one_step(std::uint32_t first,
                std::uint32_t second) -> bool
{
    const auto low = [](std::uint32_t bits) { return static_cast<std::int32_t>(static_cast<std::int16_t>(bits & 0xFFFFU)); };
    const auto high = [](std::uint32_t bits) { return static_cast<std::int32_t>((bits >> 16U) & 0x7FFFU); };
    return std::abs(low(first) - low(second)) <= 1 && std::abs(high(first) - high(second)) <= 1 && (first & 0x80000000U) == (second & 0x80000000U);
}

/// A device on each GPU of the machine and an animation library of the humanoid, two swinging clips, a skin of its rest pose,
/// a mesh of 4 influences and one of 8, and the swing graph.
class AnimationGpuTest : public VulkanDeviceTest,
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

    /// The library, meshes of @p vertices (and @p vertices + 37 for 8 influences).
    void make_library(std::uint32_t vertices)
    {
        using namespace gfx::animation;
        using namespace gfx::animation::literals;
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
        m_slow = m_library.add_clip(swinging_clip(view, "slow", 1.3F));
        m_fast = m_library.add_clip(swinging_clip(view, "fast", 0.7F));
        m_clips = {ClipSlotBinding{.slot = "slow"_clip_slot, .clip = m_slow}, ClipSlotBinding{.slot = "fast"_clip_slot, .clip = m_fast}};
        m_skin = m_library.add_skin(Skin{view, "body", joints});
        m_four = m_library.add_mesh(random_mesh(view, vertices, 4, 11), m_skin);
        m_eight = m_library.add_mesh(random_mesh(view, vertices + 37, 8, 12), m_skin);
        m_skeleton = m_library.add_skeleton(std::move(humanoid));
        m_graph = m_library.add_graph(animation::AnimationGraph{SWING_GRAPH});
    }

    /// A character with @p mesh at speed @p speed.
    auto add_character(animation::SkinnedMeshHandle mesh,
                       float speed) -> animation::Character&
    {
        using namespace gfx::animation::literals;
        m_characters.push_back(m_system->create_character({.graph = m_graph, .skeleton = m_skeleton, .clips = m_clips, .mesh = mesh,
                                                           .world = {.position = {.z = 2.0F}}}));
        m_characters.back().set_parameter("speed"_parameter, speed);
        return m_characters.back();
    }

    /// One frame at @p time: the system's update, then the resolver's uploads and pass on the compute queue.
    auto frame(std::uint64_t number,
               double time = 0.0) -> animation::AnimationFrameReport
    {
        const animation::AnimationFrameReport report = m_system->update({.time = time, .delta_seconds = 1.0F / 30.0F, .frame = number});
        run<QueueType::COMPUTE>([&](ComputeRecorder& recorder) {
            m_resolver->prepare(recorder);
            m_resolver->record(recorder);
        });
        return report;
    }

    /// The CPU reference of @p palette's skinning of @p mesh with @p morph_weights.
    auto expected_vertices(std::span<const animation::AffineMatrix> palette,
                           animation::SkinnedMeshHandle mesh,
                           std::span<const float> morph_weights) -> std::vector<animation::SkinnedVertex>
    {
        std::vector<animation::SkinnedVertex> vertices(m_library.mesh(mesh).vertex_count());
        animation::skin_vertices(m_library.mesh(mesh), palette, morph_weights, 0, vertices);
        return vertices;
    }

    animation::AnimationLibrary m_library{};
    animation::SkeletonHandle m_skeleton{};
    animation::AnimationGraphHandle m_graph{};
    animation::ClipHandle m_slow{};
    animation::ClipHandle m_fast{};
    animation::SkinHandle m_skin{};
    animation::SkinnedMeshHandle m_four{};
    animation::SkinnedMeshHandle m_eight{};
    std::vector<animation::ClipSlotBinding> m_clips{};
    std::unique_ptr<animation::GpuAnimationResolver> m_resolver{};
    std::unique_ptr<animation::AnimationSystem> m_system{};
    std::vector<animation::Character> m_characters{};
};

} // namespace gfx::tests
