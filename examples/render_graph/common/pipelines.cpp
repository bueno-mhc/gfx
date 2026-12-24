/// @file pipelines.cpp
/// @brief The examples' pipelines: shaders, pipeline objects, and the passes each pipeline declares.
module render_graph_examples.pipelines;

import std;
import gfx;
import gfx.render_graph;
import render_graph_examples.scene;
import render_graph_examples.shaders;

namespace render_graph_examples
{

using namespace gfx::render_graph;
using gfx::Format;
using gfx::ResourceState;

namespace
{

constexpr Format HDR_FORMAT = Format::R16G16B16A16_SFLOAT;
constexpr Format NORMAL_DEPTH_FORMAT = Format::R16G16B16A16_SFLOAT;
constexpr Format MOTION_FORMAT = Format::R16G16_SFLOAT;
constexpr Format DEPTH_FORMAT = Format::D32_SFLOAT;
constexpr Format MASK_FORMAT = Format::R16_SFLOAT;
constexpr std::array SCENE_FORMATS{HDR_FORMAT, NORMAL_DEPTH_FORMAT, MOTION_FORMAT};
constexpr std::array HDR_FORMATS{HDR_FORMAT};
constexpr std::array MASK_FORMATS{MASK_FORMAT};
constexpr float FAR_DEPTH = 1000.0F;

constexpr std::uint32_t SHADING_LIT = 0;
constexpr std::uint32_t SHADING_TOON = 1;
constexpr std::uint32_t FLAG_DISSOLVE = 1;

/// The scene draws' push constants (shaders/include/scene_push.glsl).
struct ScenePush
{
    std::uint32_t constants = 0;
    std::uint32_t vertices = 0;
    std::uint32_t indices = 0;
    std::uint32_t instance = 0;
    std::uint32_t view = 0;
    std::uint32_t mode = 0;
    std::uint32_t flags = 0;
    float time = 0.0F;
};

/// The post passes' push constants (shaders/include/post_push.glsl).
struct PostPush
{
    std::uint32_t source = 0;
    std::uint32_t second = 0;
    std::uint32_t third = 0;
    std::uint32_t destination = 0;
    std::uint32_t sampler = 0;
    std::uint32_t mode = 0;
    std::uint32_t frame = 0;
    std::uint32_t flags = 0;
    std::array<std::int32_t, 2> offset{};
    std::array<std::uint32_t, 2> size{};
    std::array<float, 4> parameters{};
    std::array<float, 4> more{};
};
static_assert(sizeof(PostPush) == 80);

/// The particle simulation's push constants (shaders/particles.comp).
struct SimulationPush
{
    std::uint32_t previous = 0;
    std::uint32_t current = 0;
    std::uint32_t count = 0;
    std::uint32_t frame = 0;
    std::uint32_t has_previous = 0;
    float delta = 0.0F;
    float pad0 = 0.0F;
    float pad1 = 0.0F;
    std::array<float, 4> emitter{};
};
static_assert(sizeof(SimulationPush) == 48);

/// The particles' draw push constants (shaders/particle.vert).
struct ParticlePush
{
    std::uint32_t constants = 0;
    std::uint32_t states = 0;
    std::uint32_t view = 0;
    float size = 0.0F;
};

/// The frame's shared inputs: the constants (written by a host pass) and the imported geometry.
struct FrameInputs
{
    GraphBuffer constants{};
    GraphBuffer vertices{};
    GraphBuffer indices{};
};

/// What a scene pass renders into.
struct SceneTargets
{
    GraphTexture color{};
    GraphTexture normal_depth{};
    GraphTexture motion{};
    GraphTexture depth{};
};

/// Workgroups of 8 × 8 covering @p extent.
auto
groups(gfx::Extent extent) -> std::array<std::uint32_t, 2>
{
    return {(extent.width + 7) / 8, (extent.height + 7) / 8};
}

} // namespace

struct ExamplePipelines::State
{
    gfx::Device& device;
    SceneGeometry geometry;
    SceneFrame frame{};
    std::unique_ptr<gfx::Sampler> sampler{};
    std::vector<std::unique_ptr<gfx::ShaderModule>> modules{};
    std::unique_ptr<gfx::GraphicsPipeline> scene{};
    std::unique_ptr<gfx::GraphicsPipeline> haze_volume{};
    std::unique_ptr<gfx::GraphicsPipeline> particles{};
    std::unique_ptr<gfx::ComputePipeline> pixel_art{};
    std::unique_ptr<gfx::ComputePipeline> toon{};
    std::unique_ptr<gfx::ComputePipeline> bloom_down{};
    std::unique_ptr<gfx::ComputePipeline> bloom_up{};
    std::unique_ptr<gfx::ComputePipeline> depth_of_field{};
    std::unique_ptr<gfx::ComputePipeline> motion_blur{};
    std::unique_ptr<gfx::ComputePipeline> tonemap{};
    std::unique_ptr<gfx::ComputePipeline> retro{};
    std::unique_ptr<gfx::ComputePipeline> haze{};
    std::unique_ptr<gfx::ComputePipeline> simulation{};

