/// @file skeleton.cppm
/// @brief Skeletons: joints ordered so that every parent precedes its children (one forward pass computes model space),
///        at most MAXIMUM_JOINTS, each with a unique name and a rest pose. SkeletonView reads one in place — from a
///        Skeleton built in code or from a `.gfxanim` asset — through spans laid out as the format stores them, so the
///        algorithms take a SkeletonView whatever owns the data. Views are cheap to copy and allocate nothing.
export module gfx.animation.runtime:skeleton;

import std;
import gfx.core.handles;
import gfx.animation.enums;
import gfx.animation.handles;
import :transform;

export namespace gfx::animation
{

/// @brief A joint as a description gives it.
struct JointDescription
{
    std::string_view name{};           ///< Unique in its skeleton, not empty.
    JointIndex parent = NO_PARENT_JOINT; ///< Its parent's index (smaller than its own), or NO_PARENT_JOINT for a root.
    JointTransform rest{};             ///< Its local transform in the rest pose.
};

/// @brief A joint's name as skeletons store it: the FNV-1a hash JointName uses and the index of its text.
struct JointNameRecord
{
    std::uint32_t hash = 0; ///< JointName::from_name(text).value().
    std::uint32_t name = 0; ///< Index in the skeleton's NameTable.

    /// @brief Equal members.
    [[nodiscard]] constexpr auto operator==(const JointNameRecord&) const noexcept -> bool = default;
};

/// @brief Names stored as (offset, size) pairs into UTF-8 characters, as the NAMES section of `.gfxanim` files does.
class NameTable
{
public:
    /// @brief No names.
    constexpr NameTable() noexcept = default;

    /// @brief The names of @p entries (two words each: offset and size in @p characters).
    constexpr NameTable(std::span<const std::uint32_t> entries,
                        std::span<const char> characters) noexcept
        : m_entries{entries}
        , m_characters{characters}
    {
    }

    /// @brief Names held.
    [[nodiscard]] constexpr auto count() const noexcept -> std::size_t
    {
        return m_entries.size() / 2;
    }

    /// @brief Name @p index (below count()).
    [[nodiscard]] constexpr auto name(std::size_t index) const noexcept -> std::string_view
    {
        return std::string_view{m_characters.data() + m_entries[2 * index], m_entries[2 * index + 1]};
    }

private:
    std::span<const std::uint32_t> m_entries{};
    std::span<const char> m_characters{};
};

/// @brief A skeleton's data read in place (spans into a Skeleton or a `.gfxanim` blob, which must outlive the view).
class SkeletonView
{
public:
    /// @brief The parts of a view, as their owner lays them out.
    struct Parts
    {
        std::string_view name{};                         ///< The skeleton's name.
        std::span<const JointIndex> parents{};           ///< One per joint.
        std::span<const SoaJointTransform> rest_pose{};  ///< soa_group_count(joints) groups; padding lanes hold the identity.
        std::span<const JointNameRecord> joint_names{};  ///< One per joint.
        NameTable names{};                               ///< The texts joint_names refer to.
        std::uint64_t hash = 0;                          ///< skeleton_hash() of the hierarchy and names.
    };

    /// @brief An empty view (no joints).
    constexpr SkeletonView() noexcept = default;

    /// @brief A view of @p parts (consistent: the owner checked them).
    constexpr explicit SkeletonView(const Parts& parts) noexcept
        : m_parts{parts}
    {
    }

    /// @brief The skeleton's name.
    [[nodiscard]] constexpr auto name() const noexcept -> std::string_view
    {
        return m_parts.name;
    }

    /// @brief Joints (at most MAXIMUM_JOINTS).
    [[nodiscard]] constexpr auto joint_count() const noexcept -> std::uint32_t
    {
        return static_cast<std::uint32_t>(m_parts.parents.size());
    }

    /// @brief Each joint's parent (smaller than its index) or NO_PARENT_JOINT.
    [[nodiscard]] constexpr auto parents() const noexcept -> std::span<const JointIndex>
    {
        return m_parts.parents;
    }

    /// @brief The rest pose in SoA groups (soa_group_count(joint_count()) of them).
    [[nodiscard]] constexpr auto rest_pose() const noexcept -> std::span<const SoaJointTransform>
    {
        return m_parts.rest_pose;
    }

    /// @brief Joint @p joint's rest transform.
    [[nodiscard]] constexpr auto rest_transform(JointIndex joint) const noexcept -> JointTransform
    {
        return soa_joint(m_parts.rest_pose[joint / SOA_JOINTS], joint % SOA_JOINTS);
    }

    /// @brief Joint @p joint's name.
    [[nodiscard]] constexpr auto joint_name(JointIndex joint) const noexcept -> std::string_view
    {
        return m_parts.names.name(m_parts.joint_names[joint].name);
    }

