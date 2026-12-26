/// @file streaming_feedback.cpp
/// @brief StreamingFeedback: every streamed resource's feedback in one buffer a frame, read back once (renderer_assets.cppm).
module gfx.renderer.assets;

import std;
import gfx.enums;
import gfx.errors;
import gfx.handles;
import gfx.interface;
import gfx.render_graph;
import gfx.renderer;

namespace gfx::renderer_assets
{
namespace
{

using render_graph::GraphBuffer;
using render_graph::ImportedBuffer;
using render_graph::PassBuilder;
using render_graph::PassContext;
using render_graph::RenderGraph;

// The asset library's feedback layouts are the renderer's: the header, then two words an entry.
static_assert(renderer::RENDERER_FEEDBACK_HEADER_WORDS == assets::VIRTUAL_TEXTURE_FEEDBACK_HEADER_WORDS);

} // namespace

struct StreamingFeedback::State
{
    State(Device& device_,
          const StreamingFeedbackDescription& description_)
        : device{device_}
        , description{description_}
        , clear_name{std::string{description_.debug_name} + ": clear"}
        , readback_name{std::string{description_.debug_name} + ": read back"}
    {
    }

    Device& device;
    StreamingFeedbackDescription description;
    std::string clear_name;    // made once: pass names cost no allocation a frame
    std::string readback_name;
    std::vector<std::unique_ptr<Buffer>> buffers{};   // per slot: the frame's entries
    std::vector<std::unique_ptr<Buffer>> readbacks{}; // per slot: its copy on the host
    std::vector<std::uint64_t> readback_frames{};     // the frame each slot's copy holds (0: none)
    std::uint64_t last_read_frame{0};
    std::uint64_t collected_frame{0};
    // This frame's buffer in the graph.
    std::uint64_t imported_frame{0};
    GraphBuffer frame_buffer{};
    bool read_back{false};
    std::vector<assets::VirtualTextureFeedback> texture_tiles{};
    std::vector<assets::GeometryFeedback> geometry_pages{};
    StreamingFeedbackStatistics statistics{};

