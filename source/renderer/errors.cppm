/// @file errors.cppm
/// @brief Errors of the renderer: the gfx error classes, raised with the renderer's subsystem as their origin
///        ("[gfx::renderer::SCENE] Scene::add_mesh: ...").
///
/// - gfx::InvalidUsageError: a description the renderer cannot honor (a mesh without triangles, an index past its vertices,
///   a full pool), with what to do instead.
/// - gfx::InvalidHandleError: a handle that is null or names a removed object.
/// - gfx::BackendCapabilityError: something the device lacks (indirect draws whose count is read from a buffer, ...).
export module gfx.renderer.errors;

import std;
export import gfx.core.errors;
import gfx.renderer.enums;

export namespace gfx::renderer
{

/// @brief Throws an InvalidUsageError of @p subsystem.
[[noreturn]] inline void
throw_invalid_usage(RendererSubsystem subsystem,
                    std::string_view operation,
                    std::string problem,
                    std::string suggestion,
                    std::source_location location = std::source_location::current())
{
    throw InvalidUsageError(
        {
            .backend = BackendIdentity{subsystem},
            .operation = std::string{operation},
            .problem = std::move(problem),
            .suggestion = std::move(suggestion),
        },
        location);
}

/// @brief Throws an InvalidHandleError of @p subsystem for a handle of kind @p handle_type.
[[noreturn]] inline void
throw_invalid_handle(RendererSubsystem subsystem,
                     std::string_view operation,
                     std::string_view handle_type,
                     std::string problem,
                     std::source_location location = std::source_location::current())
{
    throw InvalidHandleError(
        {
            .backend = BackendIdentity{subsystem},
            .operation = std::string{operation},
            .handle_type = std::string{handle_type},
            .problem = std::move(problem),
        },
        location);
}

/// @brief Throws a BackendCapabilityError of @p subsystem: the device lacks @p capability.
[[noreturn]] inline void
throw_unsupported(RendererSubsystem subsystem,
                  std::string_view operation,
                  std::string_view capability,
                  std::string reason,
                  std::string suggestion,
                  std::source_location location = std::source_location::current())
{
    throw BackendCapabilityError(
        {
            .backend = subsystem,
            .operation = std::string{operation},
            .capability = std::string{capability},
            .reason = std::move(reason),
            .suggestion = std::move(suggestion),
        },
        location);
}

} // namespace gfx::renderer
