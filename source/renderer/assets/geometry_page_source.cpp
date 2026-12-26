/// @file geometry_page_source.cpp
/// @brief GeometryPageSource: the renderer's VirtualGeometrySource over a GeometryPageProvider (renderer_assets.cppm).
module gfx.renderer.assets;

import std;
import gfx.enums;
import gfx.errors;
import gfx.handles;
import gfx.interface;
import gfx.render_graph;
import gfx.renderer;
import gfx.renderer.assets.shaders;

namespace gfx::renderer_assets
{
namespace
{

using render_graph::GraphBuffer;
using render_graph::ImportedBuffer;
using render_graph::PassBuilder;
using render_graph::PassContext;
using render_graph::RenderGraph;

constexpr std::string_view OPERATION = "GeometryPageSource";

// geometry_selection.comp's modes.
constexpr std::uint32_t MODE_CLEAR = 0;
constexpr std::uint32_t MODE_START = 1;
constexpr std::uint32_t MODE_NODES = 2;
constexpr std::uint32_t MODE_GROUPS = 3;

// A list's arguments: {count, workgroups, 1, 1}.
constexpr std::uint64_t ARGUMENT_BYTES = 16;
constexpr std::uint32_t NODE_LISTS = 3;
constexpr std::uint32_t LISTS = NODE_LISTS + 1;
constexpr std::uint32_t WORKGROUP = 64;

// The feedback buffers' header (VirtualTextureFeedbackReadback's layout: appended, capacity, two reserved words), then entries of
// two words (geometry, page).
constexpr std::uint32_t FEEDBACK_HEADER_WORDS = 4;

// geometry_selection.comp's push constants.
struct SelectionPush
{
    std::uint32_t constants = 0;
    std::uint32_t view_word = 0;
    std::uint32_t instances = 0;
    std::uint32_t meshes = 0;
    std::uint32_t candidates = 0;
    std::uint32_t scratch = 0;
    std::uint32_t source_arguments = 0;
    std::uint32_t destination_arguments = 0;
    std::uint32_t stale_arguments = 0;
    std::uint32_t group_arguments = 0;
    std::uint32_t table = 0;
    std::uint32_t feedback = 0;
    std::uint32_t marks = 0;
    std::uint32_t frame = 0;
    std::uint32_t mode = 0;
    std::uint32_t instance_slots = 0;
    std::uint32_t capacity = 0;
    std::uint32_t list_capacity = 0;
    float lod_scale = 0.0F;
    float near_distance = 0.0F;
    std::uint32_t source_list = 0;
    std::uint32_t destination_list = 0;
    std::uint32_t feedback_reset = 0;
    std::uint32_t arguments_0 = 0;
    std::uint32_t arguments_1 = 0;
    std::uint32_t arguments_2 = 0;
    std::uint32_t feedback_capacity = 0;
};
static_assert(sizeof(SelectionPush) <= 128, "the selection's push constants fit the bindless layout's 128 bytes");

// A pass name made without allocating (the graph copies it).
class PassName
{
public:
    template<class... Arguments>
    explicit PassName(std::format_string<Arguments...> format,
                      Arguments&&... arguments)
    {
        const auto written = std::format_to_n(m_text.data(), static_cast<std::ptrdiff_t>(m_text.size()), format, std::forward<Arguments>(arguments)...);
        m_size = static_cast<std::size_t>(std::min<std::ptrdiff_t>(written.size, static_cast<std::ptrdiff_t>(m_text.size())));
    }

    [[nodiscard]] auto view() const noexcept -> std::string_view
    {
        return {m_text.data(), m_size};
    }

private:
    std::array<char, 160> m_text{};
    std::size_t m_size = 0;
};

} // namespace

struct GeometryPageSource::State
{
    struct Geometry
    {
        assets::GeometryHandle handle{};
        const assets::GeometryView* view = nullptr;
    };

    State(Device& device_,
          const GeometryPageSourceDescription& description_)
        : device{device_}
        , description{description_}
        , name{description_.debug_name}
    {
    }

