// The headless example of gfx: the graphics library on its own, without a window, a platform library or a swapchain.
//
// Conway's Game of Life runs on the GPU on a torus of GRID_WIDTH x GRID_HEIGHT cells, and the CPU checks every
// generation it reads back:
//   - each frame, the compute queue advances the cells GENERATIONS_PER_FRAME generations with a compute shader compiled
//     at build time (gfx_add_shaders): it reads one storage buffer and writes the other, both named by their bindless
//     indices in push constants (the example has no descriptor set of its own), with barriers between the dispatches;
//     it then copies the frame's last generation into the frame's snapshot buffer, releases the snapshot to the
//     transfer queue (a queue ownership transfer) and signals the compute timeline semaphore with the frame's number;
//   - the transfer queue (on a family of its own when the GPU has one) waits for that value, acquires the snapshot,
//     copies it into the frame's readback buffer (CPU-visible memory) and signals the frame on the FrameTimeline;
//   - the FrameTimeline lets the CPU record FRAMES_IN_FLIGHT frames ahead of the GPU, FrameCommandPools give each queue a
//     command pool per frame in flight, an Uploader stages the first generation; when a frame's buffers come round
//     again, the GPU has finished that frame and the CPU compares its cells with its own simulation, cell by cell.
// After the last frame, one more frame on the graphics queue acquires the last generation and draws it into an
// offscreen image with dynamic rendering (a full-screen triangle whose fragment shader reads the cells from the
// bindless table), then copies the image into a readback buffer: the CPU checks every pixel, and --image writes the
// picture as a PPM file.
//
// Usage: gfx_headless_example [--device <index>] [--frames <count>] [--validation] [--image <file.ppm>]
//   --device N     runs on physical device N (default: the most capable one)
//   --frames N     runs N frames (default 16), each advancing GENERATIONS_PER_FRAME generations
//   --validation   enables the Vulkan validation layers; the exit code is 1 if they report an error
//   --image FILE   writes the picture of the last generation as a binary PPM (P6) file
// Exit codes: 0 when every check passed; 1 on a difference from the CPU, a validation error or a gfx error; 2 for a
// bad command line; 77 when Vulkan is not available, or the physical device asked for does not exist or lacks gfx's
// core features (CTest reports the run as skipped).
import std;
import gfx;              // the graphics library: instance, devices, queues, resources, commands, frame helpers
import headless.shaders; // the example's shaders as SPIR-V, compiled at build time by gfx_add_shaders()

namespace
{

// ------------------------------------------------------------------------------------------------- settings

constexpr std::string_view TITLE = "gfx headless example";
constexpr std::uint32_t GRID_WIDTH = 256;  ///< Cells per row; the grid wraps around (a torus).
constexpr std::uint32_t GRID_HEIGHT = 160; ///< Rows.
constexpr std::uint32_t CELL_COUNT = GRID_WIDTH * GRID_HEIGHT;
constexpr std::uint64_t CELL_BYTES = std::uint64_t{CELL_COUNT} * sizeof(std::uint32_t); ///< A word per cell: 1 alive, 0 dead.
constexpr std::uint32_t GENERATIONS_PER_FRAME = 5; ///< Odd: a frame's last generation alternates between the two buffers.
constexpr std::uint32_t WORKGROUP_SIZE = 8;        ///< life.comp's workgroup side (8 x 8 invocations).
constexpr std::uint32_t FRAMES_IN_FLIGHT = 2;
constexpr std::uint64_t DEFAULT_FRAMES = 16;
constexpr std::uint32_t RANDOM_SEED = 2026;        ///< Seed of the first generation (std::mt19937's output is the same everywhere).
constexpr std::uint32_t PIXELS_PER_CELL = 3;       ///< Side of a cell's square in the picture.
constexpr gfx::Extent PICTURE_EXTENT{.width = GRID_WIDTH * PIXELS_PER_CELL, .height = GRID_HEIGHT * PIXELS_PER_CELL, .depth = 1};
constexpr gfx::Format PICTURE_FORMAT = gfx::Format::R8G8B8A8_UNORM;
constexpr int EXIT_SKIPPED = 77;                   ///< The CTest runs' SKIP_RETURN_CODE.

/// An RGBA8 color packed as the word a little-endian readback holds (red in the low byte), as unpackUnorm4x8() reads it.
[[nodiscard]] constexpr auto
rgba(std::uint32_t red,
     std::uint32_t green,
     std::uint32_t blue,
     std::uint32_t alpha) noexcept -> std::uint32_t
{
    return red | (green << 8U) | (blue << 16U) | (alpha << 24U);
}

constexpr std::uint32_t ALIVE_COLOR = rgba(255, 140, 26, 255); ///< Orange.
constexpr std::uint32_t DEAD_COLOR = rgba(16, 24, 48, 255);    ///< Dark blue.

/// life.comp's push constants.
struct LifePush
{
    std::uint32_t source = 0;      ///< Bindless index of the buffer holding the current generation.
    std::uint32_t destination = 0; ///< Bindless index of the buffer receiving the next generation.
    std::uint32_t width = 0;       ///< Cells per row.
    std::uint32_t height = 0;      ///< Rows.
};

/// picture.frag's push constants.
struct PicturePush
{
    std::uint32_t cells = 0;           ///< Bindless index of the buffer holding the generation drawn.
    std::uint32_t width = 0;           ///< Cells per row.
    std::uint32_t pixels_per_cell = 0; ///< Side of a cell's square, in pixels.
    std::uint32_t alive_color = 0;     ///< Packed RGBA8.
    std::uint32_t dead_color = 0;      ///< Packed RGBA8.
};

// Shaders without a layout of their own use the bindless pipeline layout and its push constants.
static_assert(sizeof(LifePush) <= gfx::BINDLESS_PUSH_CONSTANT_SIZE && sizeof(PicturePush) <= gfx::BINDLESS_PUSH_CONSTANT_SIZE);

/// What the command line asks for.
struct Options
{
    std::optional<std::size_t> physical_device{};
    std::uint64_t frames = DEFAULT_FRAMES;
    bool validation = false;
    std::optional<std::filesystem::path> image{};
};

/// The positive integer @p text spells, if it does.
auto
parse_count(std::string_view text) -> std::optional<std::uint64_t>
{
    std::uint64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size())
    {
        return std::nullopt;
    }
    return value;
}

