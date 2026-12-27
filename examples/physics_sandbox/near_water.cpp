// The near water's images, pipelines and passes (near_water.cppm; what each pass does is told in its shader, shaders/near_*).
module physics_sandbox.near_water;

import std;
import gfx;
import gfx.physics;
import gfx.physics.gpu_xpbd;
import physics_sandbox.renderer;
import physics_sandbox.scene;
import physics_sandbox.shaders;

namespace physics_sandbox
{

namespace physics = gfx::physics;
namespace gpu = gfx::physics::gpu_xpbd;
using gfx::ResourceState;

namespace
{

constexpr std::uint32_t WAVES = 48;           ///< Of the wind's tile (NEAR_WAVES).
constexpr std::uint32_t WAVE_TILE = 256;      ///< Texels of a side of the wind's tile,
constexpr float WAVE_TILE_SIZE = 8.0F;        ///< and its side in m.
constexpr float WAVE_SECOND_LAYER = 2.7F;     ///< How many times smaller its second layer is.
constexpr float WAVE_SLOPE = 0.075F;          ///< The slopes of the wind's waves (root mean square) at NearWaterSettings::wind 1.
constexpr std::uint32_t MARGIN = 4;           ///< Texels of the base around the window (what the spline and the extension read).
constexpr std::uint32_t MOST_BODIES = 64;     ///< Pieces of bodies that press on the ripples (near_ripple_sources.comp).
constexpr std::uint32_t MOST_STEPS = 8;       ///< Of the ripples in a frame.
constexpr double RIPPLE_STEP = 1.0 / 60.0;    ///< The longest, in seconds.
constexpr float PATCH_SIZE = 1.0F;            ///< The window's patches, in m.
constexpr std::uint32_t CAUSTIC_CELLS = 320;  ///< Of a side of the grid of rays.
constexpr std::uint32_t CAUSTIC_TEXELS = 512; ///< Of a side of the image they fall on,
constexpr std::uint32_t CAUSTIC_LEVELS = 5;   ///< whose mips spread the light with the depth.
constexpr std::uint32_t NONE = 0xFFFFFFFFU;
constexpr std::uint32_t DROPS = 96;           ///< Of a splash.
constexpr std::size_t MOST_SPLASHES = 96;     ///< At once (the oldest goes).
constexpr double SPLASH_SECONDS = 1.3;        ///< That its drops fly.
constexpr float COMMON_CELL = 0.25F;          ///< The simulation's finest cells around the window: no triangle of it is larger.
constexpr float SNAP = 0.25F;                 ///< The window moves by whole steps of it (or of the cell, when larger).

/// A frame, as the shaders read it (near_frame.glsl).
struct NearFrame
{
    std::array<float, 16> view_projection{};
    std::array<float, 16> world_from_clip{};
    std::array<float, 4> eye{};
    std::array<float, 4> light{};
    std::array<float, 4> refracted{};
    std::array<float, 4> window{};
    std::array<float, 4> base{};
    std::array<float, 4> target{};
    std::array<float, 4> waves{};
    std::array<float, 4> look{};
    std::array<float, 4> background{};
    std::array<float, 4> ripples{};
    std::array<std::uint32_t, 4> base_images{};
    std::array<std::uint32_t, 4> near_images{};
    std::array<std::uint32_t, 4> behind{};
    std::array<std::uint32_t, 4> samplers{};
    std::array<float, 16> cut_projection{};
    std::array<float, 4> cut_eye{};
    std::array<float, 4> player{};
    std::array<std::array<float, 4>, WAVES> wind{};
};
static_assert(sizeof(NearFrame) == 128 + 15 * 16 + 80 + WAVES * 16);

/// A piece of a body that presses on the ripples (near_ripple_sources.comp).
struct NearBody
{
    std::array<float, 4> place{};       ///< Its middle and the radius around it.
    std::array<float, 4> orientation{}; ///< x, y, z, w.
    std::array<float, 4> size{};        ///< Radius and half height, or half extents; its kind.
    std::array<float, 4> planes{};      ///< A hull's first plane + 65536 times their count; its velocity along y, x and z.
};
static_assert(sizeof(NearBody) == 64);

/// NearBody::size[3].
enum class BodyKindOnRipples : std::uint8_t
{
    SPHERE = 0,
    CAPSULE = 1,
    CYLINDER = 2,
    BOX = 3,
    HULL = 4,
};

/// A splash whose drops fly (near_spray.vert).
struct Splash
{
    std::array<float, 4> origin{}; ///< Where, on the surface; when, in seconds.
    std::array<float, 4> thrown{}; ///< The velocity its drops share (x and z), the ring's radius (negative: a small spray), how fast they leave.
};

/// The push constants of every pass (near_frame.glsl).
struct NearPush
{
    std::uint32_t frame_buffer = 0;
    std::uint32_t slot = 0;
    std::uint32_t a = 0;
    std::uint32_t b = 0;
    std::uint32_t c = 0;
    std::uint32_t d = 0;
    float e = 0.0F;
    float f = 0.0F;
};

/// A wave of the wind's tile.
struct WindWave
{
    float x = 0.0F;         ///< Its periods over the tile along x
    float z = 0.0F;         ///< and z.
    float height = 0.0F;    ///< In m.
    double phase = 0.0;     ///< In radians, at the start,
    double frequency = 0.0; ///< and how fast it turns, in radians a second.
};

/// Waves around the wind's way, their lengths from 2.5 m down to 16 cm, each as steep as the others.
[[nodiscard]] auto
make_wind() -> std::array<WindWave, WAVES>
{
    std::mt19937 engine{20261226};
    std::uniform_real_distribution<double> unit{0.0, 1.0};
    std::normal_distribution<double> aside{0.0, 0.75};
    std::array<WindWave, WAVES> waves;
    constexpr double TURN = 2.0 * std::numbers::pi;
    const double steepness = WAVE_SLOPE * std::sqrt(2.0 / WAVES);
    for (std::size_t index = 0; index < WAVES; ++index)
    {
        const double share = (static_cast<double>(index) + unit(engine)) / WAVES;
        const double periods = 3.2 * std::pow(50.0 / 3.2, share);
        const double way = 0.6 + aside(engine);
        // (Whole periods over the tile: it repeats.)
        const double x = std::round(periods * std::cos(way));
        const double z = std::round(periods * std::sin(way));
        const double wave_number = TURN * std::max(std::hypot(x, z), 1.0) / WAVE_TILE_SIZE;
        waves[index] = {.x = static_cast<float>(x),
                        .z = static_cast<float>(z),
                        .height = static_cast<float>(steepness / wave_number * (0.7 + 0.6 * unit(engine))),
                        .phase = TURN * unit(engine),
                        .frequency = std::sqrt(9.81 * wave_number + 7.4e-5 * wave_number * wave_number * wave_number)};
    }
    return waves;
}

/// An image the passes write and read, and its views.
struct NearImage
{
    std::unique_ptr<gfx::Image> image{};
    std::unique_ptr<gfx::ImageView> view{};  ///< Every level, sampled.
    std::unique_ptr<gfx::ImageView> level{}; ///< The first, stored into or drawn into (the same as `view` with one level).
    std::uint32_t levels = 1;
    ResourceState state = ResourceState::UNDEFINED;

