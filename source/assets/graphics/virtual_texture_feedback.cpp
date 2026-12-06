// VirtualTextureFeedbackReadback: a device-local storage buffer and a host-readable buffer per frame in flight; the recording
// helpers are templates in the module interface, the buffers and the reading here.
module gfx.assets.graphics;

import std;
import gfx.core.enums;
import gfx.enums;
import gfx.errors;
import gfx.handles;
import gfx.interface;
import gfx.assets;

namespace gfx::assets
{

struct VirtualTextureFeedbackReadback::State
{
    /// The buffers of one frame in flight.
    struct Pair
    {
        std::unique_ptr<Buffer> device{};   ///< Appended to by the shaders.
        std::unique_ptr<Buffer> readback{}; ///< Its copy, read by the CPU.
    };

    VirtualTextureFeedbackDescription description{};
    std::vector<Pair> pairs{};
    std::uint64_t bytes = 0;
};

VirtualTextureFeedbackReadback::VirtualTextureFeedbackReadback(VirtualTextureFeedbackDescription description)
    : m_state{std::make_unique<State>()}
{
    // The description: a device, entries, at least one pair.
    std::vector<std::string> problems;
    if (description.device == nullptr)
    {
        problems.emplace_back("no device");
    }
    if (description.capacity == 0)
    {
        problems.emplace_back("a capacity of 0 entries");
    }
    if (description.frames_in_flight == 0)
    {
        problems.emplace_back("0 frames in flight");
    }
    if (!problems.empty())
    {
        throw AssetManagerError({.subsystem = AssetSubsystem::VIRTUAL_TEXTURE,
                                 .operation = "VirtualTextureFeedbackReadback::VirtualTextureFeedbackReadback",
                                 .problems = std::move(problems),
                                 .suggestion = "give it a device, a capacity and at least one frame in flight"});
    }
    State& state = *m_state;
    state.description = description;
    state.bytes = (std::uint64_t{VIRTUAL_TEXTURE_FEEDBACK_HEADER_WORDS} + 2ULL * description.capacity) * sizeof(std::uint32_t);

    // A pair per frame in flight: the shaders' buffer (any queue family: concurrent) and its readback.
    state.pairs.resize(description.frames_in_flight);
    for (std::uint32_t frame = 0; frame < description.frames_in_flight; ++frame)
    {
        const std::string device_name = std::format("{} {}", description.debug_name, frame);
        const std::string readback_name = std::format("{} {} readback", description.debug_name, frame);
        state.pairs[frame].device = description.device->create_buffer({.size = state.bytes,
                                                                       .usage = BufferUsage::STORAGE | BufferUsage::TRANSFER_SOURCE | BufferUsage::TRANSFER_DESTINATION,
                                                                       .location = MemoryLocation::DEVICE_LOCAL,
                                                                       .sharing = SharingMode::CONCURRENT,
                                                                       .debug_name = device_name});
        state.pairs[frame].readback = description.device->create_buffer({.size = state.bytes,
                                                                         .usage = BufferUsage::TRANSFER_DESTINATION,
                                                                         .location = MemoryLocation::HOST_READBACK,
                                                                         .sharing = SharingMode::CONCURRENT,
                                                                         .bindless = false,
                                                                         .debug_name = readback_name});
        // Nothing appended until a frame's commands are read back.
        std::ranges::fill(state.pairs[frame].readback->mapped_memory(), std::byte{0});
        state.pairs[frame].readback->flush_mapped_range();
    }
}

VirtualTextureFeedbackReadback::~VirtualTextureFeedbackReadback() = default;

auto
VirtualTextureFeedbackReadback::shader_index(std::uint64_t frame) const noexcept -> std::uint32_t
{
    const State& state = *m_state;
    return state.pairs[frame % state.pairs.size()].device->bindless_index().value();
}

auto
VirtualTextureFeedbackReadback::buffer(std::uint64_t frame) const noexcept -> BufferHandle
{
    const State& state = *m_state;
    return state.pairs[frame % state.pairs.size()].device->handle();
}

auto
VirtualTextureFeedbackReadback::readback_buffer(std::uint64_t frame) const noexcept -> BufferHandle
{
    const State& state = *m_state;
    return state.pairs[frame % state.pairs.size()].readback->handle();
}

auto
VirtualTextureFeedbackReadback::capacity() const noexcept -> std::uint32_t
{
    return m_state->description.capacity;
}

auto
VirtualTextureFeedbackReadback::frames_in_flight() const noexcept -> std::uint32_t
{
    return m_state->description.frames_in_flight;
}

auto
VirtualTextureFeedbackReadback::buffer_bytes() const noexcept -> std::uint64_t
{
    return m_state->bytes;
}

auto
VirtualTextureFeedbackReadback::appended(std::uint64_t frame) -> std::uint32_t
{
    // The header's first word, as the GPU's copy left it.
    State& state = *m_state;
    Buffer& readback = *state.pairs[frame % state.pairs.size()].readback;
    readback.invalidate_mapped_range(0, sizeof(std::uint32_t));
    std::uint32_t value = 0;
    std::memcpy(&value, readback.mapped_memory().data(), sizeof(value));
    return value;
}

namespace
{

/// The entries frame @p frame's shaders wrote (as many as appended, at most the capacity, after the header), as @p Entry.
template<class Entry>
[[nodiscard]] auto
written_entries(Buffer& readback,
                std::uint32_t capacity) -> std::span<const Entry>
{
    static_assert(sizeof(Entry) == 2 * sizeof(std::uint32_t) && std::is_trivially_copyable_v<Entry>);
    readback.invalidate_mapped_range();
    const std::span<std::byte> bytes = readback.mapped_memory();
    std::uint32_t appended = 0;
    std::memcpy(&appended, bytes.data(), sizeof(appended));
    const std::size_t count = std::min(appended, capacity);
    const std::span<std::byte> stored = bytes.subspan(std::size_t{VIRTUAL_TEXTURE_FEEDBACK_HEADER_WORDS} * sizeof(std::uint32_t), count * sizeof(Entry));
    // (start_lifetime_as_array<T> over a const pointer: libstdc++ 16 cannot instantiate it for a const T.)
    return {std::start_lifetime_as_array<Entry>(static_cast<const void*>(stored.data()), count), count};
}

} // namespace

auto
VirtualTextureFeedbackReadback::entries(std::uint64_t frame) -> std::span<const VirtualTextureFeedback>
{
    State& state = *m_state;
    return written_entries<VirtualTextureFeedback>(*state.pairs[frame % state.pairs.size()].readback, state.description.capacity);
}

auto
VirtualTextureFeedbackReadback::geometry_entries(std::uint64_t frame) -> std::span<const GeometryFeedback>
{
    State& state = *m_state;
    return written_entries<GeometryFeedback>(*state.pairs[frame % state.pairs.size()].readback, state.description.capacity);
}

} // namespace gfx::assets
