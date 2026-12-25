/// @file descriptions.cppm
/// @brief What the application tells the render graph: resource descriptions, subresource ranges, attachment loads,
///        imported resources, options.
export module gfx.render_graph:descriptions;

import std;
import gfx.enums;
import gfx.handles;
import gfx.interface;
import gfx.core.jobs;
import gfx.render_graph.enums;
import gfx.render_graph.handles;

export namespace gfx::render_graph
{

/// @brief A texture's extent: absolute, or a scale of the graph's reference extent (RenderGraph::set_reference_extent()).
struct TextureSize
{
    TextureSizeKind kind = TextureSizeKind::SCALED; ///< How the extent is given.
    Extent extent{};                                  ///< The extent (IN_TEXELS).
    float scale = 1.0F;                               ///< The scale of the reference extent (SCALED).

    /// @brief An extent in texels.
    [[nodiscard]] static constexpr auto absolute(Extent extent) noexcept -> TextureSize
    {
        return {.kind = TextureSizeKind::IN_TEXELS, .extent = extent, .scale = 1.0F};
    }

    /// @brief An extent in texels (2D).
    [[nodiscard]] static constexpr auto absolute(std::uint32_t width, std::uint32_t height) noexcept -> TextureSize
    {
        return absolute(Extent{.width = width, .height = height, .depth = 1});
    }

    /// @brief A scale of the reference extent (1 = the reference extent).
    [[nodiscard]] static constexpr auto relative(float scale = 1.0F) noexcept -> TextureSize
    {
        return {.kind = TextureSizeKind::SCALED, .extent = {}, .scale = scale};
    }

    /// @brief The extent for a reference extent of @p reference (relative sizes round to the nearest texel, at least 1).
    [[nodiscard]] constexpr auto resolve(Extent reference) const noexcept -> Extent
    {
        if (kind == TextureSizeKind::IN_TEXELS)
        {
            return extent;
        }
        const auto scaled = [this](std::uint32_t value)
        {
            const float texels = static_cast<float>(value) * scale + 0.5F;
            return std::max(1U, static_cast<std::uint32_t>(texels));
        };
        return {.width = scaled(reference.width), .height = scaled(reference.height), .depth = 1};
    }

    constexpr bool operator==(const TextureSize&) const = default;
};

/// @brief How to create a transient (or history) texture. Its usage is the union of the accesses the passes declare.
struct GraphTextureDescription
{
    ImageDimension dimension = ImageDimension::TWO_DIMENSIONAL; ///< 1D, 2D or 3D.
    Format format = Format::UNDEFINED;                          ///< Texel format.
    TextureSize size{};                                         ///< Extent of mip level 0.
    std::uint32_t mip_level_count = 1;                          ///< Mip levels.
    std::uint32_t array_layer_count = 1;                        ///< Array layers (6 per cube).
    SampleCount samples = SampleCount::ONE;                     ///< Samples per texel.
    ImageCreationOption options = ImageCreationOption::NONE;    ///< Cube compatibility, mutable format (ALIASED is the graph's).
    std::string_view debug_name{};                              ///< Name in errors, dumps and debugging tools.

    constexpr bool operator==(const GraphTextureDescription&) const = default;
};

/// @brief How to create a transient (or history) buffer. Its usage is the union of the accesses the passes declare.
struct GraphBufferDescription
{
    std::uint64_t size = 0;                                 ///< Bytes.
    MemoryLocation location = MemoryLocation::DEVICE_LOCAL; ///< Where its memory lives (only DEVICE_LOCAL buffers alias).
    std::string_view debug_name{};                          ///< Name in errors, dumps and debugging tools.

    constexpr bool operator==(const GraphBufferDescription&) const = default;
};

/// @brief How to create a transient acceleration structure (built by a pass of the frame).
struct GraphAccelerationStructureDescription
{
    AccelerationStructureType type = AccelerationStructureType::TOP_LEVEL; ///< Top or bottom level.
    std::uint64_t size = 0;                                                ///< Bytes (Device::acceleration_structure_build_sizes()).
    std::string_view debug_name{};                                         ///< Name in errors, dumps and debugging tools.
};

/// @brief Mip levels and array layers of a texture an access concerns.
struct TextureRange
{
    std::uint32_t base_mip_level = 0;                         ///< First mip level.
    std::uint32_t mip_level_count = REMAINING_MIP_LEVELS;     ///< Mip levels (REMAINING_MIP_LEVELS: to the last).
    std::uint32_t base_array_layer = 0;                       ///< First array layer.
    std::uint32_t array_layer_count = REMAINING_ARRAY_LAYERS; ///< Array layers (REMAINING_ARRAY_LAYERS: to the last).

