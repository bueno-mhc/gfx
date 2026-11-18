// Joint transforms and poses: to_affine() and multiply() against an independent double-precision composition of
// translation, rotation and non-uniform scale (glTF's matrix semantics, shear included); local_to_model()'s SIMD kernels
// against the constexpr functions bit for bit, for every number of joints in a partly filled last group; inverses; masks.
#include <gtest/gtest.h>

import std;
import gfx.animation;
import gfx.tests.animation_support;

namespace
{

using namespace gfx;
using namespace gfx::animation;
using namespace gfx::animation::literals;

/// A 4×4 matrix in double precision, row-major.
using Double4 = std::array<std::array<double, 4>, 4>;

/// T · R · S in double precision, computed from the definitions (rotation matrix of a unit quaternion).
auto
reference_matrix(const JointTransform& transform) -> Double4
{
    const double x = transform.rotation.x;
    const double y = transform.rotation.y;
    const double z = transform.rotation.z;
    const double w = transform.rotation.w;
    const std::array<std::array<double, 3>, 3> rotation{{{1 - 2 * (y * y + z * z), 2 * (x * y - w * z), 2 * (x * z + w * y)},
                                                         {2 * (x * y + w * z), 1 - 2 * (x * x + z * z), 2 * (y * z - w * x)},
                                                         {2 * (x * z - w * y), 2 * (y * z + w * x), 1 - 2 * (x * x + y * y)}}};
    const std::array<double, 3> scale{transform.scale.x, transform.scale.y, transform.scale.z};
    const std::array<double, 3> translation{transform.translation.x, transform.translation.y, transform.translation.z};
    Double4 matrix{};
    for (std::size_t row = 0; row < 3; ++row)
    {
        for (std::size_t column = 0; column < 3; ++column)
        {
            matrix[row][column] = rotation[row][column] * scale[column];
        }
        matrix[row][3] = translation[row];
    }
    matrix[3][3] = 1;
    return matrix;
}

auto
product(const Double4& first,
        const Double4& second) -> Double4
{
    Double4 result{};
    for (std::size_t row = 0; row < 4; ++row)
    {
        for (std::size_t column = 0; column < 4; ++column)
        {
            for (std::size_t index = 0; index < 4; ++index)
            {
                result[row][column] += first[row][index] * second[index][column];
            }
        }
    }
    return result;
}

/// The largest difference between @p matrix and the first three rows of @p reference.
auto
largest_difference(const AffineMatrix& matrix,
                   const Double4& reference) -> double
{
    double largest = 0;
    for (std::size_t row = 0; row < 3; ++row)
    {
        const std::array<float, 4> values{matrix.rows[row].x, matrix.rows[row].y, matrix.rows[row].z, matrix.rows[row].w};
        for (std::size_t column = 0; column < 4; ++column)
        {
            largest = std::max(largest, std::abs(values[column] - reference[row][column]));
        }
    }
    return largest;
}

// The functions work in constant expressions.
static_assert(to_affine(JointTransform{}) == AffineMatrix{});
static_assert(multiply(AffineMatrix{}, AffineMatrix{}) == AffineMatrix{});
static_assert(transform_point(to_affine({.translation = {.x = 1.0F}, .scale = {.x = 2.0F, .y = 2.0F, .z = 2.0F}}), {.x = 1.0F}).x == 3.0F);
static_assert(soa_group_count(0) == 0 && soa_group_count(1) == 1 && soa_group_count(4) == 1 && soa_group_count(5) == 2);
static_assert(is_valid_joint_transform(JointTransform{}));
static_assert(!is_valid_joint_transform({.rotation = {.x = 1.0F, .w = 1.0F}}), "not of unit length");
static_assert(!is_valid_joint_transform({.translation = {.x = std::numeric_limits<float>::infinity()}}));

TEST(PoseTest, MatricesMatchTheDefinitionOfTranslationRotationAndScale)
{
    std::mt19937 generator{1};
    for (int trial = 0; trial < 1000; ++trial)
    {
        const JointTransform parent = tests::random_joint_transform(generator);
        const JointTransform child = tests::random_joint_transform(generator);
        EXPECT_LT(largest_difference(to_affine(child), reference_matrix(child)), 1.0e-6);
        const Double4 model = product(reference_matrix(parent), reference_matrix(child));
        EXPECT_LT(largest_difference(multiply(to_affine(parent), to_affine(child)), model), 1.0e-5) << "trial " << trial;
    }
}

TEST(PoseTest, InversesUndoTheirMatrices)
{
    std::mt19937 generator{2};
    for (int trial = 0; trial < 1000; ++trial)
    {
        const AffineMatrix matrix = to_affine(tests::random_joint_transform(generator));
        const AffineMatrix identity = multiply(matrix, inverse(matrix));
        EXPECT_LT(largest_difference(identity, Double4{{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}}}), 1.0e-5);
        const Matrix4 converted = to_matrix4(matrix);
        EXPECT_EQ(converted.columns[3].x, matrix.rows[0].w);
        EXPECT_EQ(converted.columns[1].z, matrix.rows[2].y);
        EXPECT_EQ(converted.columns[3].w, 1.0F);
    }
}

