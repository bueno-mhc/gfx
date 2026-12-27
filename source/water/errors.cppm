/// @file errors.cppm
/// @brief Errors of the gfx water libraries. They join the gfx hierarchy (gfx::Error, a std::runtime_error):
///        - WaterError: a description or an operation that cannot be honored, naming the operation, every problem found and a
///          suggestion;
///        - gfx::BackendCapabilityError (core): something a device lacks (throw_unsupported()), so one catch covers every gfx
///          library.
/// @code
/// [gfx::water::SIMULATION] Water::fill: a level of nan m, a velocity of (0, 0) m/s
///   Suggestion: give three corners at least (or none: the whole domain) and finite values
///   Location: source/water/solver/solver.cpp:2741 (fill)
/// @endcode
export module gfx.water.errors;

import std;
export import gfx.core.errors;
import gfx.water.enums;

export namespace gfx::water
{

/// @brief Describes an operation of the water libraries that cannot be honored.
struct WaterErrorDescription
{
    WaterSubsystem subsystem = WaterSubsystem::SIMULATION; ///< The part of the libraries that refused.
    std::string operation{};                               ///< The operation, e.g. "Water::fill".
    std::string problem{};                                 ///< What is wrong (several problems: separated by semicolons).
    std::string suggestion{};                              ///< What to do instead; may be empty.
};

/// @brief Thrown when an operation of the water libraries cannot be honored.
class WaterError : public Error
{
public:
    /// @param description What failed, why, and what to do instead.
    /// @param location    Where the error was raised (defaults to the caller).
    explicit WaterError(WaterErrorDescription description,
                        std::source_location location = std::source_location::current());

    /// @brief The subsystem that refused.
    [[nodiscard]] auto subsystem() const noexcept -> WaterSubsystem;

    /// @brief What is wrong.
    [[nodiscard]] auto problem() const noexcept -> std::string_view;

    /// @brief What to do instead; may be empty.
    [[nodiscard]] auto suggestion() const noexcept -> std::string_view;

private:
    WaterSubsystem m_subsystem{};
    std::string m_problem{};
    std::string m_suggestion{};
};

/// @brief Throws gfx::BackendCapabilityError: @p subsystem cannot do @p capability for @p operation.
[[noreturn]] void throw_unsupported(WaterSubsystem subsystem,
                                    std::string_view operation,
                                    std::string_view capability,
                                    std::string_view reason,
                                    std::string_view suggestion,
                                    std::source_location location = std::source_location::current());

} // namespace gfx::water