    /// @brief Every subresource.
    [[nodiscard]] static constexpr auto all() noexcept -> TextureRange
    {
        return {};
    }

    /// @brief One mip level, every layer.
    [[nodiscard]] static constexpr auto mip(std::uint32_t level) noexcept -> TextureRange
    {
        return {.base_mip_level = level, .mip_level_count = 1, .base_array_layer = 0, .array_layer_count = REMAINING_ARRAY_LAYERS};
    }

    /// @brief Mip levels [first, first + count), every layer.
    [[nodiscard]] static constexpr auto mips(std::uint32_t first, std::uint32_t count) noexcept -> TextureRange
    {
        return {.base_mip_level = first, .mip_level_count = count, .base_array_layer = 0, .array_layer_count = REMAINING_ARRAY_LAYERS};
    }

    /// @brief One array layer, every mip level.
    [[nodiscard]] static constexpr auto layer(std::uint32_t layer) noexcept -> TextureRange
    {
        return {.base_mip_level = 0, .mip_level_count = REMAINING_MIP_LEVELS, .base_array_layer = layer, .array_layer_count = 1};
    }

    /// @brief One mip level of one array layer.
    [[nodiscard]] static constexpr auto subresource(std::uint32_t level, std::uint32_t layer) noexcept -> TextureRange
    {
        return {.base_mip_level = level, .mip_level_count = 1, .base_array_layer = layer, .array_layer_count = 1};
    }

    /// @brief This range with REMAINING_* replaced by the counts of a texture of @p mip_levels levels and @p layers layers.
    [[nodiscard]] constexpr auto resolved(std::uint32_t mip_levels, std::uint32_t layers) const noexcept -> TextureRange
    {
        TextureRange range = *this;
        if (range.mip_level_count == REMAINING_MIP_LEVELS)
        {
            range.mip_level_count = base_mip_level < mip_levels ? mip_levels - base_mip_level : 0;
        }
        if (range.array_layer_count == REMAINING_ARRAY_LAYERS)
        {
            range.array_layer_count = base_array_layer < layers ? layers - base_array_layer : 0;
        }
        return range;
    }

    /// @brief Whether two resolved ranges share a subresource.
    [[nodiscard]] constexpr auto overlaps(const TextureRange& other) const noexcept -> bool
    {
        return base_mip_level < other.base_mip_level + other.mip_level_count && other.base_mip_level < base_mip_level + mip_level_count &&
               base_array_layer < other.base_array_layer + other.array_layer_count &&
               other.base_array_layer < base_array_layer + array_layer_count;
    }

    constexpr bool operator==(const TextureRange&) const = default;
};

/// @brief Bytes of a buffer an access concerns.
struct BufferRange
{
    std::uint64_t offset = 0;       ///< First byte.
    std::uint64_t size = WHOLE_SIZE;///< Bytes (WHOLE_SIZE: to the end).

    /// @brief The whole buffer.
    [[nodiscard]] static constexpr auto whole() noexcept -> BufferRange
    {
        return {};
    }

    constexpr bool operator==(const BufferRange&) const = default;
};

/// @brief An attachment's contents at the start of a rendering pass.
struct Load
{
    LoadKind kind = LoadKind::DISCARD;          ///< Kept, cleared or undefined.
    std::array<float, 4> color{0.0F, 0.0F, 0.0F, 0.0F}; ///< Clear color (CLEAR, color attachments).
    float depth = 0.0F;                         ///< Clear depth (CLEAR, depth attachments; 0 is far with reversed depth).
    std::uint32_t stencil = 0;                  ///< Clear stencil (CLEAR, depth/stencil attachments).

    /// @brief The previous contents are kept (a read and write access).
    [[nodiscard]] static constexpr auto keep() noexcept -> Load
    {
        return {.kind = LoadKind::KEEP, .color = {}, .depth = 0.0F, .stencil = 0};
    }