    Device& device;
    GeometryPageSourceDescription description;
    std::string name;
    std::unique_ptr<ShaderModule> module{};
    std::unique_ptr<ComputePipeline> selection{};
    std::unique_ptr<Buffer> marks{};                      // a word per page-table word: the frame each page was last reported in
    bool marks_cleared{false};
    std::vector<std::unique_ptr<Buffer>> feedback{};      // per read-back slot: the frame's reports
    std::vector<std::unique_ptr<Buffer>> readbacks{};     // per read-back slot: the reports read back
    std::vector<std::uint64_t> readback_frames{};         // the frame each slot holds (0: none)
    std::vector<assets::GeometryFeedback> reports{};      // reports handed to the provider (reserved: no allocation)
    std::vector<Geometry> geometries{};
    std::uint64_t last_read_frame{0};
    // This frame's imports (one each a frame, whatever the views).
    std::uint64_t imported_frame{0};
    GraphBuffer frame_feedback{};
    GraphBuffer frame_marks{};
    GraphBuffer frame_readback{};
    GeometryPageSourceStatistics statistics{};

    [[nodiscard]] auto provider() const noexcept -> assets::GeometryPageProvider&
    {
        return *description.provider;
    }

    [[nodiscard]] auto sink() const noexcept -> assets::GraphicsGpuSink&
    {
        return *description.sink;
    }

    void update_depth() noexcept
    {
        std::uint32_t depth = 0;
        for (const Geometry& geometry : geometries)
        {
            depth = std::max(depth, geometry.view->hierarchy_depth());
        }
        statistics.hierarchy_depth = depth;
    }