    explicit State(gfx::Device& owner)
        : device{owner}
        , geometry{owner}
    {
        frame.instances.reserve(64);
        sampler = device.create_sampler({.mipmap_mode = gfx::SamplerMipmapMode::NEAREST,
                                         .address_mode_u = gfx::SamplerAddressMode::CLAMP_TO_EDGE,
                                         .address_mode_v = gfx::SamplerAddressMode::CLAMP_TO_EDGE,
                                         .address_mode_w = gfx::SamplerAddressMode::CLAMP_TO_EDGE,
                                         .debug_name = "examples: linear clamp"});
        const auto shader = [this](const gfx::ShaderModuleDescription& description) -> gfx::ShaderModuleHandle
        {
            modules.push_back(device.create_shader_module(description));
            return modules.back()->handle();
        };
        const auto compute = [&](const gfx::ShaderModuleDescription& description, std::string_view name)
        {
            return device.create_compute_pipeline({.shader = shader(description), .debug_name = name});
        };

        // The scene's surfaces: three color targets and depth (reversed: greater is nearer).
        const gfx::ShaderModuleHandle scene_vertex = shader(shaders::scene_vert);
        scene = device.create_graphics_pipeline(
            {.vertex_shader = scene_vertex,
             .fragment_shader = shader(shaders::scene_frag),
             .color_formats = SCENE_FORMATS,
             .depth_format = DEPTH_FORMAT,
             .state = {.rasterization = {.cull_mode = gfx::CullMode::BACK},
                       .depth_stencil = {.depth_test = true, .depth_write = true, .depth_compare = gfx::CompareOperation::GREATER_OR_EQUAL},
                       .debug_name = "examples: scene"}});

        // Additive volumes and particles, tested against the scene's depth without writing it.
        static constexpr std::array ADDITIVE{gfx::ColorBlendAttachment{.blend = true,
                                                                       .source_color_factor = gfx::BlendFactor::ONE,
                                                                       .destination_color_factor = gfx::BlendFactor::ONE,
                                                                       .source_alpha_factor = gfx::BlendFactor::ZERO,
                                                                       .destination_alpha_factor = gfx::BlendFactor::ONE}};
        constexpr gfx::DepthStencilState TESTED{.depth_test = true, .depth_write = false, .depth_compare = gfx::CompareOperation::GREATER_OR_EQUAL};
        haze_volume = device.create_graphics_pipeline({.vertex_shader = scene_vertex,
                                                       .fragment_shader = shader(shaders::haze_frag),
                                                       .color_formats = MASK_FORMATS,
                                                       .depth_format = DEPTH_FORMAT,
                                                       .state = {.rasterization = {.cull_mode = gfx::CullMode::BACK},
                                                                 .depth_stencil = TESTED,
                                                                 .color_blend = ADDITIVE,
                                                                 .debug_name = "examples: haze volume"}});
        particles = device.create_graphics_pipeline({.vertex_shader = shader(shaders::particle_vert),
                                                     .fragment_shader = shader(shaders::particle_frag),
                                                     .color_formats = HDR_FORMATS,
                                                     .depth_format = DEPTH_FORMAT,
                                                     .state = {.rasterization = {.cull_mode = gfx::CullMode::NONE},
                                                               .depth_stencil = TESTED,
                                                               .color_blend = ADDITIVE,
                                                               .debug_name = "examples: particles"}});

        pixel_art = compute(shaders::pixel_art_comp, "examples: pixel art");
        toon = compute(shaders::toon_comp, "examples: toon ink");
        bloom_down = compute(shaders::bloom_down_comp, "examples: bloom down");
        bloom_up = compute(shaders::bloom_up_comp, "examples: bloom up");
        depth_of_field = compute(shaders::depth_of_field_comp, "examples: depth of field");
        motion_blur = compute(shaders::motion_blur_comp, "examples: motion blur");
        tonemap = compute(shaders::tonemap_comp, "examples: tonemap");
        retro = compute(shaders::retro_comp, "examples: retro");
        haze = compute(shaders::haze_comp, "examples: heat haze");
        simulation = compute(shaders::particles_comp, "examples: particle simulation");
    }

