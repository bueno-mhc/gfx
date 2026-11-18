/// @file animation_test_support.cppm
/// @brief Helpers of the animation tests: a humanoid skeleton of 23 joints (a sixth SoA group partly filled), random
///        local poses with non-uniform scales, blobs copied to aligned or misaligned storage, and the checksums of a blob
///        recomputed after a test damaged its content (so the content checks, not the checksums, find the damage).
export module gfx.tests.animation_support;

import std;
import gfx.core.binary;
import gfx.animation;

export namespace gfx::tests
{

/// @brief The joints of a small humanoid: pelvis (root), spine chain, head, two arms, two legs with feet and toes.
[[nodiscard]] auto humanoid_joints() -> std::vector<animation::JointDescription>
{
    using animation::JointDescription;
    using animation::NO_PARENT_JOINT;
    const auto at = [](float x, float y, float z) { return animation::JointTransform{.translation = {.x = x, .y = y, .z = z}}; };
    return {
        JointDescription{.name = "pelvis", .parent = NO_PARENT_JOINT, .rest = at(0.0F, 1.0F, 0.0F)},       // 0
        JointDescription{.name = "spine_01", .parent = 0, .rest = at(0.0F, 0.1F, 0.0F)},                   // 1
        JointDescription{.name = "spine_02", .parent = 1, .rest = at(0.0F, 0.15F, 0.0F)},                  // 2
        JointDescription{.name = "spine_03", .parent = 2, .rest = at(0.0F, 0.15F, 0.0F)},                  // 3
        JointDescription{.name = "neck", .parent = 3, .rest = at(0.0F, 0.15F, 0.0F)},                      // 4
        JointDescription{.name = "head", .parent = 4, .rest = at(0.0F, 0.1F, 0.0F)},                       // 5
        JointDescription{.name = "clavicle_l", .parent = 3, .rest = at(0.05F, 0.1F, 0.0F)},                // 6
        JointDescription{.name = "upper_arm_l", .parent = 6, .rest = at(0.15F, 0.0F, 0.0F)},               // 7
        JointDescription{.name = "lower_arm_l", .parent = 7, .rest = at(0.28F, 0.0F, 0.0F)},               // 8
        JointDescription{.name = "hand_l", .parent = 8, .rest = at(0.25F, 0.0F, 0.0F)},                    // 9
        JointDescription{.name = "clavicle_r", .parent = 3, .rest = at(-0.05F, 0.1F, 0.0F)},               // 10
        JointDescription{.name = "upper_arm_r", .parent = 10, .rest = at(-0.15F, 0.0F, 0.0F)},             // 11
        JointDescription{.name = "lower_arm_r", .parent = 11, .rest = at(-0.28F, 0.0F, 0.0F)},             // 12
        JointDescription{.name = "hand_r", .parent = 12, .rest = at(-0.25F, 0.0F, 0.0F)},                  // 13
        JointDescription{.name = "thigh_l", .parent = 0, .rest = at(0.1F, -0.05F, 0.0F)},                  // 14
        JointDescription{.name = "calf_l", .parent = 14, .rest = at(0.0F, -0.45F, 0.0F)},                  // 15
        JointDescription{.name = "foot_l", .parent = 15, .rest = at(0.0F, -0.42F, 0.0F)},                  // 16
        JointDescription{.name = "ball_l", .parent = 16, .rest = at(0.0F, -0.05F, 0.12F)},                 // 17
        JointDescription{.name = "thigh_r", .parent = 0, .rest = at(-0.1F, -0.05F, 0.0F)},                 // 18
        JointDescription{.name = "calf_r", .parent = 18, .rest = at(0.0F, -0.45F, 0.0F)},                  // 19
        JointDescription{.name = "foot_r", .parent = 19, .rest = at(0.0F, -0.42F, 0.0F)},                  // 20
        JointDescription{.name = "ball_r", .parent = 20, .rest = at(0.0F, -0.05F, 0.12F)},                 // 21
        JointDescription{.name = "weapon", .parent = 13, .rest = at(0.05F, 0.0F, 0.0F)},                   // 22
    };
}

/// @brief The humanoid as a Skeleton.
[[nodiscard]] auto humanoid() -> animation::Skeleton
{
    const std::vector<animation::JointDescription> joints = humanoid_joints();
    return animation::Skeleton{"humanoid", joints};
}

/// @brief A random unit quaternion.
[[nodiscard]] auto random_rotation(std::mt19937& generator) -> Quaternion
{
    std::normal_distribution<float> normal{0.0F, 1.0F};
    float x = normal(generator);
    float y = normal(generator);
    float z = normal(generator);
    float w = normal(generator);
    const float length = std::sqrt(x * x + y * y + z * z + w * w);
    return {.x = x / length, .y = y / length, .z = z / length, .w = w / length};
}

/// @brief A random local transform: translation within ±1, any rotation, scales 0.5 to 2 per axis (non-uniform).
[[nodiscard]] auto random_joint_transform(std::mt19937& generator) -> animation::JointTransform
{
    std::uniform_real_distribution<float> offset{-1.0F, 1.0F};
    std::uniform_real_distribution<float> scale{0.5F, 2.0F};
    return {.translation = {.x = offset(generator), .y = offset(generator), .z = offset(generator)},
            .rotation = random_rotation(generator),
            .scale = {.x = scale(generator), .y = scale(generator), .z = scale(generator)}};
}

/// @brief A random local pose of @p skeleton's joints (padding lanes left at the identity).
[[nodiscard]] auto random_pose(const animation::SkeletonView& skeleton,
                               std::mt19937& generator) -> std::vector<animation::SoaJointTransform>
{
    std::vector<animation::SoaJointTransform> groups(animation::soa_group_count(skeleton.joint_count()));
    for (std::uint32_t joint = 0; joint < skeleton.joint_count(); ++joint)
    {
        animation::set_pose_joint(groups, static_cast<animation::JointIndex>(joint), random_joint_transform(generator));
    }
    return groups;
}

/// @brief Bytes at an address of a chosen alignment: a blob copied @p misalignment bytes past a 16-byte boundary.
class PlacedBlob
{
public:
    /// @brief A copy of @p blob @p misalignment bytes past an aligned address.
    explicit PlacedBlob(std::span<const std::byte> blob,
                        std::size_t misalignment = 0)
        : m_storage(blob.size() + 32)
    {
        const auto address = reinterpret_cast<std::uintptr_t>(m_storage.data());
        const std::size_t start = (16 - address % 16) % 16 + misalignment;
        std::ranges::copy(blob, m_storage.begin() + static_cast<std::ptrdiff_t>(start));
        m_bytes = std::span<std::byte>{m_storage}.subspan(start, blob.size());
    }

