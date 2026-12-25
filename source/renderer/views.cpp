/// @file views.cpp
/// @brief The Renderer: pipelines and the GPU scene's buffers, views, and the passes a frame declares on the render graph: uploads,
///        culling into four draw lists, the visibility buffer, the lights' clusters, the resolve into the G-buffer classifying tiles,
///        one shading dispatch per shading model, the output, the counters.
module gfx.renderer;

import std;
import gfx.core.math;
import gfx.core.types;
import gfx.camera.interface;
import gfx.enums;
import gfx.handles;
import gfx.interface;
import gfx.render_graph;
import gfx.renderer.enums;
import gfx.renderer.errors;
import gfx.renderer.handles;
import gfx.renderer.shaders;

namespace gfx::renderer
{

using namespace gfx::render_graph;

namespace
{

// Push constants of each shader (shaders/renderer_*.comp, .vert).
struct ScatterPush
{
    std::uint32_t upload{0};
    std::uint32_t upload_word{0};
    std::uint32_t destination{0};
    std::uint32_t record_words{0};
    std::uint32_t count{0};
};

struct PreparePush
{
    std::uint32_t counters{0};
    std::uint32_t bits{0};
    std::uint32_t bit_words{0};
    std::uint32_t tiles{0};
};

struct CullPush
{
    std::uint32_t constants{0};
    std::uint32_t view_word{0};
    std::uint32_t instances{0};
    std::uint32_t meshes{0};
    std::uint32_t draws{0};
    std::uint32_t counters{0};
    std::uint32_t previous_bits{0};
    std::uint32_t current_bits{0};
    std::uint32_t depth{0};
    std::uint32_t mode{0};
    std::uint32_t materials{0};
    std::uint32_t list_capacity{0};
};

struct LightsPush
{
    std::uint32_t constants{0};
    std::uint32_t view_word{0};
    std::uint32_t lights{0};
    std::uint32_t clusters{0};
    std::uint32_t counters{0};
};

struct DfgPush
{
    std::uint32_t table{0};
};

struct ShadePush
{
    std::uint32_t constants{0};
    std::uint32_t view_word{0};
    std::uint32_t instances{0};
    std::uint32_t materials{0};
    std::uint32_t lights{0};
    std::uint32_t ies_tables{0};
    std::uint32_t clusters{0};
    std::uint32_t tiles{0};
    std::uint32_t visibility{0};
    std::uint32_t depth{0};
    std::uint32_t normal{0};
    std::uint32_t base_color{0};
    std::uint32_t emissive{0};
    std::uint32_t specular{0};
    std::uint32_t dfg{0};
    std::uint32_t color{0};
    std::uint32_t tile_count{0};
};

struct DepthPyramidPush
{
    std::uint32_t source{0};
    std::uint32_t destination{0};
    std::uint32_t source_width{0};
    std::uint32_t source_height{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t mode{0};
};

struct VisibilityPush
{
    std::uint32_t constants{0};
    std::uint32_t view_word{0};
    std::uint32_t instances{0};
    std::uint32_t vertices{0};
    std::uint32_t materials{0};
};

struct ResolvePush
{
    std::uint32_t constants{0};
    std::uint32_t view_word{0};
    std::uint32_t instances{0};
    std::uint32_t meshes{0};
    std::uint32_t materials{0};
    std::uint32_t vertices{0};
    std::uint32_t indices{0};
    std::uint32_t visibility{0};
    std::uint32_t color{0};
    std::uint32_t normal{0};
    std::uint32_t base_color{0};
    std::uint32_t previous_bits{0};
    std::uint32_t depth_pyramid{0};
    std::uint32_t has_depth_pyramid{0};
    std::uint32_t emissive{0};
    std::uint32_t specular{0};
    std::uint32_t tiles{0};
    std::uint32_t counters{0};
    std::uint32_t tile_count{0};
};

struct OutputPush
{
    std::uint32_t color{0};
    std::uint32_t output_image{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
    float exposure{1.0F};
    std::uint32_t tonemap{0};
};

constexpr std::uint32_t CULL_SINGLE = 0;
constexpr std::uint32_t CULL_FIRST_PHASE = 1;
constexpr std::uint32_t CULL_SECOND_PHASE = 2;
constexpr std::uint64_t DRAW_BYTES = std::uint64_t{RENDERER_DRAW_WORDS} * 4;
constexpr std::uint64_t COUNTER_BYTES = std::uint64_t{RENDERER_COUNTER_WORDS} * 4;
constexpr std::uint32_t CLUSTER_COUNT = RENDERER_CLUSTER_COLUMNS * RENDERER_CLUSTER_ROWS * RENDERER_CLUSTER_SLICES;
constexpr std::uint64_t CLUSTER_BYTES = std::uint64_t{CLUSTER_COUNT + 1} * RENDERER_CLUSTER_WORDS * 4;
constexpr std::uint64_t IES_TABLE_BYTES = std::uint64_t{IES_TABLE_VALUES} * 4;

// The classification's tile counters follow the shading models' order.
static_assert(std::to_underlying(RendererCounter::UNLIT_TILES) - std::to_underlying(RendererCounter::BACKGROUND_TILES) == std::to_underlying(ShadingModel::UNLIT));
static_assert(std::to_underlying(RendererCounter::STANDARD_TILES) - std::to_underlying(RendererCounter::BACKGROUND_TILES) == std::to_underlying(ShadingModel::STANDARD));
static_assert(RENDERER_SHADING_MODELS == ENUMERATOR_COUNT<ShadingModel> && RENDERER_SHADING_MODELS * 3 <= RENDERER_TILE_HEADER_WORDS);
static_assert(RENDERER_CLUSTER_WORDS == RENDERER_CLUSTER_LIGHTS + 1 && IES_TABLE_VALUES == IES_TABLE_VERTICAL * IES_TABLE_HORIZONTAL);
static_assert(RENDERER_LIST_COUNTERS >= ENUMERATOR_COUNT<RendererCounter> && RENDERER_LIST_COUNTERS + 2 * RENDERER_DRAW_LISTS <= RENDERER_COUNTER_WORDS);

/// The visibility pipelines' order: the draw list index (masked × 2 + double-sided).
constexpr std::array<std::string_view, RENDERER_DRAW_LISTS> LIST_NAMES{"renderer: visibility (solid)", "renderer: visibility (solid, double-sided)",
                                                                        "renderer: visibility (masked)", "renderer: visibility (masked, double-sided)"};

/// Workgroups of @p size covering @p count.
[[nodiscard]] constexpr auto
groups(std::uint32_t count,
       std::uint32_t size) noexcept -> std::uint32_t
{
    return (count + size - 1) / size;
}

/// The frame's buffers every view reads.
struct FrameInputs
{
    GraphBuffer constants{};
    GraphBuffer vertices{};
    GraphBuffer indices{};
    GraphBuffer meshes{};
    GraphBuffer materials{};
    GraphBuffer instances{};
    GraphBuffer lights{};
    GraphBuffer ies_tables{};
    GraphTexture dfg{};
};

/// The names of a view's passes and images (kept: the graph copies names, but the strings are made once per view).
enum class ViewName : std::uint8_t
{
    PREPARE,
    CULL,
    VISIBILITY,
    DEPTH_PYRAMID_0,
    CULL_SECOND,
    VISIBILITY_SECOND,
    LIGHTS,
    RESOLVE,
    SHADE,
    OUTPUT,
    COUNTERS,
    HISTORY,
    COUNT,
};

} // namespace

struct Renderer::State : private HandleIssuer
{
    struct ViewSlot
    {
        std::uint32_t generation{0};
        bool live{false};
        ViewDescription description{};
        std::string name{};
        std::array<std::string, std::to_underlying(ViewName::COUNT)> names{};
        std::array<std::string, MAXIMUM_HIERARCHICAL_DEPTH_LEVELS> pyramid_names{};
        bool has_previous{false};
        WorldPoint previous_camera{};
        Quaternion previous_orientation{};
        camera::CameraProjection previous_projection{camera::PerspectiveProjection{}};
        GpuView constants{};
        std::vector<std::unique_ptr<Buffer>> readbacks{};
        std::vector<std::uint64_t> readback_frames{};
        ViewOutputs outputs{};
        bool declared{false};
    };