    [[nodiscard]] auto sampler_index() const -> std::uint32_t
    {
        return sampler->bindless_index().value();
    }

    // ------------------------------------------------------------------------------------------------- shared passes

    /// The frame's inputs: the geometry imported (read only) and a host pass writing this frame's constants.
    auto inputs(RenderGraph& graph) -> FrameInputs
    {
        FrameInputs inputs{};
        ImportedBuffer vertices = ImportedBuffer::of(geometry.vertices());
        vertices.initial_state = ResourceState::SHADER_STORAGE_READ;
        vertices.final_state = ResourceState::SHADER_STORAGE_READ;
        ImportedBuffer indices = ImportedBuffer::of(geometry.indices());
        indices.initial_state = ResourceState::SHADER_STORAGE_READ;
        indices.final_state = ResourceState::SHADER_STORAGE_READ;
        inputs.vertices = graph.import_buffer(vertices);
        inputs.indices = graph.import_buffer(indices);

        struct Constants
        {
            GraphBuffer buffer{};
        };
        const std::uint64_t bytes = constants_bytes(frame);
        const Constants& constants = graph.add_host_pass<Constants>(
            "frame constants",
            [bytes](PassBuilder& pass, Constants& data)
            {
                data.buffer = pass.write(pass.create_buffer({.size = bytes, .location = gfx::MemoryLocation::HOST_UPLOAD, .debug_name = "constants"}),
                                         ResourceState::HOST_WRITE);
            },
            [this](const Constants& data, PassContext& context) { write_constants(frame, context.mapped_memory(data.buffer)); });
        inputs.constants = constants.buffer;
        return inputs;
    }

