/// @file handles.cppm
/// @brief The handles and identifiers of the animation libraries. Handles (Handle<Tag> from gfx.core.handles, which this
///        module re-exports) name what a library or system owns — skeletons, clips, meshes, graphs, characters — one tag
///        per kind so kinds cannot be mixed. Identifiers (Identifier<Tag>) are hashed names known in data: joints,
///        graph parameters, clip slots, events, curves; written `"foot_l"_joint` after `using namespace
///        gfx::animation::literals;`, hashed at compile time (FNV-1a, the same hash `.gfxanim` files store).
export module gfx.animation.handles;

import std;
export import gfx.core.handles;

export namespace gfx::animation
{

// ================================================================================================= Handle tags

/// @brief Tag of SkeletonHandle.
struct SkeletonTag
{
    static constexpr std::string_view NAME = "Skeleton";
};

/// @brief Tag of ClipHandle.
struct ClipTag
{
    static constexpr std::string_view NAME = "AnimationClip";
};

/// @brief Tag of SkinHandle.
struct SkinTag
{
    static constexpr std::string_view NAME = "Skin";
};

/// @brief Tag of SkinnedMeshHandle.
struct SkinnedMeshTag
{
    static constexpr std::string_view NAME = "SkinnedMesh";
};

/// @brief Tag of AnimationGraphHandle.
struct AnimationGraphTag
{
    static constexpr std::string_view NAME = "AnimationGraph";
};

/// @brief Tag of CharacterHandle.
struct CharacterTag
{
    static constexpr std::string_view NAME = "Character";
};

/// @brief Tag of RigProfileHandle.
struct RigProfileTag
{
    static constexpr std::string_view NAME = "RigProfile";
};

// ================================================================================================= Handles

using SkeletonHandle = Handle<SkeletonTag>;             ///< Names a skeleton of an animation library.
using ClipHandle = Handle<ClipTag>;                     ///< Names an animation clip.
using SkinHandle = Handle<SkinTag>;                     ///< Names a skin (a palette of joints and inverse bind matrices).
using SkinnedMeshHandle = Handle<SkinnedMeshTag>;       ///< Names a mesh (skinned or static).
using AnimationGraphHandle = Handle<AnimationGraphTag>; ///< Names a compiled animation graph.
using CharacterHandle = Handle<CharacterTag>;           ///< Names a character of an animation system.
using RigProfileHandle = Handle<RigProfileTag>;         ///< Names a rig profile (limits, feet, masses, ragdoll parts).

/// @brief Any handle of the animation libraries.
template<class Type>
concept AnimationHandle =
    TaggedHandle<Type>
    && (std::same_as<Type, SkeletonHandle> || std::same_as<Type, ClipHandle> || std::same_as<Type, SkinHandle>
        || std::same_as<Type, SkinnedMeshHandle> || std::same_as<Type, AnimationGraphHandle> || std::same_as<Type, CharacterHandle>
        || std::same_as<Type, RigProfileHandle>);

// ================================================================================================= Identifier tags

/// @brief Tag of JointName.
struct JointNameTag
{
    static constexpr std::string_view NAME = "Joint";
};

/// @brief Tag of ParameterName.
struct ParameterNameTag
{
    static constexpr std::string_view NAME = "Parameter";
};

/// @brief Tag of ClipSlotName.
struct ClipSlotNameTag
{
    static constexpr std::string_view NAME = "ClipSlot";
};

/// @brief Tag of EventName.
struct EventNameTag
{
    static constexpr std::string_view NAME = "Event";
};

/// @brief Tag of CurveName.
struct CurveNameTag
{
    static constexpr std::string_view NAME = "Curve";
};

// ================================================================================================= Identifiers

using JointName = Identifier<JointNameTag>;         ///< Names a joint of a skeleton ("foot_l"_joint).
using ParameterName = Identifier<ParameterNameTag>; ///< Names a graph parameter ("speed"_parameter).
using ClipSlotName = Identifier<ClipSlotNameTag>;   ///< Names a clip slot of a graph ("walk"_clip_slot).
using EventName = Identifier<EventNameTag>;         ///< Names an animation event ("footstep"_event).
using CurveName = Identifier<CurveNameTag>;         ///< Names a float curve of a clip ("foot_contact_l"_curve).

/// @brief Any identifier of the animation libraries.
template<class Type>
concept AnimationIdentifier = std::same_as<Type, JointName> || std::same_as<Type, ParameterName> || std::same_as<Type, ClipSlotName>
                              || std::same_as<Type, EventName> || std::same_as<Type, CurveName>;

// ================================================================================================= Literals

/// @brief Compile-time identifiers: `using namespace gfx::animation::literals;` then `"foot_l"_joint`.
namespace literals
{

/// @brief The joint named @p name, e.g. `"foot_l"_joint`.
consteval auto
operator""_joint(const char* name,
                 std::size_t length) -> JointName
{
    return JointName{std::string_view{name, length}};
}

/// @brief The graph parameter named @p name, e.g. `"speed"_parameter`.
consteval auto
operator""_parameter(const char* name,
                     std::size_t length) -> ParameterName
{
    return ParameterName{std::string_view{name, length}};
}

/// @brief The clip slot named @p name, e.g. `"walk"_clip_slot`.
consteval auto
operator""_clip_slot(const char* name,
                     std::size_t length) -> ClipSlotName
{
    return ClipSlotName{std::string_view{name, length}};
}

/// @brief The animation event named @p name, e.g. `"footstep"_event`.
consteval auto
operator""_event(const char* name,
                 std::size_t length) -> EventName
{
    return EventName{std::string_view{name, length}};
}

/// @brief The clip curve named @p name, e.g. `"foot_contact_l"_curve`.
consteval auto
operator""_curve(const char* name,
                 std::size_t length) -> CurveName
{
    return CurveName{std::string_view{name, length}};
}

} // namespace literals

} // namespace gfx::animation

// Every animation handle instantiated here, once: the modules that use them then share these instantiations instead of
// each making its own, which GCC 16 fails to merge (a module file it cannot read back: §6.13 of the project memory).
template class gfx::Handle<gfx::animation::SkeletonTag>;
template class gfx::Handle<gfx::animation::ClipTag>;
template class gfx::Handle<gfx::animation::SkinTag>;
template class gfx::Handle<gfx::animation::SkinnedMeshTag>;
template class gfx::Handle<gfx::animation::AnimationGraphTag>;
template class gfx::Handle<gfx::animation::CharacterTag>;
template class gfx::Handle<gfx::animation::RigProfileTag>;
template class gfx::Identifier<gfx::animation::JointNameTag>;
template class gfx::Identifier<gfx::animation::ParameterNameTag>;
template class gfx::Identifier<gfx::animation::ClipSlotNameTag>;
template class gfx::Identifier<gfx::animation::EventNameTag>;
template class gfx::Identifier<gfx::animation::CurveNameTag>;