TEST(PoseTest, TheSimdKernelsGiveTheConstexprFunctionsBitsForEveryJointCount)
{
    // Chains of 1 to 13 joints (every number of lanes in a last group), and the humanoid; random poses.
    std::mt19937 generator{3};
    for (std::uint32_t count = 1; count <= 13; ++count)
    {
        std::vector<JointDescription> joints;
        std::vector<std::string> names;
        for (std::uint32_t joint = 0; joint < count; ++joint)
        {
            names.push_back(std::format("joint_{}", joint));
        }
        for (std::uint32_t joint = 0; joint < count; ++joint)
        {
            joints.push_back({.name = names[joint], .parent = joint == 0 ? NO_PARENT_JOINT : static_cast<JointIndex>((joint - 1) / 2)});
        }
        const Skeleton skeleton{"chain", joints};
        for (int trial = 0; trial < 20; ++trial)
        {
            const std::vector<SoaJointTransform> local = tests::random_pose(skeleton, generator);
            std::vector<AffineMatrix> model(count + 1);
            const AffineMatrix sentinel{.rows = {Vector4{.x = 7.0F}, Vector4{.x = 7.0F}, Vector4{.x = 7.0F}}};
            model.back() = sentinel;
            local_to_model(skeleton, local, model);
            EXPECT_EQ(model.back(), sentinel) << "only joint_count matrices are written";

            // The reference: each joint's matrix, then its parent's times it.
            std::vector<AffineMatrix> expected(count);
            for (std::uint32_t joint = 0; joint < count; ++joint)
            {
                const AffineMatrix matrix = to_affine(pose_joint(local, static_cast<JointIndex>(joint)));
                const JointIndex parent = skeleton.view().parents()[joint];
                expected[joint] = parent == NO_PARENT_JOINT ? matrix : multiply(expected[parent], matrix);
            }
            for (std::uint32_t joint = 0; joint < count; ++joint)
            {
                ASSERT_EQ(std::memcmp(&model[joint], &expected[joint], sizeof(AffineMatrix)), 0) << count << " joints, joint " << joint;
            }
        }
    }
}

TEST(PoseTest, TheRestPoseOfTheHumanoidPutsItsFeetOnTheGround)
{
    const Skeleton skeleton = tests::humanoid();
    LocalPoseBuffer pose{skeleton};
    EXPECT_EQ(pose.joint_count(), 23U);
    EXPECT_EQ(pose.groups().size(), 6U);
    std::vector<AffineMatrix> model(skeleton.joint_count());
    local_to_model(skeleton, pose.groups(), model);
    const Vector3 foot = translation_of(model[*skeleton.view().find_joint("foot_l"_joint)]);
    EXPECT_NEAR(foot.y, 0.08F, 1.0e-6F);
    EXPECT_NEAR(foot.x, 0.1F, 1.0e-6F);
    const Vector3 weapon = translation_of(model[*skeleton.view().find_joint("weapon"_joint)]);
    EXPECT_NEAR(weapon.x, -0.68F, 1.0e-6F);

    // Writing a joint and copying the rest pose back.
    set_pose_joint(pose.groups(), 3, {.translation = {.y = 2.0F}});
    EXPECT_EQ(pose_joint(pose.groups(), 3).translation.y, 2.0F);
    copy_rest_pose(skeleton, pose.groups());
    EXPECT_EQ(pose_joint(pose.groups(), 3), skeleton.view().rest_transform(3));
}

TEST(PoseTest, MasksCoverNamedJointsAndTheirDescendants)
{
    const Skeleton skeleton = tests::humanoid();
    const SkeletonView view = skeleton;
    const std::array legs{"thigh_l"_joint, "thigh_r"_joint};
    const JointMask mask = JointMask::from_joints(view, legs, true, 0.5F);
    EXPECT_EQ(mask.joint_count(), 23U);
    EXPECT_EQ(mask.weights().size(), 24U) << "whole SoA groups";
    for (std::uint32_t joint = 0; joint < view.joint_count(); ++joint)
    {
        const bool leg = view.joint_name(static_cast<JointIndex>(joint)).starts_with("thigh") || view.joint_name(static_cast<JointIndex>(joint)).starts_with("calf")
                         || view.joint_name(static_cast<JointIndex>(joint)).starts_with("foot") || view.joint_name(static_cast<JointIndex>(joint)).starts_with("ball");
        EXPECT_EQ(mask.weight(static_cast<JointIndex>(joint)), leg ? 0.5F : 0.0F) << view.joint_name(static_cast<JointIndex>(joint));
    }
    const JointMask alone = JointMask::from_joints(view, std::array{"spine_02"_joint}, false);
    EXPECT_EQ(alone.weight(2), 1.0F);
    EXPECT_EQ(alone.weight(3), 0.0F);
    EXPECT_EQ(JointMask::uniform(23, 1.0F).weight(22), 1.0F);
    EXPECT_THROW((void)JointMask::from_joints(view, std::array{"tail"_joint}), AnimationError);
}

} // namespace
