/// @file blending.cppm
/// @brief Blending local poses: OVERRIDE layers averaged by weight (rotations aligned to the same hemisphere, then
///        normalized), joints no override layer covers left at the rest pose, then ADDITIVE layers applied in order, each
///        scaled by its weight; every layer's weight multiplied per joint by its mask. Additive deltas are taken and applied
///        in the parent's space: rotation q ⊗ r⁻¹, translation t − r, scale s / r.
export module gfx.animation.runtime:blending;

import std;
import gfx.core.math;
import gfx.animation.enums;
import :transform;
import :skeleton;
import :pose;

export namespace gfx::animation
{

/// @brief A pose and how it joins the blend.
struct BlendLayer
{
    std::span<const SoaJointTransform> pose{};       ///< soa_group_count(joints) groups.
    float weight = 1.0F;                              ///< 0 to 1 (0: ignored).
    const JointMask* mask = nullptr;                  ///< Per-joint factors of the weight (null: every joint 1).
    LayerBlendMode mode = LayerBlendMode::OVERRIDE;   ///< Averaged, or added on top.
};

/// @brief The delta of @p pose from @p reference: rotation pose ⊗ reference⁻¹, translation pose − reference, scale
///        pose / reference.
[[nodiscard]] constexpr auto
additive_delta(const JointTransform& pose,
               const JointTransform& reference) noexcept -> JointTransform
{
    return {.translation = pose.translation - reference.translation,
            .rotation = pose.rotation * conjugate(reference.rotation),
            .scale = {.x = pose.scale.x / reference.scale.x, .y = pose.scale.y / reference.scale.y, .z = pose.scale.z / reference.scale.z}};
}

/// @brief @p delta applied to @p base at @p weight: the rotation by normalized linear interpolation from the identity,
///        translation and scale linearly (weight 1 gives back the pose the delta was taken from).
[[nodiscard]] constexpr auto
apply_additive(const JointTransform& base,
               const JointTransform& delta,
               float weight) noexcept -> JointTransform
{
    const float sign = delta.rotation.w < 0.0F ? -1.0F : 1.0F;
    const Quaternion partial = normalized(Quaternion{.x = delta.rotation.x * sign * weight,
                                                     .y = delta.rotation.y * sign * weight,
                                                     .z = delta.rotation.z * sign * weight,
                                                     .w = (1.0F - weight) + delta.rotation.w * sign * weight});
    return {.translation = base.translation + delta.translation * weight,
            .rotation = normalized(partial * base.rotation),
            .scale = {.x = base.scale.x * (1.0F + weight * (delta.scale.x - 1.0F)),
                      .y = base.scale.y * (1.0F + weight * (delta.scale.y - 1.0F)),
                      .z = base.scale.z * (1.0F + weight * (delta.scale.z - 1.0F))}};
}

/// @brief Blends @p layers into @p output (soa_group_count(joints) groups; it may be one of the layers' poses): every
///        OVERRIDE layer averaged by its weight × mask, joints whose total weight is under BLEND_WEIGHT_EPSILON at the
///        rest pose, then every ADDITIVE layer applied in order. Allocates nothing.
void blend_poses(const SkeletonView& skeleton,
                 std::span<const BlendLayer> layers,
                 std::span<SoaJointTransform> output) noexcept;

} // namespace gfx::animation
