/// @file pose.cppm
/// @brief Poses: a local pose is a span of SoA groups (soa_group_count(joints) of them, the storage owned by the caller:
///        a character's block, a LocalPoseBuffer); a model pose is a span of AffineMatrix, one per joint. local_to_model()
///        turns the first into the second with SIMD kernels (matrices composed four joints at a time, then multiplied down
///        the hierarchy). Joint masks weigh joints for layered blending. Nothing here allocates except the buffers' and
///        masks' constructors.
export module gfx.animation.runtime:pose;

import std;
import gfx.animation.enums;
import gfx.animation.handles;
import :transform;
import :skeleton;

export namespace gfx::animation
{

/// @brief Storage for one local pose of a skeleton, initialized to its rest pose (allocates once).
class LocalPoseBuffer
{
public:
    /// @brief A pose of @p skeleton's joints at its rest pose.
    explicit LocalPoseBuffer(const SkeletonView& skeleton);

    /// @brief The groups, to read or write.
    [[nodiscard]] auto groups() noexcept -> std::span<SoaJointTransform>;

    /// @brief The groups, to read.
    [[nodiscard]] auto groups() const noexcept -> std::span<const SoaJointTransform>;

    /// @brief Joints of the pose.
    [[nodiscard]] auto joint_count() const noexcept -> std::uint32_t;

private:
    std::vector<SoaJointTransform> m_groups{};
    std::uint32_t m_joint_count = 0;
};

/// @brief Joint @p joint of the local pose @p groups.
[[nodiscard]] constexpr auto
pose_joint(std::span<const SoaJointTransform> groups,
           JointIndex joint) noexcept -> JointTransform
{
    return soa_joint(groups[joint / SOA_JOINTS], joint % SOA_JOINTS);
}

/// @brief Sets joint @p joint of the local pose @p groups to @p transform.
constexpr void
set_pose_joint(std::span<SoaJointTransform> groups,
               JointIndex joint,
               const JointTransform& transform) noexcept
{
    set_soa_joint(groups[joint / SOA_JOINTS], joint % SOA_JOINTS, transform);
}

/// @brief Copies @p skeleton's rest pose into @p groups (at least soa_group_count(skeleton.joint_count()) of them).
void copy_rest_pose(const SkeletonView& skeleton,
                    std::span<SoaJointTransform> groups) noexcept;

/// @brief The model-space matrix of each joint of the local pose @p local into @p model (one per joint): each joint's
///        local matrix (to_affine) multiplied by its parent's model matrix (multiply), with SIMD kernels whose results
///        are those of the constexpr functions bit for bit. Preconditions (checked; a violation logs a CRITICAL record and
///        terminates): @p local holds soa_group_count(joints) groups, @p model at least joint_count() matrices.
void local_to_model(const SkeletonView& skeleton,
                    std::span<const SoaJointTransform> local,
                    std::span<AffineMatrix> model) noexcept;

/// @brief Weights of the joints of a skeleton, from 0 (the layer leaves the joint alone) to 1: which joints a blend layer
///        affects. Fixed storage of MAXIMUM_JOINTS weights (no allocation).
class JointMask
{
public:
    /// @brief A mask of no joint.
    constexpr JointMask() noexcept = default;

    /// @brief Every one of @p joint_count joints at @p weight.
    [[nodiscard]] static constexpr auto uniform(std::uint32_t joint_count,
                                                float weight) noexcept -> JointMask
    {
        JointMask mask;
        mask.m_joint_count = std::min(joint_count, MAXIMUM_JOINTS);
        std::fill_n(mask.m_weights.begin(), mask.m_joint_count, weight);
        return mask;
    }

    /// @brief @p joints of @p skeleton (and, with @p include_descendants, everything below them) at @p weight, the
    ///        other joints at 0.
    /// @throws AnimationError naming every joint @p skeleton lacks.
    [[nodiscard]] static auto from_joints(const SkeletonView& skeleton,
                                          std::span<const JointName> joints,
                                          bool include_descendants = true,
                                          float weight = 1.0F) -> JointMask;

    /// @brief Joints the mask covers (its skeleton's).
    [[nodiscard]] constexpr auto joint_count() const noexcept -> std::uint32_t
    {
        return m_joint_count;
    }

    /// @brief Joint @p joint's weight.
    [[nodiscard]] constexpr auto weight(JointIndex joint) const noexcept -> float
    {
        return m_weights[joint];
    }

    /// @brief Sets joint @p joint's weight.
    constexpr void set_weight(JointIndex joint,
                              float weight) noexcept
    {
        m_weights[joint] = weight;
    }

    /// @brief Every weight, joint after joint (padded with 0 to whole SoA groups).
    [[nodiscard]] constexpr auto weights() const noexcept -> std::span<const float>
    {
        return std::span<const float>{m_weights}.first(soa_group_count(m_joint_count) * SOA_JOINTS);
    }

    /// @brief Equal coverage and weights.
    [[nodiscard]] constexpr auto operator==(const JointMask&) const noexcept -> bool = default;

private:
    alignas(16) std::array<float, MAXIMUM_JOINTS> m_weights{};
    std::uint32_t m_joint_count = 0;
};

} // namespace gfx::animation