    /// A raster pass drawing every surface from view @p view into new targets of @p scale × the reference extent.
    auto scene_pass(RenderGraph& graph,
                    std::string_view name,
                    const FrameInputs& inputs,
                    std::uint32_t view,
                    float scale,
                    std::uint32_t mode,
                    std::uint32_t flags) -> SceneTargets
    {
        struct ScenePass
        {
            FrameInputs inputs{};
            SceneTargets targets{};
            std::uint32_t view = 0;
            std::uint32_t mode = 0;
            std::uint32_t flags = 0;
        };
        const ScenePass& made = graph.add_raster_pass<ScenePass>(
            name,
            [&](PassBuilder& pass, ScenePass& data)
            {
                data.inputs = inputs;
                data.view = view;
                data.mode = mode;
                data.flags = flags;
                pass.read(inputs.constants, ResourceState::SHADER_STORAGE_READ);
                pass.read(inputs.vertices, ResourceState::SHADER_STORAGE_READ);
                pass.read(inputs.indices, ResourceState::SHADER_STORAGE_READ);
                const TextureSize size = TextureSize::relative(scale);
                data.targets.color = pass.color_attachment(pass.create_texture({.format = HDR_FORMAT, .size = size, .debug_name = "scene color"}), 0,
                                                           Load::clear({frame.sky.x, frame.sky.y, frame.sky.z, 1.0F}));
                data.targets.normal_depth =
                    pass.color_attachment(pass.create_texture({.format = NORMAL_DEPTH_FORMAT, .size = size, .debug_name = "normal and depth"}), 1,
                                          Load::clear({0.0F, 1.0F, 0.0F, FAR_DEPTH}));
                data.targets.motion =
                    pass.color_attachment(pass.create_texture({.format = MOTION_FORMAT, .size = size, .debug_name = "motion"}), 2, Load::clear({}));
                data.targets.depth =
                    pass.depth_attachment(pass.create_texture({.format = DEPTH_FORMAT, .size = size, .debug_name = "depth"}), Load::clear_depth(0.0F, 0));
            },
            [this](const ScenePass& data, PassContext& context, gfx::RenderingCommands& commands)
            {
                commands.bind_pipeline(scene->handle());
                ScenePush push{.constants = context.storage_index(data.inputs.constants).value(),
                               .vertices = context.storage_index(data.inputs.vertices).value(),
                               .indices = context.storage_index(data.inputs.indices).value(),
                               .view = data.view,
                               .mode = data.mode,
                               .flags = data.flags,
                               .time = frame.time};
                for (std::uint32_t instance = 0; instance < frame.surface_count; ++instance)
                {
                    push.instance = instance;
                    commands.push_constants(push);
                    commands.draw({.vertex_count = frame.instances[instance].mesh.index_count});
                }
            });
        return made.targets;
    }

    /// A compute pass running @p pipeline over the written area: reads up to three textures (sampled), writes @p destination
    /// (read too when @p keep, so what it does not cover stays).
    auto post_pass(RenderGraph& graph,
                   std::string_view name,
                   const gfx::ComputePipeline& pipeline,
                   std::array<GraphTexture, 3> sources,
                   GraphTexture destination,
                   const PostPush& settings,
                   bool keep = false,
                   std::uint32_t destination_level = 0,
                   std::array<TextureRange, 3> ranges = {}) -> GraphTexture
    {
        struct Post
        {
            std::array<GraphTexture, 3> sources{};
            std::array<TextureRange, 3> ranges{};
            GraphTexture destination{};
            std::uint32_t level = 0;
            PostPush push{};
            gfx::ComputePipelineHandle pipeline{};
        };
        const Post& made = graph.add_compute_pass<Post>(
            name,
            [&](PassBuilder& pass, Post& data)
            {
                data.sources = sources;
                data.ranges = ranges;
                data.level = destination_level;
                data.push = settings;
                data.pipeline = pipeline.handle();
                for (std::uint32_t index = 0; index < 3; ++index)
                {
                    if (sources[index].is_valid())
                    {
                        pass.read(sources[index], ResourceState::COMPUTE_SHADER_SAMPLED_READ, ranges[index]);
                    }
                }
                data.destination = keep ? pass.read_write(destination, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE, TextureRange::mip(destination_level))
                                        : pass.write(destination, ResourceState::COMPUTE_SHADER_STORAGE_WRITE, TextureRange::mip(destination_level));
            },
            [this](const Post& data, PassContext& context, gfx::ComputeRecorder& recorder)
            {
                PostPush push = data.push;
                std::array<std::uint32_t*, 3> slots{&push.source, &push.second, &push.third};
                for (std::uint32_t index = 0; index < 3; ++index)
                {
                    if (data.sources[index].is_valid())
                    {
                        *slots[index] = context.sampled_index(data.sources[index], data.ranges[index]).value();
                    }
                }
                push.destination = context.storage_index(data.destination, data.level).value();
                push.sampler = sampler_index();
                push.frame = static_cast<std::uint32_t>(frame.frame);
                if (push.size[0] == 0)
                {
                    const gfx::Extent extent = context.scaled_extent(data.destination, data.level);
                    push.size = {extent.width, extent.height};
                }
                recorder.bind_pipeline(data.pipeline);
                recorder.push_constants(push);
                const auto [x, y] = groups({.width = push.size[0], .height = push.size[1], .depth = 1});
                recorder.dispatch(x, y);
            });
        return made.destination;
    }

