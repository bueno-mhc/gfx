module gfx.water.errors;

import std;
import gfx.core.enums;
import gfx.water.enums;

namespace gfx::water
{

namespace
{

/// The problem and the suggestion line, as Error prints details.
auto
details_of(const WaterErrorDescription& description) -> std::string
{
    return description.suggestion.empty() ? description.problem : std::format("{}\n  Suggestion: {}", description.problem, description.suggestion);
}

} // namespace

WaterError::WaterError(WaterErrorDescription description,
                       std::source_location location)
    : Error(BackendIdentity{description.subsystem}, description.operation, details_of(description), location)
    , m_subsystem{description.subsystem}
    , m_problem{std::move(description.problem)}
    , m_suggestion{std::move(description.suggestion)}
{
}

auto
WaterError::subsystem() const noexcept -> WaterSubsystem
{
    return m_subsystem;
}

auto
WaterError::problem() const noexcept -> std::string_view
{
    return m_problem;
}

auto
WaterError::suggestion() const noexcept -> std::string_view
{
    return m_suggestion;
}

void
throw_unsupported(WaterSubsystem subsystem,
                  std::string_view operation,
                  std::string_view capability,
                  std::string_view reason,
                  std::string_view suggestion,
                  std::source_location location)
{
    throw BackendCapabilityError({.backend = BackendIdentity{subsystem},
                                  .operation = std::string{operation},
                                  .capability = std::string{capability},
                                  .reason = std::string{reason},
                                  .suggestion = std::string{suggestion}},
                                 location);
}

} // namespace gfx::water