/// The command line, or std::nullopt after printing the usage.
auto
parse_options(std::span<char* const> arguments) -> std::optional<Options>
{
    Options options;
    bool valid = true;
    for (std::size_t index = 1; index < arguments.size() && valid; ++index)
    {
        const std::string_view argument = arguments[index];
        const bool has_value = index + 1 < arguments.size();
        if (argument == "--device" && has_value)
        {
            const std::optional<std::uint64_t> device = parse_count(arguments[++index]);
            valid = device.has_value();
            options.physical_device = device;
        }
        else if (argument == "--frames" && has_value)
        {
            const std::optional<std::uint64_t> frames = parse_count(arguments[++index]);
            valid = frames.has_value() && *frames > 0;
            options.frames = frames.value_or(0);
        }
        else if (argument == "--validation")
        {
            options.validation = true;
        }
        else if (argument == "--image" && has_value)
        {
            options.image = std::filesystem::path{arguments[++index]};
        }
        else
        {
            valid = false;
        }
    }
    if (!valid)
    {
        std::println(std::cerr, "usage: gfx_headless_example [--device <index>] [--frames <count>] [--validation] [--image <file.ppm>]");
        return std::nullopt;
    }
    return options;
}

/// Counts the errors the validation layers report (from any thread).
class ValidationErrors
{
public:
    void report(const gfx::DebugMessage& message)
    {
        std::println(std::cerr, "[{} {}] {}", message.severity, message.type, message.text);
        if (message.severity == gfx::DebugMessageSeverity::CRITICAL)
        {
            m_count.fetch_add(1, std::memory_order_relaxed);
        }
    }

    [[nodiscard]] auto count() const noexcept -> std::uint32_t
    {
        return m_count.load(std::memory_order_relaxed);
    }

private:
    std::atomic<std::uint32_t> m_count{0};
};

// ------------------------------------------------------------------------------------------------- the CPU's simulation

/// Writes the generation after @p cells (@p width x @p height, row by row, a word per cell: 1 alive, 0 dead) into
/// @p next, as life.comp does: a live cell with two or three live neighbors lives on, a dead cell with exactly three
/// comes alive, every other cell is dead next (B3/S23); rows and columns wrap around.
constexpr void
advance(std::span<const std::uint32_t> cells,
        std::span<std::uint32_t> next,
        std::uint32_t width,
        std::uint32_t height) noexcept
{
    for (std::uint32_t y = 0; y < height; ++y)
    {
        for (std::uint32_t x = 0; x < width; ++x)
        {
            // The eight neighbors, across the edges where needed (counted as the shader counts them).
            std::uint32_t neighbors = 0;
            for (std::uint32_t row = height - 1; row <= height + 1; ++row)
            {
                for (std::uint32_t column = width - 1; column <= width + 1; ++column)
                {
                    if (row != height || column != width)
                    {
                        neighbors += cells[((y + row) % height) * width + (x + column) % width];
                    }
                }
            }
            const bool alive = cells[y * width + x] != 0;
            next[y * width + x] = neighbors == 3 || (alive && neighbors == 2) ? 1U : 0U;
        }
    }
}

/// A 6 x 6 grid with the cells at @p indices alive.
consteval auto
grid_of(std::initializer_list<std::uint32_t> indices) -> std::array<std::uint32_t, 36>
{
    std::array<std::uint32_t, 36> cells{};
    for (const std::uint32_t index : indices)
    {
        cells[index] = 1;
    }
    return cells;
}

