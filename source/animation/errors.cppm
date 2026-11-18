/// @file errors.cppm
/// @brief Errors of the animation libraries. They join the gfx hierarchy (gfx::Error, a std::runtime_error):
///        - AnimationError: a description or an operation that cannot be honored (a skeleton with a cycle, a joint name
///          used twice, a pose of the wrong size), naming the subsystem, the operation, every problem found and a
///          suggestion;
///        - gfx::BackendCapabilityError (core): something a device or a backend lacks (throw_unsupported(), naming the
///          capability), so one catch covers every gfx library.
///        Normal outcomes are values, not exceptions: reading a `.gfxanim` blob returns std::expected (AssetReadError in
///        gfx.animation.format), and the per-frame paths never throw (problems are counted in frame reports).
/// @code
/// [gfx::animation::SAMPLING] Skeleton::Skeleton: the description has 2 problems:
///     joint 3 ('hand_l'): its parent 7 comes after it (parents must precede their children)
///     joint 5 ('hand_l'): the name is used by joint 3 too
///   Suggestion: order joints so that every parent comes first, and give each joint its own name.
///   Location: source/animation/runtime/skeleton.cpp:120 (Skeleton)
/// @endcode
export module gfx.animation.errors;

import std;
export import gfx.core.errors;
import gfx.animation.enums;

export namespace gfx::animation
{

/// @brief Describes an operation of the animation libraries that cannot be honored.
struct AnimationErrorDescription
{
    AnimationSubsystem subsystem = AnimationSubsystem::SAMPLING; ///< The part of the libraries that refused.
    std::string operation{};                                     ///< The operation, e.g. "Skeleton::Skeleton".
    std::vector<std::string> problems{};                         ///< Every problem found (at least one).
    std::string suggestion{};                                    ///< What to do instead; may be empty.
};

/// @brief Thrown when an operation of the animation libraries cannot be honored.
class AnimationError : public Error
{
public:
    /// @param description What failed, why, and what to do instead.
    /// @param location    Where the error was raised (defaults to the caller).
    explicit AnimationError(AnimationErrorDescription description,
                            std::source_location location = std::source_location::current());

    /// @brief The subsystem that refused.
    [[nodiscard]] auto subsystem() const noexcept -> AnimationSubsystem;

    /// @brief Every problem found.
    [[nodiscard]] auto problems() const noexcept -> std::span<const std::string>;

    /// @brief What to do instead; may be empty.
    [[nodiscard]] auto suggestion() const noexcept -> std::string_view;

private:
    AnimationSubsystem m_subsystem{};
    std::vector<std::string> m_problems{};
    std::string m_suggestion{};
};

/// @brief Throws gfx::BackendCapabilityError: @p subsystem cannot do @p capability for @p operation.
[[noreturn]] void throw_unsupported(AnimationSubsystem subsystem,
                                    std::string_view operation,
                                    std::string_view capability,
                                    std::string_view reason,
                                    std::string_view suggestion,
                                    std::source_location location = std::source_location::current());

} // namespace gfx::animation
