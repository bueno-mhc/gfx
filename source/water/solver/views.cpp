// What a water shows: the copies a renderer reads, the passes that write them at a step's end (water_render.comp,
// water_debug.comp), the places asked for (water_query.comp), and what is published once the step completed.
module;

#include <gfx/profiler.hpp>

module gfx.water;

import gfx.profiler;
import gfx.profiler.graphics;

import std;
import gfx.core.math;
import gfx.enums;
import gfx.handles;
import gfx.interface;
import gfx.water.enums;
import gfx.water.errors;
import gfx.water.handles;
import gfx.physics.handles;
import gfx.physics.debug_draw;
import gfx.water.shaders;
import gfx.physics.gpu_common;
import :water;
import :shared;
import :views;

namespace gfx::water
{

using namespace physics::gpu_common;
using physics::DebugLines;

namespace
{

/// The workgroups of water_query.comp (64 invocations each: its GPU_LOCAL_SIZE) covering @p count requests.
[[nodiscard]] constexpr auto
query_workgroups(std::uint32_t count) noexcept -> std::uint32_t
{
    return (count + 63) / 64;
}

/// The push constants of the views' passes (Push in water_views.glsl).
struct WaterViewPush
{
    std::uint32_t parameters = 0; ///< Bindless indices: the water's parameters,
    std::uint32_t state = 0;      ///< its state at the step's end,
    std::uint32_t other = 0;      ///< and the one its last update read.
    std::uint32_t mode = 0;
    std::uint32_t list = 0;       ///< The active slots, or the requests.
    std::uint32_t written = 0;    ///< What the pass writes,
    std::uint32_t arguments = 0;  ///< and its second buffer.
    std::uint32_t count = 0;
    std::uint32_t first = 0;
    float scale = 0.0F;
    float seconds = 0.0F;
    std::uint32_t reserved = 0;
};

/// The modes of water_render.comp.
enum class RenderPass : std::uint32_t
{
    SURFACE = 0,
    CURTAINS = 1,
    ARGUMENTS = 2,
};

/// The modes of water_debug.comp.
enum class DebugPass : std::uint32_t
{
    HEAT = 0,
    ARROWS = 1,
};

/// An answer of water_query.comp.
struct GpuWaterSample
{
    float surface = 0.0F;
    float depth = 0.0F;
    WaterPoint velocity{};
    float ground = 0.0F;
    std::uint32_t level = 0;
    std::uint32_t flags = 0; ///< Bit 0: in a tile; bit 1: wet; bits 8 to 15: the region.
    std::uint32_t reserved = 0;
};
static_assert(sizeof(GpuWaterSample) == WATER_QUERY_RESULT_BYTES);

/// What the debug passes measure (push.arguments of water_debug.comp, results of water_seams.comp).
struct GpuWaterViewResults
{
    float residual = 0.0F;         ///< The largest change of depth of water at rest, in m/s.
    float seam_imbalance = 0.0F;   ///< The largest difference of a seam's fluxes, in m²/s.
    std::uint32_t highest = 0;     ///< The heatmap's highest value (ordered bits),
    std::uint32_t lowest = 0;      ///< and its lowest (their complement).
};
static_assert(sizeof(GpuWaterViewResults) == 16);

constexpr std::uint64_t VERTEX_TILE_BYTES = std::uint64_t{(WATER_TILE_CELLS + 1) * (WATER_TILE_CELLS + 1)} * WATER_VERTEX_WORDS * sizeof(std::uint32_t);
static_assert(WATER_MAXIMUM_TILES * VERTEX_TILE_BYTES <= WATER_STORAGE_BUFFER_RANGE, "a water's vertices must be addressable on every device");
constexpr std::uint64_t HEAT_TILE_BYTES = std::uint64_t{WATER_TILE_CELLS * WATER_TILE_CELLS} * sizeof(float);
/// An arrow per square of 4 x 4 cells, of three lines; a line per face of a coarser tile along a seam.
constexpr std::uint32_t ARROW_TILE_VERTICES = (WATER_TILE_CELLS / 4) * (WATER_TILE_CELLS / 4) * 6;
constexpr std::uint32_t SEAM_EDGE_VERTICES = (WATER_TILE_CELLS / 2) * 2;
constexpr std::uint64_t LINE_VERTEX_BYTES = WATER_LINE_WORDS * sizeof(std::uint32_t);
constexpr std::uint64_t LINE_TILE_BYTES = std::uint64_t{ARROW_TILE_VERTICES + 4 * SEAM_EDGE_VERTICES} * LINE_VERTEX_BYTES;
/// The curtains' draw arguments, and their count.
constexpr std::uint64_t CURTAIN_ARGUMENT_BYTES = 32;
/// Answers kept for tickets nobody took.
constexpr std::size_t MOST_ANSWERS = 256;

/// The views that color the cells, in the order of the enumeration: the first one enabled is shown.
constexpr std::array HEATMAPS{WaterDebugView::LOD_LEVELS, WaterDebugView::OBSTACLE_FLAGS, WaterDebugView::POROSITY,     WaterDebugView::FORM_DRAG,
                              WaterDebugView::HEIGHT,     WaterDebugView::SURFACE,        WaterDebugView::FROUDE,       WaterDebugView::WET_DRY,
                              WaterDebugView::CFL,        WaterDebugView::BODY_SOURCES,   WaterDebugView::WELL_BALANCED_RESIDUAL, WaterDebugView::NAN_OVERLAY,
                              WaterDebugView::RIPPLES};

// (The numbers of the heatmaps in water_debug.comp.)
static_assert(std::ranges::equal(HEATMAPS | std::views::transform([](WaterDebugView view) { return std::countr_zero(std::to_underlying(view)); }),
                                 std::array{1, 5, 6, 7, 10, 11, 13, 14, 16, 19, 23, 24, 25}));

/// Those the CPU draws as lines from the tiles and the bodies of the completed step.
constexpr WaterDebugView SCENE_LINES = WaterDebugView::QUADTREE | WaterDebugView::LOD_SEAMS | WaterDebugView::LOD_REFINEMENT_TRIGGERS | WaterDebugView::TILE_ACTIVITY |
                                       WaterDebugView::VERTICAL_OVERLAP | WaterDebugView::FLOOD_ENVELOPE | WaterDebugView::BOUNDARY_CONDITIONS |
                                       WaterDebugView::BUOYANCY_FORCES | WaterDebugView::SUBMERGED_VOLUME | WaterDebugView::ADDED_MASS | WaterDebugView::RIPPLES;
/// And of these, what shows the things around the water.
constexpr WaterDebugView SURROUNDING_LINES = WaterDebugView::LOD_REFINEMENT_TRIGGERS | WaterDebugView::VERTICAL_OVERLAP | WaterDebugView::BUOYANCY_FORCES |
                                             WaterDebugView::SUBMERGED_VOLUME | WaterDebugView::ADDED_MASS | WaterDebugView::RIPPLES;

/// A float from its ordered bits (an unsigned order is the floats').
[[nodiscard]] auto
from_ordered(std::uint32_t ordered) noexcept -> float
{
    return std::bit_cast<float>((ordered & 0x80000000U) != 0 ? ordered ^ 0x80000000U : ~ordered);
}

[[nodiscard]] auto
shown(const std::unique_ptr<Buffer>& buffer) noexcept -> WaterBuffer
{
    return buffer != nullptr ? WaterBuffer{.buffer = buffer->handle(), .index = buffer->bindless_index().value()} : WaterBuffer{};
}

} // namespace

WaterViews::WaterViews(Device& device,
                       const WaterDescription& description)
    : m_device{&device}
    , m_description{&description}
    , m_render_pass{make_pipeline(device, shaders::water_render_comp, WATER_CONSTANTS, m_modules)}
    , m_debug_pass{make_pipeline(device, shaders::water_debug_comp, WATER_CONSTANTS, m_modules)}
    , m_query_pass{make_pipeline(device, shaders::water_query_comp, WATER_CONSTANTS, m_modules)}
{
}

// ===================================================================================================== the application's side

void
WaterViews::set_rendering(bool enabled) noexcept
{
    m_rendering_wanted = enabled;
}

void
WaterViews::set_debug_enabled(bool enabled) noexcept
{
    m_debug_wanted = enabled;
}

void
WaterViews::set_debug_view(WaterDebugView views,
                           bool shown) noexcept
{
    m_views_wanted = shown ? m_views_wanted | views : m_views_wanted & ~views;
}

auto
WaterViews::debug_views() const noexcept -> WaterDebugView
{
    return m_views_wanted;
}

void
WaterViews::set_query_batch(const WaterQueryBatchDescription& batch)
{
    std::vector<std::string> problems;
    if (batch.capacity > WATER_MAXIMUM_QUERIES)
    {
        problems.push_back(std::format("{} requests at most {}", batch.capacity, WATER_MAXIMUM_QUERIES));
    }
    const auto check = [&problems](std::string_view what, const Buffer* buffer, std::uint64_t offset, std::uint64_t bytes) {
        if (buffer == nullptr || !buffer->bindless_index().is_valid())
        {
            problems.push_back(std::format("no storage buffer of {}", what));
        }
        else if (offset % 16 != 0 || offset + bytes > buffer->size())
        {
            problems.push_back(std::format("{} of {} bytes from byte {} of a buffer of {}", what, bytes, offset, buffer->size()));
        }
    };
    if (batch.capacity > 0)
    {
        check("requests", batch.requests, batch.requests_offset, WATER_QUERY_HEADER_BYTES + std::uint64_t{batch.capacity} * WATER_QUERY_REQUEST_BYTES);
        check("results", batch.results, batch.results_offset, std::uint64_t{batch.capacity} * WATER_QUERY_RESULT_BYTES);
    }
    if (!problems.empty())
    {
        throw WaterError({.operation = "Water::set_query_batch",
                            .problem = problems | std::views::join_with(std::string{"; "}) | std::ranges::to<std::string>(),
                            .suggestion = "give storage buffers of the world's device with room for the capacity, at offsets of 16 bytes"});
    }
    m_batch_wanted = batch;
}

auto
WaterViews::request_samples(std::span<const WaterPoint> points) -> WaterSampleTicket
{
    if (points.size() > WATER_MAXIMUM_QUERIES)
    {
        throw WaterError({.operation = "Water::request_samples",
                            .problem = std::format("{} points", points.size()),
                            .suggestion = std::format("ask for {} at most at once", WATER_MAXIMUM_QUERIES)});
    }
    ++m_last_ticket;
    m_waiting.push_back({.ticket = m_last_ticket, .points = {points.begin(), points.end()}});
    return {.value = m_last_ticket};
}

auto
WaterViews::take_samples(WaterSampleTicket ticket) -> std::optional<std::vector<WaterSample>>
{
    const auto found = std::ranges::find(m_answered, ticket.value, &Samples::ticket);
    if (found == m_answered.end())
    {
        return std::nullopt;
    }
    std::vector<WaterSample> answers = std::move(found->answers);
    m_answered.erase(found);
    return answers;
}

auto
WaterViews::render_data() const noexcept -> const WaterRenderData&
{
    return m_render_data;
}

auto
WaterViews::debug_data() const noexcept -> const WaterDebugData&
{
    return m_debug_data;
}

auto
WaterViews::debug_lines() const noexcept -> const DebugLines&
{
    return m_lines;
}

// ===================================================================================================== the step's side

void
WaterViews::set_timer(profiler::GpuTimer* timer) noexcept
{
    m_passes.set(timer);
}

auto
WaterViews::shows(WaterDebugView view) const noexcept -> bool
{
    return m_debug && (m_views & view) != WaterDebugView::NONE;
}

auto
WaterViews::writes_surface() const noexcept -> bool
{
    return m_rendering || m_heatmap != WaterDebugView::NONE;
}

auto
WaterViews::runs_debug_passes() const noexcept -> bool
{
    return m_heatmap != WaterDebugView::NONE || shows(WaterDebugView::VELOCITY | WaterDebugView::LEVEL_SEAM_FLUX);
}

void
WaterViews::make_surface()
{
    if (m_copies[0].vertices != nullptr)
    {
        return;
    }
    const std::uint64_t pool = m_description->maximum_tiles;
    for (std::size_t copy = 0; copy < m_copies.size(); ++copy)
    {
        const auto buffer = [this, copy](std::string_view what, std::uint64_t size, BufferUsage more = BufferUsage::NONE) {
            return m_device->create_buffer({.size = size,
                                            .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_SOURCE | BufferUsage::TRANSFER_DESTINATION | more,
                                            .sharing = SharingMode::CONCURRENT,
                                            .debug_name = std::format("Water: '{}' {} {}", m_description->debug_name, what, copy)});
        };
        m_copies[copy].vertices = buffer("surface", pool * VERTEX_TILE_BYTES);
        m_copies[copy].curtains = buffer("curtains", std::uint64_t{WATER_MAXIMUM_CURTAINS} * WATER_CURTAIN_WORDS * sizeof(std::uint32_t));
        m_copies[copy].curtain_arguments = buffer("curtains' draw", CURTAIN_ARGUMENT_BYTES, BufferUsage::INDIRECT);
        m_copies[copy].tiles = buffer("drawn tiles", pool * WATER_RENDER_TILE_WORDS * sizeof(std::uint32_t));
    }
}

void
WaterViews::make_debugging()
{
    if (m_results != nullptr)
    {
        return;
    }
    const std::uint64_t pool = m_description->maximum_tiles;
    const auto buffer = [this](std::string_view what, std::uint64_t size) {
        return m_device->create_buffer({.size = size,
                                        .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_SOURCE | BufferUsage::TRANSFER_DESTINATION,
                                        .sharing = SharingMode::CONCURRENT,
                                        .debug_name = std::format("Water: '{}' {}", m_description->debug_name, what)});
    };
    for (Copy& copy : m_copies)
    {
        copy.heat = buffer("heatmap", pool * HEAT_TILE_BYTES);
        copy.lines = buffer("debug lines", pool * LINE_TILE_BYTES);
    }
    m_results = buffer("debug figures", sizeof(GpuWaterViewResults));
    std::vector<std::unique_ptr<Buffer>> none;
    m_results_readback.reserve(*m_device, sizeof(GpuWaterViewResults), none);
}

void
WaterViews::begin_step()
{
    m_rendering = m_rendering_wanted;
    m_debug = m_debug_wanted;
    m_views = m_debug ? m_views_wanted : WaterDebugView::NONE;
    const auto shown = std::ranges::find_if(HEATMAPS, [this](WaterDebugView view) { return shows(view); });
    m_heatmap = shown != HEATMAPS.end() ? *shown : WaterDebugView::NONE;
    m_batch = m_batch_wanted;
    if (writes_surface())
    {
        make_surface();
    }
    if (runs_debug_passes())
    {
        make_debugging();
    }

    // The points no step answered yet, as many as fit (those of a step that failed first).
    m_sample_count = 0;
    for (const Points& points : m_asked)
    {
        m_sample_count += static_cast<std::uint32_t>(points.points.size());
    }
    std::size_t taken = 0;
    while (taken < m_waiting.size() && m_sample_count + m_waiting[taken].points.size() <= WATER_MAXIMUM_QUERIES)
    {
        m_sample_count += static_cast<std::uint32_t>(m_waiting[taken].points.size());
        m_asked.push_back(std::move(m_waiting[taken]));
        ++taken;
    }
    m_waiting.erase(m_waiting.begin(), m_waiting.begin() + static_cast<std::ptrdiff_t>(taken));
    m_boxes.clear();
    m_centers.clear();
}

auto
WaterViews::wants_tiles() const noexcept -> bool
{
    return writes_surface() || shows(WaterDebugView::VELOCITY) || m_batch.capacity > 0 || m_sample_count > 0;
}

auto
WaterViews::wants_surroundings() const noexcept -> bool
{
    return shows(SURROUNDING_LINES);
}

auto
WaterViews::wants_scene() const noexcept -> bool
{
    return shows(SCENE_LINES);
}

void
WaterViews::note_surroundings(std::vector<WaterViewBox> boxes,
                              std::vector<WaterViewBody> bodies)
{
    m_boxes = std::move(boxes);
    m_centers = std::move(bodies);
}

void
WaterViews::record(ComputeRecorder& recorder,
                   const WaterViewInputs& inputs,
                   const std::function<void(const WaterSeamCheck&)>& check_seams,
                   std::vector<std::unique_ptr<Buffer>>& retired)
{
    Copy& copy = m_copies[m_copy];
    m_tile_count = inputs.tile_count;
    m_line_vertices = 0;
    const WaterViewPush common{.parameters = inputs.parameters, .state = inputs.state, .other = inputs.last_read, .list = inputs.active_tiles, .seconds = inputs.update_seconds};

    // What the passes count from nothing.
    if (writes_surface() || runs_debug_passes())
    {
        recorder.barrier({.memory_barriers = std::span{&COMPUTE_TO_TRANSFER, 1}});
        if (writes_surface())
        {
            recorder.fill_buffer(copy.curtain_arguments->handle(), 0, CURTAIN_ARGUMENT_BYTES, 0);
        }
        if (runs_debug_passes())
        {
            recorder.fill_buffer(m_results->handle(), 0, sizeof(GpuWaterViewResults), 0);
        }
        recorder.barrier({.memory_barriers = std::span{&BEFORE_PASSES, 1}});
    }
    if (writes_surface() && m_tile_count > 0)
    {
        PROFILE_GPU_SCOPE("water_render", recorder, m_passes);
        WaterViewPush surface = common;
        surface.mode = std::to_underlying(RenderPass::SURFACE);
        surface.written = copy.tiles->bindless_index().value();
        surface.arguments = copy.vertices->bindless_index().value();
        record_pass(recorder, *m_render_pass, surface, m_tile_count);
    }
    if (m_rendering && m_tile_count > 0)
    {
        PROFILE_GPU_SCOPE("water_render (curtains)", recorder, m_passes);
        WaterViewPush curtains = common;
        curtains.mode = std::to_underlying(RenderPass::CURTAINS);
        curtains.written = copy.curtains->bindless_index().value();
        curtains.arguments = copy.curtain_arguments->bindless_index().value();
        curtains.count = WATER_MAXIMUM_CURTAINS;
        record_pass(recorder, *m_render_pass, curtains, m_tile_count);
        curtains.mode = std::to_underlying(RenderPass::ARGUMENTS);
        record_pass(recorder, *m_render_pass, curtains, 1, COMPUTE_TO_INDIRECT);
    }
    if (m_heatmap != WaterDebugView::NONE && m_tile_count > 0)
    {
        PROFILE_GPU_SCOPE("water_debug (heatmap)", recorder, m_passes);
        WaterViewPush heat = common;
        heat.mode = std::to_underlying(DebugPass::HEAT);
        heat.written = copy.heat->bindless_index().value();
        heat.arguments = m_results->bindless_index().value();
        heat.count = static_cast<std::uint32_t>(std::countr_zero(std::to_underlying(m_heatmap)));
        record_pass(recorder, *m_debug_pass, heat, m_tile_count);
    }
    if (shows(WaterDebugView::VELOCITY) && m_tile_count > 0)
    {
        PROFILE_GPU_SCOPE("water_debug (arrows)", recorder, m_passes);
        WaterViewPush arrows = common;
        arrows.mode = std::to_underlying(DebugPass::ARROWS);
        arrows.written = copy.lines->bindless_index().value();
        arrows.first = m_line_vertices;
        arrows.scale = inputs.maximum_speed;
        record_pass(recorder, *m_debug_pass, arrows, m_tile_count);
        m_line_vertices += m_tile_count * ARROW_TILE_VERTICES;
    }
    if (shows(WaterDebugView::LEVEL_SEAM_FLUX) && inputs.seam_edges > 0)
    {
        check_seams({.lines = copy.lines->bindless_index().value(), .results = m_results->bindless_index().value(), .first_vertex = m_line_vertices});
        m_line_vertices += inputs.seam_edges * SEAM_EDGE_VERTICES;
    }

    // The places asked for: the application's buffers, then its points.
    if (m_batch.capacity > 0)
    {
        PROFILE_GPU_SCOPE("water_query (batch)", recorder, m_passes);
        WaterViewPush batch = common;
        batch.list = m_batch.requests->bindless_index().value();
        batch.first = static_cast<std::uint32_t>(m_batch.requests_offset / sizeof(std::uint32_t));
        batch.written = m_batch.results->bindless_index().value();
        batch.arguments = static_cast<std::uint32_t>(m_batch.results_offset / sizeof(std::uint32_t));
        batch.count = m_batch.capacity;
        record_pass(recorder, *m_query_pass, batch, query_workgroups(batch.count));
    }
    if (m_sample_count > 0)
    {
        PROFILE_GPU_SCOPE("water_query", recorder, m_passes);
        m_requests.reserve(*m_device, WATER_QUERY_HEADER_BYTES + std::uint64_t{m_sample_count} * WATER_QUERY_REQUEST_BYTES, retired);
        m_answers_readback.reserve(*m_device, std::uint64_t{m_sample_count} * sizeof(GpuWaterSample), retired);
        (void)m_answers.reserve(*m_device, recorder, m_sample_count, 0, retired);
        const std::span<std::byte> requests = m_requests.bytes();
        const std::array<std::uint32_t, 4> header{m_sample_count};
        std::memcpy(requests.data(), header.data(), sizeof(header));
        std::size_t offset = WATER_QUERY_HEADER_BYTES;
        for (const Points& points : m_asked)
        {
            for (const WaterPoint point : points.points)
            {
                const std::array<float, 4> request{point.x, point.z};
                std::memcpy(requests.data() + offset, request.data(), sizeof(request));
                offset += sizeof(request);
            }
        }
        m_requests.buffer().flush_mapped_range();
        recorder.barrier({.memory_barriers = std::span{&BEFORE_PASSES, 1}});
        WaterViewPush samples = common;
        samples.list = m_requests.index();
        samples.written = m_answers.index();
        samples.count = m_sample_count;
        record_pass(recorder, *m_query_pass, samples, query_workgroups(samples.count));
    }
}

void
WaterViews::record_copies(ComputeRecorder& recorder)
{
    if (runs_debug_passes())
    {
        const std::array figures{BufferCopyRegion{.size = sizeof(GpuWaterViewResults)}};
        recorder.copy_buffer(m_results->handle(), m_results_readback.buffer().handle(), figures);
    }
    if (m_sample_count > 0)
    {
        const std::array answers{BufferCopyRegion{.size = std::uint64_t{m_sample_count} * sizeof(GpuWaterSample)}};
        recorder.copy_buffer(m_answers.buffer().handle(), m_answers_readback.buffer().handle(), answers);
    }
}

void
WaterViews::find_range(const WaterStatistics& statistics)
{
    if (!runs_debug_passes())
    {
        return;
    }
    GpuWaterViewResults results;
    m_results_readback.buffer().invalidate_mapped_range();
    std::memcpy(&results, m_results_readback.bytes().data(), sizeof(results));
    m_debug_data.rest_residual = results.residual;
    m_debug_data.seam_imbalance = results.seam_imbalance;
    const bool measured = results.highest != 0 || results.lowest != 0;
    const float highest = measured ? from_ordered(results.highest) : 0.0F;
    const float lowest = measured ? from_ordered(~results.lowest) : 0.0F;
    switch (m_heatmap)
    {
        case WaterDebugView::LOD_LEVELS:
            m_debug_data.heat_minimum = 0.0F;
            m_debug_data.heat_maximum = static_cast<float>(std::max(m_description->coarsest_level, 1U));
            break;
        case WaterDebugView::OBSTACLE_FLAGS:
            m_debug_data.heat_minimum = 0.0F;
            m_debug_data.heat_maximum = static_cast<float>(std::to_underlying(WaterCellClass::NARROWED));
            break;
        case WaterDebugView::POROSITY:
        case WaterDebugView::WET_DRY:
        case WaterDebugView::NAN_OVERLAY:
            m_debug_data.heat_minimum = 0.0F;
            m_debug_data.heat_maximum = 1.0F;
            break;
        case WaterDebugView::CFL:
            m_debug_data.heat_minimum = 0.0F;
            m_debug_data.heat_maximum = WATER_MAXIMUM_CFL;
            break;
        case WaterDebugView::SURFACE:
            m_debug_data.heat_minimum = statistics.minimum_surface;
            m_debug_data.heat_maximum = std::max(statistics.maximum_surface, statistics.minimum_surface + 1e-3F);
            break;
        case WaterDebugView::RIPPLES:
            // As far both ways: calm water in the middle.
            m_debug_data.heat_maximum = std::clamp(std::max(highest, -lowest), 0.1F * WATER_RIPPLE_SPEED, WATER_RIPPLE_SPEED);
            m_debug_data.heat_minimum = -m_debug_data.heat_maximum;
            break;
        default:
            m_debug_data.heat_minimum = std::min(lowest, 0.0F);
            m_debug_data.heat_maximum = std::max(highest, m_debug_data.heat_minimum + 1e-6F);
            break;
    }
}

void
WaterViews::complete_step(const WaterStatistics& statistics,
                          const WaterViewScene& scene)
{
    const Copy& copy = m_copies[m_copy];
    if (writes_surface())
    {
        m_render_data = {.step = statistics.step,
                         .copy = m_copy,
                         .tile_count = m_tile_count,
                         .tiles = shown(copy.tiles),
                         .vertices = shown(copy.vertices),
                         .curtains = shown(copy.curtains),
                         .curtain_arguments = shown(copy.curtain_arguments)};
    }
    else
    {
        m_render_data = {};
    }
    m_debug_data = {};
    m_lines.clear();
    if (m_debug)
    {
        m_debug_data = {.step = statistics.step, .views = m_views, .heatmap = m_heatmap};
        if (m_heatmap != WaterDebugView::NONE)
        {
            m_debug_data.heat = shown(copy.heat);
        }
        if (m_line_vertices > 0)
        {
            m_debug_data.lines = shown(copy.lines);
            m_debug_data.line_vertices = m_line_vertices;
        }
        find_range(statistics);
        draw_lines(scene);
    }
    else
    {
        m_pulses.clear();
        m_tiles_before.clear();
    }
    if (writes_surface() || runs_debug_passes())
    {
        m_copy = 1 - m_copy;
    }

    // The answers, in the order of the points.
    if (!m_asked.empty())
    {
        std::vector<GpuWaterSample> read(m_sample_count);
        if (m_sample_count > 0)
        {
            m_answers_readback.buffer().invalidate_mapped_range();
            std::memcpy(read.data(), m_answers_readback.bytes().data(), read.size() * sizeof(GpuWaterSample));
        }
        std::size_t next = 0;
        for (const Points& points : m_asked)
        {
            Samples samples{.ticket = points.ticket};
            samples.answers.reserve(points.points.size());
            for (std::size_t point = 0; point < points.points.size(); ++point, ++next)
            {
                const GpuWaterSample& answer = read[next];
                samples.answers.push_back({.surface = answer.surface,
                                           .depth = answer.depth,
                                           .velocity = answer.velocity,
                                           .ground = answer.ground,
                                           .level = answer.level,
                                           .region = (answer.flags >> 8U) & 0xFFU,
                                           .covered = (answer.flags & 1U) != 0,
                                           .wet = (answer.flags & 2U) != 0});
            }
            m_answered.push_back(std::move(samples));
        }
        m_asked.clear();
        m_sample_count = 0;
        while (m_answered.size() > MOST_ANSWERS)
        {
            m_answered.pop_front();
        }
    }
}

void
WaterViews::release() noexcept
{
    m_render_data = {};
    m_debug_data = {};
    m_copies = {};
    m_results.reset();
    m_answers = GpuArray{{}, WATER_QUERY_RESULT_BYTES};
    m_requests = HostBuffer{{}, MemoryLocation::HOST_UPLOAD, BufferUsage::STORAGE};
    for (HostBuffer* buffer : {&m_results_readback, &m_answers_readback})
    {
        *buffer = HostBuffer{{}, MemoryLocation::HOST_READBACK, BufferUsage::TRANSFER_DESTINATION};
    }
    m_render_pass.reset();
    m_debug_pass.reset();
    m_query_pass.reset();
    m_modules.clear();
}

} // namespace gfx::water