    Device& device;
    RendererDescription description;
    Scene scene;
    std::vector<std::unique_ptr<ShaderModule>> modules{};
    std::unique_ptr<ComputePipeline> scatter{};
    std::unique_ptr<ComputePipeline> prepare{};
    std::unique_ptr<ComputePipeline> cull{};
    std::unique_ptr<ComputePipeline> depth_pyramid{};
    std::unique_ptr<ComputePipeline> resolve{};
    std::unique_ptr<ComputePipeline> output{};
    std::unique_ptr<ComputePipeline> lights_cull{};
    std::unique_ptr<ComputePipeline> dfg{};
    std::array<std::unique_ptr<ComputePipeline>, RENDERER_SHADING_MODELS> shade{};
    std::array<std::unique_ptr<GraphicsPipeline>, RENDERER_DRAW_LISTS> visibility{};
    std::unique_ptr<Buffer> vertices{};
    std::unique_ptr<Buffer> indices{};
    std::unique_ptr<Buffer> meshes{};
    std::unique_ptr<Buffer> materials{};
    std::unique_ptr<Buffer> instances{};
    std::unique_ptr<Buffer> lights{};
    std::unique_ptr<Buffer> ies_tables{};
    std::unique_ptr<Image> dfg_table{};
    bool dfg_ready{false};
    std::vector<ViewSlot> views{};
    std::vector<std::byte> record_staging{};
    std::vector<std::byte> geometry_staging{};
    std::vector<GeometryCopy> copies{};
    std::vector<BufferCopyRegion> vertex_regions{};
    std::vector<BufferCopyRegion> index_regions{};
    std::vector<BufferCopyRegion> ies_regions{};
    std::vector<GpuView> view_constants{};
    RecordUploads uploads{};
    std::uint64_t geometry_bytes{0};
    std::uint32_t instance_slots{0};
    std::uint32_t light_slots{0};
    WorldPoint origin{};
    bool origin_set{false};
    bool buffers_cleared{false};
    RendererStatistics statistics{};

    State(Device& owner,
          const RendererDescription& renderer)
        : device{owner}
        , description{renderer}
        , scene{renderer.scene}
    {
    }

    template<class Tag>
    [[nodiscard]] static auto make(std::uint32_t index,
                                   std::uint32_t generation) noexcept -> Handle<Tag>
    {
        return Handle<Tag>::create(handle_key(), index, generation);
    }

    auto resolve_view(ViewHandle view,
                      std::string_view operation) -> ViewSlot&
    {
        if (!view.is_valid())
        {
            throw_invalid_handle(RendererSubsystem::VIEWS, operation, ViewTag::NAME, "the handle is null");
        }
        const std::uint32_t index = view.index(handle_key());
        if (index >= views.size() || !views[index].live || views[index].generation != view.generation(handle_key()))
        {
            throw_invalid_handle(RendererSubsystem::VIEWS, operation, ViewTag::NAME, std::format("{} names no live view of this renderer", view));
        }
        return views[index];
    }

    [[nodiscard]] auto bit_words() const noexcept -> std::uint32_t
    {
        return (description.scene.maximum_instances + 31) / 32;
    }

    // ------------------------------------------------------------------------------------------------- views

    void name_view(ViewSlot& slot)
    {
        slot.name.assign(slot.description.debug_name);
        static constexpr std::array<std::string_view, std::to_underlying(ViewName::COUNT)> SUFFIXES{
            "prepare culling", "cull", "visibility", "depth pyramid 0", "cull (second phase)", "visibility (second phase)",
            "light clusters", "resolve", "shade", "output", "counters", "visibility bits"};
        for (std::size_t index = 0; index < SUFFIXES.size(); ++index)
        {
            slot.names[index] = std::format("{}: {}", slot.name, SUFFIXES[index]);
        }
        for (std::uint32_t level = 0; level < MAXIMUM_HIERARCHICAL_DEPTH_LEVELS; ++level)
        {
            slot.pyramid_names[level] = std::format("{}: depth pyramid {}", slot.name, level);
        }
        // The history's key names the slot: two views never share one.
        slot.names[std::to_underlying(ViewName::HISTORY)] =
            std::format("gfx::renderer view {} ({}) visibility bits", static_cast<std::size_t>(&slot - views.data()), slot.name);
    }

    static auto check_view(const ViewDescription& description,
                                         std::string_view operation) -> void
    {
        if (description.extent.width == 0 || description.extent.height == 0)
        {
            throw_invalid_usage(RendererSubsystem::VIEWS, operation, std::format("view '{}' has a zero extent", description.debug_name),
                                "give the view a width and a height of at least 1");
        }
        if (hierarchical_depth_levels(description.extent.width, description.extent.height) > MAXIMUM_HIERARCHICAL_DEPTH_LEVELS)
        {
            throw_invalid_usage(RendererSubsystem::VIEWS, operation,
                                std::format("view '{}' is {} × {}: larger than the renderer's hierarchical depth holds", description.debug_name,
                                            description.extent.width, description.extent.height),
                                "use views at most 32768 texels on a side");
        }
    }

    /// The camera of @p slot relative to the frame's origin, in the renderer's clip conventions.
    [[nodiscard]] auto relative_camera(const WorldPoint& world,
                                       const Quaternion& orientation,
                                       const camera::CameraProjection& projection) const -> camera::CameraDescription
    {
        return {.projection = projection,
                .clip = {.depth_range = physics::DepthRange::ZERO_TO_ONE, .reversed_depth = true, .y_axis = camera::NormalizedDeviceYAxis::DOWN},
                .position = world.relative_to(origin),
                .orientation = orientation};
    }

    [[nodiscard]] static auto camera_world(const ViewDescription& description) noexcept -> WorldPoint
    {
        return description.camera_origin + description.camera.position;
    }

    /// The constants of @p slot for this frame (history validity set by the caller).
    void make_constants(ViewSlot& slot,
                        std::uint64_t frame)
    {
        const ViewDescription& view = slot.description;
        const WorldPoint world = camera_world(view);
        const camera::CameraDescription current = relative_camera(world, view.camera.orientation, view.camera.projection);
        const Matrix4 view_projection = camera::view_projection_matrix(current);
        const camera::CameraDescription previous = slot.has_previous
                                                       ? relative_camera(slot.previous_camera, slot.previous_orientation, slot.previous_projection)
                                                       : current;
        const physics::Frustum frustum = camera::camera_frustum(view_projection, current.clip);

        GpuView constants{};
        constants.view_projection = matrix_array(view_projection);
        constants.previous_view_projection = matrix_array(camera::view_projection_matrix(previous));
        constants.inverse_view_projection = matrix_array(inverse(view_projection));
        for (std::size_t plane = 0; plane < 6; ++plane)
        {
            constants.planes[plane * 4 + 0] = frustum.planes[plane].normal.x;
            constants.planes[plane * 4 + 1] = frustum.planes[plane].normal.y;
            constants.planes[plane * 4 + 2] = frustum.planes[plane].normal.z;
            constants.planes[plane * 4 + 3] = -frustum.planes[plane].distance;
        }
        constants.camera_position = {current.position.x, current.position.y, current.position.z};
        const float near_plane = std::visit([](const auto& projection) { return projection.near_plane; }, view.camera.projection);
        constants.near_plane = near_plane;
        const Vector3 forward = normalized(gfx::rotate(view.camera.orientation, Vector3{.z = -1.0F}));
        constants.camera_forward = {forward.x, forward.y, forward.z};
        // Cluster slices: logarithmic in view depth from the near plane (at least 1 cm) to RENDERER_CLUSTER_FAR.
        const auto cluster_near = static_cast<float>(std::max(static_cast<double>(near_plane), 0.01));
        const auto cluster_far = static_cast<float>(std::max(RENDERER_CLUSTER_FAR, static_cast<double>(cluster_near) * 2.0));
        constants.cluster_near = cluster_near;
        constants.cluster_far = cluster_far;
        constants.cluster_scale = static_cast<float>(RENDERER_CLUSTER_SLICES / std::log(static_cast<double>(cluster_far) / cluster_near));
        constants.width = view.extent.width;
        constants.height = view.extent.height;
        constants.hierarchical_depth_levels = hierarchical_depth_levels(view.extent.width, view.extent.height);
        constants.debug_view = std::to_underlying(view.debug_view);
        constants.ambient = {view.ambient.x, view.ambient.y, view.ambient.z};
        constants.background = {view.background.x, view.background.y, view.background.z};
        constants.exposure = view.exposure;
        constants.frame = static_cast<std::uint32_t>(frame);
        constants.flags = std::holds_alternative<camera::OrthographicProjection>(view.camera.projection) ? GPU_VIEW_ORTHOGRAPHIC : 0U;
        constants.culling = std::to_underlying(view.culling);
        constants.instance_slots = instance_slots;
        constants.light_slots = light_slots;
        constants.tile_columns = (view.extent.width + RENDERER_IMAGE_WORKGROUP - 1) / RENDERER_IMAGE_WORKGROUP;
        constants.tile_rows = (view.extent.height + RENDERER_IMAGE_WORKGROUP - 1) / RENDERER_IMAGE_WORKGROUP;
        slot.constants = constants;
    }

