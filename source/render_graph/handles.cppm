/// @file handles.cppm
/// @brief The render graph's typed, versioned handles: GraphTexture, GraphBuffer, GraphAccelerationStructure name a virtual
///        resource and one version of its contents (each write makes the next version); GraphPass names a declared pass.
///
/// Handles are 32-bit values: a resource index (20 bits) and a version (12 bits). Only the graph creates them (it is a
/// HandleIssuer); anyone may read their index and version. Handles of different kinds do not mix (they are different types),
/// and a handle is only meaningful for the frame of the graph that issued it.
export module gfx.render_graph.handles;

import std;
export import gfx.core.handles;
import gfx.render_graph.enums;

export namespace gfx::render_graph
{

/// @brief A virtual resource of kind @p Tag at one version of its contents.
template<class Tag>
class GraphResource
{
public:
    /// @brief Kind of resource this handle names.
    using TagType = Tag;

    /// @brief The invalid handle.
    constexpr GraphResource() noexcept = default;

    /// @brief Encodes a resource index and a version. Reserved for the graph.
    [[nodiscard]] static constexpr auto create([[maybe_unused]] HandleKey key,
                                               std::uint32_t resource,
                                               std::uint32_t version) noexcept -> GraphResource
    {
        GraphResource handle;
        handle.m_value = (version << GRAPH_RESOURCE_INDEX_BITS) | (resource & ((1U << GRAPH_RESOURCE_INDEX_BITS) - 1U));
        return handle;
    }

    /// @brief Whether the handle names a resource.
    [[nodiscard]] constexpr auto is_valid() const noexcept -> bool
    {
        return m_value != INVALID;
    }

    /// @brief Same as is_valid().
    [[nodiscard]] constexpr explicit operator bool() const noexcept
    {
        return is_valid();
    }

    /// @brief Index of the virtual resource in its frame's graph.
    [[nodiscard]] constexpr auto resource() const noexcept -> std::uint32_t
    {
        return m_value & ((1U << GRAPH_RESOURCE_INDEX_BITS) - 1U);
    }

    /// @brief Version of the contents: 0 before any write of the frame, then one more per write.
    [[nodiscard]] constexpr auto version() const noexcept -> std::uint32_t
    {
        return m_value >> GRAPH_RESOURCE_INDEX_BITS;
    }

    /// @brief Handles of one kind compare by value (resource, then version).
    [[nodiscard]] constexpr auto operator<=>(const GraphResource&) const noexcept = default;

private:
    static constexpr std::uint32_t INVALID = ~0U;

    std::uint32_t m_value = INVALID;
};

/// @brief Tag of graph textures.
struct GraphTextureTag
{
    static constexpr std::string_view NAME = "GraphTexture";
    static constexpr GraphResourceKind KIND = GraphResourceKind::TEXTURE;
};

/// @brief Tag of graph buffers.
struct GraphBufferTag
{
    static constexpr std::string_view NAME = "GraphBuffer";
    static constexpr GraphResourceKind KIND = GraphResourceKind::BUFFER;
};

/// @brief Tag of graph acceleration structures.
struct GraphAccelerationStructureTag
{
    static constexpr std::string_view NAME = "GraphAccelerationStructure";
    static constexpr GraphResourceKind KIND = GraphResourceKind::ACCELERATION_STRUCTURE;
};

/// @brief A texture of the graph at one version.
using GraphTexture = GraphResource<GraphTextureTag>;

/// @brief A buffer of the graph at one version.
using GraphBuffer = GraphResource<GraphBufferTag>;

/// @brief An acceleration structure of the graph at one version.
using GraphAccelerationStructure = GraphResource<GraphAccelerationStructureTag>;

/// @brief Any graph resource handle.
template<class Type>
concept GraphResourceHandle = requires { typename Type::TagType; } && std::same_as<Type, GraphResource<typename Type::TagType>>;

/// @brief A pass declared in the graph's current frame (for explicit dependencies).
class GraphPass
{
public:
    /// @brief The invalid pass.
    constexpr GraphPass() noexcept = default;

    /// @brief Names declared pass @p index. Reserved for the graph.
    [[nodiscard]] static constexpr auto create([[maybe_unused]] HandleKey key, std::uint32_t index) noexcept -> GraphPass
    {
        GraphPass pass;
        pass.m_index = index;
        return pass;
    }

    /// @brief Whether it names a pass.
    [[nodiscard]] constexpr auto is_valid() const noexcept -> bool
    {
        return m_index != INVALID;
    }

    /// @brief Index of the pass in declaration order.
    [[nodiscard]] constexpr auto index() const noexcept -> std::uint32_t
    {
        return m_index;
    }

    [[nodiscard]] constexpr auto operator<=>(const GraphPass&) const noexcept = default;

private:
    static constexpr std::uint32_t INVALID = ~0U;

    std::uint32_t m_index = INVALID;
};

/// @brief The two versions a history resource has in a frame: last frame's contents and this frame's.
template<class Handle>
struct History
{
    Handle previous{};          ///< Last frame's contents (read only; undefined in the first frame, see previous_valid).
    Handle current{};           ///< This frame's contents, written by a pass and kept for the next frame.
    bool previous_valid = false;///< Whether previous holds a frame's contents (false on the first frame and after a resize).
};

} // namespace gfx::render_graph

/// @brief Formats a graph handle as "GraphTexture(resource 3, version 2)" or "GraphTexture(invalid)".
template<class Tag>
struct std::formatter<gfx::render_graph::GraphResource<Tag>, char> : std::formatter<std::string_view, char>
{
    template<class FormatContext>
    auto format(const gfx::render_graph::GraphResource<Tag>& handle, FormatContext& context) const -> FormatContext::iterator
    {
        const std::string text = handle.is_valid()
            ? std::format("{}(resource {}, version {})", Tag::NAME, handle.resource(), handle.version())
            : std::format("{}(invalid)", Tag::NAME);
        return std::formatter<std::string_view, char>::format(text, context);
    }
};

// One instantiation per kind, shared by every importer (CLAUDE.md §6 defect 13: a handle instantiated by several modules
// can make a module file unreadable).
template class gfx::render_graph::GraphResource<gfx::render_graph::GraphTextureTag>;
template class gfx::render_graph::GraphResource<gfx::render_graph::GraphBufferTag>;
template class gfx::render_graph::GraphResource<gfx::render_graph::GraphAccelerationStructureTag>;
