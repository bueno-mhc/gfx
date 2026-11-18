// Skeletons built in code: every problem of a description is found and reported at once; names and rest poses are laid
// out as `.gfxanim` files store them (a name table, SoA groups padded with the identity), so a Skeleton's view and an
// asset's are the same kind of thing.
module gfx.animation.runtime;

import std;
import gfx.core.handles;
import gfx.animation.enums;
import gfx.animation.errors;
import gfx.animation.handles;

namespace gfx::animation
{

namespace
{

/// The problems of @p joints, one text each.
auto
problems_of(std::span<const JointDescription> joints) -> std::vector<std::string>
{
    std::vector<std::string> problems;
    if (joints.empty())
    {
        problems.emplace_back("a skeleton needs at least one joint");
    }
    if (joints.size() > MAXIMUM_JOINTS)
    {
        problems.push_back(std::format("{} joints: a skeleton has at most {}", joints.size(), MAXIMUM_JOINTS));
    }
    for (std::size_t index = 0; index < joints.size(); ++index)
    {
        const JointDescription& joint = joints[index];
        const std::string label = std::format("joint {} ('{}')", index, joint.name);

        // Its parent first, a name of its own, a usable rest transform.
        if (joint.parent != NO_PARENT_JOINT && joint.parent >= index)
        {
            problems.push_back(std::format("{}: its parent {} does not come before it (parents must precede their children)", label, joint.parent));
        }
        if (joint.name.empty())
        {
            problems.push_back(std::format("joint {}: it has no name", index));
        }
        for (std::size_t other = 0; other < index && !joint.name.empty(); ++other)
        {
            if (joints[other].name == joint.name)
            {
                problems.push_back(std::format("{}: the name is used by joint {} too", label, other));
                break;
            }
            if (JointName::from_name(joints[other].name) == JointName::from_name(joint.name))
            {
                problems.push_back(std::format("{}: the name has the same hash as joint {}'s ('{}'): rename one", label, other, joints[other].name));
                break;
            }
        }
        if (!is_valid_joint_transform(joint.rest))
        {
            const Quaternion& rotation = joint.rest.rotation;
            problems.push_back(std::format("{}: the rest transform is not finite or its rotation is not of unit length (length² {})", label,
                                           rotation.x * rotation.x + rotation.y * rotation.y + rotation.z * rotation.z + rotation.w * rotation.w));
        }
    }
    return problems;
}

} // namespace

Skeleton::Skeleton(std::string_view name,
                   std::span<const JointDescription> joints)
{
    // Every problem at once.
    std::vector<std::string> problems = problems_of(joints);
    if (!problems.empty())
    {
        throw AnimationError({.subsystem = AnimationSubsystem::SAMPLING,
                              .operation = "Skeleton::Skeleton",
                              .problems = std::move(problems),
                              .suggestion = "order joints so that every parent comes first, give each joint its own name, and use finite "
                                            "transforms with unit quaternions"});
    }

    // Parents, names and rest pose (whole SoA groups: the padding lanes keep the identity).
    const auto count = static_cast<std::uint32_t>(joints.size());
    m_parents.reserve(count);
    m_joint_names.reserve(count);
    m_rest_pose.resize(soa_group_count(count));
    for (std::uint32_t index = 0; index < count; ++index)
    {
        const JointDescription& joint = joints[index];
        m_parents.push_back(joint.parent);
        m_joint_names.push_back({.hash = JointName::from_name(joint.name).value(), .name = add_name(joint.name)});
        set_soa_joint(m_rest_pose[index / SOA_JOINTS], index % SOA_JOINTS, joint.rest);
    }
    m_name = add_name(name);
    m_hash = skeleton_hash(m_parents, m_joint_names);
}

Skeleton::Skeleton(const SkeletonView& view)
    : m_parents{view.parents().begin(), view.parents().end()}
    , m_rest_pose{view.rest_pose().begin(), view.rest_pose().end()}
{
    // The names copied into this skeleton's own table.
    m_joint_names.reserve(view.joint_count());
    for (std::uint32_t joint = 0; joint < view.joint_count(); ++joint)
    {
        m_joint_names.push_back({.hash = view.joint_name_hash(static_cast<JointIndex>(joint)),
                                 .name = add_name(view.joint_name(static_cast<JointIndex>(joint)))});
    }
    m_name = add_name(view.name());
    m_hash = view.hash();
}

auto
Skeleton::add_name(std::string_view text) -> std::uint32_t
{
    const auto index = static_cast<std::uint32_t>(m_name_entries.size() / 2);
    m_name_entries.push_back(static_cast<std::uint32_t>(m_name_characters.size()));
    m_name_entries.push_back(static_cast<std::uint32_t>(text.size()));
    m_name_characters.insert(m_name_characters.end(), text.begin(), text.end());
    return index;
}

auto
Skeleton::view() const noexcept -> SkeletonView
{
    const NameTable names{m_name_entries, m_name_characters};
    return SkeletonView{SkeletonView::Parts{.name = names.name(m_name),
                                            .parents = m_parents,
                                            .rest_pose = m_rest_pose,
                                            .joint_names = m_joint_names,
                                            .names = names,
                                            .hash = m_hash}};
}

auto
Skeleton::joint_count() const noexcept -> std::uint32_t
{
    return static_cast<std::uint32_t>(m_parents.size());
}

Skeleton::operator SkeletonView() const noexcept
{
    return view();
}

} // namespace gfx::animation