    // ------------------------------------------------------------------------------------------------- frame passes

    auto declare_inputs(RenderGraph& graph) -> FrameInputs
    {
        const auto import = [&graph](Buffer& buffer)
        {
            ImportedBuffer imported = ImportedBuffer::of(buffer);
            imported.initial_state = ResourceState::SHADER_STORAGE_READ;
            imported.final_state = ResourceState::SHADER_STORAGE_READ;
            return graph.import_buffer(imported);
        };
        FrameInputs inputs{};
        inputs.vertices = import(*vertices);
        inputs.indices = import(*indices);
        inputs.meshes = import(*meshes);
        inputs.materials = import(*materials);
        inputs.instances = import(*instances);
        inputs.lights = import(*lights);
        inputs.ies_tables = import(*ies_tables);

        // The DFG table: computed by the first frame, sampled ever after.
        ImportedTexture table = ImportedTexture::of(*dfg_table);
        table.initial_state = dfg_ready ? ResourceState::SHADER_SAMPLED_READ : ResourceState::UNDEFINED;
        table.final_state = ResourceState::SHADER_SAMPLED_READ;
        inputs.dfg = graph.import_texture(table);
        if (!dfg_ready)
        {
            struct Table
            {
                GraphTexture table{};
            };
            const Table& computed = graph.add_compute_pass<Table>(
                "renderer: DFG table", [&](PassBuilder& pass, Table& data) { data.table = pass.write(inputs.dfg, ResourceState::COMPUTE_SHADER_STORAGE_WRITE); },
                [this](const Table& data, PassContext& context, ComputeRecorder& recorder)
                {
                    recorder.bind_pipeline(dfg->handle());
                    recorder.push_constants(DfgPush{.table = context.storage_index(data.table).value()});
                    recorder.dispatch(groups(RENDERER_DFG_SIZE, RENDERER_IMAGE_WORKGROUP), groups(RENDERER_DFG_SIZE, RENDERER_IMAGE_WORKGROUP));
                });
            inputs.dfg = computed.table;
            dfg_ready = true;
        }

        // The host pass: this frame's view constants, record uploads and geometry staging, copied from what declare() prepared.
        struct FrameData
        {
            GraphBuffer constants{};
            GraphBuffer uploads{};
            GraphBuffer staging{};
        };
        const bool geometry = !copies.empty();
        const std::uint64_t constant_bytes = std::uint64_t{description.maximum_views} * sizeof(GpuView);
        const FrameData& frame_data = graph.add_host_pass<FrameData>(
            "renderer: frame data",
            [&](PassBuilder& pass, FrameData& data)
            {
                data.constants = pass.write(pass.create_buffer({.size = constant_bytes, .location = MemoryLocation::HOST_UPLOAD, .debug_name = "renderer: view constants"}),
                                            ResourceState::HOST_WRITE);
                data.uploads = pass.write(pass.create_buffer({.size = description.record_upload_bytes,
                                                              .location = MemoryLocation::HOST_UPLOAD,
                                                              .debug_name = "renderer: record uploads"}),
                                          ResourceState::HOST_WRITE);
                if (geometry)
                {
                    data.staging = pass.write(pass.create_buffer({.size = description.geometry_upload_bytes,
                                                                  .location = MemoryLocation::HOST_UPLOAD,
                                                                  .debug_name = "renderer: geometry staging"}),
                                              ResourceState::HOST_WRITE);
                }
            },
            [this](const FrameData& data, PassContext& context)
            {
                const std::span<std::byte> constants = context.mapped_memory(data.constants);
                std::memcpy(constants.data(), view_constants.data(), view_constants.size() * sizeof(GpuView));
                if (uploads.bytes != 0)
                {
                    std::memcpy(context.mapped_memory(data.uploads).data(), record_staging.data(), uploads.bytes);
                }
                if (data.staging.is_valid() && geometry_bytes != 0)
                {
                    std::memcpy(context.mapped_memory(data.staging).data(), geometry_staging.data(), geometry_bytes);
                }
            });
        inputs.constants = frame_data.constants;

        // The first frame clears the record buffers: slots never written read as dead instances and empty meshes.
        if (!buffers_cleared)
        {
            struct Clear
            {
                GraphBuffer meshes{};
                GraphBuffer materials{};
                GraphBuffer instances{};
                GraphBuffer lights{};
            };
            const Clear& cleared = graph.add_transfer_pass<Clear>(
                "renderer: clear scene records",
                [&](PassBuilder& pass, Clear& data)
                {
                    data.meshes = pass.write(inputs.meshes, ResourceState::TRANSFER_DESTINATION);
                    data.materials = pass.write(inputs.materials, ResourceState::TRANSFER_DESTINATION);
                    data.instances = pass.write(inputs.instances, ResourceState::TRANSFER_DESTINATION);
                    data.lights = pass.write(inputs.lights, ResourceState::TRANSFER_DESTINATION);
                },
                [](const Clear& data, PassContext& context, TransferRecorder& recorder)
                {
                    for (const GraphBuffer buffer : {data.meshes, data.materials, data.instances, data.lights})
                    {
                        recorder.fill_buffer(context.buffer(buffer), 0, WHOLE_SIZE, 0);
                    }
                });
            inputs.meshes = cleared.meshes;
            inputs.materials = cleared.materials;
            inputs.instances = cleared.instances;
            inputs.lights = cleared.lights;
            buffers_cleared = true;
        }

        // Geometry: copies from the staging buffer into the pool.
        if (geometry)
        {
            struct Copy
            {
                GraphBuffer staging{};
                GraphBuffer vertices{};
                GraphBuffer indices{};
                GraphBuffer ies_tables{};
            };
            const Copy& copied = graph.add_transfer_pass<Copy>(
                "renderer: geometry upload",
                [&](PassBuilder& pass, Copy& data)
                {
                    data.staging = frame_data.staging;
                    pass.read(data.staging, ResourceState::TRANSFER_SOURCE);
                    data.vertices = vertex_regions.empty() ? inputs.vertices : pass.write(inputs.vertices, ResourceState::TRANSFER_DESTINATION);
                    data.indices = index_regions.empty() ? inputs.indices : pass.write(inputs.indices, ResourceState::TRANSFER_DESTINATION);
                    data.ies_tables = ies_regions.empty() ? inputs.ies_tables : pass.write(inputs.ies_tables, ResourceState::TRANSFER_DESTINATION);
                },
                [this](const Copy& data, PassContext& context, TransferRecorder& recorder)
                {
                    if (!vertex_regions.empty())
                    {
                        recorder.copy_buffer(context.buffer(data.staging), context.buffer(data.vertices), vertex_regions);
                    }
                    if (!index_regions.empty())
                    {
                        recorder.copy_buffer(context.buffer(data.staging), context.buffer(data.indices), index_regions);
                    }
                    if (!ies_regions.empty())
                    {
                        recorder.copy_buffer(context.buffer(data.staging), context.buffer(data.ies_tables), ies_regions);
                    }
                });
            inputs.vertices = copied.vertices;
            inputs.indices = copied.indices;
            inputs.ies_tables = copied.ies_tables;
        }

        // Records: scattered from the upload table into the GPU scene (always declared: a steady topology).
        struct Scatter
        {
            GraphBuffer uploads{};
            GraphBuffer meshes{};
            GraphBuffer materials{};
            GraphBuffer instances{};
            GraphBuffer lights{};
        };
        const Scatter& scattered = graph.add_compute_pass<Scatter>(
            "renderer: scene records",
            [&](PassBuilder& pass, Scatter& data)
            {
                data.uploads = frame_data.uploads;
                pass.read(data.uploads, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                data.meshes = pass.read_write(inputs.meshes, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                data.materials = pass.read_write(inputs.materials, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                data.instances = pass.read_write(inputs.instances, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                data.lights = pass.read_write(inputs.lights, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
            },
            [this](const Scatter& data, PassContext& context, ComputeRecorder& recorder)
            {
                recorder.bind_pipeline(scatter->handle());
                const std::uint32_t upload = context.storage_index(data.uploads).value();
                const auto dispatch = [&](GraphBuffer destination, std::uint32_t word, std::uint32_t count, std::uint32_t record_words)
                {
                    if (count == 0)
                    {
                        return;
                    }
                    recorder.push_constants(ScatterPush{.upload = upload,
                                                        .upload_word = word,
                                                        .destination = context.storage_index(destination).value(),
                                                        .record_words = record_words,
                                                        .count = count});
                    recorder.dispatch(groups(count * record_words, RENDERER_CULLING_WORKGROUP));
                };
                dispatch(data.meshes, uploads.mesh_word, uploads.mesh_count, RENDERER_MESH_WORDS);
                dispatch(data.materials, uploads.material_word, uploads.material_count, RENDERER_MATERIAL_WORDS);
                dispatch(data.instances, uploads.instance_word, uploads.instance_count, RENDERER_INSTANCE_WORDS);
                dispatch(data.lights, uploads.light_word, uploads.light_count, RENDERER_LIGHT_WORDS);
            });
        inputs.meshes = scattered.meshes;
        inputs.materials = scattered.materials;
        inputs.instances = scattered.instances;
        inputs.lights = scattered.lights;
        return inputs;
    }

    /// A culling pass (mode CULL_SINGLE, CULL_FIRST_PHASE or CULL_SECOND_PHASE) writing new draw records.
    struct CullResult
    {
        GraphBuffer draws{};
        GraphBuffer counters{};
        GraphBuffer bits{};
    };

    auto cull_pass(RenderGraph& graph,
                   ViewSlot& slot,
                   const FrameInputs& inputs,
                   std::uint32_t mode,
                   GraphBuffer counters,
                   GraphBuffer previous_bits,
                   GraphBuffer current_bits,
                   GraphTexture pyramid) -> CullResult
    {
        struct Cull
        {
            FrameInputs inputs{};
            GraphBuffer draws{};
            GraphBuffer counters{};
            GraphBuffer previous_bits{};
            GraphBuffer current_bits{};
            GraphTexture pyramid{};
            std::uint32_t mode{0};
            std::uint32_t view_word{0};
        };
        const std::string_view name = slot.names[std::to_underlying(mode == CULL_SECOND_PHASE ? ViewName::CULL_SECOND : ViewName::CULL)];
        const auto view_word = static_cast<std::uint32_t>(static_cast<std::size_t>(&slot - views.data()) * RENDERER_VIEW_WORDS);
        const Cull& made = graph.add_compute_pass<Cull>(
            name,
            [&](PassBuilder& pass, Cull& data)
            {
                data.inputs = inputs;
                data.mode = mode;
                data.view_word = view_word;
                pass.read(inputs.constants, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                pass.read(inputs.instances, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                pass.read(inputs.meshes, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                pass.read(inputs.materials, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                if (previous_bits.is_valid())
                {
                    data.previous_bits = previous_bits;
                    pass.read(previous_bits, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                }
                if (current_bits.is_valid())
                {
                    data.current_bits = pass.read_write(current_bits, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                }
                if (pyramid.is_valid())
                {
                    data.pyramid = pyramid;
                    pass.read(pyramid, ResourceState::COMPUTE_SHADER_SAMPLED_READ, TextureRange::all());
                }
                data.counters = pass.read_write(counters, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                data.draws = pass.write(pass.create_buffer({.size = std::uint64_t{RENDERER_DRAW_LISTS} * description.scene.maximum_instances * DRAW_BYTES,
                                                            .debug_name = "renderer: draws"}),
                                        ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
            },
            [this](const Cull& data, PassContext& context, ComputeRecorder& recorder)
            {
                if (instance_slots == 0)
                {
                    return;
                }
                recorder.bind_pipeline(cull->handle());
                recorder.push_constants(CullPush{.constants = context.storage_index(data.inputs.constants).value(),
                                                 .view_word = data.view_word,
                                                 .instances = context.storage_index(data.inputs.instances).value(),
                                                 .meshes = context.storage_index(data.inputs.meshes).value(),
                                                 .draws = context.storage_index(data.draws).value(),
                                                 .counters = context.storage_index(data.counters).value(),
                                                 .previous_bits = data.previous_bits.is_valid() ? context.storage_index(data.previous_bits).value() : 0U,
                                                 .current_bits = data.current_bits.is_valid() ? context.storage_index(data.current_bits).value() : 0U,
                                                 .depth = data.pyramid.is_valid() ? context.sampled_index(data.pyramid, TextureRange::all()).value() : 0U,
                                                 .mode = data.mode,
                                                 .materials = context.storage_index(data.inputs.materials).value(),
                                                 .list_capacity = description.scene.maximum_instances});
                recorder.dispatch(groups(instance_slots, RENDERER_CULLING_WORKGROUP));
            });
        return {.draws = made.draws, .counters = made.counters, .bits = made.current_bits};
    }

    struct VisibilityTargets
    {
        GraphTexture visibility{};
        GraphTexture depth{};
    };

    /// The visibility pass drawing @p draws (count at word @p counter of @p counters) into new targets, or into @p keep's.
    auto visibility_pass(RenderGraph& graph,
                         ViewSlot& slot,
                         const FrameInputs& inputs,
                         GraphBuffer draws,
                         GraphBuffer counters,
                         std::uint32_t first_counter,
                         std::optional<VisibilityTargets> keep) -> VisibilityTargets
    {
        struct Visibility
        {
            FrameInputs inputs{};
            GraphBuffer draws{};
            GraphBuffer counters{};
            VisibilityTargets targets{};
            std::uint32_t counter{0};
            std::uint32_t view_word{0};
        };
        const Extent extent = slot.description.extent;
        const TextureSize size = TextureSize::absolute(extent.width, extent.height);
        const std::string_view name = slot.names[std::to_underlying(keep ? ViewName::VISIBILITY_SECOND : ViewName::VISIBILITY)];
        const auto view_word = static_cast<std::uint32_t>(static_cast<std::size_t>(&slot - views.data()) * RENDERER_VIEW_WORDS);
        const Visibility& made = graph.add_raster_pass<Visibility>(
            name,
            [&](PassBuilder& pass, Visibility& data)
            {
                data.inputs = inputs;
                data.counter = first_counter;
                data.view_word = view_word;
                data.draws = draws;
                data.counters = counters;
                pass.read(draws, ResourceState::INDIRECT_ARGUMENT);
                pass.read(counters, ResourceState::INDIRECT_ARGUMENT);
                pass.read(inputs.constants, ResourceState::VERTEX_SHADER_STORAGE_READ);
                pass.read(inputs.instances, ResourceState::VERTEX_SHADER_STORAGE_READ);
                pass.read(inputs.vertices, ResourceState::VERTEX_SHADER_STORAGE_READ);
                pass.read(inputs.materials, ResourceState::SHADER_STORAGE_READ);
                pass.read(inputs.indices, ResourceState::INDEX_BUFFER);
                if (keep)
                {
                    data.targets.visibility = pass.color_attachment(keep->visibility, 0, Load::keep());
                    data.targets.depth = pass.depth_attachment(keep->depth, Load::keep());
                }
                else
                {
                    data.targets.visibility = pass.color_attachment(
                        pass.create_texture({.format = RENDERER_VISIBILITY_FORMAT, .size = size, .debug_name = "renderer: visibility"}), 0,
                        Load::clear({0.0F, 0.0F, 0.0F, 0.0F}));
                    data.targets.depth = pass.depth_attachment(pass.create_texture({.format = RENDERER_DEPTH_FORMAT, .size = size, .debug_name = "renderer: depth"}),
                                                               Load::clear_depth(0.0F));
                }
            },
            [this](const Visibility& data, PassContext& context, RenderingCommands& commands)
            {
                if (instance_slots == 0)
                {
                    return;
                }
                commands.bind_index_buffer(context.buffer(data.inputs.indices), 0, IndexType::UNSIGNED_INTEGER_32);
                const VisibilityPush push{.constants = context.storage_index(data.inputs.constants).value(),
                                          .view_word = data.view_word,
                                          .instances = context.storage_index(data.inputs.instances).value(),
                                          .vertices = context.storage_index(data.inputs.vertices).value(),
                                          .materials = context.storage_index(data.inputs.materials).value()};
                // One draw per list (each its pipeline: culled or not, alpha-tested or not), its count from the culling.
                const std::uint64_t list_bytes = std::uint64_t{description.scene.maximum_instances} * DRAW_BYTES;
                for (std::uint32_t list = 0; list < RENDERER_DRAW_LISTS; ++list)
                {
                    commands.bind_pipeline(visibility[list]->handle());
                    commands.push_constants(push);
                    commands.draw_indexed_indirect_count(
                        {.buffer = context.buffer(data.draws), .offset = list * list_bytes, .draw_count = instance_slots, .stride = static_cast<std::uint32_t>(DRAW_BYTES)},
                        {.buffer = context.buffer(data.counters), .offset = std::uint64_t{data.counter + list} * 4, .maximum_draw_count = instance_slots});
                }
            });
        return made.targets;
    }

    /// The hierarchical depth of @p depth: level 0 a copy, each next level the minimum of the texels it covers.
    auto depth_pyramid_passes(RenderGraph& graph,
                              ViewSlot& slot,
                              GraphTexture depth) -> GraphTexture
    {
        struct Level
        {
            GraphTexture source{};
            GraphTexture destination{};
            std::uint32_t level{0};
        };
        const Extent extent = slot.description.extent;
        const std::uint32_t levels = hierarchical_depth_levels(extent.width, extent.height);
        GraphTexture pyramid = graph.create_texture({.format = RENDERER_HIERARCHICAL_DEPTH_FORMAT,
                                                     .size = TextureSize::absolute(extent.width, extent.height),
                                                     .mip_level_count = levels,
                                                     .debug_name = "renderer: depth pyramid"});
        for (std::uint32_t level = 0; level < levels; ++level)
        {
            const Level& made = graph.add_compute_pass<Level>(
                slot.pyramid_names[level],
                [&](PassBuilder& pass, Level& data)
                {
                    data.level = level;
                    data.source = level == 0 ? depth : pyramid;
                    pass.read(data.source, ResourceState::COMPUTE_SHADER_SAMPLED_READ, level == 0 ? TextureRange::mip(0) : TextureRange::mip(level - 1));
                    data.destination = pass.write(pyramid, ResourceState::COMPUTE_SHADER_STORAGE_WRITE, TextureRange::mip(level));
                },
                [this](const Level& data, PassContext& context, ComputeRecorder& recorder)
                {
                    const std::uint32_t source_level = data.level == 0 ? 0 : data.level - 1;
                    const Extent source = context.extent(data.source);
                    const std::uint32_t source_width = std::max(source.width >> source_level, 1U);
                    const std::uint32_t source_height = std::max(source.height >> source_level, 1U);
                    const Extent destination = context.extent(data.destination);
                    const std::uint32_t width = std::max(destination.width >> data.level, 1U);
                    const std::uint32_t height = std::max(destination.height >> data.level, 1U);
                    recorder.bind_pipeline(depth_pyramid->handle());
                    recorder.push_constants(DepthPyramidPush{.source = context.sampled_index(data.source, TextureRange::mip(source_level)).value(),
                                                             .destination = context.storage_index(data.destination, data.level).value(),
                                                             .source_width = source_width,
                                                             .source_height = source_height,
                                                             .width = width,
                                                             .height = height,
                                                             .mode = data.level == 0 ? 0U : 1U});
                    recorder.dispatch(groups(width, RENDERER_IMAGE_WORKGROUP), groups(height, RENDERER_IMAGE_WORKGROUP));
                });
            pyramid = made.destination;
        }
        return pyramid;
    }

    void declare_view(RenderGraph& graph,
                      ViewSlot& slot,
                      const FrameInputs& inputs)
    {
        const ViewDescription& view = slot.description;
        const Extent extent = view.extent;
        const TextureSize size = TextureSize::absolute(extent.width, extent.height);
        const bool occlusion = view.culling == CullingMode::FRUSTUM_AND_OCCLUSION;
        const auto view_index = static_cast<std::size_t>(&slot - views.data());

        // History of the visibility bits (occlusion culling only).
        History<GraphBuffer> history{};
        if (occlusion)
        {
            history = graph.history_buffer(slot.names[std::to_underlying(ViewName::HISTORY)],
                                           {.size = std::uint64_t{bit_words()} * 4, .debug_name = "renderer: visibility bits"});
        }
        make_constants(slot, graph.frame());
        slot.constants.flags = history.previous_valid ? GPU_VIEW_HISTORY_VALID : 0U;
        view_constants[view_index] = slot.constants;
        const GraphBuffer previous_bits = history.previous_valid ? history.previous : GraphBuffer{};

        // Prepare: counters, the tiles' dispatches (and this frame's bits) cleared.
        struct Prepare
        {
            GraphBuffer counters{};
            GraphBuffer bits{};
            GraphBuffer tiles{};
        };
        const std::uint32_t bit_word_count = occlusion ? bit_words() : 0U;
        const std::uint32_t tile_count = slot.constants.tile_columns * slot.constants.tile_rows;
        const std::uint64_t tile_bytes = (std::uint64_t{RENDERER_TILE_HEADER_WORDS} + std::uint64_t{RENDERER_SHADING_MODELS} * tile_count) * 4;
        const Prepare& prepared = graph.add_compute_pass<Prepare>(
            slot.names[std::to_underlying(ViewName::PREPARE)],
            [&](PassBuilder& pass, Prepare& data)
            {
                data.counters = pass.write(pass.create_buffer({.size = COUNTER_BYTES, .debug_name = "renderer: counters"}), ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                data.tiles = pass.write(pass.create_buffer({.size = tile_bytes, .debug_name = "renderer: tiles"}),
                                        ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                if (occlusion)
                {
                    data.bits = pass.write(history.current, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                }
            },
            [this, bit_word_count](const Prepare& data, PassContext& context, ComputeRecorder& recorder)
            {
                recorder.bind_pipeline(prepare->handle());
                recorder.push_constants(PreparePush{.counters = context.storage_index(data.counters).value(),
                                                    .bits = data.bits.is_valid() ? context.storage_index(data.bits).value() : 0U,
                                                    .bit_words = bit_word_count,
                                                    .tiles = context.storage_index(data.tiles).value()});
                recorder.dispatch(groups(std::max({RENDERER_COUNTER_WORDS, bit_word_count, RENDERER_TILE_HEADER_WORDS}), RENDERER_CULLING_WORKGROUP));
            });

        // The lights' clusters: each froxel lists the lights reaching it, the last list the directional lights.
        struct Lights
        {
            GraphBuffer constants{};
            GraphBuffer lights{};
            GraphBuffer clusters{};
            GraphBuffer counters{};
            std::uint32_t view_word{0};
        };
        const auto view_word = static_cast<std::uint32_t>(view_index * RENDERER_VIEW_WORDS);
        const Lights& lit = graph.add_compute_pass<Lights>(
            slot.names[std::to_underlying(ViewName::LIGHTS)],
            [&](PassBuilder& pass, Lights& data)
            {
                data.view_word = view_word;
                data.constants = inputs.constants;
                data.lights = inputs.lights;
                pass.read(inputs.constants, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                pass.read(inputs.lights, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                data.counters = pass.read_write(prepared.counters, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                data.clusters = pass.write(pass.create_buffer({.size = CLUSTER_BYTES, .debug_name = "renderer: clusters"}), ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
            },
            [this](const Lights& data, PassContext& context, ComputeRecorder& recorder)
            {
                recorder.bind_pipeline(lights_cull->handle());
                recorder.push_constants(LightsPush{.constants = context.storage_index(data.constants).value(),
                                                   .view_word = data.view_word,
                                                   .lights = context.storage_index(data.lights).value(),
                                                   .clusters = context.storage_index(data.clusters).value(),
                                                   .counters = context.storage_index(data.counters).value()});
                recorder.dispatch(CLUSTER_COUNT + 1);
            });

        // First phase (or the single pass), its draws.
        const CullResult first = cull_pass(graph, slot, inputs, occlusion ? CULL_FIRST_PHASE : CULL_SINGLE, lit.counters, previous_bits, {}, {});
        VisibilityTargets targets = visibility_pass(graph, slot, inputs, first.draws, first.counters, RENDERER_LIST_COUNTERS, std::nullopt);
        GraphBuffer counters = first.counters;
        GraphBuffer current_bits{};
        GraphTexture pyramid{};
        if (occlusion)
        {
            // The hierarchical depth of what the first phase drew; the second phase tests every instance against it.
            pyramid = depth_pyramid_passes(graph, slot, targets.depth);
            const CullResult second = cull_pass(graph, slot, inputs, CULL_SECOND_PHASE, counters, previous_bits, prepared.bits, pyramid);
            targets = visibility_pass(graph, slot, inputs, second.draws, second.counters, RENDERER_LIST_COUNTERS + RENDERER_DRAW_LISTS, targets);
            counters = second.counters;
            current_bits = second.bits;
        }

        // Resolve: the G-buffer, the tiles of each shading model, and the debug views made of the G-buffer.
        struct Resolve
        {
            FrameInputs inputs{};
            GraphTexture visibility{};
            GraphTexture pyramid{};
            GraphBuffer previous_bits{};
            GraphBuffer tiles{};
            GraphBuffer counters{};
            GraphTexture color{};
            GraphTexture normal{};
            GraphTexture base_color{};
            GraphTexture emissive{};
            GraphTexture specular{};
            std::uint32_t view_word{0};
            std::uint32_t width{0};
            std::uint32_t height{0};
            std::uint32_t tile_count{0};
        };
        const Resolve& resolved = graph.add_compute_pass<Resolve>(
            slot.names[std::to_underlying(ViewName::RESOLVE)],
            [&](PassBuilder& pass, Resolve& data)
            {
                data.inputs = inputs;
                data.view_word = view_word;
                data.width = extent.width;
                data.height = extent.height;
                data.tile_count = tile_count;
                data.visibility = targets.visibility;
                pass.read(targets.visibility, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                for (const GraphBuffer buffer : {inputs.constants, inputs.instances, inputs.meshes, inputs.materials, inputs.vertices, inputs.indices})
                {
                    pass.read(buffer, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                }
                if (previous_bits.is_valid())
                {
                    data.previous_bits = previous_bits;
                    pass.read(previous_bits, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                }
                if (pyramid.is_valid())
                {
                    data.pyramid = pyramid;
                    pass.read(pyramid, ResourceState::COMPUTE_SHADER_SAMPLED_READ, TextureRange::all());
                }
                data.tiles = pass.read_write(prepared.tiles, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                data.counters = pass.read_write(counters, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
                const auto target = [&](Format format, std::string_view name)
                { return pass.write(pass.create_texture({.format = format, .size = size, .debug_name = name}), ResourceState::COMPUTE_SHADER_STORAGE_WRITE); };
                data.color = target(RENDERER_COLOR_FORMAT, "renderer: color");
                data.normal = target(RENDERER_NORMAL_FORMAT, "renderer: normal");
                data.base_color = target(RENDERER_BASE_COLOR_FORMAT, "renderer: base color");
                data.emissive = target(RENDERER_EMISSIVE_FORMAT, "renderer: emissive");
                data.specular = target(RENDERER_SPECULAR_FORMAT, "renderer: specular");
            },
            [this](const Resolve& data, PassContext& context, ComputeRecorder& recorder)
            {
                recorder.bind_pipeline(resolve->handle());
                recorder.push_constants(ResolvePush{.constants = context.storage_index(data.inputs.constants).value(),
                                                    .view_word = data.view_word,
                                                    .instances = context.storage_index(data.inputs.instances).value(),
                                                    .meshes = context.storage_index(data.inputs.meshes).value(),
                                                    .materials = context.storage_index(data.inputs.materials).value(),
                                                    .vertices = context.storage_index(data.inputs.vertices).value(),
                                                    .indices = context.storage_index(data.inputs.indices).value(),
                                                    .visibility = context.sampled_index(data.visibility).value(),
                                                    .color = context.storage_index(data.color).value(),
                                                    .normal = context.storage_index(data.normal).value(),
                                                    .base_color = context.storage_index(data.base_color).value(),
                                                    .previous_bits = data.previous_bits.is_valid() ? context.storage_index(data.previous_bits).value() : 0U,
                                                    .depth_pyramid = data.pyramid.is_valid() ? context.sampled_index(data.pyramid, TextureRange::all()).value() : 0U,
                                                    .has_depth_pyramid = data.pyramid.is_valid() ? 1U : 0U,
                                                    .emissive = context.storage_index(data.emissive).value(),
                                                    .specular = context.storage_index(data.specular).value(),
                                                    .tiles = context.storage_index(data.tiles).value(),
                                                    .counters = context.storage_index(data.counters).value(),
                                                    .tile_count = data.tile_count});
                recorder.dispatch(groups(data.width, RENDERER_IMAGE_WORKGROUP), groups(data.height, RENDERER_IMAGE_WORKGROUP));
            });

        // Shade: one indirect dispatch per shading model over its tiles (background, unlit, metallic-roughness).
        struct Shade
        {
            FrameInputs inputs{};
            GraphBuffer clusters{};
            GraphBuffer tiles{};
            GraphTexture visibility{};
            GraphTexture depth{};
            GraphTexture normal{};
            GraphTexture base_color{};
            GraphTexture emissive{};
            GraphTexture specular{};
            GraphTexture color{};
            std::uint32_t view_word{0};
            std::uint32_t tile_count{0};
        };
        const Shade& shaded = graph.add_compute_pass<Shade>(
            slot.names[std::to_underlying(ViewName::SHADE)],
            [&](PassBuilder& pass, Shade& data)
            {
                data.inputs = inputs;
                data.view_word = view_word;
                data.tile_count = tile_count;
                for (const GraphBuffer buffer : {inputs.constants, inputs.instances, inputs.materials, inputs.lights, inputs.ies_tables})
                {
                    pass.read(buffer, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                }
                data.clusters = lit.clusters;
                pass.read(lit.clusters, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                data.tiles = resolved.tiles;
                pass.read(resolved.tiles, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                pass.read(resolved.tiles, ResourceState::INDIRECT_ARGUMENT);
                data.visibility = targets.visibility;
                data.depth = targets.depth;
                data.normal = resolved.normal;
                data.base_color = resolved.base_color;
                data.emissive = resolved.emissive;
                data.specular = resolved.specular;
                for (const GraphTexture texture : {targets.visibility, targets.depth, resolved.normal, resolved.base_color, resolved.emissive, resolved.specular})
                {
                    pass.read(texture, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                }
                pass.read(inputs.dfg, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                data.color = pass.read_write(resolved.color, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE);
            },
            [this](const Shade& data, PassContext& context, ComputeRecorder& recorder)
            {
                const ShadePush push{.constants = context.storage_index(data.inputs.constants).value(),
                                     .view_word = data.view_word,
                                     .instances = context.storage_index(data.inputs.instances).value(),
                                     .materials = context.storage_index(data.inputs.materials).value(),
                                     .lights = context.storage_index(data.inputs.lights).value(),
                                     .ies_tables = context.storage_index(data.inputs.ies_tables).value(),
                                     .clusters = context.storage_index(data.clusters).value(),
                                     .tiles = context.storage_index(data.tiles).value(),
                                     .visibility = context.sampled_index(data.visibility).value(),
                                     .depth = context.sampled_index(data.depth).value(),
                                     .normal = context.sampled_index(data.normal).value(),
                                     .base_color = context.sampled_index(data.base_color).value(),
                                     .emissive = context.sampled_index(data.emissive).value(),
                                     .specular = context.sampled_index(data.specular).value(),
                                     .dfg = context.sampled_index(data.inputs.dfg).value(),
                                     .color = context.storage_index(data.color).value(),
                                     .tile_count = data.tile_count};
                for (std::uint32_t model = 0; model < RENDERER_SHADING_MODELS; ++model)
                {
                    recorder.bind_pipeline(shade[model]->handle());
                    recorder.push_constants(push);
                    recorder.dispatch_indirect(context.buffer(data.tiles), std::uint64_t{model} * 3 * 4);
                }
            });

        // Output: exposure, tonemapping and sRGB encoding.
        struct Output
        {
            GraphTexture color{};
            GraphTexture output{};
            OutputPush push{};
        };
        const Output& outputted = graph.add_compute_pass<Output>(
            slot.names[std::to_underlying(ViewName::OUTPUT)],
            [&](PassBuilder& pass, Output& data)
            {
                data.color = shaded.color;
                pass.read(shaded.color, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                data.output = pass.write(pass.create_texture({.format = RENDERER_OUTPUT_FORMAT, .size = size, .debug_name = "renderer: output"}),
                                         ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
                data.push = {.width = extent.width,
                             .height = extent.height,
                             .exposure = view.exposure,
                             .tonemap = view.debug_view == DebugView::SHADED ? 1U : 0U};
            },
            [this](const Output& data, PassContext& context, ComputeRecorder& recorder)
            {
                OutputPush push = data.push;
                push.color = context.sampled_index(data.color).value();
                push.output_image = context.storage_index(data.output).value();
                recorder.bind_pipeline(output->handle());
                recorder.push_constants(push);
                recorder.dispatch(groups(push.width, RENDERER_IMAGE_WORKGROUP), groups(push.height, RENDERER_IMAGE_WORKGROUP));
            });

        // Counters: copied into this frame's read-back buffer.
        const std::size_t readback_index = graph.frame() % slot.readbacks.size();
        Buffer& readback = *slot.readbacks[readback_index];
        ImportedBuffer imported = ImportedBuffer::of(readback);
        imported.initial_state = ResourceState::UNDEFINED;
        imported.final_state = ResourceState::HOST_READ;
        const GraphBuffer readback_buffer = graph.import_buffer(imported);
        struct CopyCounters
        {
            GraphBuffer counters{};
            GraphBuffer readback{};
        };
        graph.add_transfer_pass<CopyCounters>(
            slot.names[std::to_underlying(ViewName::COUNTERS)],
            [&](PassBuilder& pass, CopyCounters& data)
            {
                data.counters = resolved.counters;
                pass.read(resolved.counters, ResourceState::TRANSFER_SOURCE);
                data.readback = pass.write(readback_buffer, ResourceState::TRANSFER_DESTINATION);
            },
            [](const CopyCounters& data, PassContext& context, TransferRecorder& recorder)
            {
                const std::array regions{BufferCopyRegion{.size = COUNTER_BYTES}};
                recorder.copy_buffer(context.buffer(data.counters), context.buffer(data.readback), regions);
            });
        slot.readback_frames[readback_index] = graph.frame();

        slot.outputs = ViewOutputs{.output = outputted.output,
                                   .color = shaded.color,
                                   .visibility = targets.visibility,
                                   .depth = targets.depth,
                                   .hierarchical_depth = pyramid,
                                   .normal = resolved.normal,
                                   .base_color = resolved.base_color,
                                   .emissive = resolved.emissive,
                                   .specular = resolved.specular,
                                   .tiles = resolved.tiles,
                                   .clusters = lit.clusters,
                                   .dfg = inputs.dfg,
                                   .counters = resolved.counters,
                                   .visibility_bits = current_bits};
        slot.declared = true;

        // This frame's camera is the next frame's previous.
        slot.previous_camera = camera_world(view);
        slot.previous_orientation = view.camera.orientation;
        slot.previous_projection = view.camera.projection;
        slot.has_previous = true;
    }
};

// ===================================================================================================== Renderer

Renderer::Renderer(Device& device,
                   const RendererDescription& description)
{
    constexpr std::string_view OPERATION = "Renderer::Renderer";
    // What the passes need of the device.
    static constexpr std::array<std::pair<DeviceFeature, std::string_view>, 4> NEEDED{
        std::pair{DeviceFeature::DRAW_INDIRECT_COUNT, "the culling's draws are indirect, their count read from a buffer"},
        std::pair{DeviceFeature::MULTI_DRAW_INDIRECT, "one indirect command draws every instance the culling kept"},
        std::pair{DeviceFeature::DRAW_INDIRECT_FIRST_INSTANCE, "each draw record names its instance as its first instance"},
        std::pair{DeviceFeature::GEOMETRY_SHADER, "the visibility pass writes the primitive id from its fragment shader"},
    };
    for (const auto& [feature, reason] : NEEDED)
    {
        if (!device.enabled(feature))
        {
            throw_unsupported(RendererSubsystem::DEVICE, OPERATION, to_string(feature),
                              std::format("the device does not enable {}: {}", to_string(feature), reason),
                              "use a device that offers it (every desktop GPU does); request it in DeviceDescription when it is not automatic");
        }
    }
    if (description.maximum_views == 0 || description.frames_in_flight == 0 || description.record_upload_bytes < 1024 ||
        description.geometry_upload_bytes < 1024)
    {
        throw_invalid_usage(RendererSubsystem::DEVICE, OPERATION,
                            "maximum_views and frames_in_flight must be at least 1, the upload budgets at least 1 KiB",
                            "keep the RendererDescription defaults or give positive values");
    }

    m_state = std::make_unique<State>(device, description);
    State& state = *m_state;

    // Pipelines.
    const auto module = [&state](const ShaderModuleDescription& shader) -> ShaderModuleHandle
    {
        state.modules.push_back(state.device.create_shader_module(shader));
        return state.modules.back()->handle();
    };
    const auto compute = [&](const ShaderModuleDescription& shader, std::string_view name)
    {
        return state.device.create_compute_pipeline({.shader = module(shader), .debug_name = name});
    };
    state.scatter = compute(shaders::renderer_scatter_comp, "renderer: scatter");
    state.prepare = compute(shaders::renderer_prepare_comp, "renderer: prepare culling");
    state.cull = compute(shaders::renderer_cull_comp, "renderer: cull");
    state.depth_pyramid = compute(shaders::renderer_depth_pyramid_comp, "renderer: depth pyramid");
    state.resolve = compute(shaders::renderer_resolve_comp, "renderer: resolve");
    state.output = compute(shaders::renderer_output_comp, "renderer: output");
    state.lights_cull = compute(shaders::renderer_lights_comp, "renderer: light clusters");
    state.dfg = compute(shaders::renderer_dfg_comp, "renderer: DFG table");
    // The shading pipelines: one per shading model, the model a specialization constant (no divergent branch on it).
    const ShaderModuleHandle shade_module = module(shaders::renderer_shade_comp);
    static constexpr std::array<std::string_view, RENDERER_SHADING_MODELS> SHADE_NAMES{"renderer: shade (background)", "renderer: shade (unlit)",
                                                                                       "renderer: shade (standard)"};
    for (std::uint32_t model = 0; model < RENDERER_SHADING_MODELS; ++model)
    {
        const std::array constants{specialization_constant(0, model)};
        state.shade[model] = device.create_compute_pipeline({.shader = shade_module, .specialization_constants = constants, .debug_name = SHADE_NAMES[model]});
    }
    // The visibility pipelines, one per draw list: back faces culled or not, alpha tested or not.
    static constexpr std::array VISIBILITY_FORMATS{RENDERER_VISIBILITY_FORMAT};
    const ShaderModuleHandle visibility_vertex = module(shaders::renderer_visibility_vert);
    const ShaderModuleHandle visibility_solid = module(shaders::renderer_visibility_frag);
    const ShaderModuleHandle visibility_masked = module(shaders::renderer_visibility_masked_frag);
    for (std::uint32_t list = 0; list < RENDERER_DRAW_LISTS; ++list)
    {
        const bool masked = list >= 2;
        const bool double_sided = (list & 1U) != 0;
        state.visibility[list] = device.create_graphics_pipeline(
            {.vertex_shader = visibility_vertex,
             .fragment_shader = masked ? visibility_masked : visibility_solid,
             .color_formats = VISIBILITY_FORMATS,
             .depth_format = RENDERER_DEPTH_FORMAT,
             .state = {.rasterization = {.cull_mode = double_sided ? CullMode::NONE : CullMode::BACK},
                       .depth_stencil = {.depth_test = true, .depth_write = true, .depth_compare = CompareOperation::GREATER},
                       .debug_name = LIST_NAMES[list]}});
    }

    // The GPU scene's buffers.
    const SceneDescription& scene = description.scene;
    const auto buffer = [&device](std::uint64_t size, BufferUsage usage, std::string_view name)
    {
        return device.create_buffer({.size = size, .usage = usage, .location = MemoryLocation::DEVICE_LOCAL, .debug_name = name});
    };
    constexpr BufferUsage RECORDS = BufferUsage::STORAGE | BufferUsage::TRANSFER_DESTINATION;
    state.vertices = buffer(std::uint64_t{scene.maximum_vertices} * sizeof(GpuVertex), RECORDS, "renderer: vertices");
    state.indices = buffer(std::uint64_t{scene.maximum_indices} * 4, RECORDS | BufferUsage::INDEX, "renderer: indices");
    state.meshes = buffer(std::uint64_t{scene.maximum_meshes} * sizeof(GpuMesh), RECORDS, "renderer: mesh records");
    state.materials = buffer(std::uint64_t{scene.maximum_materials} * sizeof(GpuMaterial), RECORDS, "renderer: material records");
    state.instances = buffer(std::uint64_t{scene.maximum_instances} * sizeof(GpuInstance), RECORDS, "renderer: instance records");
    state.lights = buffer(std::uint64_t{scene.maximum_lights} * sizeof(GpuLight), RECORDS, "renderer: light records");
    state.ies_tables = buffer(std::uint64_t{scene.maximum_ies_profiles} * IES_TABLE_BYTES, RECORDS, "renderer: photometric tables");
    state.dfg_table = device.create_image({.format = RENDERER_DFG_FORMAT,
                                           .extent = {.width = RENDERER_DFG_SIZE, .height = RENDERER_DFG_SIZE, .depth = 1},
                                           .usage = ImageUsage::SAMPLED | ImageUsage::STORAGE | ImageUsage::TRANSFER_SOURCE,
                                           .debug_name = "renderer: DFG table"});

    // CPU staging, reserved once (steady frames allocate nothing).
    state.views.resize(description.maximum_views);
    state.view_constants.resize(description.maximum_views);
    state.record_staging.resize(description.record_upload_bytes);
    state.geometry_staging.resize(description.geometry_upload_bytes);
    state.copies.reserve(256);
    state.vertex_regions.reserve(256);
    state.index_regions.reserve(256);
    state.ies_regions.reserve(scene.maximum_ies_profiles);
}

Renderer::~Renderer() = default;

auto
Renderer::scene() noexcept -> Scene&
{
    return m_state->scene;
}

auto
Renderer::scene() const noexcept -> const Scene&
{
    return m_state->scene;
}

auto
Renderer::add_view(const ViewDescription& description) -> ViewHandle
{
    State& state = *m_state;
    State::check_view(description, "Renderer::add_view");
    const auto free = std::ranges::find_if(state.views, [](const State::ViewSlot& slot) { return !slot.live; });
    if (free == state.views.end())
    {
        throw_invalid_usage(RendererSubsystem::VIEWS, "Renderer::add_view", std::format("the renderer holds its {} views already", state.views.size()),
                            "remove views no longer drawn, or raise RendererDescription::maximum_views");
    }
    State::ViewSlot& slot = *free;
    slot.live = true;
    slot.generation = slot.generation >= MAXIMUM_HANDLE_GENERATION ? 1U : slot.generation + 1U;
    slot.description = description;
    slot.has_previous = false;
    slot.declared = false;
    state.name_view(slot);
    slot.description.debug_name = slot.name;
    if (slot.readbacks.empty())
    {
        // One more than the frames in flight: after frame N is declared, frame N − frames_in_flight (finished: the graph waited for
        // it before frame N) still has its own buffer.
        for (std::uint32_t index = 0; index <= state.description.frames_in_flight; ++index)
        {
            slot.readbacks.push_back(state.device.create_buffer({.size = COUNTER_BYTES,
                                                                 .usage = BufferUsage::TRANSFER_DESTINATION,
                                                                 .location = MemoryLocation::HOST_READBACK,
                                                                 .bindless = false,
                                                                 .debug_name = "renderer: counters read back"}));
        }
    }
    slot.readback_frames.assign(state.description.frames_in_flight + 1, 0);
    return State::make<ViewTag>(static_cast<std::uint32_t>(free - state.views.begin()), slot.generation);
}

void
Renderer::update_view(ViewHandle view,
                      const ViewDescription& description)
{
    State& state = *m_state;
    State::ViewSlot& slot = state.resolve_view(view, "Renderer::update_view");
    State::check_view(description, "Renderer::update_view");
    const bool renamed = description.debug_name != slot.name;
    slot.description = description;
    if (renamed)
    {
        state.name_view(slot);
    }
    slot.description.debug_name = slot.name;
}

void
Renderer::remove_view(ViewHandle view)
{
    State::ViewSlot& slot = m_state->resolve_view(view, "Renderer::remove_view");
    slot.live = false;
    slot.declared = false;
}

auto
Renderer::view(ViewHandle view) const -> const ViewDescription&
{
    return m_state->resolve_view(view, "Renderer::view").description;
}

void
Renderer::declare(RenderGraph& graph)
{
    State& state = *m_state;
    const std::uint64_t frame = graph.frame();

    // The frame's origin: the first live view's camera snapped to the grid; moving it uploads every instance again.
    const auto first_view = std::ranges::find_if(state.views, [](const State::ViewSlot& slot) { return slot.live; });
    if (first_view != state.views.end())
    {
        const WorldPoint origin = State::camera_world(first_view->description).snapped(RENDERER_ORIGIN_GRID);
        if (!state.origin_set || !(origin == state.origin))
        {
            if (state.origin_set)
            {
                state.scene.mark_placed_dirty();
                ++state.statistics.origin_moves;
            }
            state.origin = origin;
            state.origin_set = true;
        }
    }

    // What this frame uploads: geometry first (a mesh planned whole gets its record in the same frame), then records.
    state.copies.clear();
    state.vertex_regions.clear();
    state.index_regions.clear();
    state.ies_regions.clear();
    state.scene.plan_geometry(state.geometry_staging, state.copies);
    state.geometry_bytes = 0;
    for (const GeometryCopy& copy : state.copies)
    {
        std::vector<BufferCopyRegion>& regions = copy.target == GeometryTarget::INDICES   ? state.index_regions
                                                 : copy.target == GeometryTarget::VERTICES ? state.vertex_regions
                                                                                           : state.ies_regions;
        regions.push_back({.source_offset = copy.staging_offset, .destination_offset = copy.destination_offset, .size = copy.size});
        state.geometry_bytes = std::max(state.geometry_bytes, copy.staging_offset + copy.size);
    }
    state.uploads = state.scene.write_records(state.record_staging, state.origin);
    state.instance_slots = state.scene.instance_slots();
    state.light_slots = state.scene.light_slots();

    // The frame's passes, then each view's.
    std::ranges::fill(state.view_constants, GpuView{});
    const FrameInputs inputs = state.declare_inputs(graph);
    std::uint32_t declared_views = 0;
    for (State::ViewSlot& slot : state.views)
    {
        slot.declared = false;
        if (slot.live)
        {
            state.declare_view(graph, slot, inputs);
            ++declared_views;
        }
    }

    state.statistics.frame = frame;
    state.statistics.record_bytes = state.uploads.bytes;
    state.statistics.mesh_records = state.uploads.mesh_count;
    state.statistics.material_records = state.uploads.material_count;
    state.statistics.instance_records = state.uploads.instance_count;
    state.statistics.light_records = state.uploads.light_count;
    state.statistics.geometry_bytes = state.geometry_bytes;
    state.statistics.views = declared_views;
}

auto
Renderer::outputs(ViewHandle view) const -> const ViewOutputs&
{
    const State::ViewSlot& slot = m_state->resolve_view(view, "Renderer::outputs");
    if (!slot.declared)
    {
        throw_invalid_usage(RendererSubsystem::FRAME, "Renderer::outputs", std::format("view '{}' was not declared in the last frame", slot.name),
                            "call Renderer::declare() with the view live before asking for its outputs");
    }
    return slot.outputs;
}

auto
Renderer::counters(ViewHandle view,
                   std::uint64_t frame) const -> std::optional<ViewCounters>
{
    const State::ViewSlot& slot = m_state->resolve_view(view, "Renderer::counters");
    const std::size_t index = frame % slot.readbacks.size();
    if (slot.readback_frames[index] != frame || frame == 0)
    {
        return std::nullopt;
    }
    Buffer& readback = *slot.readbacks[index];
    readback.invalidate_mapped_range();
    std::array<std::uint32_t, RENDERER_COUNTER_WORDS> words{};
    std::memcpy(words.data(), readback.mapped_memory().data(), sizeof(words));
    ViewCounters counters{.first_phase_draws = words[std::to_underlying(RendererCounter::FIRST_PHASE_DRAWS)],
                          .second_phase_draws = words[std::to_underlying(RendererCounter::SECOND_PHASE_DRAWS)],
                          .tested = words[std::to_underlying(RendererCounter::TESTED)],
                          .frustum_culled = words[std::to_underlying(RendererCounter::FRUSTUM_CULLED)],
                          .occlusion_culled = words[std::to_underlying(RendererCounter::OCCLUSION_CULLED)],
                          .visible = words[std::to_underlying(RendererCounter::VISIBLE)],
                          .cluster_lights = words[std::to_underlying(RendererCounter::CLUSTER_LIGHTS)],
                          .cluster_overflows = words[std::to_underlying(RendererCounter::CLUSTER_OVERFLOWS)]};
    for (std::uint32_t model = 0; model < RENDERER_SHADING_MODELS; ++model)
    {
        counters.tiles[model] = words[std::to_underlying(RendererCounter::BACKGROUND_TILES) + model];
    }
    for (std::uint32_t list = 0; list < RENDERER_DRAW_LISTS; ++list)
    {
        counters.first_phase_lists[list] = words[RENDERER_LIST_COUNTERS + list];
        counters.second_phase_lists[list] = words[RENDERER_LIST_COUNTERS + RENDERER_DRAW_LISTS + list];
    }
    return counters;
}

auto
Renderer::origin() const noexcept -> const WorldPoint&
{
    return m_state->origin;
}

auto
Renderer::view_constants(ViewHandle view) const -> const GpuView&
{
    return m_state->resolve_view(view, "Renderer::view_constants").constants;
}

auto
Renderer::statistics() const noexcept -> const RendererStatistics&
{
    return m_state->statistics;
}

auto
Renderer::device() const noexcept -> Device&
{
    return m_state->device;
}

auto
Renderer::dfg_table() const noexcept -> const Image&
{
    return *m_state->dfg_table;
}

auto
Renderer::dfg_table_ready() const noexcept -> bool
{
    return m_state->dfg_ready;
}

auto
Renderer::ies_tables() const noexcept -> const Buffer&
{
    return *m_state->ies_tables;
}

auto
Renderer::light_records() const noexcept -> const Buffer&
{
    return *m_state->lights;
}

} // namespace gfx::renderer
