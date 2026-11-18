// Poses: rest poses copied, local poses turned into model space by the SIMD kernels (pose_kernels.cpp), joint masks.
module;

#include "pose_kernels.hpp"

module gfx.animation.runtime;

import std;
import gfx.core.log;
import gfx.animation.enums;
import gfx.animation.errors;
import gfx.animation.handles;

namespace gfx::animation
{

namespace
{

static_assert(sizeof(SoaJointTransform) == 40 * sizeof(float), "the kernels read a group as 40 floats");
static_assert(sizeof(AffineMatrix) == 12 * sizeof(float), "the kernels read a matrix as 12 floats");
static_assert(sizeof(JointIndex) == sizeof(unsigned short), "the kernels read parents as unsigned short");

/// Stops the program when a precondition of a per-frame function is broken (they cannot throw): the record says which.
void
require(bool condition,
        std::string_view operation,
        std::string_view problem) noexcept
{
    if (!condition) [[unlikely]]
    {
        log_message(LogSeverity::CRITICAL, "gfx::animation::SAMPLING", "{}: {}", operation, problem);
        std::terminate();
    }
}

} // namespace

LocalPoseBuffer::LocalPoseBuffer(const SkeletonView& skeleton)
    : m_groups{skeleton.rest_pose().begin(), skeleton.rest_pose().end()}
    , m_joint_count{skeleton.joint_count()}
{
}

auto
LocalPoseBuffer::groups() noexcept -> std::span<SoaJointTransform>
{
    return m_groups;
}

auto
LocalPoseBuffer::groups() const noexcept -> std::span<const SoaJointTransform>
{
    return m_groups;
}

auto
LocalPoseBuffer::joint_count() const noexcept -> std::uint32_t
{
    return m_joint_count;
}

void
copy_rest_pose(const SkeletonView& skeleton,
               std::span<SoaJointTransform> groups) noexcept
{
    require(groups.size() >= skeleton.rest_pose().size(), "copy_rest_pose", "the pose has fewer SoA groups than the skeleton");
    std::ranges::copy(skeleton.rest_pose(), groups.begin());
}

void
local_to_model(const SkeletonView& skeleton,
               std::span<const SoaJointTransform> local,
               std::span<AffineMatrix> model) noexcept
{
    // Local matrices four joints at a time, then each joint times its parent's model matrix, parents first.
    const std::uint32_t joint_count = skeleton.joint_count();
    require(local.size() >= soa_group_count(joint_count), "local_to_model", "the local pose has fewer SoA groups than the skeleton needs");
    require(model.size() >= joint_count, "local_to_model", "the model pose has fewer matrices than the skeleton has joints");
    pose_kernels::compose_matrices(&local.data()->translation_x[0], joint_count, &model.data()->rows[0].x);
    pose_kernels::multiply_hierarchy(skeleton.parents().data(), joint_count, &model.data()->rows[0].x);
}

auto
JointMask::from_joints(const SkeletonView& skeleton,
                       std::span<const JointName> joints,
                       bool include_descendants,
                       float weight) -> JointMask
{
    // The joints named, every one of them in the skeleton.
    JointMask mask;
    mask.m_joint_count = skeleton.joint_count();
    std::array<bool, MAXIMUM_JOINTS> selected{};
    std::vector<std::string> problems;
    for (const JointName name : joints)
    {
        if (const std::optional<JointIndex> joint = skeleton.find_joint(name))
        {
            selected[*joint] = true;
        }
        else
        {
            problems.push_back(std::format("skeleton '{}' has no joint {}", skeleton.name(), name));
        }
    }
    if (!problems.empty())
    {
        throw AnimationError({.subsystem = AnimationSubsystem::SAMPLING,
                              .operation = "JointMask::from_joints",
                              .problems = std::move(problems),
                              .suggestion = "name joints of the skeleton the mask is for"});
    }

    // Descendants follow their parents (parents come first).
    for (std::uint32_t joint = 0; joint < mask.m_joint_count; ++joint)
    {
        const JointIndex parent = skeleton.parents()[joint];
        if (include_descendants && parent != NO_PARENT_JOINT && selected[parent])
        {
            selected[joint] = true;
        }
        mask.m_weights[joint] = selected[joint] ? weight : 0.0F;
    }
    return mask;
}

} // namespace gfx::animation
