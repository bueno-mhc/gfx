// Blending: group by group (four joints), every layer's group read before the output's is written, so the output may be
// one of the layers' poses.
module gfx.animation.runtime;

import std;
import gfx.core.math;
import gfx.animation.enums;

namespace gfx::animation
{

void
blend_poses(const SkeletonView& skeleton,
            std::span<const BlendLayer> layers,
            std::span<SoaJointTransform> output) noexcept
{
    const std::uint32_t joint_count = skeleton.joint_count();
    const std::uint32_t groups = soa_group_count(joint_count);
    for (std::uint32_t group = 0; group < groups; ++group)
    {
        // The override layers' weighted sums, lane by lane.
        std::array<float, SOA_JOINTS> total{};
        std::array<Vector3, SOA_JOINTS> translation{};
        std::array<Vector3, SOA_JOINTS> scale{};
        std::array<Quaternion, SOA_JOINTS> rotation{};
        for (std::uint32_t lane = 0; lane < SOA_JOINTS; ++lane)
        {
            rotation[lane] = Quaternion{.w = 0.0F};
        }
        for (const BlendLayer& layer : layers)
        {
            if (layer.mode != LayerBlendMode::OVERRIDE || layer.weight <= 0.0F)
            {
                continue;
            }
            const SoaJointTransform& source = layer.pose[group];
            for (std::uint32_t lane = 0; lane < SOA_JOINTS; ++lane)
            {
                const std::uint32_t joint = group * SOA_JOINTS + lane;
                const float weight = joint < joint_count ? layer.weight * (layer.mask != nullptr ? layer.mask->weight(static_cast<JointIndex>(joint)) : 1.0F) : 0.0F;
                if (weight <= 0.0F)
                {
                    continue;
                }
                const JointTransform value = soa_joint(source, lane);
                const float sign = dot(rotation[lane], value.rotation) < 0.0F ? -weight : weight;
                rotation[lane] = {.x = rotation[lane].x + value.rotation.x * sign,
                                  .y = rotation[lane].y + value.rotation.y * sign,
                                  .z = rotation[lane].z + value.rotation.z * sign,
                                  .w = rotation[lane].w + value.rotation.w * sign};
                translation[lane] = translation[lane] + value.translation * weight;
                scale[lane] = scale[lane] + value.scale * weight;
                total[lane] += weight;
            }
        }

        // The averages, or the rest pose where no override layer reached.
        std::array<JointTransform, SOA_JOINTS> result{};
        const SoaJointTransform& rest = skeleton.rest_pose()[group];
        for (std::uint32_t lane = 0; lane < SOA_JOINTS; ++lane)
        {
            if (total[lane] < BLEND_WEIGHT_EPSILON)
            {
                result[lane] = soa_joint(rest, lane);
                continue;
            }
            const float inverse_total = 1.0F / total[lane];
            result[lane] = {.translation = translation[lane] * inverse_total, .rotation = normalized(rotation[lane]), .scale = scale[lane] * inverse_total};
        }

        // The additive layers on top, in order.
        for (const BlendLayer& layer : layers)
        {
            if (layer.mode != LayerBlendMode::ADDITIVE || layer.weight <= 0.0F)
            {
                continue;
            }
            const SoaJointTransform& source = layer.pose[group];
            for (std::uint32_t lane = 0; lane < SOA_JOINTS; ++lane)
            {
                const std::uint32_t joint = group * SOA_JOINTS + lane;
                const float weight = joint < joint_count ? layer.weight * (layer.mask != nullptr ? layer.mask->weight(static_cast<JointIndex>(joint)) : 1.0F) : 0.0F;
                if (weight > 0.0F)
                {
                    result[lane] = apply_additive(result[lane], soa_joint(source, lane), weight);
                }
            }
        }

        // Written last: the output may be a layer's pose.
        for (std::uint32_t lane = 0; lane < SOA_JOINTS; ++lane)
        {
            set_soa_joint(output[group], lane, group * SOA_JOINTS + lane < joint_count ? result[lane] : JointTransform{});
        }
    }
}

} // namespace gfx::animation
