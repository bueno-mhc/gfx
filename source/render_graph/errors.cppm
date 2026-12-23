/// @file errors.cppm
/// @brief Errors of the render graph.
///
/// **RenderGraphError** (a gfx::Error) is thrown when a frame's declarations cannot be compiled or a pass uses what it did not
/// declare. It lists every problem the compilation found, each naming its pass and its resource, and says what to do:
/// @code
/// [gfx::render_graph::COMPILATION] RenderGraph::compile: the graph has 2 problems:
///     READ_BEFORE_WRITE: pass 'lighting' reads 'shadow map' (version 0), which no pass wrote this frame
///     FORMAT_MISMATCH: pass 'scene' uses 'depth' (D32_SFLOAT) as color attachment 0
///   Suggestion: ...
///   Location: source/render_graph/compiler.cpp:120 (compile)
/// @endcode
/// What a device lacks is reported by gfx::BackendCapabilityError, as everywhere in gfx.
export module gfx.render_graph.errors;

import std;
export import gfx.core.errors;
import gfx.render_graph.enums;

export namespace gfx::render_graph
{

/// @brief One problem a validation found.
struct GraphIssue
{
    RenderGraphProblem problem = RenderGraphProblem::INVALID_DESCRIPTION; ///< What is wrong.
    std::string pass{};                                                    ///< The pass concerned ("" when none).
    std::string resource{};                                                ///< The resource concerned ("" when none).
    std::string message{};                                                 ///< A sentence saying what is wrong.
};

/// @brief Describes a render graph error.
struct RenderGraphErrorDescription
{
    RenderGraphSubsystem subsystem = RenderGraphSubsystem::COMPILATION; ///< The part of the graph that refused.
    std::string operation{};                                             ///< The operation, e.g. "RenderGraph::compile".
    std::vector<GraphIssue> issues{};                                    ///< Every problem found (at least one).
    std::string suggestion{};                                            ///< What to do instead; may be empty.
};

/// @brief Thrown when a frame's declarations cannot be compiled or executed as declared.
class RenderGraphError : public Error
{
public:
    /// @param description What failed, why, and what to do instead.
    /// @param location    Where the error was raised (defaults to the caller).
    explicit RenderGraphError(RenderGraphErrorDescription description,
                              std::source_location location = std::source_location::current());

    /// @brief The subsystem that refused.
    [[nodiscard]] auto subsystem() const noexcept -> RenderGraphSubsystem;

    /// @brief Every problem found.
    [[nodiscard]] auto issues() const noexcept -> std::span<const GraphIssue>;

    /// @brief Whether a problem of kind @p problem is among them.
    [[nodiscard]] auto has(RenderGraphProblem problem) const noexcept -> bool;

    /// @brief What to do instead; may be empty.
    [[nodiscard]] auto suggestion() const noexcept -> std::string_view;

private:
    RenderGraphSubsystem m_subsystem{};
    std::vector<GraphIssue> m_issues{};
    std::string m_suggestion{};
};

} // namespace gfx::render_graph
