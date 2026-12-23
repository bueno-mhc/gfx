module gfx.render_graph.errors;

import std;
import gfx.core.enums;
import gfx.render_graph.enums;

namespace gfx::render_graph
{

namespace
{

/// The problems (one, or a count followed by one indented line each) and the suggestion line, as Error prints details.
auto
details_of(const RenderGraphErrorDescription& description) -> std::string
{
    std::string details;
    if (description.issues.size() == 1)
    {
        details = std::format("{}: {}", description.issues.front().problem, description.issues.front().message);
    }
    else
    {
        details = std::format("the graph has {} problems:", description.issues.size());
        for (const GraphIssue& issue : description.issues)
        {
            details += std::format("\n    {}: {}", issue.problem, issue.message);
        }
    }
    if (!description.suggestion.empty())
    {
        details += std::format("\n  Suggestion: {}", description.suggestion);
    }
    return details;
}

} // namespace

RenderGraphError::RenderGraphError(RenderGraphErrorDescription description,
                                   std::source_location location)
    : Error(BackendIdentity{description.subsystem}, description.operation, details_of(description), location)
    , m_subsystem{description.subsystem}
    , m_issues{std::move(description.issues)}
    , m_suggestion{std::move(description.suggestion)}
{
}

auto
RenderGraphError::subsystem() const noexcept -> RenderGraphSubsystem
{
    return m_subsystem;
}

auto
RenderGraphError::issues() const noexcept -> std::span<const GraphIssue>
{
    return m_issues;
}

auto
RenderGraphError::has(RenderGraphProblem problem) const noexcept -> bool
{
    return std::ranges::any_of(m_issues, [problem](const GraphIssue& issue) { return issue.problem == problem; });
}

auto
RenderGraphError::suggestion() const noexcept -> std::string_view
{
    return m_suggestion;
}

} // namespace gfx::render_graph