    /// The output texture: the reference extent, OUTPUT_FORMAT.
    static auto output_texture(RenderGraph& graph) -> GraphTexture
    {
        return graph.create_texture({.format = OUTPUT_FORMAT, .size = TextureSize::relative(1.0F), .debug_name = "output"});
    }

    /// A bloom chain of @p levels at half resolution from @p color; returns its first level (the sum of the others).
    auto bloom(RenderGraph& graph,
               GraphTexture color,
               std::uint32_t levels,
               float threshold) -> GraphTexture
    {
        GraphTexture chain =
            graph.create_texture({.format = HDR_FORMAT, .size = TextureSize::relative(0.5F), .mip_level_count = levels, .debug_name = "bloom"});
        chain = post_pass(graph, "bloom down 0", *bloom_down, {color, {}, {}}, chain,
                          {.mode = 0, .parameters = {threshold, threshold * 0.5F, 0.0F, 0.0F}}, false, 0);
        static constexpr std::array<std::string_view, 8> DOWN{"bloom down 0", "bloom down 1", "bloom down 2", "bloom down 3",
                                                              "bloom down 4", "bloom down 5", "bloom down 6", "bloom down 7"};
        static constexpr std::array<std::string_view, 8> UP{"bloom up 0", "bloom up 1", "bloom up 2", "bloom up 3",
                                                            "bloom up 4", "bloom up 5", "bloom up 6", "bloom up 7"};
        for (std::uint32_t level = 1; level < levels; ++level)
        {
            chain = post_pass(graph, DOWN[level], *bloom_down, {chain, {}, {}}, chain, {.mode = 1}, false, level,
                              {TextureRange::mip(level - 1), {}, {}});
        }
        for (std::uint32_t level = levels - 1; level-- > 0;)
        {
            chain = post_pass(graph, UP[level], *bloom_up, {chain, {}, {}}, chain, {.parameters = {1.0F, 0.0F, 0.0F, 0.0F}}, true, level,
                              {TextureRange::mip(level + 1), {}, {}});
        }
        return chain;
    }

    // ------------------------------------------------------------------------------------------------------ pipelines

    auto pixel_art_pipeline(RenderGraph& graph) -> GraphTexture
    {
        const FrameInputs frame_inputs = inputs(graph);
        const SceneTargets scene_targets = scene_pass(graph, "scene (quarter resolution)", frame_inputs, 0, 0.25F, SHADING_LIT, 0);
        return post_pass(graph, "pixel art", *pixel_art, {scene_targets.color, scene_targets.normal_depth, {}}, output_texture(graph),
                         {.parameters = {1.1F, 6.0F, 0.12F, 0.0F}});
    }

    auto toon_pipeline(RenderGraph& graph) -> GraphTexture
    {
        const FrameInputs frame_inputs = inputs(graph);
        const SceneTargets scene_targets = scene_pass(graph, "scene (cel shaded)", frame_inputs, 0, 1.0F, SHADING_TOON, 0);
        return post_pass(graph, "ink", *toon, {scene_targets.color, scene_targets.normal_depth, {}}, output_texture(graph),
                         {.parameters = {1.0F, 0.25F, 0.3F, 0.0F}});
    }

