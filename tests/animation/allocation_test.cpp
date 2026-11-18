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

// Global allocation functions of this executable: counted while g_counting is set.
auto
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

auto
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

} // namespace