    [[nodiscard]] auto sampled() const -> std::uint32_t
    {
        return view->sampled_index().value();
    }
    [[nodiscard]] auto stored() const -> std::uint32_t
    {
        return (level != nullptr ? level : view)->storage_index().value();
    }
    [[nodiscard]] auto target() const -> gfx::ImageViewHandle
    {
        return (level != nullptr ? level : view)->handle();
    }
};

[[nodiscard]] auto
make_image(gfx::Device& device,
           gfx::Format format,
           std::uint32_t side,
           gfx::ImageUsage usage,
           std::string_view name,
           std::uint32_t levels = 1) -> NearImage
{
    NearImage made{.levels = levels};
    made.image = device.create_image({.format = format,
                                      .extent = {.width = side, .height = side, .depth = 1},
                                      .mip_level_count = levels,
                                      .usage = usage | gfx::ImageUsage::SAMPLED
                                               | (levels > 1 ? gfx::ImageUsage::TRANSFER_SOURCE | gfx::ImageUsage::TRANSFER_DESTINATION : gfx::ImageUsage::NONE),
                                      .debug_name = name});
    made.view = device.create_image_view({.image = made.image->handle(), .range = {.mip_level_count = levels}, .debug_name = name});
    if (levels > 1)
    {
        made.level = device.create_image_view({.image = made.image->handle(), .range = {.mip_level_count = 1}, .debug_name = name});
    }
    return made;
}

/// The heights of a shape's surface over a place, as the ripples need them; nothing for the ground.
void
add_pieces(const physics::Shape& shape,
           const gfx::Transform& pose,
           gfx::Vector3 velocity,
           std::vector<NearBody>& pieces,
           std::vector<std::array<float, 4>>& planes)
{
    const auto add = [&](BodyKindOnRipples kind, std::array<float, 3> size, std::uint32_t range = 0) {
        const physics::Aabb box = shape.bounds();
        const float around = gfx::length(gfx::Vector3{std::max(std::abs(box.minimum.x), std::abs(box.maximum.x)), std::max(std::abs(box.minimum.y), std::abs(box.maximum.y)),
                                                      std::max(std::abs(box.minimum.z), std::abs(box.maximum.z))});
        pieces.push_back({.place = {pose.position.x, pose.position.y, pose.position.z, around},
                          .orientation = {pose.orientation.x, pose.orientation.y, pose.orientation.z, pose.orientation.w},
                          .size = {size[0], size[1], size[2], static_cast<float>(std::to_underlying(kind))},
                          .planes = {static_cast<float>(range), velocity.y, velocity.x, velocity.z}});
    };
    if (const auto* sphere = shape.get_if<physics::SphereShape>())
    {
        add(BodyKindOnRipples::SPHERE, {sphere->radius, 0.0F, 0.0F});
    }
    else if (const auto* capsule = shape.get_if<physics::CapsuleShape>())
    {
        add(BodyKindOnRipples::CAPSULE, {capsule->radius, capsule->half_height, 0.0F});
    }
    else if (const auto* cylinder = shape.get_if<physics::CylinderShape>())
    {
        add(BodyKindOnRipples::CYLINDER, {cylinder->radius, cylinder->half_height, 0.0F});
    }
    else if (const auto* cone = shape.get_if<physics::ConeShape>())
    {
        add(BodyKindOnRipples::CYLINDER, {0.6F * cone->radius, cone->half_height, 0.0F}); // (about as wide)
    }
    else if (const auto* box = shape.get_if<physics::BoxShape>())
    {
        add(BodyKindOnRipples::BOX, {box->half_extents.x + box->radius, box->half_extents.y + box->radius, box->half_extents.z + box->radius});
    }
    else if (const auto* hull = shape.get_if<physics::HullShape>())
    {
        const auto first = static_cast<std::uint32_t>(planes.size());
        for (const physics::Plane& plane : hull->view().planes)
        {
            planes.push_back({plane.normal.x, plane.normal.y, plane.normal.z, plane.distance + hull->margin()});
        }
        // (A whole number a float holds: under 2^24.)
        add(BodyKindOnRipples::HULL, {}, first | std::min<std::uint32_t>(static_cast<std::uint32_t>(hull->view().planes.size()), 127U) << 16U);
    }
    else if (const auto* compound = shape.get_if<physics::CompoundShape>())
    {
        for (const physics::CompoundChild& child : compound->children())
        {
            add_pieces(*child.shape, pose * child.pose, velocity, pieces, planes);
        }
    }
}

} // namespace

struct NearWater::State
{
    /// A body around the window that moves, or may.
    struct Mover
    {
        const SceneBody* body = nullptr;
        gfx::Transform before{};
        gfx::Transform now{};
        float away = 0.0F;
    };

    gfx::Device& device;
    NearWaterDescription description;
    bool srgb = false;
    float window_size = 0.0F;
    std::uint32_t base_texels = 0;
    std::uint32_t patches = 0; ///< Of a side of the window.

    std::unique_ptr<gfx::Buffer> frames{}; ///< A NearFrame per frame in flight.
    gfx::TransientBufferAllocator body_data;
    std::unique_ptr<gfx::Buffer> indices{};
    std::unique_ptr<gfx::Sampler> linear_clamped{};
    std::unique_ptr<gfx::Sampler> waves_repeated{};
    std::unique_ptr<gfx::Sampler> detail_clamped{};

    NearImage base_heights{};
    NearImage base_shares{};
    NearImage heights{};
    NearImage shares{};
    NearImage waves{};
    std::array<NearImage, 2> ripples{};
    NearImage surface{};
    NearImage detail{};
    NearImage caustics{};