/// A glider on a 6 x 6 torus after @p generations.
consteval auto
glider_after(std::uint32_t generations) -> std::array<std::uint32_t, 36>
{
    // . X . . . .
    // . . X . . .
    // X X X . . .
    std::array<std::uint32_t, 36> cells = grid_of({1, 8, 12, 13, 14});
    std::array<std::uint32_t, 36> next{};
    for (std::uint32_t generation = 0; generation < generations; ++generation)
    {
        advance(cells, next, 6, 6);
        cells = next;
    }
    return cells;
}

// The rule and the wrapping, checked at compile time: every four generations the glider moves one cell right and one
// down; after 24 it has crossed both edges of the torus and is back where it started.
static_assert(glider_after(4) == grid_of({8, 15, 19, 20, 21}));
static_assert(glider_after(24) == glider_after(0));

/// The first generation: about a third of the cells alive, from a fixed seed.
auto
first_generation() -> std::vector<std::uint32_t>
{
    std::mt19937 random{RANDOM_SEED};
    std::vector<std::uint32_t> cells(CELL_COUNT);
    std::ranges::generate(cells, [&random] { return random() % 3 == 0 ? 1U : 0U; });
    return cells;
}

/// Whether the cells the GPU computed for frame @p frame are the CPU's @p expected ones; prints the frame's
/// population, or the first difference.
auto
cells_match(std::uint64_t frame,
            std::span<const std::uint32_t> computed,
            std::span<const std::uint32_t> expected) -> bool
{
    const auto first_difference = std::ranges::mismatch(computed, expected).in1;
    if (first_difference == computed.end())
    {
        std::println("frame {:>3}: generation {:>4}, {:>5} cells alive, as the CPU computed", frame, frame * GENERATIONS_PER_FRAME,
                     std::ranges::count(expected, 1U));
        return true;
    }
    const auto index = static_cast<std::uint32_t>(first_difference - computed.begin());
    const auto differences = std::ranges::count_if(std::views::zip(computed, expected), [](const auto& pair)
    {
        return std::get<0>(pair) != std::get<1>(pair);
    });
    std::println(std::cerr, "frame {}: {} of {} cells differ from the CPU's; the first, cell ({}, {}), is {} instead of {}", frame,
                 differences, CELL_COUNT, index % GRID_WIDTH, index / GRID_WIDTH, computed[index], expected[index]);
    return false;
}

/// Whether every pixel of the picture (RGBA8 words, row by row) has the color of its cell in @p cells; prints the first
/// difference otherwise.
auto
picture_matches(std::span<const std::uint32_t> pixels,
                std::span<const std::uint32_t> cells) -> bool
{
    std::uint64_t differences = 0;
    for (std::uint32_t y = 0; y < PICTURE_EXTENT.height; ++y)
    {
        for (std::uint32_t x = 0; x < PICTURE_EXTENT.width; ++x)
        {
            const std::uint32_t expected = cells[(y / PIXELS_PER_CELL) * GRID_WIDTH + x / PIXELS_PER_CELL] != 0 ? ALIVE_COLOR : DEAD_COLOR;
            const std::uint32_t drawn = pixels[std::size_t{y} * PICTURE_EXTENT.width + x];
            if (drawn != expected && differences++ == 0)
            {
                std::println(std::cerr, "pixel ({}, {}) is {:#010x} instead of {:#010x}", x, y, drawn, expected);
            }
        }
    }
    if (differences != 0)
    {
        std::println(std::cerr, "{} pixels of the picture differ from the CPU's last generation", differences);
    }
    return differences == 0;
}

/// Writes @p pixels (RGBA8 words, red in the low byte, row by row) as a binary PPM picture; false if it cannot.
auto
write_ppm(const std::filesystem::path& path,
          std::span<const std::uint32_t> pixels,
          gfx::Extent extent) -> bool
{
    std::vector<char> bytes;
    bytes.reserve(pixels.size() * 3);
    for (const std::uint32_t pixel : pixels)
    {
        bytes.push_back(static_cast<char>(pixel & 0xFFU));
        bytes.push_back(static_cast<char>((pixel >> 8U) & 0xFFU));
        bytes.push_back(static_cast<char>((pixel >> 16U) & 0xFFU));
    }
    std::ofstream file{path, std::ios::binary};
    file << std::format("P6\n{} {}\n255\n", extent.width, extent.height);
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(file);
}

// ------------------------------------------------------------------------------------------------- synchronization

/// A buffer and the state its last use left it in, from which transition() derives the barrier its next use needs (as a
/// render graph derives barriers from the uses its passes declare).
struct TrackedBuffer
{
    std::unique_ptr<gfx::Buffer> buffer{};
    gfx::ResourceState state = gfx::ResourceState::UNDEFINED;
};

