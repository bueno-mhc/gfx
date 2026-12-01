module gfx.assets.errors;

import std;
import gfx.core.enums;
import gfx.assets.enums;

namespace gfx::assets
{

namespace
{

/// The problems (one, or a count followed by one indented line each) and the suggestion line, as Error prints details.
auto
details_of(const AssetManagerErrorDescription& description) -> std::string
{
    std::string details;
    if (description.problems.size() == 1)
    {
        details = description.problems.front();
    }
    else
    {
        details = std::format("the request has {} problems:", description.problems.size());
        for (const std::string& problem : description.problems)
        {
            details += std::format("\n    {}", problem);
        }
    }
    if (!description.suggestion.empty())
    {
        details += std::format("\n  Suggestion: {}", description.suggestion);
    }
    return details;
}

} // namespace

AssetManagerError::AssetManagerError(AssetManagerErrorDescription description,
                                     std::source_location location)
    : Error(BackendIdentity{description.subsystem}, description.operation, details_of(description), location)
    , m_subsystem{description.subsystem}
    , m_problems{std::move(description.problems)}
    , m_suggestion{std::move(description.suggestion)}
{
}

auto
AssetManagerError::subsystem() const noexcept -> AssetSubsystem
{
    return m_subsystem;
}

auto
AssetManagerError::problems() const noexcept -> std::span<const std::string>
{
    return m_problems;
}

auto
AssetManagerError::suggestion() const noexcept -> std::string_view
{
    return m_suggestion;
}

void
throw_unsupported(AssetSubsystem subsystem,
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

} // namespace gfx::assets