    auto cinematic_pipeline(RenderGraph& graph) -> GraphTexture
    {
        const FrameInputs frame_inputs = inputs(graph);
        const SceneTargets scene_targets = scene_pass(graph, "scene", frame_inputs, 0, 1.0F, SHADING_LIT, 0);
        const GraphTexture focused = post_pass(graph, "depth of field", *depth_of_field, {scene_targets.color, scene_targets.normal_depth, {}},
                                               graph.create_texture({.format = HDR_FORMAT, .size = TextureSize::relative(1.0F), .debug_name = "focused"}),
                                               {.parameters = {9.5F, 0.6F, 10.0F, 0.0F}});
        const GraphTexture blurred = post_pass(graph, "motion blur", *motion_blur, {focused, scene_targets.motion, {}},
                                               graph.create_texture({.format = HDR_FORMAT, .size = TextureSize::relative(1.0F), .debug_name = "blurred"}),
                                               {.parameters = {1.0F, 40.0F, 0.0F, 0.0F}});
        const GraphTexture bloomed = bloom(graph, scene_targets.color, 5, 3.0F);
        return post_pass(graph, "tonemap", *tonemap, {blurred, bloomed, {}}, output_texture(graph),
                         {.flags = 1, .parameters = {1.0F, 0.25F, 0.0F, 0.0F}}, false, 0, {TextureRange{}, TextureRange::mip(0), TextureRange{}});
    }

    auto retro_pipeline(RenderGraph& graph) -> GraphTexture
    {
        const FrameInputs frame_inputs = inputs(graph);
        const SceneTargets scene_targets = scene_pass(graph, "scene (half resolution)", frame_inputs, 0, 0.5F, SHADING_LIT, 0);
        const GraphTexture screen = post_pass(graph, "tonemap (half resolution)", *tonemap, {scene_targets.color, {}, {}},
                                              graph.create_texture({.format = OUTPUT_FORMAT, .size = TextureSize::relative(0.5F), .debug_name = "screen"}),
                                              {.parameters = {1.0F, 0.0F, 0.0F, 0.0F}});
        return post_pass(graph, "cathode-ray tube", *retro, {screen, {}, {}}, output_texture(graph),
                         {.parameters = {0.09F, 0.004F, 0.35F, 0.8F}, .more = {0.07F, 0.0F, 0.0F, 0.0F}});
    }

    auto heat_haze_pipeline(RenderGraph& graph) -> GraphTexture
    {
        const FrameInputs frame_inputs = inputs(graph);
        const SceneTargets scene_targets = scene_pass(graph, "scene (dissolving)", frame_inputs, 0, 1.0F, SHADING_LIT, FLAG_DISSOLVE);

        // The hot air: its volume's thickness in front of the scene, into a mask.
        struct Volume
        {
            FrameInputs inputs{};
            GraphTexture mask{};
        };
        const Volume& volume = graph.add_raster_pass<Volume>(
            "haze volume",
            [&](PassBuilder& pass, Volume& data)
            {
                data.inputs = frame_inputs;
                pass.read(frame_inputs.constants, ResourceState::SHADER_STORAGE_READ);
                pass.read(frame_inputs.vertices, ResourceState::SHADER_STORAGE_READ);
                pass.read(frame_inputs.indices, ResourceState::SHADER_STORAGE_READ);
                pass.depth_attachment_read_only(scene_targets.depth);
                data.mask = pass.color_attachment(
                    pass.create_texture({.format = MASK_FORMAT, .size = TextureSize::relative(1.0F), .debug_name = "haze mask"}), 0, Load::clear({}));
            },
            [this](const Volume& data, PassContext& context, gfx::RenderingCommands& commands)
            {
                commands.bind_pipeline(haze_volume->handle());
                commands.push_constants(ScenePush{.constants = context.storage_index(data.inputs.constants).value(),
                                                  .vertices = context.storage_index(data.inputs.vertices).value(),
                                                  .indices = context.storage_index(data.inputs.indices).value(),
                                                  .instance = frame.haze_instance,
                                                  .time = frame.time});
                commands.draw({.vertex_count = frame.instances[frame.haze_instance].mesh.index_count});
            });
        return post_pass(graph, "heat haze", *haze, {scene_targets.color, volume.mask, {}}, output_texture(graph),
                         {.parameters = {0.07F, 1.0F, 40.0F, 0.0F}, .more = {frame.time, 0.0F, 0.0F, 0.0F}});
    }