/// The barrier moving @p tracked into state @p next (which it records), or none when the buffer is read again as it was
/// last read. A change from one kind of read to another gets a barrier too: an earlier write made visible to the first
/// kind of read becomes visible to the second only through it.
[[nodiscard]] auto
transition(TrackedBuffer& tracked,
           gfx::ResourceState next) -> std::optional<gfx::BufferBarrier>
{
    const gfx::ResourceState previous = std::exchange(tracked.state, next);
    if (previous == next && !gfx::needs_barrier(previous, next, gfx::ResourceCategory::BUFFER))
    {
        return std::nullopt;
    }
    return gfx::buffer_barrier(tracked.buffer->handle(), previous, next);
}

/// Records the barriers among @p barriers that exist, in one batch.
template<gfx::QueueType Type>
void
record_barriers(gfx::Recorder<Type>& recorder,
                std::initializer_list<std::optional<gfx::BufferBarrier>> barriers)
{
    std::array<gfx::BufferBarrier, 4> batch{};
    std::size_t count = 0;
    for (const std::optional<gfx::BufferBarrier>& barrier : barriers)
    {
        if (barrier)
        {
            batch.at(count++) = *barrier;
        }
    }
    if (count != 0)
    {
        recorder.barrier({.buffer_barriers = std::span{batch}.first(count)});
    }
}

/// The two halves of a queue ownership transfer of a buffer.
struct OwnershipTransfer
{
    gfx::BufferBarrier release{}; ///< Recorded on the releasing queue, after the buffer's last use there.
    gfx::BufferBarrier acquire{}; ///< Recorded on the acquiring queue, before the buffer's first use there.
};

/// The ownership transfer of @p buffer, last used in state @p before on the queues of type @p from, to the queues of
/// type @p to, which use it next in state @p after. The acquiring submission waits on a semaphore the releasing one
/// signals. Between queues of one family (or one hardware queue), the backend records both halves as plain barriers and
/// the semaphore alone orders the two uses: the same code runs on GPUs with and without dedicated queue families.
[[nodiscard]] constexpr auto
ownership_transfer(gfx::BufferHandle buffer,
                   gfx::QueueType from,
                   gfx::ResourceState before,
                   gfx::QueueType to,
                   gfx::ResourceState after) noexcept -> OwnershipTransfer
{
    // The release makes the last use's writes available; its destination half is ignored.
    gfx::BufferBarrier release = gfx::buffer_barrier(buffer, before, after);
    release.destination_stages = gfx::PipelineStage::NONE;
    release.destination_access = gfx::MemoryAccess::NONE;
    release.source_queue = from;
    release.destination_queue = to;

    // The acquire makes them visible to the next use; its source half is ignored.
    gfx::BufferBarrier acquire = gfx::buffer_barrier(buffer, before, after);
    acquire.source_stages = gfx::PipelineStage::NONE;
    acquire.source_access = gfx::MemoryAccess::NONE;
    acquire.source_queue = from;
    acquire.destination_queue = to;
    return {.release = release, .acquire = acquire};
}

/// What one frame in flight owns.
struct FrameSlot
{
    std::unique_ptr<gfx::Buffer> snapshot{}; ///< Device-local copy of the frame's last generation (compute to transfer).
    std::unique_ptr<gfx::Buffer> readback{}; ///< CPU-visible copy the transfer queue writes (HOST_READBACK).
    std::vector<std::uint32_t> expected{};   ///< The CPU's simulation of the frame's last generation.
    std::uint64_t frame = 0;                 ///< Frame whose cells it holds, not checked yet (0: none).
};

// ------------------------------------------------------------------------------------------------- the example