    /// @brief The placed bytes.
    [[nodiscard]] auto bytes() noexcept -> std::span<std::byte>
    {
        return m_bytes;
    }

private:
    std::vector<std::byte> m_storage;
    std::span<std::byte> m_bytes{};
};

/// @brief Recomputes every section's checksum and the header's, after a test changed a section's content. Entries the
///        test made unreadable (a table or a section outside the blob) are left as they are.
void refresh_checksums(std::span<std::byte> blob)
{
    using animation::asset_layout::Header;
    using animation::asset_layout::SectionEntry;
    const std::uint64_t count = load_little_endian<std::uint32_t>(blob, Header::SECTION_COUNT);
    const std::uint64_t table = load_little_endian<std::uint32_t>(blob, Header::SECTION_TABLE_OFFSET);
    if (table >= Header::SIZE && table + count * SectionEntry::SIZE <= blob.size())
    {
        for (std::uint64_t index = 0; index < count; ++index)
        {
            const auto entry = static_cast<std::size_t>(table + index * SectionEntry::SIZE);
            const std::uint64_t offset = load_little_endian<std::uint64_t>(blob, entry + SectionEntry::OFFSET);
            const std::uint64_t size = load_little_endian<std::uint64_t>(blob, entry + SectionEntry::BYTES);
            if (offset <= blob.size() && size <= blob.size() - offset)
            {
                store_little_endian(blob, entry + SectionEntry::CHECKSUM,
                                    xxhash64(blob.subspan(static_cast<std::size_t>(offset), static_cast<std::size_t>(size))));
            }
        }
    }
    store_little_endian(blob, Header::CHECKSUM, xxhash64(blob.subspan(Header::SIZE)));
}

} // namespace gfx::tests