    /// @brief The attachment is cleared to @p color.
    [[nodiscard]] static constexpr auto clear(std::array<float, 4> color) noexcept -> Load
    {
        return {.kind = LoadKind::CLEAR, .color = color, .depth = 0.0F, .stencil = 0};
    }

    /// @brief The depth/stencil attachment is cleared to @p depth and @p stencil.
    [[nodiscard]] static constexpr auto clear_depth(float depth, std::uint32_t stencil = 0) noexcept -> Load
    {
        return {.kind = LoadKind::CLEAR, .color = {}, .depth = depth, .stencil = stencil};
    }

    /// @brief The previous contents are not needed: every pixel will be written.
    [[nodiscard]] static constexpr auto discard() noexcept -> Load
    {
        return {};
    }

    constexpr bool operator==(const Load&) const = default;
};

/// @brief A texture the application owns, imported for a frame.
struct ImportedTexture
{
    ImageHandle image{};                                     ///< The image.
    ImageViewHandle view{};                                  ///< A view of every subresource (null: the graph makes views).
    ImageDimension dimension = ImageDimension::TWO_DIMENSIONAL; ///< 1D, 2D or 3D.
    Format format = Format::UNDEFINED;                       ///< Its format.
    Extent extent{};                                         ///< Extent of mip level 0.
    std::uint32_t mip_level_count = 1;                       ///< Mip levels.
    std::uint32_t array_layer_count = 1;                     ///< Array layers.
    SampleCount samples = SampleCount::ONE;                  ///< Samples per texel.
    ImageUsage usage = ImageUsage::NONE;                     ///< Its usage (the accesses must need no more).
    SharingMode sharing = SharingMode::EXCLUSIVE;            ///< How it was created (CONCURRENT: no ownership transfers).
    SampledImageIndex sampled_index{};                       ///< Its bindless sampled index, when it has one.
    ResourceState initial_state = ResourceState::UNDEFINED;  ///< Its state when the frame starts.
    ResourceState final_state = ResourceState::UNDEFINED;    ///< The state it must be left in (UNDEFINED: wherever its last access left it).
    PassQueue initial_queue = PassQueue::GRAPHICS;           ///< The queue owning it when the frame starts.
    PassQueue final_queue = PassQueue::GRAPHICS;             ///< The queue it must be left to.
    SemaphoreHandle wait{};                                  ///< A binary semaphore its first use waits for (a swapchain acquisition).
    PipelineStage wait_stages = PipelineStage::ALL_COMMANDS; ///< The stages that wait for it.
    SemaphoreHandle signal{};                                ///< A binary semaphore signaled after its last use (presentation).
    std::string_view debug_name{};                           ///< Name in errors, dumps and debugging tools.

    /// @brief The fields an Image object tells.
    [[nodiscard]] static auto of(const Image& image, ImageViewHandle view = {}) -> ImportedTexture
    {
        return {
            .image = image.handle(),
            .view = view,
            .dimension = image.dimension(),
            .format = image.format(),
            .extent = image.extent(),
            .mip_level_count = image.mip_level_count(),
            .array_layer_count = image.array_layer_count(),
            .samples = image.samples(),
            .usage = image.usage(),
            .debug_name = image.debug_name(),
        };
    }
};

/// @brief A buffer the application owns, imported for a frame.
struct ImportedBuffer
{
    BufferHandle buffer{};                                  ///< The buffer.
    std::uint64_t size = 0;                                 ///< Its size in bytes.
    BufferUsage usage = BufferUsage::NONE;                  ///< Its usage (the accesses must need no more).
    SharingMode sharing = SharingMode::EXCLUSIVE;           ///< How it was created (CONCURRENT: no ownership transfers).
    StorageBufferIndex storage_index{};                     ///< Its bindless storage index, when it has one.
    ResourceState initial_state = ResourceState::UNDEFINED; ///< Its state when the frame starts.
    ResourceState final_state = ResourceState::UNDEFINED;   ///< The state it must be left in (UNDEFINED: wherever its last access left it).
    PassQueue initial_queue = PassQueue::GRAPHICS;          ///< The queue owning it when the frame starts.
    PassQueue final_queue = PassQueue::GRAPHICS;            ///< The queue it must be left to.
    std::string_view debug_name{};                          ///< Name in errors, dumps and debugging tools.