/// Runs the example; returns the exit code.
auto
run(const Options& options) -> int
{
    // ---------------------------------------------------------------------------------- the GPU

    // Vulkan, when the machine has it.
    const gfx::BackendAvailability availability = gfx::backend_availability(gfx::BackendKind::VULKAN);
    if (!availability.available)
    {
        std::println("Vulkan is not available: {}", availability.reason);
        return EXIT_SKIPPED;
    }

    // An instance, with the validation layers on request.
    ValidationErrors validation_errors;
    const gfx::InstanceDescription instance_description{
        .application_name = TITLE,
        .enable_validation = options.validation,
        .debug_message_severities = gfx::DebugMessageSeverity::WARNING | gfx::DebugMessageSeverity::CRITICAL,
        .debug_callback = [&validation_errors](const gfx::DebugMessage& message) { validation_errors.report(message); },
    };
    const std::unique_ptr<gfx::Instance> instance = gfx::create_instance(gfx::BackendKind::VULKAN, instance_description);

    // The physical device asked for, or the most capable one with gfx's core features.
    if (options.physical_device && *options.physical_device >= instance->physical_device_count())
    {
        std::println("physical device {} does not exist: this machine has {}", *options.physical_device, instance->physical_device_count());
        return EXIT_SKIPPED;
    }
    gfx::PhysicalDevice& physical_device =
        options.physical_device ? instance->physical_device(*options.physical_device) : instance->select_physical_device();
    if (const std::vector<gfx::DeviceFeature> missing = physical_device.missing_core_features(); !missing.empty())
    {
        std::println("'{}' lacks {} of gfx's core features, the first {}", physical_device.properties().name, missing.size(), missing.front());
        return EXIT_SKIPPED;
    }

    // A device with a graphics, a compute and a transfer queue: the backend puts each on a family of its own when the
    // GPU has one, else they share a family (or a single hardware queue).
    static constexpr std::array QUEUES{
        gfx::QueueRequest{.type = gfx::QueueType::GRAPHICS, .count = 1, .priority = 1.0F},
        gfx::QueueRequest{.type = gfx::QueueType::COMPUTE, .count = 1, .priority = 1.0F},
        gfx::QueueRequest{.type = gfx::QueueType::TRANSFER, .count = 1, .priority = 1.0F},
    };
    const std::unique_ptr<gfx::Device> device = physical_device.create_device({.queues = QUEUES, .debug_name = "headless device"});
    gfx::Queue& graphics_queue = device->queue(gfx::QueueType::GRAPHICS);
    gfx::Queue& compute_queue = device->queue(gfx::QueueType::COMPUTE);
    gfx::Queue& transfer_queue = device->queue(gfx::QueueType::TRANSFER);
    std::println("'{}' ({}): queue families: graphics {}, compute {}, transfer {}", physical_device.properties().name,
                 physical_device.properties().type, graphics_queue.family_index(), compute_queue.family_index(),
                 transfer_queue.family_index());

    // ---------------------------------------------------------------------------------- resources

    // The pipelines, from shaders compiled to SPIR-V at build time. Without a layout of their own they use the bindless
    // pipeline layout: their buffers are named by bindless index in push constants. The backend checks each shader's
    // reflected layout against the pipeline's when it creates the pipeline.
    const std::unique_ptr<gfx::ShaderModule> life_shader = device->create_shader_module(headless::shaders::life_comp);
    const std::unique_ptr<gfx::ComputePipeline> life_pipeline =
        device->create_compute_pipeline({.shader = life_shader->handle(), .debug_name = "life"});
    const std::unique_ptr<gfx::ShaderModule> picture_vertex = device->create_shader_module(headless::shaders::picture_vert);
    const std::unique_ptr<gfx::ShaderModule> picture_fragment = device->create_shader_module(headless::shaders::picture_frag);
    static constexpr std::array PICTURE_FORMATS{PICTURE_FORMAT};
    const std::unique_ptr<gfx::GraphicsPipeline> picture_pipeline = device->create_graphics_pipeline({
        .vertex_shader = picture_vertex->handle(),
        .fragment_shader = picture_fragment->handle(),
        .color_formats = PICTURE_FORMATS,
        .state = {.rasterization = {.cull_mode = gfx::CullMode::NONE}, .debug_name = "picture"},
    });

    // The cells: two device-local storage buffers in the bindless table; each generation is read from one and the next
    // written into the other.
    std::array<TrackedBuffer, 2> cells{};
    for (std::size_t index = 0; index < cells.size(); ++index)
    {
        const std::string name = std::format("cells {}", index);
        cells[index].buffer = device->create_buffer({
            .size = CELL_BYTES,
            .usage = gfx::BufferUsage::STORAGE | gfx::BufferUsage::TRANSFER_SOURCE | gfx::BufferUsage::TRANSFER_DESTINATION,
            .debug_name = name,
        });
    }

    // Per frame in flight: the snapshot (which lets the compute queue go on with the next frame while the transfer
    // queue copies this one) and the readback buffer.
    std::array<FrameSlot, FRAMES_IN_FLIGHT> slots{};
    for (std::size_t index = 0; index < slots.size(); ++index)
    {
        const std::string snapshot_name = std::format("snapshot {}", index);
        slots[index].snapshot = device->create_buffer({
            .size = CELL_BYTES,
            .usage = gfx::BufferUsage::TRANSFER_SOURCE | gfx::BufferUsage::TRANSFER_DESTINATION,
            .debug_name = snapshot_name,
        });
        const std::string readback_name = std::format("readback {}", index);
        slots[index].readback = device->create_buffer({
            .size = CELL_BYTES,
            .usage = gfx::BufferUsage::TRANSFER_DESTINATION,
            .location = gfx::MemoryLocation::HOST_READBACK,
            .debug_name = readback_name,
        });
    }

    // The picture: an offscreen color image, its view, and the buffer it is read back into.
    const std::unique_ptr<gfx::Image> picture = device->create_image({
        .format = PICTURE_FORMAT,
        .extent = PICTURE_EXTENT,
        .usage = gfx::ImageUsage::COLOR_ATTACHMENT | gfx::ImageUsage::TRANSFER_SOURCE,
        .debug_name = "picture",
    });
    const std::unique_ptr<gfx::ImageView> picture_view = device->create_image_view({.image = picture->handle(), .debug_name = "picture view"});
    const std::unique_ptr<gfx::Buffer> picture_readback = device->create_buffer({
        .size = std::uint64_t{PICTURE_EXTENT.width} * PICTURE_EXTENT.height * sizeof(std::uint32_t),
        .usage = gfx::BufferUsage::TRANSFER_DESTINATION,
        .location = gfx::MemoryLocation::HOST_READBACK,
        .debug_name = "picture readback",
    });

    // Frame pacing: frame N signals N on the frame timeline once the transfer queue copied its cells (the graphics
    // queue, for the picture's frame); each queue records into a command pool per frame in flight; the Uploader stages
    // the first generation. The compute timeline reaches N once the compute queue finished frame N's generations.
    gfx::FrameTimeline timeline{*device, FRAMES_IN_FLIGHT};
    gfx::FrameCommandPools compute_pools{*device, {.queue_type = gfx::QueueType::COMPUTE, .debug_name = "compute commands"},
                                         timeline.timeline(), FRAMES_IN_FLIGHT};
    gfx::FrameCommandPools transfer_pools{*device, {.queue_type = gfx::QueueType::TRANSFER, .debug_name = "transfer commands"},
                                          timeline.timeline(), FRAMES_IN_FLIGHT};
    gfx::FrameCommandPools graphics_pools{*device, {.queue_type = gfx::QueueType::GRAPHICS, .debug_name = "graphics commands"},
                                          timeline.timeline(), FRAMES_IN_FLIGHT};
    gfx::Uploader uploader{*device, CELL_BYTES, FRAMES_IN_FLIGHT};
    const std::unique_ptr<gfx::TimelineSemaphore> compute_timeline =
        device->create_timeline_semaphore({.initial_value = 0, .debug_name = "compute timeline"});

    // ---------------------------------------------------------------------------------- the checks

    // The CPU's simulation runs as the frames are recorded; each frame's slot keeps the generation the GPU should leave
    // in its readback buffer, compared once the frame timeline shows the GPU finished that frame.
    const std::vector<std::uint32_t> first = first_generation();
    std::vector<std::uint32_t> simulated = first;
    std::vector<std::uint32_t> scratch(CELL_COUNT);
    std::uint64_t frames_checked = 0;
    bool every_frame_matches = true;
    const auto check = [&](FrameSlot& slot)
    {
        // The GPU finished the slot's frame (the frame timeline passed it): its cells are in the readback buffer.
        if (slot.frame == 0)
        {
            return;
        }
        slot.readback->invalidate_mapped_range();
        const std::span<const std::uint32_t> computed = slot.readback->mapped_elements<std::uint32_t>().first(CELL_COUNT);
        every_frame_matches = cells_match(slot.frame, computed, slot.expected) && every_frame_matches;
        ++frames_checked;
        slot.frame = 0;
    };

    // ---------------------------------------------------------------------------------- the frames

    static constexpr std::array CELL_COPY{gfx::BufferCopyRegion{.size = CELL_BYTES}};
    std::uint64_t generation = 0;
    OwnershipTransfer picture_handoff{};
    for (std::uint64_t index = 0; index < options.frames; ++index)
    {
        // Pace: wait until the GPU finished the frame that last used this frame's pools and buffers, then check that
        // frame's cells.
        const std::uint64_t frame = timeline.begin_frame();
        compute_pools.begin_frame(frame);
        transfer_pools.begin_frame(frame);
        uploader.begin_frame(frame);
        FrameSlot& slot = slots[frame % FRAMES_IN_FLIGHT];
        check(slot);
        const bool last_frame = index + 1 == options.frames;

        // The CPU's simulation of this frame's generations.
        for (std::uint32_t step = 0; step < GENERATIONS_PER_FRAME; ++step)
        {
            advance(simulated, scratch, GRID_WIDTH, GRID_HEIGHT);
            std::swap(simulated, scratch);
        }
        slot.expected = simulated;
        slot.frame = frame;

        // The snapshot goes from the compute queue, which writes it, to the transfer queue, which reads it.
        const OwnershipTransfer handoff = ownership_transfer(slot.snapshot->handle(), gfx::QueueType::COMPUTE,
                                                             gfx::ResourceState::TRANSFER_DESTINATION, gfx::QueueType::TRANSFER,
                                                             gfx::ResourceState::TRANSFER_SOURCE);

        // Compute: the frame's generations, then its last generation copied into the snapshot and released to the
        // transfer queue (and, in the last frame, the cells released to the graphics queue, which draws them).
        gfx::CommandBuffer& compute_commands = compute_pools.command_buffer();
        {
            gfx::ComputeRecorder recorder{compute_commands};
            recorder.begin_debug_label("generations");
            if (frame == 1)
            {
                // The first generation, staged by the Uploader (barriers included).
                uploader.upload_buffer(recorder, cells[0].buffer->handle(), 0, first, gfx::ResourceState::UNDEFINED,
                                       gfx::ResourceState::COMPUTE_SHADER_STORAGE_READ);
                cells[0].state = gfx::ResourceState::COMPUTE_SHADER_STORAGE_READ;
            }
            recorder.bind_pipeline(life_pipeline->handle());
            for (std::uint32_t step = 0; step < GENERATIONS_PER_FRAME; ++step, ++generation)
            {
                // Generation g is read from buffer g % 2, generation g + 1 written into the other.
                TrackedBuffer& source = cells[generation % 2];
                TrackedBuffer& destination = cells[(generation + 1) % 2];
                record_barriers(recorder, {transition(source, gfx::ResourceState::COMPUTE_SHADER_STORAGE_READ),
                                           transition(destination, gfx::ResourceState::COMPUTE_SHADER_STORAGE_WRITE)});
                recorder.push_constants(LifePush{
                    .source = source.buffer->bindless_index().value(),
                    .destination = destination.buffer->bindless_index().value(),
                    .width = GRID_WIDTH,
                    .height = GRID_HEIGHT,
                });
                recorder.dispatch((GRID_WIDTH + WORKGROUP_SIZE - 1) / WORKGROUP_SIZE, (GRID_HEIGHT + WORKGROUP_SIZE - 1) / WORKGROUP_SIZE);
            }
            recorder.end_debug_label();

            // The snapshot, handed to the transfer queue.
            TrackedBuffer& newest = cells[generation % 2];
            record_barriers(recorder, {transition(newest, gfx::ResourceState::TRANSFER_SOURCE)});
            recorder.copy_buffer(newest.buffer->handle(), slot.snapshot->handle(), CELL_COPY);
            std::optional<gfx::BufferBarrier> picture_release{};
            if (last_frame)
            {
                picture_handoff = ownership_transfer(newest.buffer->handle(), gfx::QueueType::COMPUTE, gfx::ResourceState::TRANSFER_SOURCE,
                                                     gfx::QueueType::GRAPHICS, gfx::ResourceState::FRAGMENT_SHADER_STORAGE_READ);
                picture_release = picture_handoff.release;
            }
            record_barriers(recorder, {handoff.release, picture_release});
        }

        // Transfer: the snapshot, acquired, copied into the readback buffer for the CPU.
        gfx::CommandBuffer& transfer_commands = transfer_pools.command_buffer();
        {
            gfx::TransferRecorder recorder{transfer_commands};
            record_barriers(recorder, {handoff.acquire});
            recorder.copy_buffer(slot.snapshot->handle(), slot.readback->handle(), CELL_COPY);
            record_barriers(recorder, {gfx::buffer_barrier(slot.readback->handle(), gfx::ResourceState::TRANSFER_DESTINATION,
                                                           gfx::ResourceState::HOST_READ)});
        }

        // Compute first, signaling the compute timeline; then transfer, waiting for that value and signaling the frame.
        // (Submitting a signal before the work that waits for it is safe even when every queue runs on one hardware queue.)
        const std::array compute_buffers{compute_commands.handle()};
        const std::array compute_signals{gfx::TimelineSemaphoreSignal{.semaphore = compute_timeline->handle(), .value = frame}};
        const std::array compute_batches{gfx::SubmitDescription{.command_buffers = compute_buffers, .timeline_signals = compute_signals}};
        compute_queue.submit(compute_batches);
        const std::array transfer_buffers{transfer_commands.handle()};
        const std::array transfer_waits{gfx::TimelineSemaphoreWait{
            .semaphore = compute_timeline->handle(), .value = frame, .stages = gfx::PipelineStage::TRANSFER}};
        const std::array transfer_signals{timeline.frame_signal()};
        const std::array transfer_batches{gfx::SubmitDescription{
            .command_buffers = transfer_buffers, .timeline_waits = transfer_waits, .timeline_signals = transfer_signals}};
        transfer_queue.submit(transfer_batches);
    }

    // ---------------------------------------------------------------------------------- the picture

    // One more frame, on the graphics queue: the last generation, acquired from the compute queue, drawn into the
    // offscreen image, which is then copied into CPU-visible memory.
    const std::uint64_t picture_frame = timeline.begin_frame();
    graphics_pools.begin_frame(picture_frame);
    check(slots[picture_frame % FRAMES_IN_FLIGHT]);
    gfx::CommandBuffer& graphics_commands = graphics_pools.command_buffer();
    {
        gfx::GraphicsRecorder recorder{graphics_commands};
        const std::array acquire{picture_handoff.acquire};
        const std::array to_attachment{
            gfx::image_barrier(picture->handle(), gfx::ResourceState::UNDEFINED, gfx::ResourceState::COLOR_ATTACHMENT_WRITE)};
        recorder.barrier({.buffer_barriers = acquire, .image_barriers = to_attachment});
        {
            // Dynamic rendering: no render pass or framebuffer objects, just the attachments of the pass.
            const std::array attachments{gfx::ColorAttachment{.view = picture_view->handle()}};
            gfx::RenderingScope scope = recorder.begin_rendering({
                .area = {.width = PICTURE_EXTENT.width, .height = PICTURE_EXTENT.height},
                .color_attachments = attachments,
                .debug_name = "picture",
            });
            scope.set_viewport({.width = static_cast<float>(PICTURE_EXTENT.width), .height = static_cast<float>(PICTURE_EXTENT.height)});
            scope.set_scissor({.width = PICTURE_EXTENT.width, .height = PICTURE_EXTENT.height});
            scope.bind_pipeline(picture_pipeline->handle());
            scope.push_constants(PicturePush{
                .cells = cells[generation % 2].buffer->bindless_index().value(),
                .width = GRID_WIDTH,
                .pixels_per_cell = PIXELS_PER_CELL,
                .alive_color = ALIVE_COLOR,
                .dead_color = DEAD_COLOR,
            });
            scope.draw({.vertex_count = 3});
        }
        const std::array to_copy{
            gfx::image_barrier(picture->handle(), gfx::ResourceState::COLOR_ATTACHMENT_WRITE, gfx::ResourceState::TRANSFER_SOURCE)};
        recorder.barrier({.image_barriers = to_copy});
        const std::array regions{gfx::BufferImageCopyRegion{.image_extent = PICTURE_EXTENT}};
        recorder.copy_image_to_buffer(picture->handle(), gfx::ImageLayout::TRANSFER_SOURCE, picture_readback->handle(), regions);
        const std::array to_host{
            gfx::buffer_barrier(picture_readback->handle(), gfx::ResourceState::TRANSFER_DESTINATION, gfx::ResourceState::HOST_READ)};
        recorder.barrier({.buffer_barriers = to_host});
    }
    const std::array graphics_buffers{graphics_commands.handle()};
    const std::array graphics_waits{gfx::TimelineSemaphoreWait{
        .semaphore = compute_timeline->handle(), .value = options.frames, .stages = gfx::PipelineStage::FRAGMENT_SHADER}};
    const std::array graphics_signals{timeline.frame_signal()};
    const std::array graphics_batches{gfx::SubmitDescription{
        .command_buffers = graphics_buffers, .timeline_waits = graphics_waits, .timeline_signals = graphics_signals}};
    graphics_queue.submit(graphics_batches);

    // The GPU's last work, then the last checks: the frames still in flight, the picture.
    timeline.wait_idle();
    for (std::uint64_t frame = picture_frame - FRAMES_IN_FLIGHT + 1; frame < picture_frame; ++frame)
    {
        check(slots[frame % FRAMES_IN_FLIGHT]);
    }
    picture_readback->invalidate_mapped_range();
    const std::span<const std::uint32_t> pixels =
        picture_readback->mapped_elements<std::uint32_t>().first(std::size_t{PICTURE_EXTENT.width} * PICTURE_EXTENT.height);
    const bool picture_correct = picture_matches(pixels, simulated);
    bool image_written = true;
    if (options.image)
    {
        image_written = write_ppm(*options.image, pixels, PICTURE_EXTENT);
        std::println(image_written ? std::cout : std::cerr, "{} {}", image_written ? "picture written to" : "could not write",
                     options.image->string());
    }

    // Every object is released below; the device first finishes the work it still holds.
    device->wait_idle();
    std::println("{} frames ({} generations) read back and {} as the CPU computed them; the {}x{} picture {}; {} validation errors",
                 frames_checked, generation, every_frame_matches ? "all" : "NOT all", PICTURE_EXTENT.width, PICTURE_EXTENT.height,
                 picture_correct ? "matches" : "does NOT match", validation_errors.count());
    const bool passed = every_frame_matches && frames_checked == options.frames && picture_correct && image_written &&
                        validation_errors.count() == 0;
    return passed ? 0 : 1;
}

} // namespace

int
main(int argument_count,
     char** arguments)
{
    // Every gfx error says which backend failed, in which operation, why, and what to do instead.
    try
    {
        const std::optional<Options> options = parse_options(std::span{arguments, static_cast<std::size_t>(argument_count)});
        return options ? run(*options) : 2;
    }
    catch (const gfx::Error& error)
    {
        std::println(std::cerr, "{}", error.what());
        return 1;
    }
}