    // The frame's feedback, marks and read-back buffers in the graph (imported at the frame's first selection).
    void import_frame(RenderGraph& graph)
    {
        const std::uint64_t frame = graph.frame();
        if (imported_frame == frame)
        {
            return;
        }
        imported_frame = frame;
        const std::size_t slot = frame % readbacks.size();
        ImportedBuffer feedback_import = ImportedBuffer::of(*feedback[slot]);
        feedback_import.initial_state = ResourceState::UNDEFINED;
        frame_feedback = graph.import_buffer(feedback_import);
        ImportedBuffer marks_import = ImportedBuffer::of(*marks);
        marks_import.initial_state = marks_cleared ? ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE : ResourceState::UNDEFINED;
        marks_import.final_state = ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE;
        frame_marks = graph.import_buffer(marks_import);
        ImportedBuffer readback_import = ImportedBuffer::of(*readbacks[slot]);
        readback_import.initial_state = ResourceState::UNDEFINED;
        readback_import.final_state = ResourceState::HOST_READ;
        frame_readback = graph.import_buffer(readback_import);
        readback_frames[slot] = frame;
        if (!marks_cleared)
        {
            // The marks start at 0 (no page reported in any frame: frames start at 1).
            struct Clear
            {
                GraphBuffer marks{};
            };
            const Clear& cleared = graph.add_transfer_pass<Clear>(
                PassName{"{}: clear the feedback marks", name}.view(),
                [&](PassBuilder& pass, Clear& data) { data.marks = pass.write(frame_marks, ResourceState::TRANSFER_DESTINATION); },
                [](const Clear& data, PassContext& context, TransferRecorder& recorder)
                { recorder.fill_buffer(context.buffer(data.marks), 0, WHOLE_SIZE, 0); });
            frame_marks = cleared.marks;
            marks_cleared = true;
        }
    }
};

GeometryPageSource::GeometryPageSource(Device& device,
                                       const GeometryPageSourceDescription& description)
    : m_state{std::make_unique<State>(device, description)}
{
    if (description.provider == nullptr || description.sink == nullptr || description.frames_in_flight == 0 ||
        description.list_capacity == 0 || description.feedback_capacity == 0)
    {
        renderer::throw_invalid_usage(renderer::RendererSubsystem::GEOMETRY, OPERATION,
                                "GeometryPageSourceDescription needs a provider, its sink, frames in flight and capacities of at least 1",
                                "give the GeometryPageProvider and the GraphicsGpuSink it streams into, and keep the default capacities");
    }
    State& state = *m_state;
    state.module = device.create_shader_module(shaders::geometry_selection_comp);
    state.selection = device.create_compute_pipeline({.shader = state.module->handle(), .debug_name = "geometry pages: selection"});
    state.marks = device.create_buffer({.size = std::max<std::uint64_t>(description.provider->page_table_bytes(), 4),
                                        .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_DESTINATION,
                                        .debug_name = "geometry pages: feedback marks"});
    const std::uint32_t slots = description.frames_in_flight + 1;
    const std::uint64_t feedback_bytes = (std::uint64_t{FEEDBACK_HEADER_WORDS} + 2 * std::uint64_t{description.feedback_capacity}) * 4;
    for (std::uint32_t slot = 0; slot < slots; ++slot)
    {
        state.feedback.push_back(device.create_buffer({.size = feedback_bytes,
                                                       .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_SOURCE,
                                                       .debug_name = "geometry pages: feedback"}));
        state.readbacks.push_back(device.create_buffer({.size = feedback_bytes,
                                                        .usage = BufferUsage::TRANSFER_DESTINATION,
                                                        .location = MemoryLocation::HOST_READBACK,
                                                        .bindless = false,
                                                        .debug_name = "geometry pages: feedback read back"}));
    }
    state.readback_frames.assign(slots, 0);
    state.reports.reserve(description.feedback_capacity);
    state.geometries.reserve(64);
}

GeometryPageSource::~GeometryPageSource() = default;

auto
GeometryPageSource::add_geometry(const assets::GeometryView& view) -> std::expected<assets::GeometryHandle, assets::AssetError>
{
    State& state = *m_state;
    auto added = state.provider().add_geometry(view);
    if (added)
    {
        state.geometries.push_back({.handle = *added, .view = &view});
        state.update_depth();
    }
    return added;
}

void
GeometryPageSource::remove_geometry(assets::GeometryHandle geometry) noexcept
{
    State& state = *m_state;
    std::erase_if(state.geometries, [geometry](const State::Geometry& entry) { return entry.handle == geometry; });
    state.provider().remove_geometry(geometry);
    state.update_depth();
}

auto
GeometryPageSource::mesh_description(assets::GeometryHandle geometry,
                                     std::uint32_t mesh) const -> renderer::VirtualizedMeshDescription
{
    const State& state = *m_state;
    const auto found = std::ranges::find(state.geometries, geometry, &State::Geometry::handle);
    const std::optional<assets::GeometryInformation> information = state.provider().information(geometry);
    if (found == state.geometries.end() || !information || mesh >= found->view->mesh_count())
    {
        renderer::throw_invalid_usage(renderer::RendererSubsystem::GEOMETRY, "GeometryPageSource::mesh_description",
                                std::format("{} has no mesh {} (or is not this source's)", geometry, mesh),
                                "describe meshes of geometries added through this source, below the geometry's mesh count");
    }
    const assets::GeometryMesh record = found->view->mesh(mesh);
    const Vector3 minimum{record.minimum[0], record.minimum[1], record.minimum[2]};
    const Vector3 maximum{record.maximum[0], record.maximum[1], record.maximum[2]};
    const Vector3 center = (minimum + maximum) * 0.5F;
    return {.geometry = information->index,
            .mesh = mesh,
            .bounds = {.box_minimum = minimum, .box_maximum = maximum, .center = center, .radius = length(maximum - center)},
            .debug_name = state.name};
}

namespace
{

/// Page data no one reads: the proxies are made of root pages, which the head holds.
class NoPageData final : public assets::GeometryPageReader
{
public:
    [[nodiscard]] auto read(std::uint64_t /*offset*/,
                            std::span<std::byte> /*bytes*/) noexcept -> bool override
    {
        return false;
    }
};

} // namespace

auto
GeometryPageSource::proxy_mesh(assets::GeometryHandle geometry,
                               std::uint32_t mesh,
                               std::uint32_t maximum_triangles,
                               assets::GeometryPageReader* data) const -> std::expected<GeometryProxy, assets::AssetError>
{
    const State& state = *m_state;
    const auto found = std::ranges::find(state.geometries, geometry, &State::Geometry::handle);
    if (found == state.geometries.end() || mesh >= found->view->mesh_count())
    {
        renderer::throw_invalid_usage(renderer::RendererSubsystem::GEOMETRY, "GeometryPageSource::proxy_mesh",
                                      std::format("{} has no mesh {} (or is not this source's)", geometry, mesh),
                                      "make proxies of meshes of geometries added through this source, below the geometry's mesh count");
    }
    const assets::GeometryView& view = *found->view;

    // The mesh's coarsest level; then, from the finest, the first level within the triangles (held by root pages alone without a
    // reader).
    std::uint32_t coarsest = 0;
    for (std::uint32_t group = 0; group < view.group_count(); ++group)
    {
        if (view.group(group).mesh == mesh)
        {
            coarsest = std::max(coarsest, view.group(group).level);
        }
    }
    std::vector<std::uint32_t> clusters;
    std::vector<std::uint32_t> chosen;
    std::uint32_t chosen_level = coarsest;
    for (std::uint32_t level = 0; level <= coarsest; ++level)
    {
        clusters.clear();
        assets::select_geometry_level(view, mesh, level, clusters);
        std::uint64_t triangles = 0;
        bool rooted = true;
        for (const std::uint32_t cluster : clusters)
        {
            const assets::GeometryCluster record = view.cluster(cluster);
            triangles += record.triangles;
            rooted = rooted && (data != nullptr || view.group(record.group).page < view.root_page_count());
        }
        if (rooted && (triangles <= maximum_triangles || level == coarsest))
        {
            chosen = clusters;
            chosen_level = level;
            break;
        }
    }

    // Decoded with their vertices welded.
    NoPageData none;
    std::expected<assets::GeometryTriangles, assets::AssetError> triangles =
        assets::decode_geometry_clusters(view, data != nullptr ? *data : none, chosen, true);
    if (!triangles)
    {
        return std::unexpected(triangles.error());
    }
    GeometryProxy proxy{.indices = std::move(triangles->indices), .level = chosen_level, .error = assets::geometry_clusters_error(view, chosen)};
    proxy.vertices.resize(triangles->positions.size());
    for (std::size_t vertex = 0; vertex < proxy.vertices.size(); ++vertex)
    {
        const std::array<float, 3>& position = triangles->positions[vertex];
        proxy.vertices[vertex].position = {.x = position[0], .y = position[1], .z = position[2]};
        if (!triangles->normals.empty())
        {
            const std::array<float, 3>& normal = triangles->normals[vertex];
            proxy.vertices[vertex].normal = {.x = normal[0], .y = normal[1], .z = normal[2]};
        }
        if (!triangles->uvs.empty())
        {
            proxy.vertices[vertex].uv = {.x = triangles->uvs[vertex][0], .y = triangles->uvs[vertex][1]};
        }
    }
    return proxy;
}

void
GeometryPageSource::update(RenderGraph& graph)
{
    State& state = *m_state;
    const std::uint64_t frame = graph.frame();

    // The page-table copy this update rewrites was read last copies() frames ago: that frame must be done (execute() waits for it
    // anyway when the graph keeps as many frames in flight).
    const std::uint32_t copies = state.provider().copies();
    if (frame > copies)
    {
        graph.wait_for_frame(frame - copies);
    }

    // The reports of finished frames not read yet.
    const std::uint64_t completed = graph.completed_frame();
    state.reports.clear();
    for (std::size_t slot = 0; slot < state.readbacks.size(); ++slot)
    {
        const std::uint64_t written = state.readback_frames[slot];
        if (written == 0 || written <= state.last_read_frame || written > completed)
        {
            continue;
        }
        Buffer& readback = *state.readbacks[slot];
        readback.invalidate_mapped_range();
        const std::span<const std::byte> bytes = readback.mapped_memory();
        std::array<std::uint32_t, FEEDBACK_HEADER_WORDS> header{};
        std::memcpy(header.data(), bytes.data(), sizeof(header));
        const std::uint32_t appended = header[0];
        const std::uint32_t entries = std::min({appended, header[1], state.description.feedback_capacity});
        state.statistics.feedback_dropped += appended - entries;
        state.statistics.feedback_pages += entries;
        ++state.statistics.feedback_frames;
        for (std::uint32_t entry = 0; entry < entries && state.reports.size() < state.reports.capacity(); ++entry)
        {
            std::array<std::uint32_t, 2> words{};
            std::memcpy(words.data(), bytes.data() + (std::size_t{FEEDBACK_HEADER_WORDS} + 2 * std::size_t{entry}) * 4, sizeof(words));
            state.reports.push_back({.geometry = words[0], .page = words[1]});
        }
    }
    state.last_read_frame = std::max(state.last_read_frame, completed);
    if (!state.reports.empty())
    {
        state.provider().submit_feedback(state.reports);
    }
    state.provider().update(frame);
}

auto
GeometryPageSource::declare_selection(RenderGraph& graph,
                                      const renderer::VirtualGeometrySelection& selection) -> GraphBuffer
{
    State& state = *m_state;
    ++state.statistics.selections;
    const bool first_view = state.imported_frame != graph.frame();
    state.import_frame(graph);
    const std::uint32_t table = state.sink().shader_index(state.provider().current_page_table());
    const std::uint32_t list_capacity = state.description.list_capacity;
    const std::uint32_t depth = state.statistics.hierarchy_depth;

    SelectionPush base{.view_word = selection.view_word,
                       .table = table,
                       .frame = static_cast<std::uint32_t>(selection.frame),
                       .instance_slots = selection.instance_slots,
                       .capacity = selection.capacity,
                       .list_capacity = list_capacity,
                       .lod_scale = selection.lod_scale,
                       .near_distance = selection.near_distance,
                       .feedback_capacity = state.description.feedback_capacity};

    // The lists: their entries and arguments, and the feedback header (the frame's first view).
    struct Clear
    {
        GraphBuffer scratch{};
        std::array<GraphBuffer, LISTS> arguments{};
        GraphBuffer feedback{};
        bool reset = false;
    };
    const Clear& cleared = graph.add_compute_pass<Clear>(
        PassName{"{}: {}: clear", state.name, selection.name}.view(),
        [&](PassBuilder& pass, Clear& data)
        {
            data.scratch = pass.create_buffer({.size = std::uint64_t{LISTS} * list_capacity * 2 * 4, .debug_name = "geometry pages: lists"});
            for (std::uint32_t list = 0; list < LISTS; ++list)
            {
                data.arguments[list] = pass.write(pass.create_buffer({.size = ARGUMENT_BYTES, .debug_name = "geometry pages: list arguments"}),
                                                  ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
            }
            data.reset = first_view;
            // The frame's first view starts the reports (the header written); later views add to them.
            data.feedback = first_view ? pass.write(state.frame_feedback, ResourceState::COMPUTE_SHADER_STORAGE_WRITE)
                                       : pass.read_write(state.frame_feedback, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
        },
        [this, base](const Clear& data, PassContext& context, ComputeRecorder& recorder)
        {
            SelectionPush push = base;
            push.mode = MODE_CLEAR;
            push.arguments_0 = context.storage_index(data.arguments[0]).value();
            push.arguments_1 = context.storage_index(data.arguments[1]).value();
            push.arguments_2 = context.storage_index(data.arguments[2]).value();
            push.group_arguments = context.storage_index(data.arguments[NODE_LISTS]).value();
            push.feedback = context.storage_index(data.feedback).value();
            push.feedback_reset = data.reset ? 1U : 0U;
            recorder.bind_pipeline(m_state->selection->handle());
            recorder.push_constants(push);
            recorder.dispatch(1);
        });
    state.frame_feedback = cleared.feedback;

    // The roots of every live instance of a virtualized mesh, into node list 0.
    struct Start
    {
        GraphBuffer constants{};
        GraphBuffer instances{};
        GraphBuffer meshes{};
        GraphBuffer scratch{};
        GraphBuffer arguments{};
    };
    const Start& started = graph.add_compute_pass<Start>(
        PassName{"{}: {}: roots", state.name, selection.name}.view(),
        [&](PassBuilder& pass, Start& data)
        {
            data.constants = selection.constants;
            pass.read(selection.constants, ResourceState::COMPUTE_SHADER_STORAGE_READ);
            data.instances = selection.instances;
            pass.read(selection.instances, ResourceState::COMPUTE_SHADER_STORAGE_READ);
            data.meshes = selection.meshes;
            pass.read(selection.meshes, ResourceState::COMPUTE_SHADER_STORAGE_READ);
            data.scratch = pass.write(cleared.scratch, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
            data.arguments = pass.read_write(cleared.arguments[0], ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
        },
        [this, base](const Start& data, PassContext& context, ComputeRecorder& recorder)
        {
            SelectionPush push = base;
            push.mode = MODE_START;
            push.constants = context.storage_index(data.constants).value();
            push.instances = context.storage_index(data.instances).value();
            push.meshes = context.storage_index(data.meshes).value();
            push.scratch = context.storage_index(data.scratch).value();
            push.destination_arguments = context.storage_index(data.arguments).value();
            push.destination_list = 0;
            recorder.bind_pipeline(m_state->selection->handle());
            recorder.push_constants(push);
            recorder.dispatch((base.instance_slots + WORKGROUP - 1) / WORKGROUP);
        });

    // The hierarchy, a level a pass: node list level % 3 read, its children into list (level + 1) % 3 or the group list, list
    // (level + 2) % 3 cleared for the next level.
    std::array<GraphBuffer, LISTS> arguments = cleared.arguments;
    arguments[0] = started.arguments;
    GraphBuffer scratch = started.scratch;
    struct Level
    {
        GraphBuffer constants{};
        GraphBuffer instances{};
        GraphBuffer meshes{};
        GraphBuffer scratch{};
        GraphBuffer source{};
        GraphBuffer destination{};
        GraphBuffer stale{};
        GraphBuffer groups{};
        std::uint32_t level = 0;
    };
    for (std::uint32_t level = 0; level < depth; ++level)
    {
        const std::uint32_t source = level % NODE_LISTS;
        const std::uint32_t destination = (level + 1) % NODE_LISTS;
        const std::uint32_t stale = (level + 2) % NODE_LISTS;
        const Level& walked = graph.add_compute_pass<Level>(
            PassName{"{}: {}: level {}", state.name, selection.name, level}.view(),
            [&](PassBuilder& pass, Level& data)
            {
                data.level = level;
                data.constants = selection.constants;
                pass.read(selection.constants, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                data.instances = selection.instances;
                pass.read(selection.instances, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                data.meshes = selection.meshes;
                pass.read(selection.meshes, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                data.scratch = pass.read_write(scratch, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                data.source = arguments[source];
                pass.read(arguments[source], ResourceState::INDIRECT_ARGUMENT);
                pass.read(arguments[source], ResourceState::COMPUTE_SHADER_STORAGE_READ);
                data.destination = pass.read_write(arguments[destination], ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                data.stale = pass.write(arguments[stale], ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                data.groups = pass.read_write(arguments[NODE_LISTS], ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
            },
            [this, base](const Level& data, PassContext& context, ComputeRecorder& recorder)
            {
                SelectionPush push = base;
                push.mode = MODE_NODES;
                push.constants = context.storage_index(data.constants).value();
                push.instances = context.storage_index(data.instances).value();
                push.meshes = context.storage_index(data.meshes).value();
                push.scratch = context.storage_index(data.scratch).value();
                push.source_arguments = context.storage_index(data.source).value();
                push.destination_arguments = context.storage_index(data.destination).value();
                push.stale_arguments = context.storage_index(data.stale).value();
                push.group_arguments = context.storage_index(data.groups).value();
                push.source_list = data.level % NODE_LISTS;
                push.destination_list = (data.level + 1) % NODE_LISTS;
                recorder.bind_pipeline(m_state->selection->handle());
                recorder.push_constants(push);
                recorder.dispatch_indirect(context.buffer(data.source), 4);
            });
        scratch = walked.scratch;
        arguments[source] = walked.source;
        arguments[destination] = walked.destination;
        arguments[stale] = walked.stale;
        arguments[NODE_LISTS] = walked.groups;
    }

    // The groups: their pages reported, the clusters of the cut written as candidates.
    struct Groups
    {
        GraphBuffer constants{};
        GraphBuffer instances{};
        GraphBuffer meshes{};
        GraphBuffer scratch{};
        GraphBuffer arguments{};
        GraphBuffer candidates{};
        GraphBuffer feedback{};
        GraphBuffer marks{};
    };
    const Groups& grouped = graph.add_compute_pass<Groups>(
        PassName{"{}: {}: groups", state.name, selection.name}.view(),
        [&](PassBuilder& pass, Groups& data)
        {
            data.constants = selection.constants;
            pass.read(selection.constants, ResourceState::COMPUTE_SHADER_STORAGE_READ);
            data.instances = selection.instances;
            pass.read(selection.instances, ResourceState::COMPUTE_SHADER_STORAGE_READ);
            data.meshes = selection.meshes;
            pass.read(selection.meshes, ResourceState::COMPUTE_SHADER_STORAGE_READ);
            data.scratch = scratch;
            pass.read(scratch, ResourceState::COMPUTE_SHADER_STORAGE_READ);
            data.arguments = arguments[NODE_LISTS];
            pass.read(arguments[NODE_LISTS], ResourceState::INDIRECT_ARGUMENT);
            pass.read(arguments[NODE_LISTS], ResourceState::COMPUTE_SHADER_STORAGE_READ);
            data.candidates = pass.read_write(selection.candidates, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
            data.feedback = pass.read_write(state.frame_feedback, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
            data.marks = pass.read_write(state.frame_marks, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
        },
        [this, base](const Groups& data, PassContext& context, ComputeRecorder& recorder)
        {
            SelectionPush push = base;
            push.mode = MODE_GROUPS;
            push.constants = context.storage_index(data.constants).value();
            push.instances = context.storage_index(data.instances).value();
            push.meshes = context.storage_index(data.meshes).value();
            push.scratch = context.storage_index(data.scratch).value();
            push.group_arguments = context.storage_index(data.arguments).value();
            push.candidates = context.storage_index(data.candidates).value();
            push.feedback = context.storage_index(data.feedback).value();
            push.marks = context.storage_index(data.marks).value();
            recorder.bind_pipeline(m_state->selection->handle());
            recorder.push_constants(push);
            recorder.dispatch_indirect(context.buffer(data.arguments), 4);
        });
    state.frame_feedback = grouped.feedback;
    state.frame_marks = grouped.marks;

    // The reports so far, into the frame's read-back buffer (each view's copy holds the views before it: the last one all).
    struct Copy
    {
        GraphBuffer feedback{};
        GraphBuffer readback{};
    };
    const Copy& copied = graph.add_transfer_pass<Copy>(
        PassName{"{}: {}: feedback", state.name, selection.name}.view(),
        [&](PassBuilder& pass, Copy& data)
        {
            data.feedback = state.frame_feedback;
            pass.read(state.frame_feedback, ResourceState::TRANSFER_SOURCE);
            data.readback = pass.write(state.frame_readback, ResourceState::TRANSFER_DESTINATION);
        },
        [bytes = state.feedback.front()->size()](const Copy& data, PassContext& context, TransferRecorder& recorder)
        {
            const std::array regions{BufferCopyRegion{.size = bytes}};
            recorder.copy_buffer(context.buffer(data.feedback), context.buffer(data.readback), regions);
        });
    state.frame_feedback = copied.feedback;
    state.frame_readback = copied.readback;
    return grouped.candidates;
}

auto
GeometryPageSource::statistics() const noexcept -> const GeometryPageSourceStatistics&
{
    return m_state->statistics;
}

} // namespace gfx::renderer_assets