    std::vector<std::unique_ptr<gfx::ShaderModule>> modules{};
    std::unique_ptr<gfx::GraphicsPipeline> base_pipeline{};
    std::unique_ptr<gfx::ComputePipeline> extend_pipeline{};
    std::unique_ptr<gfx::ComputePipeline> waves_pipeline{};
    std::unique_ptr<gfx::ComputePipeline> sources_pipeline{};
    std::unique_ptr<gfx::ComputePipeline> ripples_pipeline{};
    std::unique_ptr<gfx::ComputePipeline> surface_pipeline{};
    std::unique_ptr<gfx::GraphicsPipeline> caustics_pipeline{};
    std::unique_ptr<gfx::GraphicsPipeline> patch_pipeline{};
    std::unique_ptr<gfx::GraphicsPipeline> far_pipeline{};
    std::unique_ptr<gfx::GraphicsPipeline> sky_pipeline{};
    std::unique_ptr<gfx::GraphicsPipeline> spray_pipeline{};
    std::unique_ptr<gfx::GraphicsPipeline> window_mesh_pipeline{};
    std::unique_ptr<gfx::GraphicsPipeline> far_mesh_pipeline{};
    NearMesh mesh = NearMesh::HIDDEN; ///< This frame's.
    gfx::Vector3 cut_forward{.z = -1.0F}; ///< The way the view the window is cut for looks.
    bool was_cut = false;                 ///< Whether there is one yet.

    std::array<WindWave, WAVES> wind = make_wind();
    NearFrame frame{};
    std::uint32_t slot = 0;
    gfx::water::WaterRenderData shown{};
    bool window_drawn = false;
    std::optional<std::array<float, 2>> window_low{}; ///< The last frame's window with ripples (none: they start from nothing).
    std::unordered_map<gfx::physics::RigidBodyHandle, gfx::Transform> poses{}; ///< Of the bodies, last frame.
    std::vector<Mover> movers{};                                               ///< This frame's.
    std::unordered_map<gfx::physics::RigidBodyHandle, float> submerged{}; ///< The bodies' share under water, last frame.
    std::unordered_map<gfx::physics::RigidBodyHandle, double> sprayed{};  ///< When those that run through it last threw drops.
    std::deque<Splash> splashes{};
    std::uint32_t splash_buffer = 0; ///< This frame's splashes,
    std::uint32_t first_splash = 0;  ///< from this one on.
    NearWaterStatistics statistics{};

    State(gfx::Device& on_device,
          const NearWaterDescription& made_for)
        : device{on_device}
        , description{made_for}
        , body_data{on_device, 256ULL << 10U, made_for.frames_in_flight, gfx::BufferUsage::STORAGE, gfx::MemoryLocation::HOST_UPLOAD, "near water bodies"}
    {
    }

    /// Barriers that bring images to a state (whole).
    void bring(gfx::GraphicsRecorder& recorder,
               std::initializer_list<NearImage*> images,
               ResourceState to,
               bool discards = false)
    {
        std::array<gfx::ImageBarrier, 8> barriers{};
        std::size_t count = 0;
        for (NearImage* image : images)
        {
            barriers[count++] = gfx::image_barrier(image->image->handle(), discards ? ResourceState::UNDEFINED : image->state, to, {.mip_level_count = image->levels});
            // (A discarded image's earlier readers are waited for by the barrier before: states leave from SHADER_SAMPLED_READ.)
            image->state = to;
        }
        recorder.barrier({.image_barriers = std::span{barriers}.first(count)});
    }

    [[nodiscard]] auto push() const -> NearPush
    {
        return {.frame_buffer = frames->bindless_index().value(), .slot = slot};
    }

    void write_frame()
    {
        std::memcpy(frames->mapped_memory().data() + std::size_t{slot} * sizeof(NearFrame), &frame, sizeof(NearFrame));
        frames->flush_mapped_range();
    }