    /// @brief The fields a Buffer object tells.
    [[nodiscard]] static auto of(Buffer& buffer) -> ImportedBuffer
    {
        return {
            .buffer = buffer.handle(),
            .size = buffer.size(),
            .usage = buffer.usage(),
            .storage_index = buffer.bindless_index(),
            .debug_name = buffer.debug_name(),
        };
    }
};

/// @brief An acceleration structure the application owns, imported for a frame.
struct ImportedAccelerationStructure
{
    AccelerationStructureHandle acceleration_structure{};                  ///< The acceleration structure.
    AccelerationStructureIndex bindless_index{};                           ///< Its bindless index (top level).
    ResourceState initial_state = ResourceState::ACCELERATION_STRUCTURE_READ; ///< Its state when the frame starts.
    ResourceState final_state = ResourceState::UNDEFINED;                  ///< The state it must be left in.
    std::string_view debug_name{};                                         ///< Name in errors, dumps and debugging tools.
};

/// @brief Switches of the compiler, for debugging (every combination gives the same images).
struct RenderGraphOptions
{
    bool culling = true;                                        ///< Passes whose results nothing uses are not run.
    bool reordering = true;                                     ///< Passes move earlier when their dependencies allow (else declaration order).
    bool aliasing = true;                                       ///< Transients whose lifetimes do not meet share memory.
    bool split_barriers = false;                                ///< Barriers with work between producer and consumer use events.
    bool concurrent_sharing = false;                            ///< Resources used by several queue families are shared, not transferred.
    AsyncQueuePolicy async_compute = AsyncQueuePolicy::AUTOMATIC; ///< When ASYNC_COMPUTE passes use the compute queue.
    AsyncQueuePolicy async_transfer = AsyncQueuePolicy::AUTOMATIC;///< When ASYNC_TRANSFER passes use the transfer queue.

    constexpr bool operator==(const RenderGraphOptions&) const = default;
};

/// @brief What RenderGraph::execute() needs from the application.
struct GraphExecution
{
    std::span<const TimelineSemaphoreWait> waits{};       ///< Waited for by the frame's first submission on each queue (uploads the
                                                          ///< frame reads, another graph's frame).
    std::optional<TimelineSemaphoreSignal> frame_signal{};///< Signaled by the frame's last submission, after every queue's work
                                                          ///< (FrameTimeline::frame_signal()).
};

/// @brief How to create a RenderGraph.
struct RenderGraphDescription
{
    std::uint32_t frames_in_flight = DEFAULT_GRAPH_FRAMES_IN_FLIGHT; ///< Frames the CPU records ahead of the GPU.
    Extent reference_extent{.width = 1, .height = 1, .depth = 1};    ///< The extent relative texture sizes scale.
    JobScheduler* scheduler = nullptr;                               ///< Records chunks in parallel (null: on the calling thread).
    RenderGraphOptions options{};                                    ///< Compiler switches.
    bool timestamps = true;                                          ///< Time each pass on the GPU (when the device writes timestamps).
    std::uint32_t cached_plans = DEFAULT_GRAPH_CACHED_PLANS;         ///< Compiled plans kept, at least 1 (the least recently used one
                                                                     ///< replaced); each frame in flight keeps the transients of each,
                                                                     ///< in heaps they share (as large as the largest plan needs).
    std::string_view debug_name = "render graph";                    ///< Prefix of the names of its objects.
};

/// @brief Whether @p format can be a color attachment (it has a color aspect).
[[nodiscard]] constexpr auto
is_color_format(Format format) noexcept -> bool
{
    return format != Format::UNDEFINED && has_any(format_properties(format).aspects, ImageAspect::COLOR);
}

/// @brief Whether @p format can be a depth/stencil attachment (it has a depth or stencil aspect).
[[nodiscard]] constexpr auto
is_depth_stencil_format(Format format) noexcept -> bool
{
    return format != Format::UNDEFINED && has_any(format_properties(format).aspects, ImageAspect::DEPTH | ImageAspect::STENCIL);
}

/// @brief The aspects of @p format (COLOR, or DEPTH and/or STENCIL).
[[nodiscard]] constexpr auto
format_aspects(Format format) noexcept -> ImageAspect
{
    return format == Format::UNDEFINED ? ImageAspect::COLOR : format_properties(format).aspects;
}

} // namespace gfx::render_graph