    /// @brief Joint @p joint's name hash (JointName's value).
    [[nodiscard]] constexpr auto joint_name_hash(JointIndex joint) const noexcept -> std::uint32_t
    {
        return m_parts.joint_names[joint].hash;
    }

    /// @brief The joint named @p name, or nullopt.
    [[nodiscard]] constexpr auto find_joint(JointName name) const noexcept -> std::optional<JointIndex>
    {
        for (std::size_t joint = 0; joint < m_parts.joint_names.size(); ++joint)
        {
            if (m_parts.joint_names[joint].hash == name.value())
            {
                return static_cast<JointIndex>(joint);
            }
        }
        return std::nullopt;
    }

    /// @brief The joint named @p name (a run-time text), or nullopt.
    [[nodiscard]] constexpr auto find_joint(std::string_view name) const noexcept -> std::optional<JointIndex>
    {
        const std::optional<JointIndex> joint = find_joint(JointName::from_name(name));
        return joint && joint_name(*joint) == name ? joint : std::nullopt;
    }

    /// @brief Whether @p ancestor is @p joint or one of its ancestors.
    [[nodiscard]] constexpr auto is_ancestor(JointIndex ancestor,
                                             JointIndex joint) const noexcept -> bool
    {
        for (JointIndex current = joint; current != NO_PARENT_JOINT; current = m_parts.parents[current])
        {
            if (current == ancestor)
            {
                return true;
            }
        }
        return false;
    }

    /// @brief The hash of the hierarchy and joint names (skeleton_hash()): skeletons with the same hash have the same
    ///        joints in the same order, so poses, clips and skins made for one fit the other.
    [[nodiscard]] constexpr auto hash() const noexcept -> std::uint64_t
    {
        return m_parts.hash;
    }

    /// @brief The parts, for writers and copies.
    [[nodiscard]] constexpr auto parts() const noexcept -> const Parts&
    {
        return m_parts;
    }

private:
    Parts m_parts{};
};

/// @brief FNV-1a (64 bits) of the joint count, then each joint's parent (2 bytes, little-endian) and name hash (4 bytes):
///        what makes skeletons compatible. Written in `.gfxanim` files and checked when read.
[[nodiscard]] constexpr auto
skeleton_hash(std::span<const JointIndex> parents,
              std::span<const JointNameRecord> joint_names) noexcept -> std::uint64_t
{
    std::uint64_t hash = 0xCBF29CE484222325ULL;
    const auto add = [&hash](std::uint64_t value, std::size_t bytes) constexpr
    {
        for (std::size_t index = 0; index < bytes; ++index)
        {
            hash ^= (value >> (8 * index)) & 0xFFU;
            hash *= 0x100000001B3ULL;
        }
    };
    add(parents.size(), 4);
    for (std::size_t joint = 0; joint < parents.size(); ++joint)
    {
        add(parents[joint], 2);
        add(joint_names[joint].hash, 4);
    }
    return hash;
}

/// @brief A skeleton built in code (or copied from a view): owns its data, gives a SkeletonView of it. Every part lives in
///        a vector (the names too), so moving the skeleton keeps earlier views valid; a copy has its own data.
class Skeleton
{
public:
    /// @brief Checks and stores @p joints.
    /// @throws AnimationError listing every problem: no joint, more than MAXIMUM_JOINTS, a parent not before its child,
    ///         an empty or repeated name (or two names with the same hash), a rest transform not finite or whose rotation
    ///         is not of unit length.
    Skeleton(std::string_view name,
             std::span<const JointDescription> joints);

    /// @brief A copy of @p view's data (for a skeleton that must outlive its asset).
    explicit Skeleton(const SkeletonView& view);

    /// @brief A view of this skeleton (valid while it lives).
    [[nodiscard]] auto view() const noexcept -> SkeletonView;

    /// @brief Joints.
    [[nodiscard]] auto joint_count() const noexcept -> std::uint32_t;

    /// @brief The view's conversion, so a Skeleton can be passed where a SkeletonView is taken.
    [[nodiscard]] operator SkeletonView() const noexcept; // NOLINT(google-explicit-constructor): a view of itself

private:
    /// Appends @p text to the name table; returns its index.
    auto add_name(std::string_view text) -> std::uint32_t;

private:
    std::vector<JointIndex> m_parents{};
    std::vector<SoaJointTransform> m_rest_pose{};
    std::vector<JointNameRecord> m_joint_names{};
    std::vector<std::uint32_t> m_name_entries{};
    std::vector<char> m_name_characters{};
    std::uint32_t m_name = 0; ///< The skeleton's own name, in the table after the joints'.
    std::uint64_t m_hash = 0;
};

} // namespace gfx::animation