    void draw_base(gfx::GraphicsRecorder& recorder);
    void draw_lines(gfx::RenderingCommands& commands);
    void throw_drops(const Scene& scene,
                     const NearWaterView& view);
    void follow_bodies(const Scene& scene,
                       std::array<float, 2> low);
    void step_ripples(gfx::GraphicsRecorder& recorder,
                      const NearWaterView& view,
                      std::array<float, 2> low);
};

NearWater::NearWater(gfx::Device& device,
                     const NearWaterDescription& description)
    : m_state{std::make_unique<State>(device, description)}
{
    if (!device.enabled(gfx::DeviceFeature::TESSELLATION_SHADER))
    {
        throw gfx::BackendCapabilityError{{.backend = device.backend(),
                                           .operation = "NearWater::NearWater",
                                           .capability = "tessellation shaders",
                                           .reason = "the device has none: the near water's mesh is cut by them",
                                           .suggestion = "draw the water with WaterRenderer (--near off)"}};
    }
    State& state = *m_state;
    state.srgb = gfx::format_properties(description.color_format).numeric_type == gfx::FormatNumericType::SRGB;
    state.window_size = static_cast<float>(description.texels) * description.texel_size;
    state.base_texels = static_cast<std::uint32_t>(std::lround(state.window_size / description.cell_size)) + 1 + 2 * MARGIN;
    state.patches = std::max(1U, static_cast<std::uint32_t>(std::lround(state.window_size / PATCH_SIZE)));

    // The buffers: the frames', the tiles' grid.
    state.frames = device.create_buffer({.size = sizeof(NearFrame) * description.frames_in_flight,
                                         .usage = gfx::BufferUsage::STORAGE,
                                         .location = gfx::MemoryLocation::HOST_UPLOAD,
                                         .debug_name = "near water frames"});
    static constexpr auto INDICES = gfx::water::water_grid_indices();
    state.indices = device.create_buffer(
        {.size = sizeof(INDICES), .usage = gfx::BufferUsage::INDEX, .location = gfx::MemoryLocation::HOST_UPLOAD, .bindless = false, .debug_name = "water grid"});
    std::memcpy(state.indices->mapped_memory().data(), INDICES.data(), sizeof(INDICES));
    state.indices->flush_mapped_range();

    // The samplers.
    const float anisotropy = std::min(8.0F, device.physical_device().properties().limits.maximum_sampler_anisotropy);
    const std::optional<float> anisotropic = device.enabled(gfx::DeviceFeature::SAMPLER_ANISOTROPY) && anisotropy > 1.0F ? std::optional{anisotropy} : std::nullopt;
    constexpr gfx::SamplerAddressMode CLAMPED = gfx::SamplerAddressMode::CLAMP_TO_EDGE;
    state.linear_clamped = device.create_sampler({.address_mode_u = CLAMPED, .address_mode_v = CLAMPED, .debug_name = "near water, clamped"});
    state.waves_repeated = device.create_sampler({.maximum_anisotropy = anisotropic, .debug_name = "near water, repeated"});
    state.detail_clamped = device.create_sampler({.address_mode_u = CLAMPED, .address_mode_v = CLAMPED, .maximum_anisotropy = anisotropic, .debug_name = "near water, detail"});

    // The images.
    using gfx::Format;
    using gfx::ImageUsage;
    const std::uint32_t texels = description.texels;
    const auto levels = static_cast<std::uint32_t>(std::bit_width(texels));
    state.base_heights = make_image(device, Format::R32G32B32A32_SFLOAT, state.base_texels, ImageUsage::COLOR_ATTACHMENT, "near water, simulated heights");
    state.base_shares = make_image(device, Format::R16G16B16A16_SFLOAT, state.base_texels, ImageUsage::COLOR_ATTACHMENT, "near water, simulated shares");
    state.heights = make_image(device, Format::R32G32B32A32_SFLOAT, state.base_texels, ImageUsage::STORAGE, "near water, extended heights");
    state.shares = make_image(device, Format::R16G16B16A16_SFLOAT, state.base_texels, ImageUsage::STORAGE, "near water, extended shares");
    state.waves = make_image(device, Format::R16G16B16A16_SFLOAT, WAVE_TILE, ImageUsage::STORAGE, "near water, the wind's waves", static_cast<std::uint32_t>(std::bit_width(WAVE_TILE)));
    for (NearImage& image : state.ripples)
    {
        image = make_image(device, Format::R32G32B32A32_SFLOAT, texels, ImageUsage::STORAGE, "near water, ripples");
    }
    state.surface = make_image(device, Format::R32_SFLOAT, texels, ImageUsage::STORAGE, "near water, heights");
    state.detail = make_image(device, Format::R16G16B16A16_SFLOAT, texels, ImageUsage::STORAGE, "near water, slopes and foam", levels);
    state.caustics = make_image(device, Format::R16_SFLOAT, CAUSTIC_TEXELS, ImageUsage::COLOR_ATTACHMENT, "near water, caustics", CAUSTIC_LEVELS);

    // The pipelines.
    const auto module = [&device, &state](const gfx::ShaderModuleDescription& shader) {
        state.modules.push_back(device.create_shader_module(shader));
        return state.modules.back()->handle();
    };
    const auto compute = [&](const gfx::ShaderModuleDescription& shader, std::string_view name) {
        return device.create_compute_pipeline({.shader = module(shader), .debug_name = name});
    };
    state.extend_pipeline = compute(shaders::near_extend_comp, "near water: extend");
    state.waves_pipeline = compute(shaders::near_waves_comp, "near water: the wind's waves");
    state.sources_pipeline = compute(shaders::near_ripple_sources_comp, "near water: what stirs the ripples");
    state.ripples_pipeline = compute(shaders::near_ripples_comp, "near water: ripples");
    state.surface_pipeline = compute(shaders::near_surface_comp, "near water: surface");
    const std::array base_formats{Format::R32G32B32A32_SFLOAT, Format::R16G16B16A16_SFLOAT};
    const std::array<gfx::ColorBlendAttachment, 2> no_blending{};
    constexpr gfx::RasterizationState BOTH_SIDES{.cull_mode = gfx::CullMode::NONE};
    state.base_pipeline = device.create_graphics_pipeline({.vertex_shader = module(shaders::near_base_vert),
                                                           .fragment_shader = module(shaders::near_base_frag),
                                                           .color_formats = base_formats,
                                                           .state = {.rasterization = BOTH_SIDES, .color_blend = no_blending, .debug_name = "near water: the simulated surface"}});
    const std::array caustic_formats{Format::R16_SFLOAT};
    const std::array adding{gfx::ColorBlendAttachment{.blend = true, .source_color_factor = gfx::BlendFactor::ONE, .destination_color_factor = gfx::BlendFactor::ONE}};
    state.caustics_pipeline = device.create_graphics_pipeline({.vertex_shader = module(shaders::near_caustics_vert),
                                                               .fragment_shader = module(shaders::near_caustics_frag),
                                                               .color_formats = caustic_formats,
                                                               .state = {.topology = gfx::PrimitiveTopology::TRIANGLE_STRIP, .rasterization = BOTH_SIDES, .color_blend = adding, .debug_name = "near water: caustics"}});
    const std::array formats{description.color_format};
    constexpr gfx::DepthStencilState WRITTEN{.depth_test = true, .depth_write = true, .depth_compare = gfx::CompareOperation::GREATER_OR_EQUAL};
    constexpr gfx::DepthStencilState TESTED{.depth_test = true, .depth_write = false, .depth_compare = gfx::CompareOperation::GREATER_OR_EQUAL};
    state.patch_pipeline = device.create_graphics_pipeline({.vertex_shader = module(shaders::near_patch_vert),
                                                            .fragment_shader = module(shaders::near_patch_frag),
                                                            .tessellation_control_shader = module(shaders::near_patch_tesc),
                                                            .tessellation_evaluation_shader = module(shaders::near_patch_tese),
                                                            .color_formats = formats,
                                                            .depth_format = description.depth_format,
                                                            .samples = description.samples,
                                                            .state = {.topology = gfx::PrimitiveTopology::PATCH_LIST,
                                                                      .rasterization = BOTH_SIDES,
                                                                      .depth_stencil = WRITTEN,
                                                                      .patch_control_points = 4,
                                                                      .debug_name = "near water: window"}});
    state.far_pipeline = device.create_graphics_pipeline({.vertex_shader = module(shaders::near_far_vert),
                                                          .fragment_shader = module(shaders::near_far_frag),
                                                          .color_formats = formats,
                                                          .depth_format = description.depth_format,
                                                          .samples = description.samples,
                                                          .state = {.rasterization = BOTH_SIDES, .depth_stencil = WRITTEN, .debug_name = "near water: tiles beyond"}});
    state.sky_pipeline = device.create_graphics_pipeline({.vertex_shader = module(shaders::near_sky_vert),
                                                          .fragment_shader = module(shaders::near_sky_frag),
                                                          .color_formats = formats,
                                                          .depth_format = description.depth_format,
                                                          .samples = description.samples,
                                                          .state = {.rasterization = BOTH_SIDES, .depth_stencil = TESTED, .debug_name = "near water: sky"}});
    const std::array over{gfx::ColorBlendAttachment{.blend = true,
                                                    .source_color_factor = gfx::BlendFactor::SOURCE_ALPHA,
                                                    .destination_color_factor = gfx::BlendFactor::ONE_MINUS_SOURCE_ALPHA,
                                                    .source_alpha_factor = gfx::BlendFactor::ONE,
                                                    .destination_alpha_factor = gfx::BlendFactor::ONE_MINUS_SOURCE_ALPHA}};
    state.spray_pipeline = device.create_graphics_pipeline({.vertex_shader = module(shaders::near_spray_vert),
                                                            .fragment_shader = module(shaders::near_spray_frag),
                                                            .color_formats = formats,
                                                            .depth_format = description.depth_format,
                                                            .samples = description.samples,
                                                            .state = {.topology = gfx::PrimitiveTopology::TRIANGLE_STRIP,
                                                                      .rasterization = BOTH_SIDES,
                                                                      .depth_stencil = TESTED,
                                                                      .color_blend = over,
                                                                      .debug_name = "near water: spray"}});

    // The triangles as lines (their shaders bring them nearer: a bias by the slope would draw those seen edge-on through bodies).
    constexpr gfx::RasterizationState LINES{.polygon_mode = gfx::PolygonMode::LINE, .cull_mode = gfx::CullMode::NONE};
    state.window_mesh_pipeline = device.create_graphics_pipeline({.vertex_shader = module(shaders::near_patch_vert),
                                                                  .fragment_shader = module(shaders::near_mesh_window_frag),
                                                                  .tessellation_control_shader = module(shaders::near_patch_tesc),
                                                                  .tessellation_evaluation_shader = module(shaders::near_patch_tese),
                                                                  .color_formats = formats,
                                                                  .depth_format = description.depth_format,
                                                                  .samples = description.samples,
                                                                  .state = {.topology = gfx::PrimitiveTopology::PATCH_LIST,
                                                                            .rasterization = LINES,
                                                                            .depth_stencil = TESTED,
                                                                            .color_blend = over,
                                                                            .patch_control_points = 4,
                                                                            .debug_name = "near water: the window's mesh"}});
    state.far_mesh_pipeline = device.create_graphics_pipeline({.vertex_shader = module(shaders::near_far_vert),
                                                               .fragment_shader = module(shaders::near_mesh_far_frag),
                                                               .color_formats = formats,
                                                               .depth_format = description.depth_format,
                                                               .samples = description.samples,
                                                               .state = {.rasterization = LINES, .depth_stencil = TESTED, .color_blend = over, .debug_name = "near water: the tiles' mesh"}});
}

NearWater::~NearWater() = default;

void
NearWater::State::draw_base(gfx::GraphicsRecorder& recorder)
{
    // The simulation's surface from above, then on under the ground beside it.
    bring(recorder, {&base_heights, &base_shares}, ResourceState::COLOR_ATTACHMENT_WRITE);
    {
        const gfx::Rectangle area{.width = base_texels, .height = base_texels};
        const std::array targets{gfx::ColorAttachment{.view = base_heights.target(), .clear_color = {0.0F, 0.0F, 0.0F, 0.0F}},
                                 gfx::ColorAttachment{.view = base_shares.target(), .clear_color = {0.0F, 0.0F, 0.0F, 0.0F}}};
        gfx::RenderingScope scope = recorder.begin_rendering({.area = area, .color_attachments = targets, .debug_name = "near water: the simulated surface"});
        scope.set_viewport({.width = static_cast<float>(base_texels), .height = static_cast<float>(base_texels)});
        scope.set_scissor(area);
        scope.bind_pipeline(base_pipeline->handle());
        scope.bind_index_buffer(indices->handle(), 0, gfx::IndexType::UNSIGNED_INTEGER_16);
        NearPush constants = push();
        constants.a = shown.tiles.index;
        constants.b = shown.vertices.index;
        scope.push_constants(constants);
        scope.draw_indexed({.index_count = static_cast<std::uint32_t>(gfx::water::water_grid_indices().size()), .instance_count = shown.tile_count});
    }
    bring(recorder, {&base_heights, &base_shares}, ResourceState::SHADER_SAMPLED_READ);
    bring(recorder, {&heights, &shares}, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
    recorder.bind_pipeline(extend_pipeline->handle());
    NearPush constants = push();
    constants.a = heights.stored();
    constants.b = shares.stored();
    recorder.push_constants(constants);
    recorder.dispatch((base_texels + 7) / 8, (base_texels + 7) / 8);
    bring(recorder, {&heights, &shares}, ResourceState::SHADER_SAMPLED_READ);
}

void
NearWater::State::throw_drops(const Scene& scene,
                              const NearWaterView& view)
{
    // A splash where a body falls into the water, small ones along the way of what runs through it.
    std::unordered_map<physics::RigidBodyHandle, float> now;
    for (const gfx::water::WaterBodyState& body : view.bodies)
    {
        now.emplace(body.body, body.submerged_share);
        const SceneBody* drawn = scene.find(body.body);
        const auto before = poses.find(body.body);
        if (drawn == nullptr || drawn->colliders.empty() || before == poses.end() || view.advanced <= 0.0 || body.submerged_share <= 0.0F)
        {
            continue;
        }
        const gfx::Transform pose = scene.drawn_pose(*drawn);
        const gfx::Vector3 velocity = (pose.position - before->second.position) / static_cast<float>(view.advanced);
        const physics::Aabb box = drawn->colliders.front().shape->bounds(pose);
        const float radius = std::min(0.25F * (box.maximum.x - box.minimum.x + box.maximum.z - box.minimum.z), 0.8F);
        const auto last = submerged.find(body.body);
        const bool enters = last == submerged.end() || last->second < 0.03F;
        const float run = std::hypot(velocity.x - body.water_velocity.x, velocity.z - body.water_velocity.z);
        const auto seconds = static_cast<float>(std::fmod(view.seconds, 3600.0));
        const auto add = [&](float speed, float ring, gfx::Vector3 shared, gfx::Vector3 aside = {}) {
            splashes.push_back({.origin = {pose.position.x + aside.x, body.surface, pose.position.z + aside.z, seconds}, .thrown = {shared.x, shared.z, ring, speed}});
        };
        if (enters && velocity.y < -1.0F)
        {
            const float speed = std::min(1.1F * std::sqrt(-velocity.y) + 0.35F, 4.5F);
            add(speed, radius, velocity * 0.12F);
            add(0.6F * speed, 1.15F * radius, velocity * 0.05F);
        }
        else if (run > 1.6F && body.submerged_share > 0.05F && body.submerged_share < 0.97F)
        {
            double& when = sprayed[body.body];
            if (view.seconds - when > 0.09 || view.seconds < when)
            {
                when = view.seconds;
                // (At its bow, where the water piles up, and going with it.)
                const float pace = std::max(std::hypot(velocity.x, velocity.z), 1.0e-3F);
                add(std::min(0.42F * run, 1.6F), -0.45F * radius, velocity * 0.75F, gfx::Vector3{velocity.x, 0.0F, velocity.z} * (0.8F * radius / pace));
            }
        }
    }
    submerged = std::move(now);
    const auto seconds = static_cast<float>(std::fmod(view.seconds, 3600.0));
    while (!splashes.empty() && (splashes.size() > MOST_SPLASHES || seconds - splashes.front().origin[3] > SPLASH_SECONDS || seconds < splashes.front().origin[3]))
    {
        splashes.pop_front();
    }
    statistics.splashes = static_cast<std::uint32_t>(splashes.size());
    if (!splashes.empty())
    {
        const gfx::TransientAllocation memory = body_data.allocate(splashes.size() * sizeof(Splash), sizeof(Splash));
        std::size_t index = 0;
        for (const Splash& splash : splashes)
        {
            std::memcpy(memory.memory.data() + index++ * sizeof(Splash), &splash, sizeof(Splash));
        }
        splash_buffer = memory.buffer_index.value();
        first_splash = static_cast<std::uint32_t>(memory.offset / sizeof(Splash));
    }
}

void
NearWater::State::follow_bodies(const Scene& scene,
                                std::array<float, 2> low)
{
    // The bodies around: where they are now, where they were last frame, the nearest first.
    movers.clear();
    std::unordered_map<physics::RigidBodyHandle, gfx::Transform> now;
    for (const SceneBody& body : scene.bodies())
    {
        if (body.kind == physics::BodyKind::STATIC)
        {
            continue;
        }
        const gfx::Transform pose = scene.drawn_pose(body);
        const physics::RigidBodyHandle key = body.body->handle();
        const auto found = poses.find(key);
        now.emplace(key, pose);
        const float away = std::max(std::abs(pose.position.x - low[0] - 0.5F * window_size), std::abs(pose.position.z - low[1] - 0.5F * window_size));
        if (away < 0.5F * window_size + 4.5F)
        {
            movers.push_back({.body = &body, .before = found != poses.end() ? found->second : pose, .now = pose, .away = away});
        }
    }
    poses = std::move(now);
    std::ranges::sort(movers, {}, &Mover::away);
}

void
NearWater::State::step_ripples(gfx::GraphicsRecorder& recorder,
                               const NearWaterView& view,
                               std::array<float, 2> low)
{
    // As many steps as the time takes, the bodies on their way between the two frames.
    const std::uint32_t steps = std::clamp(static_cast<std::uint32_t>(std::ceil(view.advanced / RIPPLE_STEP - 0.01)), 1U, MOST_STEPS);
    statistics.ripple_steps = steps;
    std::array<float, 2> moved{1.0e6F, 1.0e6F}; // (from nothing: every texel comes from outside)
    if (window_low)
    {
        moved = {std::round((low[0] - (*window_low)[0]) / description.texel_size), std::round((low[1] - (*window_low)[1]) / description.texel_size)};
    }
    window_low = low;
    const std::uint32_t groups = (description.texels + 15) / 16;
    std::vector<NearBody> pieces;
    std::vector<std::array<float, 4>> planes;
    for (std::uint32_t step = 0; step < steps; ++step)
    {
        pieces.clear();
        planes.clear();
        const float share = static_cast<float>(step + 1) / static_cast<float>(steps);
        for (const Mover& mover : movers)
        {
            const gfx::Transform pose = gfx::interpolate(mover.before, mover.now, share);
            const gfx::Vector3 velocity = view.advanced > 0.0 ? (mover.now.position - mover.before.position) / static_cast<float>(view.advanced) : gfx::Vector3{};
            for (const SceneCollider& collider : mover.body->colliders)
            {
                add_pieces(*collider.shape, pose * collider.pose, velocity, pieces, planes);
            }
            if (pieces.size() >= MOST_BODIES)
            {
                break;
            }
        }
        pieces.resize(std::min<std::size_t>(pieces.size(), MOST_BODIES));
        statistics.bodies = static_cast<std::uint32_t>(pieces.size());
        pieces.resize(std::max<std::size_t>(pieces.size(), 1)); // (a buffer region is never empty)
        planes.resize(std::max<std::size_t>(planes.size(), 1));
        const gfx::TransientAllocation plane_memory = body_data.allocate(planes.size() * sizeof(planes[0]), 64);
        std::memcpy(plane_memory.memory.data(), planes.data(), planes.size() * sizeof(planes[0]));
        for (NearBody& piece : pieces)
        {
            piece.planes[0] += static_cast<float>(plane_memory.offset / sizeof(planes[0]));
        }
        const gfx::TransientAllocation body_memory = body_data.allocate(pieces.size() * sizeof(NearBody), sizeof(NearBody));
        std::memcpy(body_memory.memory.data(), pieces.data(), pieces.size() * sizeof(NearBody));

        // What stirs them, then their step.
        bring(recorder, {&ripples[1]}, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
        if (ripples[0].state == ResourceState::UNDEFINED)
        {
            bring(recorder, {&ripples[0]}, ResourceState::SHADER_SAMPLED_READ);
        }
        NearPush constants = push();
        constants.a = ripples[1].stored();
        constants.b = ripples[0].sampled();
        constants.c = body_memory.buffer_index.value() | plane_memory.buffer_index.value() << 16U;
        constants.d = static_cast<std::uint32_t>(body_memory.offset / sizeof(NearBody)) | statistics.bodies << 16U;
        constants.e = step == 0 ? moved[0] : 0.0F;
        constants.f = step == 0 ? moved[1] : 0.0F;
        recorder.bind_pipeline(sources_pipeline->handle());
        recorder.push_constants(constants);
        recorder.dispatch(groups, groups);
        bring(recorder, {&ripples[1]}, ResourceState::SHADER_SAMPLED_READ);
        bring(recorder, {&ripples[0]}, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
        constants.a = ripples[0].stored();
        constants.b = ripples[1].sampled();
        recorder.bind_pipeline(ripples_pipeline->handle());
        recorder.push_constants(constants);
        recorder.dispatch(groups, groups);
        bring(recorder, {&ripples[0]}, ResourceState::SHADER_SAMPLED_READ);
    }
}

void
NearWater::prepare(gfx::GraphicsRecorder& recorder,
                   std::uint64_t frame_number,
                   const gfx::water::WaterRenderData& shown,
                   const Scene& scene,
                   const NearWaterView& view,
                   const NearWaterSettings& settings,
                   gfx::GpuProfiler* timer)
{
    State& state = *m_state;
    const NearWaterDescription& description = state.description;
    state.statistics = {.patches = settings.window ? state.patches * state.patches : 0, .base_texels = state.base_texels};
    state.shown = shown;
    state.slot = static_cast<std::uint32_t>(frame_number % description.frames_in_flight);
    state.body_data.begin_frame(frame_number);
    state.window_drawn = settings.window && shown.tile_count > 0;

    // The window: around a place a little ahead of the player, moved by whole steps (its texels and the simulation's corners stay
    // on the same places of the world).
    const float snap = std::max(SNAP, description.cell_size);
    const float ahead = 0.16F * state.window_size;
    const bool held = settings.hold_cutting && state.was_cut;
    state.cut_forward = held ? state.cut_forward : view.forward;
    state.was_cut = true;
    state.mesh = settings.mesh;
    const gfx::Vector3 forward = state.cut_forward;
    const float flat = std::max(std::hypot(forward.x, forward.z), 1.0e-3F);
    const auto low_corner = [&](float middle, float domain_low) {
        return domain_low + std::floor((middle - 0.5F * state.window_size - domain_low) / snap + 0.5F) * snap;
    };
    const std::array low{low_corner(view.player.x + ahead * forward.x / flat, description.domain.minimum_x), low_corner(view.player.z + ahead * forward.z / flat, description.domain.minimum_z)};

    // The frame, for the shaders.
    NearFrame& frame = state.frame;
    const gfx::Vector3 light = gfx::normalized(view.light_direction);
    constexpr float WATER_OVER_AIR = 1.0F / 1.333F;
    const float sine = WATER_OVER_AIR * std::sqrt(std::max(1.0F - light.y * light.y, 0.0F));
    const float beside = std::max(std::hypot(light.x, light.z), 1.0e-6F);
    const std::uint32_t steps = std::clamp(static_cast<std::uint32_t>(std::ceil(view.advanced / RIPPLE_STEP - 0.01)), 1U, MOST_STEPS);
    const auto ripple_seconds = static_cast<float>(std::min(view.advanced / steps, 1.0 / 45.0));
    frame.view_projection = std::bit_cast<std::array<float, 16>>(view.view_projection);
    frame.world_from_clip = std::bit_cast<std::array<float, 16>>(view.inverse_view_projection);
    frame.eye = {view.eye.x, view.eye.y, view.eye.z, static_cast<float>(std::fmod(view.seconds, 3600.0))};
    if (!held)
    {
        frame.cut_projection = frame.view_projection;
        frame.cut_eye = frame.eye;
        frame.player = {view.player.x, view.player.z, 1.0F / COMMON_CELL, settings.sides_a_meter};
    }
    frame.light = {light.x, light.y, light.z, view.light_strength};
    frame.refracted = {-light.x / beside * sine, -std::sqrt(1.0F - sine * sine), -light.z / beside * sine, view.near_plane};
    frame.window = {low[0], low[1], state.window_size, static_cast<float>(description.texels)};
    frame.base = {low[0] - MARGIN * description.cell_size, low[1] - MARGIN * description.cell_size, description.cell_size, static_cast<float>(state.base_texels)};
    frame.target = {1.0F, 1.0F, view.pixels_per_meter, std::max(settings.triangle_pixels, 1.0F)}; // (its size: draw())
    frame.waves = {settings.wind, WAVE_TILE_SIZE, WAVE_SECOND_LAYER, settings.foam};
    frame.look = {1.0F, settings.caustics && settings.window ? 1.0F : 0.0F, settings.mirrors ? 1.0F : 0.0F, settings.relief};
    frame.background = {view.background[0], view.background[1], view.background[2], 1.0F};
    frame.ripples = {ripple_seconds, settings.ripple_height, 0.0F, 0.0F};
    frame.base_images = {state.base_heights.sampled(), state.base_shares.sampled(), state.heights.sampled(), state.shares.sampled()};
    frame.near_images = {state.surface.sampled(), state.detail.sampled(), state.waves.sampled(), state.caustics.sampled()};
    frame.behind = {0, 0, state.srgb ? 1U : 0U, 0};
    frame.samplers = {state.linear_clamped->bindless_index().value(), state.waves_repeated->bindless_index().value(), state.detail_clamped->bindless_index().value(), 0};
    for (std::size_t index = 0; index < WAVES; ++index)
    {
        const WindWave& wave = state.wind[index];
        const double phase = std::remainder(wave.phase - wave.frequency * view.seconds, 2.0 * std::numbers::pi);
        frame.wind[index] = {wave.x, wave.z, wave.height, static_cast<float>(phase)};
    }

    const auto timed = [&](std::string_view name, const auto& work) {
        if (timer != nullptr)
        {
            const gfx::GpuProfilerScope<gfx::QueueType::GRAPHICS> time = timer->scope(recorder, name);
            work();
        }
        else
        {
            work();
        }
    };

    if (settings.spray)
    {
        state.throw_drops(scene, view); // (from the bodies' places last frame)
    }
    state.follow_bodies(scene, low);

    // The wind's waves (near and far).
    timed("near: the wind's waves", [&] {
        state.bring(recorder, {&state.waves}, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
        NearPush constants = state.push();
        constants.a = state.waves.stored();
        constants.b = WAVE_TILE;
        recorder.bind_pipeline(state.waves_pipeline->handle());
        recorder.push_constants(constants);
        recorder.dispatch(WAVE_TILE / 8, WAVE_TILE / 8);
        recorder.generate_mipmaps(state.waves.image->handle(), {.width = WAVE_TILE, .height = WAVE_TILE, .depth = 1}, state.waves.levels, ResourceState::COMPUTE_SHADER_STORAGE_WRITE,
                                  ResourceState::SHADER_SAMPLED_READ);
        state.waves.state = ResourceState::SHADER_SAMPLED_READ;
    });
    if (!state.window_drawn)
    {
        state.window_low.reset();
        // (The images the shaders name are in the state they are read in, whether they are or not.)
        for (NearImage* image : {&state.base_heights, &state.base_shares, &state.heights, &state.shares, &state.surface, &state.detail, &state.caustics})
        {
            if (image->state == ResourceState::UNDEFINED)
            {
                state.bring(recorder, {image}, ResourceState::SHADER_SAMPLED_READ);
            }
        }
        return;
    }

    timed("near: the simulated surface", [&] { state.draw_base(recorder); });
    if (settings.ripples)
    {
        timed("near: ripples", [&] { state.step_ripples(recorder, view, low); });
    }
    else
    {
        state.window_low.reset();
    }
    timed("near: the surface", [&] {
        state.bring(recorder, {&state.surface, &state.detail}, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
        NearPush constants = state.push();
        constants.a = state.surface.stored();
        constants.b = state.detail.stored();
        constants.c = settings.ripples ? state.ripples[0].sampled() : NONE;
        recorder.bind_pipeline(state.surface_pipeline->handle());
        recorder.push_constants(constants);
        recorder.dispatch((description.texels + 7) / 8, (description.texels + 7) / 8);
        recorder.generate_mipmaps(state.detail.image->handle(), {.width = description.texels, .height = description.texels, .depth = 1}, state.detail.levels,
                                  ResourceState::COMPUTE_SHADER_STORAGE_WRITE, ResourceState::SHADER_SAMPLED_READ);
        state.detail.state = ResourceState::SHADER_SAMPLED_READ;
        state.bring(recorder, {&state.surface}, ResourceState::SHADER_SAMPLED_READ);
    });
    if (settings.caustics)
    {
        timed("near: caustics", [&] {
            state.bring(recorder, {&state.caustics}, ResourceState::COLOR_ATTACHMENT_READ_WRITE);
            {
                const gfx::Rectangle area{.width = CAUSTIC_TEXELS, .height = CAUSTIC_TEXELS};
                const std::array targets{gfx::ColorAttachment{.view = state.caustics.target(), .clear_color = {0.0F, 0.0F, 0.0F, 0.0F}}};
                gfx::RenderingScope scope = recorder.begin_rendering({.area = area, .color_attachments = targets, .debug_name = "near water: caustics"});
                scope.set_viewport({.width = static_cast<float>(CAUSTIC_TEXELS), .height = static_cast<float>(CAUSTIC_TEXELS)});
                scope.set_scissor(area);
                scope.bind_pipeline(state.caustics_pipeline->handle());
                NearPush constants = state.push();
                constants.a = CAUSTIC_CELLS;
                scope.push_constants(constants);
                scope.draw({.vertex_count = 2 * (CAUSTIC_CELLS + 1), .instance_count = CAUSTIC_CELLS});
            }
            recorder.generate_mipmaps(state.caustics.image->handle(), {.width = CAUSTIC_TEXELS, .height = CAUSTIC_TEXELS, .depth = 1}, CAUSTIC_LEVELS,
                                      ResourceState::COLOR_ATTACHMENT_READ_WRITE, ResourceState::SHADER_SAMPLED_READ);
            state.caustics.state = ResourceState::SHADER_SAMPLED_READ;
        });
    }
    else if (state.caustics.state == ResourceState::UNDEFINED)
    {
        state.bring(recorder, {&state.caustics}, ResourceState::SHADER_SAMPLED_READ);
    }
}

void
NearWater::draw(gfx::RenderingCommands& commands,
                const SceneBehind& behind)
{
    // What is behind is known now: the frame is written (the passes recorded before read it too, when they run).
    State& state = *m_state;
    state.frame.target[0] = static_cast<float>(behind.extent.width);
    state.frame.target[1] = static_cast<float>(behind.extent.height);
    state.frame.behind[0] = behind.color;
    state.frame.behind[1] = behind.depth;
    state.write_frame();

    NearPush constants = state.push();
    commands.bind_pipeline(state.sky_pipeline->handle());
    commands.push_constants(constants);
    commands.draw({.vertex_count = 3});
    if (state.mesh == NearMesh::ALONE)
    {
        state.draw_lines(commands);
        return;
    }
    if (state.window_drawn)
    {
        constants.a = state.patches;
        commands.bind_pipeline(state.patch_pipeline->handle());
        commands.push_constants(constants);
        commands.draw({.vertex_count = 4 * state.patches * state.patches});
    }
    if (state.shown.tile_count > 0)
    {
        constants.a = state.shown.tiles.index;
        constants.b = state.shown.vertices.index;
        constants.c = state.window_drawn ? 1U : 0U;
        commands.bind_pipeline(state.far_pipeline->handle());
        commands.bind_index_buffer(state.indices->handle(), 0, gfx::IndexType::UNSIGNED_INTEGER_16);
        commands.push_constants(constants);
        commands.draw_indexed({.index_count = static_cast<std::uint32_t>(gfx::water::water_grid_indices().size()), .instance_count = state.shown.tile_count});
    }
    if (state.statistics.splashes > 0)
    {
        constants.a = state.splash_buffer;
        constants.b = state.first_splash;
        constants.c = DROPS;
        commands.bind_pipeline(state.spray_pipeline->handle());
        commands.push_constants(constants);
        commands.draw({.vertex_count = 4, .instance_count = DROPS * state.statistics.splashes});
    }
    state.draw_lines(commands);
}

void
NearWater::State::draw_lines(gfx::RenderingCommands& commands)
{
    if (mesh == NearMesh::HIDDEN)
    {
        return;
    }
    NearPush constants = push();
    constants.b = mesh == NearMesh::ALONE ? 1U : 0U;
    constants.f = 0.012F; // (of their distance)
    const bool window = window_drawn && mesh != NearMesh::SIMULATED;
    if (shown.tile_count > 0)
    {
        NearPush tiles = constants;
        tiles.a = shown.tiles.index;
        tiles.c = window ? 1U : 0U;
        tiles.d = constants.b;
        tiles.e = window_drawn && mesh == NearMesh::SIMULATED ? 0.12F : 0.0F; // (m: about the highest of the wind's waves)
        tiles.b = shown.vertices.index;
        commands.bind_pipeline(far_mesh_pipeline->handle());
        commands.bind_index_buffer(indices->handle(), 0, gfx::IndexType::UNSIGNED_INTEGER_16);
        commands.push_constants(tiles);
        commands.draw_indexed({.index_count = static_cast<std::uint32_t>(gfx::water::water_grid_indices().size()), .instance_count = shown.tile_count});
    }
    if (window)
    {
        constants.a = patches;
        commands.bind_pipeline(window_mesh_pipeline->handle());
        commands.push_constants(constants);
        commands.draw({.vertex_count = 4 * patches * patches});
    }
}

void
NearWater::draw_mesh(gfx::RenderingCommands& commands,
                     gfx::Extent extent)
{
    State& state = *m_state;
    state.frame.target[0] = static_cast<float>(extent.width);
    state.frame.target[1] = static_cast<float>(extent.height);
    state.frame.behind[0] = 0;
    state.frame.behind[1] = 0;
    state.write_frame();
    state.draw_lines(commands);
}

auto
NearWater::statistics() const noexcept -> const NearWaterStatistics&
{
    return m_state->statistics;
}

} // namespace physics_sandbox
