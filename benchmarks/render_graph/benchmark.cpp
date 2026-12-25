// The render graph's compile times (docs/render-design.md, R2): a frame of 200 passes like a renderer's (shadow cascades, a
// G-buffer, decals, light culling on the asynchronous compute queue, lighting, a bloom chain of mip levels, a long post chain,
// temporal history, uploads on the transfer queue) declared on the machine's GPU (Vulkan) and compiled:
//   cold:      every frame changes the topology (two variants in turn) on a graph keeping one plan (cached_plans 1), so every
//              frame compiles a plan;
//   cached:    the same topology every frame, so compile() finds the plan it made;
//   switching: the two variants in turn on a graph keeping several plans (the default), so compile() swaps in the other's.
// Prints the median and slowest of each (and of declaring the frame). With --check-targets, exits 1 when the median cold
// compile is 1 ms or more or the median cached or switching one 0.05 ms or more (docs/PERFORMANCE.md; judged in optimized builds
// only).
//
// gfx_render_graph_benchmark [--frames 200] [--passes 200] [--check-targets] [--device N] [--only-when-asked]
// Exit 77: no Vulkan device, or --only-when-asked without GFX_RUN_BENCHMARKS=1 in the environment.
#include <cstdlib>

import std;
import gfx;
import gfx.render_graph;