    [[nodiscard]] auto slot_of(std::uint64_t frame) const noexcept -> std::size_t
    {
        return static_cast<std::size_t>(frame % buffers.size());
    }
};

StreamingFeedback::StreamingFeedback(Device& device,
                                     const StreamingFeedbackDescription& description)
    : m_state{std::make_unique<State>(device, description)}
{
    if (description.frames_in_flight == 0 || description.capacity == 0)
    {
        renderer::throw_invalid_usage(renderer::RendererSubsystem::GEOMETRY, "StreamingFeedback",
                                      "StreamingFeedbackDescription needs frames in flight and a capacity of at least 1",
                                      "give the render graph's frames in flight and keep the default capacity");
    }
    State& state = *m_state;
    const std::uint32_t slots = description.frames_in_flight + 1;
    const std::uint64_t bytes = (std::uint64_t{renderer::RENDERER_FEEDBACK_HEADER_WORDS} + 2 * std::uint64_t{description.capacity}) * 4;
    for (std::uint32_t slot = 0; slot < slots; ++slot)
    {
        state.buffers.push_back(device.create_buffer({.size = bytes,
                                                      .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_SOURCE | BufferUsage::TRANSFER_DESTINATION,
                                                      .debug_name = "streaming feedback"}));
        state.readbacks.push_back(device.create_buffer({.size = bytes,
                                                        .usage = BufferUsage::TRANSFER_DESTINATION,
                                                        .location = MemoryLocation::HOST_READBACK,
                                                        .bindless = false,
                                                        .debug_name = "streaming feedback read back"}));
    }
    state.readback_frames.assign(slots, 0);
    state.texture_tiles.reserve(description.capacity);
    state.geometry_pages.reserve(description.capacity);
}

StreamingFeedback::~StreamingFeedback() = default;

auto
StreamingFeedback::buffer(RenderGraph& graph) -> GraphBuffer
{
    State& state = *m_state;
    const std::uint64_t frame = graph.frame();
    if (state.imported_frame == frame)
    {
        return state.frame_buffer;
    }

    // The frame's slot imported and its header cleared: no entry appended, the capacity.
    state.imported_frame = frame;
    state.read_back = false;
    ImportedBuffer imported = ImportedBuffer::of(*state.buffers[state.slot_of(frame)]);
    imported.initial_state = ResourceState::UNDEFINED;
    const GraphBuffer buffer = graph.import_buffer(imported);
    struct Clear
    {
        GraphBuffer buffer{};
        std::uint32_t capacity{0};
    };
    const Clear& cleared = graph.add_transfer_pass<Clear>(
        state.clear_name,
        [&](PassBuilder& pass, Clear& data)
        {
            data.capacity = state.description.capacity;
            data.buffer = pass.write(buffer, ResourceState::TRANSFER_DESTINATION);
        },
        [](const Clear& data, PassContext& context, TransferRecorder& recorder)
        {
            recorder.fill_buffer(context.buffer(data.buffer), 0, 4, 0);
            recorder.fill_buffer(context.buffer(data.buffer), 4, 4, data.capacity);
            recorder.fill_buffer(context.buffer(data.buffer), 8, 8, 0);
        });
    state.frame_buffer = cleared.buffer;
    return state.frame_buffer;
}

void
StreamingFeedback::wrote(RenderGraph& graph,
                         GraphBuffer version)
{
    State& state = *m_state;
    if (state.imported_frame == graph.frame() && version.is_valid())
    {
        state.frame_buffer = version;
    }
}

void
StreamingFeedback::declare_readback(RenderGraph& graph)
{
    State& state = *m_state;
    const std::uint64_t frame = graph.frame();
    if (state.imported_frame != frame || state.read_back)
    {
        return;
    }
    state.read_back = true;
    const std::size_t slot = state.slot_of(frame);
    ImportedBuffer readback = ImportedBuffer::of(*state.readbacks[slot]);
    readback.initial_state = ResourceState::UNDEFINED;
    readback.final_state = ResourceState::HOST_READ;
    const GraphBuffer host = graph.import_buffer(readback);
    state.readback_frames[slot] = frame;
    struct Copy
    {
        GraphBuffer buffer{};
        GraphBuffer host{};
        std::uint64_t bytes{0};
    };
    const Copy& copied = graph.add_transfer_pass<Copy>(
        state.readback_name,
        [&](PassBuilder& pass, Copy& data)
        {
            data.bytes = state.buffers[slot]->size();
            data.buffer = state.frame_buffer;
            pass.read(state.frame_buffer, ResourceState::TRANSFER_SOURCE);
            data.host = pass.write(host, ResourceState::TRANSFER_DESTINATION);
        },
        [](const Copy& data, PassContext& context, TransferRecorder& recorder)
        {
            const std::array regions{BufferCopyRegion{.source_offset = 0, .destination_offset = 0, .size = data.bytes}};
            recorder.copy_buffer(context.buffer(data.buffer), context.buffer(data.host), regions);
        });
    static_cast<void>(copied);
}

void
StreamingFeedback::collect(RenderGraph& graph)
{
    State& state = *m_state;
    if (state.collected_frame == graph.frame())
    {
        return;
    }
    state.collected_frame = graph.frame();
    state.texture_tiles.clear();
    state.geometry_pages.clear();
    const std::uint64_t completed = graph.completed_frame();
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
        std::array<std::uint32_t, renderer::RENDERER_FEEDBACK_HEADER_WORDS> header{};
        std::memcpy(header.data(), bytes.data(), sizeof(header));
        const std::uint32_t appended = header[0];
        const std::uint32_t entries = std::min({appended, header[1], state.description.capacity});
        state.statistics.dropped += appended - entries;
        ++state.statistics.frames;
        for (std::uint32_t entry = 0; entry < entries; ++entry)
        {
            std::array<std::uint32_t, 2> words{};
            std::memcpy(words.data(), bytes.data() + (std::size_t{renderer::RENDERER_FEEDBACK_HEADER_WORDS} + 2 * std::size_t{entry}) * 4, sizeof(words));
            if ((words[0] & renderer::RENDERER_FEEDBACK_GEOMETRY_TAG) != 0)
            {
                if (state.geometry_pages.size() < state.geometry_pages.capacity())
                {
                    state.geometry_pages.push_back({.geometry = words[0] & ~renderer::RENDERER_FEEDBACK_GEOMETRY_TAG, .page = words[1]});
                }
            }
            else if (state.texture_tiles.size() < state.texture_tiles.capacity())
            {
                state.texture_tiles.push_back({.texture_level = words[0], .tile = words[1]});
            }
        }
    }
    state.statistics.texture_tiles += state.texture_tiles.size();
    state.statistics.geometry_pages += state.geometry_pages.size();
    state.last_read_frame = std::max(state.last_read_frame, completed);
}

auto
StreamingFeedback::texture_tiles() const noexcept -> std::span<const assets::VirtualTextureFeedback>
{
    return m_state->texture_tiles;
}

auto
StreamingFeedback::geometry_pages() const noexcept -> std::span<const assets::GeometryFeedback>
{
    return m_state->geometry_pages;
}

auto
StreamingFeedback::capacity() const noexcept -> std::uint32_t
{
    return m_state->description.capacity;
}

auto
StreamingFeedback::statistics() const noexcept -> const StreamingFeedbackStatistics&
{
    return m_state->statistics;
}

} // namespace gfx::renderer_assets