    auto particles_pipeline(RenderGraph& graph) -> GraphTexture
    {
        const FrameInputs frame_inputs = inputs(graph);

        // The simulation, on the asynchronous compute queue, from last frame's states to this frame's.
        const History<GraphBuffer> states = graph.history_buffer("particles", {.size = std::uint64_t{PARTICLE_COUNT} * 32, .debug_name = "particle states"});
        struct Simulation
        {
            GraphBuffer previous{};
            GraphBuffer current{};
        };
        const Simulation& simulated = graph.add_async_compute_pass<Simulation>(
            "simulate particles",
            [&states](PassBuilder& pass, Simulation& data)
            {
                if (states.previous_valid)
                {
                    data.previous = states.previous;
                    pass.read(data.previous, ResourceState::COMPUTE_SHADER_STORAGE_READ);
                }
                data.current = pass.write(states.current, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
            },
            [this](const Simulation& data, PassContext& context, gfx::ComputeRecorder& recorder)
            {
                const bool has_previous = data.previous.is_valid();
                recorder.bind_pipeline(simulation->handle());
                recorder.push_constants(SimulationPush{.previous = has_previous ? context.storage_index(data.previous).value() : 0U,
                                                       .current = context.storage_index(data.current).value(),
                                                       .count = PARTICLE_COUNT,
                                                       .frame = static_cast<std::uint32_t>(frame.frame),
                                                       .has_previous = has_previous ? 1U : 0U,
                                                       .delta = FRAME_SECONDS,
                                                       .emitter = {frame.emitter.x, frame.emitter.y, frame.emitter.z, frame.emitter_radius}});
                recorder.dispatch((PARTICLE_COUNT + 63) / 64);
            });

        // The scene, then the particles added to its color where they are not hidden.
        const SceneTargets scene_targets = scene_pass(graph, "scene", frame_inputs, 0, 1.0F, SHADING_LIT, 0);
        struct Particles
        {
            GraphBuffer constants{};
            GraphBuffer states{};
            GraphTexture color{};
        };
        const Particles& drawn = graph.add_raster_pass<Particles>(
            "particles",
            [&](PassBuilder& pass, Particles& data)
            {
                data.constants = frame_inputs.constants;
                data.states = simulated.current;
                pass.read(data.constants, ResourceState::SHADER_STORAGE_READ);
                pass.read(data.states, ResourceState::VERTEX_SHADER_STORAGE_READ);
                pass.depth_attachment_read_only(scene_targets.depth);
                data.color = pass.color_attachment(scene_targets.color, 0, Load::keep());
            },
            [this](const Particles& data, PassContext& context, gfx::RenderingCommands& commands)
            {
                commands.bind_pipeline(particles->handle());
                commands.push_constants(ParticlePush{.constants = context.storage_index(data.constants).value(),
                                                     .states = context.storage_index(data.states).value(),
                                                     .view = 0,
                                                     .size = 0.09F});
                commands.draw({.vertex_count = 6, .instance_count = PARTICLE_COUNT});
            });
        const GraphTexture bloomed = bloom(graph, drawn.color, 4, 1.6F);
        return post_pass(graph, "tonemap", *tonemap, {drawn.color, bloomed, {}}, output_texture(graph),
                         {.flags = 1, .parameters = {1.0F, 0.06F, 0.0F, 0.0F}}, false, 0, {TextureRange{}, TextureRange::mip(0), TextureRange{}});
    }

    auto multi_view_pipeline(RenderGraph& graph) -> GraphTexture
    {
        const FrameInputs frame_inputs = inputs(graph);
        static constexpr std::array<std::string_view, MAXIMUM_VIEWS> SCENES{"scene (orbit view)", "scene (top view)", "scene (side view)",
                                                                            "scene (chase view)"};
        static constexpr std::array<std::string_view, MAXIMUM_VIEWS> TONEMAPS{"tonemap (orbit view)", "tonemap (top view)", "tonemap (side view)",
                                                                              "tonemap (chase view)"};
        const gfx::Extent extent = graph.reference_extent();
        const std::uint32_t half_width = std::max(1U, extent.width / 2);
        const std::uint32_t half_height = std::max(1U, extent.height / 2);
        GraphTexture output = output_texture(graph);
        for (std::uint32_t view = 0; view < MAXIMUM_VIEWS; ++view)
        {
            const SceneTargets scene_targets = scene_pass(graph, SCENES[view], frame_inputs, view, 0.5F, SHADING_LIT, 0);
            const std::array<std::int32_t, 2> offset{static_cast<std::int32_t>((view % 2) * half_width), static_cast<std::int32_t>((view / 2) * half_height)};
            output = post_pass(graph, TONEMAPS[view], *tonemap, {scene_targets.color, {}, {}}, output,
                               {.flags = 2, .offset = offset, .size = {half_width, half_height}, .parameters = {1.0F, 0.0F, 0.0F, 0.0F}},
                               view > 0);
        }
        return output;
    }
};

auto
pipeline_name(Pipeline pipeline) noexcept -> std::string_view
{
    switch (pipeline)
    {
        case Pipeline::PIXEL_ART:
            return "pixel_art";
        case Pipeline::TOON:
            return "toon";
        case Pipeline::CINEMATIC:
            return "cinematic";
        case Pipeline::RETRO:
            return "retro";
        case Pipeline::HEAT_HAZE:
            return "heat_haze";
        case Pipeline::PARTICLES:
            return "particles";
        case Pipeline::MULTI_VIEW:
            return "multi_view";
    }
    return "unknown";
}

auto
pipeline_title(Pipeline pipeline) noexcept -> std::string_view
{
    switch (pipeline)
    {
        case Pipeline::PIXEL_ART:
            return "Pixel-art 3D";
        case Pipeline::TOON:
            return "Toon shading";
        case Pipeline::CINEMATIC:
            return "Bloom, depth of field, motion blur";
        case Pipeline::RETRO:
            return "CRT, chromatic aberration, vignette, grain";
        case Pipeline::HEAT_HAZE:
            return "Heat haze and dissolve";
        case Pipeline::PARTICLES:
            return "Asynchronous compute particles";
        case Pipeline::MULTI_VIEW:
            return "Four views";
    }
    return "unknown";
}

auto
find_pipeline(std::string_view name) noexcept -> std::optional<Pipeline>
{
    for (const Pipeline pipeline : PIPELINES)
    {
        if (pipeline_name(pipeline) == name)
        {
            return pipeline;
        }
    }
    return std::nullopt;
}

ExamplePipelines::ExamplePipelines(gfx::Device& device)
    : m_state{std::make_unique<State>(device)}
{}

ExamplePipelines::~ExamplePipelines() = default;

auto
ExamplePipelines::declare(RenderGraph& graph,
                          Pipeline pipeline,
                          std::uint64_t frame) -> GraphTexture
{
    State& state = *m_state;
    animate_scene(state.frame, frame, graph.reference_extent(), state.geometry,
                  {.dissolve = pipeline == Pipeline::HEAT_HAZE, .multi_view = pipeline == Pipeline::MULTI_VIEW, .dusk = pipeline == Pipeline::PARTICLES});
    switch (pipeline)
    {
        case Pipeline::PIXEL_ART:
            return state.pixel_art_pipeline(graph);
        case Pipeline::TOON:
            return state.toon_pipeline(graph);
        case Pipeline::CINEMATIC:
            return state.cinematic_pipeline(graph);
        case Pipeline::RETRO:
            return state.retro_pipeline(graph);
        case Pipeline::HEAT_HAZE:
            return state.heat_haze_pipeline(graph);
        case Pipeline::PARTICLES:
            return state.particles_pipeline(graph);
        case Pipeline::MULTI_VIEW:
            return state.multi_view_pipeline(graph);
    }
    return {};
}

} // namespace render_graph_examples
