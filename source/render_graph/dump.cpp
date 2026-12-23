/// @file dump.cpp
/// @brief The last compiled plan as text: a Mermaid flowchart or a Graphviz digraph (passes by queue, culled ones dashed,
///        resources with their lifetimes and places in memory, accesses as edges, barrier counts).
module gfx.render_graph;

import std;
import gfx.enums;
import gfx.errors;
import gfx.interface;
import gfx.render_graph.enums;
import gfx.render_graph.handles;
import :descriptions;
import :plan;
import :graph;
import :state;

namespace gfx::render_graph
{

namespace
{

/// Characters a label can hold in both formats (quotes and brackets replaced).
auto
label_text(std::string_view text) -> std::string
{
    std::string result;
    result.reserve(text.size());
    for (const char character : text)
    {
        switch (character)
        {
            case '"':
                result += '\'';
                break;
            case '[':
            case '{':
            case '<':
                result += '(';
                break;
            case ']':
            case '}':
            case '>':
                result += ')';
                break;
            case '\n':
                result += ' ';
                break;
            default:
                result += character;
                break;
        }
    }
    return result;
}

/// A queue's name as an identifier.
auto
queue_index_name(PassQueue queue) -> std::string_view
{
    switch (queue)
    {
        case PassQueue::HOST:
            return "host";
        case PassQueue::COMPUTE:
            return "compute";
        case PassQueue::TRANSFER:
            return "transfer";
        default:
            return "graphics";
    }
}

/// A resource's second line: lifetime, and its heap place when placed.
auto
resource_detail(const PlannedResource& resource) -> std::string
{
    std::string detail = std::format("{}", resource.lifetime);
    if (resource.kind == GraphResourceKind::TEXTURE)
    {
        detail += std::format(" {} {}x{}", resource.texture.format, resource.texture.size.extent.width, resource.texture.size.extent.height);
    }
    else if (resource.kind == GraphResourceKind::BUFFER)
    {
        detail += std::format(" {} bytes", resource.buffer.size);
    }
    if (resource.heap != PlannedResource::NO_HEAP)
    {
        detail += std::format(", heap {} at {}", resource.heap, resource.offset);
    }
    return detail;
}

/// The accesses of the kept passes: (position, resource, writes) once each.
auto
access_edges(const RenderGraphState& state,
             const CompiledGraph& plan) -> std::vector<std::tuple<std::uint32_t, std::uint32_t, bool>>
{
    std::vector<std::tuple<std::uint32_t, std::uint32_t, bool>> edges;
    for (std::uint32_t position = 0; position < plan.passes.size(); ++position)
    {
        const std::uint32_t declared = plan.passes[position].declared;
        if (declared >= state.passes.size())
        {
            continue;
        }
        const PassDeclaration& pass = state.passes[declared];
        for (std::uint32_t index = pass.first_access; index < pass.first_access + pass.access_count && index < state.accesses.size(); ++index)
        {
            const AccessDeclaration& access = state.accesses[index];
            edges.emplace_back(position, access.resource, access.mode != AccessMode::READ);
        }
    }
    std::ranges::sort(edges);
    const auto [first, last] = std::ranges::unique(edges);
    edges.erase(first, last);
    return edges;
}

} // namespace

auto
RenderGraph::mermaid() const -> std::string
{
    const CompiledGraph& plan = compiled();
    std::string text = "flowchart LR\n";

    // Passes grouped by queue, culled passes apart.
    for (const PassQueue queue : {PassQueue::HOST, PassQueue::GRAPHICS, PassQueue::COMPUTE, PassQueue::TRANSFER})
    {
        std::string members;
        for (std::uint32_t position = 0; position < plan.passes.size(); ++position)
        {
            const PlannedPass& pass = plan.passes[position];
            if (pass.queue != queue)
            {
                continue;
            }
            members += std::format("    p{}[\"{}. {}<br/>{}, {} barriers\"]\n", position, position, label_text(pass.name), pass.kind,
                                   pass.barrier_count + pass.post_barrier_count);
        }
        if (!members.empty())
        {
            text += std::format("  subgraph queue_{}[\"{}\"]\n{}  end\n", queue_index_name(queue), queue, members);
        }
    }
    for (std::uint32_t index = 0; index < plan.culled.size(); ++index)
    {
        text += std::format("  c{}[\"culled: {}\"]\n  style c{} stroke-dasharray: 5 5\n", index, label_text(plan.culled_names[index]), index);
    }

    // Resources used by kept passes.
    const auto edges = access_edges(*m_state, plan);
    std::vector<bool> shown(plan.resources.size(), false);
    for (const auto& [position, resource, writes] : edges)
    {
        if (resource < shown.size())
        {
            shown[resource] = true;
        }
    }
    for (std::uint32_t index = 0; index < plan.resources.size(); ++index)
    {
        if (shown[index])
        {
            const PlannedResource& resource = plan.resources[index];
            text += std::format("  r{}[(\"{}<br/>{}\")]\n", index, label_text(resource.name.empty() ? std::format("{} {}", resource.kind, index) : resource.name),
                                label_text(resource_detail(resource)));
        }
    }
    for (const auto& [position, resource, writes] : edges)
    {
        text += writes ? std::format("  p{} --> r{}\n", position, resource) : std::format("  r{} --> p{}\n", resource, position);
    }
    return text;
}

auto
RenderGraph::graphviz() const -> std::string
{
    const CompiledGraph& plan = compiled();
    std::string text = "digraph render_graph {\n  rankdir=LR;\n  node [fontname=\"Helvetica\"];\n";
    for (const PassQueue queue : {PassQueue::HOST, PassQueue::GRAPHICS, PassQueue::COMPUTE, PassQueue::TRANSFER})
    {
        std::string members;
        for (std::uint32_t position = 0; position < plan.passes.size(); ++position)
        {
            const PlannedPass& pass = plan.passes[position];
            if (pass.queue == queue)
            {
                members += std::format("    p{} [shape=box, label=\"{}. {}\\n{}, {} barriers\"];\n", position, position, label_text(pass.name),
                                       pass.kind, pass.barrier_count + pass.post_barrier_count);
            }
        }
        if (!members.empty())
        {
            text += std::format("  subgraph cluster_{} {{\n    label=\"{}\";\n{}  }}\n", queue_index_name(queue), queue, members);
        }
    }
    for (std::uint32_t index = 0; index < plan.culled.size(); ++index)
    {
        text += std::format("  c{} [shape=box, style=dashed, label=\"culled: {}\"];\n", index, label_text(plan.culled_names[index]));
    }
    const auto edges = access_edges(*m_state, plan);
    std::vector<bool> shown(plan.resources.size(), false);
    for (const auto& [position, resource, writes] : edges)
    {
        if (resource < shown.size())
        {
            shown[resource] = true;
        }
    }
    for (std::uint32_t index = 0; index < plan.resources.size(); ++index)
    {
        if (shown[index])
        {
            const PlannedResource& resource = plan.resources[index];
            text += std::format("  r{} [shape=ellipse, label=\"{}\\n{}\"];\n", index,
                                label_text(resource.name.empty() ? std::format("{} {}", resource.kind, index) : resource.name),
                                label_text(resource_detail(resource)));
        }
    }
    for (const auto& [position, resource, writes] : edges)
    {
        text += writes ? std::format("  p{} -> r{};\n", position, resource) : std::format("  r{} -> p{};\n", resource, position);
    }
    text += "}\n";
    return text;
}

} // namespace gfx::render_graph