namespace
{

using namespace gfx;
using namespace gfx::render_graph;

constexpr double COLD_TARGET_MILLISECONDS = 1.0;
constexpr double CACHED_TARGET_MILLISECONDS = 0.05;
constexpr std::uint32_t SKIPPED_EXIT_CODE = 77;

struct Options
{
    std::uint32_t frames{200};
    std::uint32_t passes{200};
    bool check_targets{false};
    bool only_when_asked{false};
    std::optional<std::uint32_t> device{};
};

auto
parse_options(int argument_count,
              char** arguments) -> Options
{
    Options options{};
    for (int index = 1; index < argument_count; ++index)
    {
        const std::string_view argument = arguments[index];
        const auto value = [&]() -> std::uint32_t
        {
            if (index + 1 >= argument_count)
            {
                throw std::invalid_argument{std::format("{} needs a value", argument)};
            }
            return static_cast<std::uint32_t>(std::stoul(arguments[++index]));
        };
        if (argument == "--frames")
        {
            options.frames = std::max(1U, value());
        }
        else if (argument == "--passes")
        {
            options.passes = std::max(40U, value());
        }
        else if (argument == "--check-targets")
        {
            options.check_targets = true;
        }
        else if (argument == "--only-when-asked")
        {
            options.only_when_asked = true;
        }
        else if (argument == "--device")
        {
            options.device = value();
        }
        else
        {
            throw std::invalid_argument{std::format("unknown option '{}'", argument)};
        }
    }
    return options;
}

/// An execute callable that records nothing (the benchmark never executes).
constexpr auto NOTHING = [](PassContext&, auto&) {};

/// Declares a frame of @p passes passes; @p variant changes one pass's reads (another topology).
void
declare_frame(RenderGraph& graph,
              std::uint32_t passes,
              bool variant)
{
    const auto size = [](float scale) { return TextureSize::relative(scale); };
    std::uint32_t declared = 0;

    // Uploads on the transfer queue: 8 buffers.
    std::array<GraphBuffer, 8> uploads{};
    for (GraphBuffer& upload : uploads)
    {
        graph.add_async_transfer_pass(
            "upload",
            [&](PassBuilder& pass) { upload = pass.write(pass.create_buffer({.size = 65536, .debug_name = "upload"}), ResourceState::TRANSFER_DESTINATION); },
            NOTHING);
        ++declared;
    }

    // Four shadow cascades.
    std::array<GraphTexture, 4> cascades{};
    for (GraphTexture& cascade : cascades)
    {
        graph.add_raster_pass(
            "shadow cascade",
            [&](PassBuilder& pass)
            {
                pass.read(uploads[0], ResourceState::VERTEX_SHADER_STORAGE_READ);
                cascade = pass.create_texture({.format = Format::D32_SFLOAT,
                                               .size = TextureSize::absolute({.width = 2048, .height = 2048, .depth = 1}),
                                               .debug_name = "cascade"});
                cascade = pass.depth_attachment(cascade, Load::clear_depth(0.0F));
            },
            NOTHING);
        ++declared;
    }

    // The G-buffer.
    std::array<GraphTexture, 4> gbuffer{};
    GraphTexture depth{};
    graph.add_raster_pass(
        "g-buffer",
        [&](PassBuilder& pass)
        {
            for (std::uint32_t location = 0; location < gbuffer.size(); ++location)
            {
                pass.read(uploads[1 + location], ResourceState::VERTEX_SHADER_STORAGE_READ);
                gbuffer[location] = pass.color_attachment(
                    pass.create_texture({.format = location == 0 ? Format::R8G8B8A8_SRGB : Format::R16G16B16A16_SFLOAT, .size = size(1.0F), .debug_name = "g-buffer"}),
                    location, Load::clear({}));
            }
            depth = pass.depth_attachment(pass.create_texture({.format = Format::D32_SFLOAT, .size = size(1.0F), .debug_name = "depth"}),
                                          Load::clear_depth(0.0F));
        },
        NOTHING);
    ++declared;

    // Decals blended into the G-buffer.
    for (std::uint32_t decal = 0; decal < 16; ++decal)
    {
        graph.add_raster_pass(
            "decal",
            [&](PassBuilder& pass)
            {
                gbuffer[0] = pass.color_attachment(gbuffer[0], 0, Load::keep());
                pass.depth_attachment_read_only(depth);
            },
            NOTHING);
        ++declared;
    }

    // Light culling on the asynchronous compute queue.
    GraphBuffer lights{};
    graph.add_async_compute_pass(
        "light culling",
        [&](PassBuilder& pass)
        {
            pass.read(uploads[5], ResourceState::COMPUTE_SHADER_STORAGE_READ);
            lights = pass.write(pass.create_buffer({.size = 1 << 20, .debug_name = "light lists"}), ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
        },
        NOTHING);
    ++declared;

    // Lighting.
    GraphTexture color{};
    graph.add_compute_pass(
        "lighting",
        [&](PassBuilder& pass)
        {
            for (const GraphTexture texture : gbuffer)
            {
                pass.read(texture, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
            }
            pass.read(depth, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
            for (const GraphTexture cascade : cascades)
            {
                pass.read(cascade, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
            }
            pass.read(lights, ResourceState::COMPUTE_SHADER_STORAGE_READ);
            color = pass.write(pass.create_texture({.format = Format::R16G16B16A16_SFLOAT, .size = size(1.0F), .debug_name = "color"}),
                               ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
        },
        NOTHING);
    ++declared;

    // Temporal history.
    const History<GraphTexture> history = graph.history_texture("temporal", {.format = Format::R16G16B16A16_SFLOAT, .size = size(1.0F), .debug_name = "temporal"});
    graph.add_compute_pass(
        "temporal",
        [&](PassBuilder& pass)
        {
            pass.read(color, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
            if (history.previous_valid)
            {
                pass.read(history.previous, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
            }
            color = pass.write(history.current, ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
        },
        NOTHING);
    ++declared;

    // Bloom: 8 levels down, 7 up.
    constexpr std::uint32_t BLOOM_LEVELS = 8;
    GraphTexture bloom{};
    graph.add_compute_pass(
        "bloom prefilter",
        [&](PassBuilder& pass)
        {
            pass.read(color, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
            bloom = pass.create_texture({.format = Format::R16G16B16A16_SFLOAT, .size = size(0.5F), .mip_level_count = BLOOM_LEVELS, .debug_name = "bloom"});
            bloom = pass.write(bloom, ResourceState::COMPUTE_SHADER_STORAGE_WRITE, TextureRange::mip(0));
        },
        NOTHING);
    ++declared;
    for (std::uint32_t level = 1; level < BLOOM_LEVELS; ++level)
    {
        graph.add_compute_pass(
            "bloom down",
            [&](PassBuilder& pass)
            {
                pass.read(bloom, ResourceState::COMPUTE_SHADER_SAMPLED_READ, TextureRange::mip(level - 1));
                bloom = pass.write(bloom, ResourceState::COMPUTE_SHADER_STORAGE_WRITE, TextureRange::mip(level));
            },
            NOTHING);
        ++declared;
    }
    for (std::uint32_t level = BLOOM_LEVELS - 1; level > 0; --level)
    {
        graph.add_compute_pass(
            "bloom up",
            [&](PassBuilder& pass)
            {
                pass.read(bloom, ResourceState::COMPUTE_SHADER_SAMPLED_READ, TextureRange::mip(level));
                bloom = pass.read_write(bloom, ResourceState::COMPUTE_SHADER_STORAGE_READ_WRITE, TextureRange::mip(level - 1));
            },
            NOTHING);
        ++declared;
    }

    // The post chain: each pass reads the last one's output (and every eighth the bloom), until the pass count is reached.
    GraphTexture post = color;
    while (declared + 1 < passes)
    {
        const std::uint32_t index = declared;
        graph.add_compute_pass(
            "post",
            [&](PassBuilder& pass)
            {
                pass.read(post, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
                if (index % 8 == 0 || (variant && index == passes / 2 + 1))
                {
                    pass.read(bloom, ResourceState::COMPUTE_SHADER_SAMPLED_READ, TextureRange::mip(0));
                }
                post = pass.write(pass.create_texture({.format = index % 3 == 0 ? Format::R8G8B8A8_UNORM : Format::R16G16B16A16_SFLOAT,
                                                       .size = size(index % 5 == 0 ? 0.5F : 1.0F),
                                                       .debug_name = "post"}),
                                  ResourceState::COMPUTE_SHADER_STORAGE_WRITE);
            },
            NOTHING);
        ++declared;
    }

    // The output (kept: a side effect).
    graph.add_compute_pass(
        "output",
        [&](PassBuilder& pass)
        {
            pass.read(post, ResourceState::COMPUTE_SHADER_SAMPLED_READ);
            pass.side_effect();
        },
        NOTHING);
}

struct Summary
{
    double median{0.0};
    double slowest{0.0};
};

auto
summarize(std::vector<double> values) -> Summary
{
    if (values.empty())
    {
        return {};
    }
    std::ranges::sort(values);
    return {.median = values[values.size() / 2], .slowest = values.back()};
}

auto
run(const Options& options) -> int
{
    if (const char* asked = std::getenv("GFX_RUN_BENCHMARKS"); options.only_when_asked && (asked == nullptr || std::string_view{asked} != "1"))
    {
        std::println("Not asked (GFX_RUN_BENCHMARKS=1 runs it): skipped.");
        return SKIPPED_EXIT_CODE;
    }
    if (!std::ranges::contains(available_backends(), BackendKind::VULKAN))
    {
        std::println("No Vulkan: skipped.");
        return SKIPPED_EXIT_CODE;
    }
    std::unique_ptr<Instance> instance = create_instance(BackendKind::VULKAN, {.application_name = "gfx_render_graph_benchmark"});
    if (instance->physical_device_count() == 0)
    {
        std::println("No Vulkan device: skipped.");
        return SKIPPED_EXIT_CODE;
    }
    PhysicalDevice& physical = options.device.has_value() ? instance->physical_device(*options.device) : instance->select_physical_device();
    static constexpr std::array<QueueRequest, 3> QUEUES{
        QueueRequest{.type = QueueType::GRAPHICS, .count = 1, .priority = 1.0F},
        QueueRequest{.type = QueueType::COMPUTE, .count = 1, .priority = 1.0F},
        QueueRequest{.type = QueueType::TRANSFER, .count = 1, .priority = 1.0F},
    };
    std::unique_ptr<Device> device = physical.create_device({.queues = QUEUES, .debug_name = "benchmark device"});
    enum class Measured : std::uint8_t
    {
        COLD,
        CACHED,
        SWITCHING,
    };
    std::vector<double> declare_times;
    std::vector<double> cold_times;
    std::vector<double> cached_times;
    std::vector<double> switching_times;
    std::uint32_t compiled_passes = 0;
    std::uint32_t barriers = 0;
    for (const Measured measured : {Measured::COLD, Measured::CACHED, Measured::SWITCHING})
    {
        // Each measurement on its own graph: one plan kept for the cold compilations (every change compiles), several otherwise.
        RenderGraph graph{*device, {.cached_plans = measured == Measured::COLD ? 1U : DEFAULT_GRAPH_CACHED_PLANS, .debug_name = "benchmark graph"}};
        graph.set_reference_extent({.width = 2560, .height = 1440, .depth = 1});
        const bool alternating = measured != Measured::CACHED;
        std::uint64_t frame = 0;
        for (std::uint32_t index = 0; index < options.frames + 4; ++index)
        {
            graph.begin_frame(++frame);
            const auto start = std::chrono::steady_clock::now();
            declare_frame(graph, options.passes, alternating && index % 2 == 1);
            const auto declared = std::chrono::steady_clock::now();
            const std::uint64_t compilations = graph.statistics().compilations;
            (void)graph.compile();
            const auto compiled = std::chrono::steady_clock::now();
            if (index < 4)
            {
                continue; // the first frames make the history and, switching, each variant's plan with its previous version
            }
            const double milliseconds = std::chrono::duration<double, std::milli>(compiled - declared).count();
            const bool compiled_now = graph.statistics().compilations != compilations;
            const bool expected = measured == Measured::COLD;
            if (compiled_now != expected)
            {
                std::println(std::cerr, "frame {}: the plan was {} (expected {})", frame, compiled_now ? "compiled" : "cached", expected ? "a compilation" : "a cached plan");
                return 1;
            }
            switch (measured)
            {
                case Measured::COLD:
                    declare_times.push_back(std::chrono::duration<double, std::milli>(declared - start).count());
                    cold_times.push_back(milliseconds);
                    compiled_passes = graph.statistics().declared_passes - graph.statistics().culled_passes;
                    barriers = graph.statistics().barriers;
                    break;
                case Measured::CACHED:
                    cached_times.push_back(milliseconds);
                    break;
                case Measured::SWITCHING:
                    switching_times.push_back(milliseconds);
                    break;
            }
        }
    }

    const Summary declare = summarize(declare_times);
    const Summary cold = summarize(cold_times);
    const Summary cached = summarize(cached_times);
    const Summary switching = summarize(switching_times);
    std::println("Render graph of {} passes ({} kept, {} barriers) on '{}', {} frames each:", options.passes, compiled_passes, barriers,
                 physical.properties().name, options.frames);
    std::println("  declaring the frame:  median {:.4f} ms, slowest {:.4f} ms", declare.median, declare.slowest);
    std::println("  compiling (cold):     median {:.4f} ms, slowest {:.4f} ms (target < {} ms)", cold.median, cold.slowest, COLD_TARGET_MILLISECONDS);
    std::println("  compiling (cached):   median {:.4f} ms, slowest {:.4f} ms (target < {} ms)", cached.median, cached.slowest,
                 CACHED_TARGET_MILLISECONDS);
    std::println("  compiling (switching): median {:.4f} ms, slowest {:.4f} ms (target < {} ms)", switching.median, switching.slowest,
                 CACHED_TARGET_MILLISECONDS);
    if (!options.check_targets)
    {
        return 0;
    }
    if constexpr (DEBUG_BUILD)
    {
        std::println("Targets not judged: a Debug build.");
        return 0;
    }
    bool met = true;
    if (cold.median >= COLD_TARGET_MILLISECONDS)
    {
        std::println("MISSED: cold compile median {:.4f} ms >= {} ms", cold.median, COLD_TARGET_MILLISECONDS);
        met = false;
    }
    if (cached.median >= CACHED_TARGET_MILLISECONDS)
    {
        std::println("MISSED: cached compile median {:.4f} ms >= {} ms", cached.median, CACHED_TARGET_MILLISECONDS);
        met = false;
    }
    if (switching.median >= CACHED_TARGET_MILLISECONDS)
    {
        std::println("MISSED: switching compile median {:.4f} ms >= {} ms", switching.median, CACHED_TARGET_MILLISECONDS);
        met = false;
    }
    std::println("{}", met ? "Targets met." : "Targets missed.");
    return met ? 0 : 1;
}

} // namespace

auto
main(int argument_count,
     char** arguments) -> int
{
    try
    {
        return run(parse_options(argument_count, arguments));
    }
    catch (const std::exception& error)
    {
        std::println(std::cerr, "gfx_render_graph_benchmark: {}", error.what());
        return 1;
    }
}
