/// @file clusters.cpp
/// @brief The asset examples' cluster renderer: the traversal's passes over lists in a scratch buffer, one indirect draw.
module asset_examples.clusters;

import std;
import asset_examples.shaders;

namespace asset_examples
{

namespace
{

namespace assets = gfx::assets;

/// Entries a list of the scratch buffer holds (nodes, groups, clusters).
constexpr std::uint32_t LIST_CAPACITY = 1U << 18U;

/// Scratch words (clusters.glsl): counts, dispatch arguments, the draw's arguments, then four lists of two words an entry.
constexpr std::uint32_t COUNT_NODES_0 = 0;
constexpr std::uint32_t COUNT_NODES_1 = 1;
constexpr std::uint32_t COUNT_GROUPS = 2;
constexpr std::uint32_t COUNT_CLUSTERS = 3;
constexpr std::uint32_t COUNT_TRIANGLES = 4;
constexpr std::uint32_t COUNT_NODES_VISITED = 5;
constexpr std::uint32_t COUNT_GROUPS_VISITED = 6;
constexpr std::uint32_t LEVEL_TRIANGLES = 8;
constexpr std::uint32_t STATISTICS_WORDS = 16;
constexpr std::uint32_t ARGUMENTS = 16;
constexpr std::uint32_t DRAW_ARGUMENTS = 112;
constexpr std::uint32_t LISTS = 128;
constexpr std::uint64_t SCRATCH_WORDS = LISTS + 4ULL * LIST_CAPACITY * 2;
static_assert(LEVEL_TRIANGLES + CLUSTER_COUNTED_LEVELS <= STATISTICS_WORDS);

/// The frame's view (clusters.glsl's ViewData).
struct ViewData
{
    gfx::Matrix4 view_projection{};
    std::array<float, 4> camera{};
    std::array<float, 4> lod_camera{};
    std::array<std::array<float, 4>, 6> planes{};
    std::array<float, 4> light{};
};

/// traversal.comp's push constants.
struct TraversalPush
{
    std::uint32_t table = 0;
    std::uint32_t scratch = 0;
    std::uint32_t instances = 0;
    std::uint32_t requests = 0;
    std::uint32_t view = 0;
    std::uint32_t feedback = 0;
    std::uint32_t marks = 0;
    std::uint32_t frame = 0;
    std::uint32_t mode = 0;
    std::uint32_t request_count = 0;
    std::uint32_t source = 0;
    std::uint32_t destination = 0;
    std::uint32_t arguments = 0;
    std::uint32_t list_capacity = LIST_CAPACITY;
    std::uint32_t cluster_triangles = 0;
};

/// cluster.vert's and cluster.frag's push constants (cluster_push.glsl).
struct ClusterPush
{
    std::uint32_t table = 0;
    std::uint32_t scratch = 0;
    std::uint32_t instances = 0;
    std::uint32_t view = 0;
    std::uint32_t list_capacity = LIST_CAPACITY;
    std::uint32_t mode = 0;
    std::uint32_t flags = 0;
    std::uint32_t texture_table = 0;
    std::uint32_t texture = 0;
    std::uint32_t sampler_index = 0;
    std::uint32_t feedback = 0;
    std::uint32_t frame = 0;
    float terrain_size = 0.0F;
    float water_level = 0.0F;
    std::uint32_t padding_0 = 0;
    std::uint32_t padding_1 = 0;
    std::array<float, 4> fog{};
};
static_assert(sizeof(ClusterPush) == 80);

} // namespace

auto
TraversalCounts::finest_share() const noexcept -> double
{
    return triangles == 0 ? 0.0 : static_cast<double>(level_triangles[0]) / static_cast<double>(triangles);
}

auto
TraversalCounts::mean_level() const noexcept -> double
{
    double sum = 0.0;
    double total = 0.0;
    for (std::size_t level = 0; level < level_triangles.size(); ++level)
    {
        sum += static_cast<double>(level) * static_cast<double>(level_triangles[level]);
        total += static_cast<double>(level_triangles[level]);
    }
    return total == 0.0 ? 0.0 : sum / total;
}

ClusterRenderer::ClusterRenderer(gfx::Device& device,
                                 gfx::Format color_format,
                                 std::uint32_t maximum_instances,
                                 std::uint32_t maximum_requests)
    : m_device{&device}
    , m_maximum_instances{std::max(maximum_instances, 1U)}
    , m_maximum_requests{std::max(maximum_requests, 1U)}
    , m_encode_srgb{gfx::format_properties(color_format).numeric_type != gfx::FormatNumericType::SRGB}
{
    // The pipelines: the traversal, the clusters (no vertex buffer; both sides lit).
    m_traversal_module = device.create_shader_module(asset_examples::shaders::traversal_comp);
    m_traversal = device.create_compute_pipeline({.shader = m_traversal_module->handle(), .debug_name = "geometry traversal"});
    m_vertex_module = device.create_shader_module(asset_examples::shaders::cluster_vert);
    m_fragment_module = device.create_shader_module(asset_examples::shaders::cluster_frag);
    const std::array formats{color_format};
    m_pipeline = device.create_graphics_pipeline(
        {.vertex_shader = m_vertex_module->handle(),
         .fragment_shader = m_fragment_module->handle(),
         .color_formats = formats,
         .depth_format = asset_examples::DEPTH_FORMAT,
         .state = {.rasterization = {.cull_mode = gfx::CullMode::NONE},
                   .depth_stencil = {.depth_test = true, .depth_write = true, .depth_compare = gfx::CompareOperation::GREATER_OR_EQUAL},
                   .debug_name = "geometry clusters"}});
    // Their edges (the wireframe view): polygons as lines, depth tested not written, biased toward the camera (reversed depth:
    // greater is nearer).
    if (device.enabled(gfx::DeviceFeature::FILL_MODE_NON_SOLID))
    {
        m_wireframe = device.create_graphics_pipeline(
            {.vertex_shader = m_vertex_module->handle(),
             .fragment_shader = m_fragment_module->handle(),
             .color_formats = formats,
             .depth_format = asset_examples::DEPTH_FORMAT,
             .state = {.rasterization = {.polygon_mode = gfx::PolygonMode::LINE,
                                         .cull_mode = gfx::CullMode::NONE,
                                         .depth_bias = true,
                                         .depth_bias_constant = 2.0F,
                                         .depth_bias_slope = 1.0F},
                       .depth_stencil = {.depth_test = true, .depth_write = false, .depth_compare = gfx::CompareOperation::GREATER_OR_EQUAL},
                       .debug_name = "geometry cluster edges"}});
    }
    // A virtual texture's pools have one level and borders: linear filtering, clamped to the slot's edge by the coordinates.
    m_sampler = device.create_sampler({.mipmap_mode = gfx::SamplerMipmapMode::NEAREST,
                                       .address_mode_u = gfx::SamplerAddressMode::CLAMP_TO_EDGE,
                                       .address_mode_v = gfx::SamplerAddressMode::CLAMP_TO_EDGE,
                                       .address_mode_w = gfx::SamplerAddressMode::CLAMP_TO_EDGE,
                                       .maximum_level_of_detail = 0.0F,
                                       .debug_name = "cluster material pools"});
    for (FrameBuffers& frame : m_frames)
    {
        frame.scratch = device.create_buffer({.size = SCRATCH_WORDS * 4,
                                              .usage = gfx::BufferUsage::STORAGE | gfx::BufferUsage::INDIRECT | gfx::BufferUsage::TRANSFER_DESTINATION |
                                                       gfx::BufferUsage::TRANSFER_SOURCE,
                                              .debug_name = "traversal lists"});
        frame.view = device.create_buffer({.size = sizeof(ViewData), .usage = gfx::BufferUsage::STORAGE, .location = gfx::MemoryLocation::HOST_UPLOAD, .debug_name = "view"});
        frame.counts = device.create_buffer({.size = STATISTICS_WORDS * 4, .usage = gfx::BufferUsage::TRANSFER_DESTINATION, .location = gfx::MemoryLocation::HOST_READBACK,
                                             .bindless = false, .debug_name = "traversal counts"});
        frame.instances = device.create_buffer({.size = std::uint64_t{m_maximum_instances} * sizeof(ClusterInstance),
                                                .usage = gfx::BufferUsage::STORAGE,
                                                .location = gfx::MemoryLocation::HOST_UPLOAD,
                                                .debug_name = "cluster instances"});
        frame.requests = device.create_buffer({.size = std::uint64_t{m_maximum_requests} * sizeof(ClusterRequest),
                                               .usage = gfx::BufferUsage::STORAGE,
                                               .location = gfx::MemoryLocation::HOST_UPLOAD,
                                               .debug_name = "traversal requests"});
    }
}

void
ClusterRenderer::set_provider(const gfx::assets::GeometryPageProvider& provider)
{
    // A mark word per page-table word: a page reported once a frame.
    const std::uint64_t mark_bytes = std::uint64_t{provider.page_table_words().size()} * 4;
    for (FrameBuffers& frame : m_frames)
    {
        frame.marks = m_device->create_buffer({.size = mark_bytes, .usage = gfx::BufferUsage::STORAGE | gfx::BufferUsage::TRANSFER_DESTINATION, .debug_name = "feedback marks"});
        frame.recorded = false;
    }
}

void
ClusterRenderer::set_instances(std::span<const ClusterInstance> instances,
                               std::span<const ClusterRequest> requests,
                               std::uint32_t hierarchy_depth,
                               std::uint32_t cluster_triangles)
{
    if (instances.size() > m_maximum_instances || requests.size() > m_maximum_requests)
    {
        throw std::length_error{std::format("{} instances and {} requests: the cluster renderer holds {} and {}", instances.size(), requests.size(),
                                            m_maximum_instances, m_maximum_requests)};
    }
    m_instances.assign(instances.begin(), instances.end());
    m_requests.assign(requests.begin(), requests.end());
    m_hierarchy_depth = hierarchy_depth;
    m_cluster_triangles = cluster_triangles;
}

auto
ClusterRenderer::read_counts(std::uint64_t gpu_frame) -> bool
{
    FrameBuffers& buffers = m_frames[gpu_frame % m_frames.size()];
    if (!buffers.recorded)
    {
        return false;
    }
    buffers.counts->invalidate_mapped_range();
    const std::span<const std::uint32_t> words = buffers.counts->mapped_elements<std::uint32_t>();
    m_counts = {.clusters = words[COUNT_CLUSTERS],
                .triangles = words[COUNT_TRIANGLES],
                .nodes = words[COUNT_NODES_VISITED],
                .groups = words[COUNT_GROUPS_VISITED],
                .overflowed = std::max({words[COUNT_NODES_0], words[COUNT_NODES_1], words[COUNT_GROUPS], words[COUNT_CLUSTERS]}) > LIST_CAPACITY};
    std::ranges::copy(words.subspan(LEVEL_TRIANGLES, CLUSTER_COUNTED_LEVELS), m_counts.level_triangles.begin());
    return true;
}

void
ClusterRenderer::write_view(FrameBuffers& buffers,
                            const gfx::camera::Camera& camera,
                            gfx::Extent extent,
                            const ClusterSettings& settings)
{
    // The camera the traversal uses (frozen or the view's) and its frustum's planes (inside: dot(n, p) + w ≥ 0).
    const gfx::Vector3 eye = camera.position();
    std::array<std::array<float, 4>, 6> planes{};
    const gfx::physics::Frustum frustum = camera.frustum();
    for (std::size_t index = 0; index < 6; ++index)
    {
        const gfx::physics::Plane& plane = frustum.planes[index];
        planes[index] = {plane.normal.x, plane.normal.y, plane.normal.z, -plane.distance};
    }
    planes[5] = {0.0F, 0.0F, 0.0F, 1.0F}; // no far plane
    if (!settings.frozen)
    {
        m_frozen_camera = eye;
        m_frozen_planes = planes;
    }
    const float height = static_cast<float>(std::max(extent.height, 1U));
    const float lod_scale = assets::geometry_lod_scale(std::abs(camera.projection_matrix().element(1, 1)), height, settings.pixel_error);
    const gfx::Vector3 light = gfx::normalized(gfx::Vector3{.x = -0.45F, .y = 0.80F, .z = -0.40F});
    const ViewData data{.view_projection = camera.view_projection(),
                        .camera = {eye.x, eye.y, eye.z, 0.05F},
                        .lod_camera = {m_frozen_camera.x, m_frozen_camera.y, m_frozen_camera.z, lod_scale},
                        .planes = m_frozen_planes,
                        .light = {light.x, light.y, light.z, settings.cull ? 1.0F : 0.0F}};
    std::memcpy(buffers.view->mapped_memory().data(), &data, sizeof(ViewData));
    buffers.view->flush_mapped_range();
}

void
ClusterRenderer::record_traversal(gfx::GraphicsRecorder& recorder,
                                  std::uint64_t gpu_frame,
                                  std::uint32_t table,
                                  std::uint32_t feedback,
                                  const gfx::camera::Camera& camera,
                                  gfx::Extent extent,
                                  const ClusterSettings& settings)
{
    FrameBuffers& buffers = m_frames[gpu_frame % m_frames.size()];
    if (!buffers.marks)
    {
        throw std::logic_error{"ClusterRenderer::record_traversal() before set_provider()"};
    }
    write_view(buffers, camera, extent, settings);
    if (!m_instances.empty())
    {
        std::memcpy(buffers.instances->mapped_memory().data(), m_instances.data(), m_instances.size() * sizeof(ClusterInstance));
        buffers.instances->flush_mapped_range();
    }
    if (!m_requests.empty())
    {
        std::memcpy(buffers.requests->mapped_memory().data(), m_requests.data(), m_requests.size() * sizeof(ClusterRequest));
        buffers.requests->flush_mapped_range();
    }
    const auto request_count = static_cast<std::uint32_t>(m_requests.size());

    // The passes: lists cleared, START, per hierarchy level COUNT + NODES, COUNT + GROUPS, ARGUMENTS.
    TraversalPush push{.table = table,
                       .scratch = buffers.scratch->bindless_index().value(),
                       .instances = buffers.instances->bindless_index().value(),
                       .requests = buffers.requests->bindless_index().value(),
                       .view = buffers.view->bindless_index().value(),
                       .feedback = feedback,
                       .marks = buffers.marks->bindless_index().value(),
                       .frame = static_cast<std::uint32_t>(gpu_frame),
                       .request_count = request_count,
                       .cluster_triangles = m_cluster_triangles};
    constexpr gfx::GlobalMemoryBarrier BEFORE{.source_stages = gfx::PipelineStage::TRANSFER,
                                              .source_access = gfx::MemoryAccess::TRANSFER_WRITE,
                                              .destination_stages = gfx::PipelineStage::COMPUTE_SHADER | gfx::PipelineStage::DRAW_INDIRECT,
                                              .destination_access = gfx::MemoryAccess::SHADER_STORAGE_READ | gfx::MemoryAccess::SHADER_STORAGE_WRITE |
                                                                    gfx::MemoryAccess::INDIRECT_COMMAND_READ};
    constexpr gfx::GlobalMemoryBarrier BETWEEN{.source_stages = gfx::PipelineStage::COMPUTE_SHADER,
                                               .source_access = gfx::MemoryAccess::SHADER_STORAGE_WRITE,
                                               .destination_stages = gfx::PipelineStage::DRAW_INDIRECT | gfx::PipelineStage::COMPUTE_SHADER,
                                               .destination_access = gfx::MemoryAccess::INDIRECT_COMMAND_READ | gfx::MemoryAccess::SHADER_STORAGE_READ |
                                                                     gfx::MemoryAccess::SHADER_STORAGE_WRITE};
    constexpr gfx::GlobalMemoryBarrier TO_DRAW{.source_stages = gfx::PipelineStage::COMPUTE_SHADER,
                                               .source_access = gfx::MemoryAccess::SHADER_STORAGE_WRITE,
                                               .destination_stages = gfx::PipelineStage::DRAW_INDIRECT | gfx::PipelineStage::VERTEX_SHADER,
                                               .destination_access = gfx::MemoryAccess::INDIRECT_COMMAND_READ | gfx::MemoryAccess::SHADER_STORAGE_READ};
    const auto barrier = [&recorder](const gfx::GlobalMemoryBarrier& memory) { recorder.barrier({.memory_barriers = std::span{&memory, 1}}); };
    std::uint32_t argument_set = 0;
    const auto pass = [&](std::uint32_t mode, std::uint32_t source, std::uint32_t destination, bool indirect, std::uint32_t groups) {
        if (mode == 1)
        {
            ++argument_set;
        }
        push.mode = mode;
        push.source = source;
        push.destination = destination;
        push.arguments = ARGUMENTS + 3 * argument_set;
        recorder.push_constants(push);
        if (indirect)
        {
            recorder.dispatch_indirect(buffers.scratch->handle(), std::uint64_t{push.arguments} * 4);
        }
        else
        {
            recorder.dispatch(groups);
        }
        barrier(BETWEEN);
    };
    if (!buffers.recorded)
    {
        // The marks start at 0: no frame has reported a page.
        recorder.fill_buffer(buffers.marks->handle(), 0, buffers.marks->size(), 0);
    }
    recorder.fill_buffer(buffers.scratch->handle(), 0, LISTS * 4, 0);
    barrier(BEFORE);
    if (request_count == 0)
    {
        // Nothing to walk: the cleared draw arguments draw nothing.
        return;
    }
    recorder.bind_pipeline(m_traversal->handle());
    pass(0, 0, 0, false, (request_count + 63) / 64);
    std::uint32_t source = COUNT_NODES_0;
    std::uint32_t destination = COUNT_NODES_1;
    for (std::uint32_t level = 0; level < m_hierarchy_depth; ++level)
    {
        pass(1, source, destination, false, 1);
        pass(2, source, destination, true, 0);
        std::swap(source, destination);
    }
    pass(1, COUNT_GROUPS, COUNT_CLUSTERS, false, 1);
    pass(3, 0, 0, true, 0);
    pass(4, 0, 0, false, 1);
    barrier(TO_DRAW);
}

void
ClusterRenderer::draw(gfx::RenderingCommands& commands,
                      std::uint64_t gpu_frame,
                      std::uint32_t table,
                      ClusterView view,
                      const ClusterMaterial* material) const
{
    const FrameBuffers& buffers = m_frames[gpu_frame % m_frames.size()];
    ClusterPush push{.table = table,
                     .scratch = buffers.scratch->bindless_index().value(),
                     .instances = buffers.instances->bindless_index().value(),
                     .view = buffers.view->bindless_index().value(),
                     .mode = static_cast<std::uint32_t>(view),
                     .flags = m_encode_srgb ? 1U : 0U};
    if (material != nullptr)
    {
        push.flags |= 2U | (material->write_feedback ? 4U : 0U) | ((material->texture_view & 3U) << 3U);
        push.texture_table = material->texture_table;
        push.texture = material->texture;
        push.sampler_index = m_sampler->bindless_index().value();
        push.feedback = material->feedback;
        push.frame = static_cast<std::uint32_t>(material->frame);
        push.terrain_size = material->terrain_size;
        push.water_level = material->water_level;
        push.fog = material->fog;
    }
    commands.bind_pipeline(m_pipeline->handle());
    commands.push_constants(push);
    commands.draw_indirect({.buffer = buffers.scratch->handle(), .offset = std::uint64_t{DRAW_ARGUMENTS} * 4});
}

void
ClusterRenderer::draw_wireframe(gfx::RenderingCommands& commands,
                                std::uint64_t gpu_frame,
                                std::uint32_t table) const
{
    // The same indirect draw, the fragments their edge color (cluster.frag's flag bit 5).
    if (m_wireframe == nullptr)
    {
        return;
    }
    const FrameBuffers& buffers = m_frames[gpu_frame % m_frames.size()];
    const ClusterPush push{.table = table,
                           .scratch = buffers.scratch->bindless_index().value(),
                           .instances = buffers.instances->bindless_index().value(),
                           .view = buffers.view->bindless_index().value(),
                           .mode = 0,
                           .flags = (m_encode_srgb ? 1U : 0U) | 32U};
    commands.bind_pipeline(m_wireframe->handle());
    commands.push_constants(push);
    commands.draw_indirect({.buffer = buffers.scratch->handle(), .offset = std::uint64_t{DRAW_ARGUMENTS} * 4});
}

void
ClusterRenderer::record_counts(gfx::GraphicsRecorder& recorder,
                               std::uint64_t gpu_frame)
{
    FrameBuffers& buffers = m_frames[gpu_frame % m_frames.size()];
    const std::array regions{gfx::BufferCopyRegion{.size = STATISTICS_WORDS * 4}};
    const std::array before{gfx::buffer_barrier(buffers.scratch->handle(), gfx::ResourceState::COMPUTE_SHADER_STORAGE_WRITE, gfx::ResourceState::TRANSFER_SOURCE)};
    recorder.barrier({.buffer_barriers = before});
    recorder.copy_buffer(buffers.scratch->handle(), buffers.counts->handle(), regions);
    const std::array after{gfx::buffer_barrier(buffers.counts->handle(), gfx::ResourceState::TRANSFER_DESTINATION, gfx::ResourceState::HOST_READ)};
    recorder.barrier({.buffer_barriers = after});
    buffers.recorded = true;
}

} // namespace asset_examples
