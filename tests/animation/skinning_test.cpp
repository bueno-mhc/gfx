// Skins and CPU skinning: octahedral directions and tangents within their precision, palettes as model × inverse bind
// (the rest pose skinned onto itself), linear blend skinning with 4 and 8 influences against a double-precision reference,
// morph deltas added before skinning, weights quantized to sum exactly 65535, static meshes, every problem of a mesh.
#include <gtest/gtest.h>

import std;
import gfx.animation;
import gfx.tests.animation_support;

namespace
{

using namespace gfx;
using namespace gfx::animation;

/// A random direction.
auto
random_direction(std::mt19937& generator) -> Vector3
{
    std::normal_distribution<float> normal{0.0F, 1.0F};
    return normalized(Vector3{.x = normal(generator), .y = normal(generator), .z = normal(generator)});
}

/// The angle between two unit vectors, in double precision (atan2 of the cross and dot products: an acos of a float dot
/// product cannot tell angles under a few ten-thousandths of a radian apart).
auto
angle(Vector3 first,
      Vector3 second) -> double
{
    const std::array<double, 3> a{first.x, first.y, first.z};
    const std::array<double, 3> b{second.x, second.y, second.z};
    const std::array<double, 3> cross{a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
    return std::atan2(std::sqrt(cross[0] * cross[0] + cross[1] * cross[1] + cross[2] * cross[2]), a[0] * b[0] + a[1] * b[1] + a[2] * b[2]);
}

static_assert(decode_direction(encode_direction({.z = 1.0F})).z == 1.0F);
static_assert(decode_direction(encode_direction({.z = -1.0F})).z == -1.0F);
static_assert(decode_tangent(encode_tangent({.x = 1.0F}, -1.0F)).w == -1.0F);

TEST(SkinningTest, DirectionsAndTangentsKeepTheirPrecision)
{
    std::mt19937 generator{31};
    double largest_direction = 0;
    double largest_tangent = 0;
    for (int trial = 0; trial < 10'000; ++trial)
    {
        const Vector3 direction = random_direction(generator);
        largest_direction = std::max(largest_direction, angle(direction, decode_direction(encode_direction(direction))));
        const float handedness = trial % 2 == 0 ? 1.0F : -1.0F;
        const Vector4 tangent = decode_tangent(encode_tangent(direction, handedness));
        largest_tangent = std::max(largest_tangent, angle(direction, {.x = tangent.x, .y = tangent.y, .z = tangent.z}));
        ASSERT_EQ(tangent.w, handedness);
    }
    EXPECT_LT(largest_direction, 1.0e-4) << "16 bits per component: hundredths of a degree";
    EXPECT_LT(largest_tangent, 2.0e-4) << "15 bits for y";
}

TEST(SkinningTest, ThePaletteOfTheBindPoseIsTheIdentity)
{
    const Skeleton skeleton = tests::humanoid();
    std::vector<AffineMatrix> model(skeleton.joint_count());
    local_to_model(skeleton, skeleton.view().rest_pose(), model);
    std::vector<SkinJoint> joints;
    for (std::uint32_t joint = 0; joint < skeleton.joint_count(); ++joint)
    {
        joints.push_back({.joint = static_cast<JointIndex>(joint), .inverse_bind = inverse(model[joint])});
    }
    const Skin skin{skeleton, "body", joints};
    std::vector<AffineMatrix> palette(skin.view().size());
    skinning_matrices(model, skin, palette);
    for (const AffineMatrix& entry : palette)
    {
        for (std::size_t row = 0; row < 3; ++row)
        {
            const std::array<float, 4> values{entry.rows[row].x, entry.rows[row].y, entry.rows[row].z, entry.rows[row].w};
            for (std::size_t column = 0; column < 4; ++column)
            {
                EXPECT_NEAR(values[column], row == column ? 1.0F : 0.0F, 1.0e-6F);
            }
        }
    }
    EXPECT_THROW((Skin{skeleton, "broken", std::array{SkinJoint{.joint = 99}}}), AnimationError);
    EXPECT_THROW((Skin{skeleton, "flat", std::array{SkinJoint{.joint = 1, .inverse_bind = {.rows = {Vector4{}, Vector4{}, Vector4{}}}}}}), AnimationError);
}

TEST(SkinningTest, LinearBlendSkinningMatchesADoublePrecisionReference)
{
    std::mt19937 generator{32};
    for (const std::uint32_t influences : {4U, 8U})
    {
        // A random mesh, a palette of random transforms.
        constexpr std::uint32_t VERTICES = 1000;
        constexpr std::uint32_t PALETTE = 30;
        std::uniform_real_distribution<float> coordinate{-1.0F, 1.0F};
        std::uniform_real_distribution<float> unit{0.0F, 1.0F};
        std::uniform_int_distribution<int> palette_index{0, PALETTE - 1};
        std::vector<Vector3> positions;
        std::vector<Vector3> normals;
        std::vector<std::uint8_t> joints;
        std::vector<float> weights;
        for (std::uint32_t vertex = 0; vertex < VERTICES; ++vertex)
        {
            positions.push_back({.x = coordinate(generator), .y = coordinate(generator), .z = coordinate(generator)});
            normals.push_back(random_direction(generator));
            for (std::uint32_t influence = 0; influence < influences; ++influence)
            {
                joints.push_back(static_cast<std::uint8_t>(palette_index(generator)));
                weights.push_back(influence < 3 ? unit(generator) : 0.0F);
            }
        }
        const SkinnedMesh mesh{{.name = "random", .influences = influences, .palette_size = PALETTE, .positions = positions, .normals = normals,
                                .joints = joints, .weights = weights}};
        std::vector<AffineMatrix> palette;
        for (std::uint32_t entry = 0; entry < PALETTE; ++entry)
        {
            palette.push_back(to_affine(tests::random_joint_transform(generator)));
        }
        std::vector<SkinnedVertex> skinned(VERTICES);
        skin_vertices(mesh, palette, {}, 0, skinned);

        // The reference: the stored (quantized) weights, each matrix applied in double precision.
        const SkinnedMeshView view = mesh.view();
        const SkinnedMeshView::Parts& parts = view.parts();
        for (std::uint32_t vertex = 0; vertex < VERTICES; ++vertex)
        {
            std::array<double, 3> expected{};
            std::array<double, 3> normal{};
            const Vector3 stored_normal = decode_direction(parts.normals[vertex]);
            std::uint32_t total = 0;
            for (std::uint32_t influence = 0; influence < influences; ++influence)
            {
                const std::size_t slot = std::size_t{vertex} * influences + influence;
                const AffineMatrix& matrix = palette[parts.joints[slot]];
                const double weight = parts.weights[slot] / 65535.0;
                total += parts.weights[slot];
                const std::array<Vector4, 3>& rows = matrix.rows;
                for (std::size_t row = 0; row < 3; ++row)
                {
                    expected[row] += weight * (static_cast<double>(rows[row].x) * positions[vertex].x + static_cast<double>(rows[row].y) * positions[vertex].y
                                               + static_cast<double>(rows[row].z) * positions[vertex].z + rows[row].w);
                    normal[row] += weight * (static_cast<double>(rows[row].x) * stored_normal.x + static_cast<double>(rows[row].y) * stored_normal.y
                                             + static_cast<double>(rows[row].z) * stored_normal.z);
                }
            }
            ASSERT_EQ(total, 65535U) << "weights sum exactly to one";
            EXPECT_NEAR(skinned[vertex].position.x, expected[0], 2.0e-5);
            EXPECT_NEAR(skinned[vertex].position.y, expected[1], 2.0e-5);
            EXPECT_NEAR(skinned[vertex].position.z, expected[2], 2.0e-5);
            const double length = std::sqrt(normal[0] * normal[0] + normal[1] * normal[1] + normal[2] * normal[2]);
            const Vector3 reference_normal{.x = static_cast<float>(normal[0] / length), .y = static_cast<float>(normal[1] / length),
                                           .z = static_cast<float>(normal[2] / length)};
            EXPECT_LT(angle(decode_direction(skinned[vertex].normal), reference_normal), 2.0e-4) << vertex;
        }

        // A range of vertices gives the same bits as the whole.
        std::vector<SkinnedVertex> part(100);
        skin_vertices(mesh, palette, {}, 450, part);
        EXPECT_EQ(std::memcmp(part.data(), skinned.data() + 450, part.size() * sizeof(SkinnedVertex)), 0);
    }
}

TEST(SkinningTest, MorphDeltasAreAddedBeforeSkinning)
{
    const std::array positions{Vector3{}, Vector3{.x = 1.0F}};
    const std::array normals{Vector3{.y = 1.0F}, Vector3{.y = 1.0F}};
    const std::array first_deltas{Vector3{.y = 1.0F}, Vector3{}};
    const std::array second_deltas{Vector3{.z = 2.0F}, Vector3{.z = 4.0F}};
    const std::array targets{MorphTargetDescription{.positions = first_deltas}, MorphTargetDescription{.positions = second_deltas}};
    const std::array<std::uint8_t, 8> joints{};
    const std::array weights{1.0F, 0.0F, 0.0F, 0.0F, 1.0F, 0.0F, 0.0F, 0.0F};
    const SkinnedMesh mesh{{.name = "face", .influences = 4, .palette_size = 1, .positions = positions, .normals = normals, .joints = joints,
                            .weights = weights, .morph_targets = targets}};
    EXPECT_EQ(mesh.view().parts().morph_deltas.size(), 3U) << "the zero delta is dropped";
    EXPECT_EQ(mesh.view().parts().morph_target_count, 2U);
    const std::array palette{to_affine({.translation = {.x = 10.0F}})};
    std::array<SkinnedVertex, 2> skinned{};
    skin_vertices(mesh, palette, std::array{0.5F, 0.25F}, 0, skinned);
    // (A whole weight is 65535 × (1 / 65535) in floats: one, give or take its last bit.)
    const auto near = [](Vector3 actual, Vector3 expected) { return length(actual - expected) < 1.0e-5F; };
    EXPECT_TRUE(near(skinned[0].position, {.x = 10.0F, .y = 0.5F, .z = 0.5F}));
    EXPECT_TRUE(near(skinned[1].position, {.x = 11.0F, .z = 1.0F}));
    skin_vertices(mesh, palette, {}, 0, skinned);
    EXPECT_TRUE(near(skinned[0].position, {.x = 10.0F})) << "no weights: no morphing";
}

TEST(SkinningTest, WeightsAreQuantizedToSumExactly)
{
    std::mt19937 generator{33};
    std::uniform_real_distribution<float> unit{0.0F, 1.0F};
    std::array<std::uint16_t, 8> words{};
    for (int trial = 0; trial < 10'000; ++trial)
    {
        std::array<float, 8> weights{};
        for (float& weight : weights)
        {
            weight = unit(generator) < 0.3F ? 0.0F : unit(generator);
        }
        weights[static_cast<std::size_t>(trial % 8)] += 0.01F;
        ASSERT_TRUE(quantize_weights(weights, words));
        ASSERT_EQ(std::accumulate(words.begin(), words.end(), 0U), 65535U);
    }
    EXPECT_FALSE(quantize_weights(std::array{0.0F, 0.0F}, words));
    EXPECT_FALSE(quantize_weights(std::array{-1.0F, 2.0F}, words));
}

TEST(SkinningTest, StaticMeshesKeepTheirVerticesAndBadMeshesAreRefused)
{
    const std::array positions{Vector3{.x = 1.0F, .y = 2.0F, .z = 3.0F}};
    const std::array normals{Vector3{.z = 1.0F}};
    const SkinnedMesh rock{{.name = "rock", .influences = 0, .positions = positions, .normals = normals}};
    std::array<SkinnedVertex, 1> output{};
    skin_vertices(rock, {}, {}, 0, output);
    EXPECT_EQ(output[0].position, positions[0]);
    EXPECT_EQ(decode_direction(output[0].normal), (Vector3{.z = 1.0F}));
    try
    {
        const std::array<std::uint8_t, 4> joints{0, 1, 2, 9};
        const std::array weights{0.0F, 0.0F, 0.0F, 0.0F};
        const std::array<std::uint32_t, 2> indices{0, 5};
        const SkinnedMesh broken{{.name = "broken", .influences = 4, .palette_size = 4, .positions = positions, .normals = {}, .joints = joints,
                                  .weights = weights, .indices = indices}};
        FAIL() << "accepted";
    }
    catch (const AnimationError& error)
    {
        EXPECT_EQ(error.problems().size(), 4U) << error.what(); // normals, indices, joint 9, weights all 0
    }
}

} // namespace
