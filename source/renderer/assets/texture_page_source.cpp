/// @file texture_page_source.cpp
/// @brief TexturePageSource: the renderer's VirtualTextureSource over a VirtualTextureProvider (renderer_assets.cppm).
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
using render_graph::RenderGraph;

constexpr std::string_view OPERATION = "TexturePageSource";

// The set table's one shared missing cell (dead sets point their one cell at it).
constexpr std::uint32_t MISSING_CELL_WORD = renderer::RENDERER_UDIM_TABLE_HEADER_WORDS;

// The renderer reads the provider's page table through its own copy of the layout (gfx/renderer/virtual_texture.glsl): the two must
// agree word for word.
static_assert(renderer::RENDERER_VIRTUAL_TEXTURE_TABLE_HEADER_WORDS == assets::VIRTUAL_TEXTURE_TABLE_HEADER_WORDS);
static_assert(renderer::RENDERER_VIRTUAL_TEXTURE_POOL_WORDS == assets::VIRTUAL_TEXTURE_POOL_RECORD_WORDS);
static_assert(renderer::RENDERER_VIRTUAL_TEXTURE_POOL_IMAGES_WORD == assets::VIRTUAL_TEXTURE_POOL_RECORD_IMAGES_WORD);
static_assert(renderer::RENDERER_VIRTUAL_TEXTURE_RECORD_WORDS == assets::VIRTUAL_TEXTURE_RECORD_WORDS);
static_assert(renderer::RENDERER_VIRTUAL_TEXTURE_LEVELS_WORD == assets::VIRTUAL_TEXTURE_RECORD_LEVELS_WORD);
static_assert(renderer::RENDERER_VIRTUAL_TEXTURE_BORDER == assets::VIRTUAL_TEXTURE_BORDER);
static_assert(renderer::RENDERER_VIRTUAL_PAGE_VALID == assets::VIRTUAL_PAGE_VALID);
static_assert(renderer::RENDERER_VIRTUAL_PAGE_LEVEL_SHIFT == assets::VIRTUAL_PAGE_LEVEL_SHIFT);
static_assert(renderer::RENDERER_VIRTUAL_PAGE_SLOT_MASK == assets::VIRTUAL_PAGE_SLOT_MASK);
static_assert(renderer::RENDERER_VIRTUAL_TEXTURE_ADDRESS_WRAP == std::to_underlying(assets::VirtualTextureAddress::WRAP));
static_assert(renderer::RENDERER_VIRTUAL_TEXTURE_LAYERS == assets::MAXIMUM_VIRTUAL_TEXTURE_LAYERS);
static_assert(renderer::RENDERER_MAXIMUM_VIRTUAL_TEXTURES == assets::MAXIMUM_VIRTUAL_TEXTURES);

} // namespace

struct TexturePageSource::State
{
    struct Texture
    {
        assets::VirtualTextureHandle handle{};
        const assets::VirtualTextureView* view = nullptr;
    };

    struct Set
    {
        std::uint32_t generation{0};  // of the slot (0: never used)
        bool live{false};
        std::uint32_t columns{0};
        std::uint32_t rows{0};
        std::uint32_t layers{0};
        std::vector<assets::VirtualTextureHandle> cells{};
    };

    // A copy of the set table, rewritten when it is older than the sets (one per frame in flight and one more).
    struct SetTable
    {
        std::unique_ptr<Buffer> buffer{};
        std::uint64_t version{0};
    };

    State(Device& device_,
          const TexturePageSourceDescription& description_)
        : device{device_}
        , description{description_}
    {
    }

    Device& device;
    TexturePageSourceDescription description;
    std::unique_ptr<Sampler> sampler{};
    std::unique_ptr<StreamingFeedback> own_feedback{}; // without a shared one
    StreamingFeedback* feedback{nullptr};
    std::vector<Texture> textures{};
    std::vector<Set> sets{};
    std::vector<SetTable> set_tables{};
    std::uint64_t sets_version{1};
    std::uint32_t set_cells{0}; // of the live sets
    TexturePageSourceStatistics statistics{};

    [[nodiscard]] auto provider() const noexcept -> assets::VirtualTextureProvider&
    {
        return *description.provider;
    }

    [[nodiscard]] auto find(assets::VirtualTextureHandle texture) const noexcept -> const Texture*
    {
        const auto found = std::ranges::find(textures, texture, &Texture::handle);
        return found != textures.end() ? &*found : nullptr;
    }

    // The set table's words: the header, a record per set slot (a dead one: one missing cell), the missing cell, the live sets' cells.
    void write_sets(std::span<std::uint32_t> words) const noexcept
    {
        std::ranges::fill(words, 0U);
        const auto slots = static_cast<std::uint32_t>(sets.size());
        words[0] = slots;
        std::uint32_t cell_word = MISSING_CELL_WORD + slots * renderer::RENDERER_UDIM_SET_WORDS + 1;
        words[MISSING_CELL_WORD + slots * renderer::RENDERER_UDIM_SET_WORDS] = renderer::NO_VIRTUAL_TEXTURE;
        for (std::uint32_t slot = 0; slot < slots; ++slot)
        {
            const Set& set = sets[slot];
            const std::size_t record = renderer::RENDERER_UDIM_TABLE_HEADER_WORDS + std::size_t{slot} * renderer::RENDERER_UDIM_SET_WORDS;
            if (!set.live)
            {
                words[record] = MISSING_CELL_WORD + slots * renderer::RENDERER_UDIM_SET_WORDS;
                words[record + 1] = 1;
                words[record + 2] = 1;
                continue;
            }
            words[record] = cell_word;
            words[record + 1] = set.columns;
            words[record + 2] = set.rows;
            for (const assets::VirtualTextureHandle cell : set.cells)
            {
                const std::optional<assets::VirtualTextureInformation> information = cell.is_valid() ? provider().information(cell) : std::nullopt;
                words[cell_word++] = information ? information->index : renderer::NO_VIRTUAL_TEXTURE;
            }
        }
    }
};

TexturePageSource::TexturePageSource(Device& device,
                                     const TexturePageSourceDescription& description)
    : m_state{std::make_unique<State>(device, description)}
{
    if (description.provider == nullptr || description.sink == nullptr || description.frames_in_flight == 0 || description.feedback_capacity == 0)
    {
        renderer::throw_invalid_usage(renderer::RendererSubsystem::SCENE, OPERATION,
                                      "TexturePageSourceDescription needs a provider, its sink, frames in flight and a feedback capacity of at least 1",
                                      "give the VirtualTextureProvider and the GraphicsGpuSink it streams into, and keep the default capacity");
    }
    State& state = *m_state;
    // The pools hold tiles with their borders and no mip levels: one level, filtered, clamped (the border is the address mode).
    state.sampler = device.create_sampler({.mipmap_mode = SamplerMipmapMode::NEAREST,
                                           .address_mode_u = SamplerAddressMode::CLAMP_TO_EDGE,
                                           .address_mode_v = SamplerAddressMode::CLAMP_TO_EDGE,
                                           .address_mode_w = SamplerAddressMode::CLAMP_TO_EDGE,
                                           .maximum_level_of_detail = 0.0F,
                                           .debug_name = "virtual textures: pools"});
    if (description.feedback == nullptr)
    {
        state.own_feedback = std::make_unique<StreamingFeedback>(
            device, StreamingFeedbackDescription{.frames_in_flight = description.frames_in_flight, .capacity = description.feedback_capacity,
                                                 .debug_name = "virtual textures: feedback"});
    }
    state.feedback = description.feedback != nullptr ? description.feedback : state.own_feedback.get();
    state.textures.reserve(64);

    // The UDIM set tables: the header, a record per set, the missing cell, the cells.
    if (description.maximum_udim_sets == 0 || description.maximum_udim_sets > renderer::RENDERER_MAXIMUM_VIRTUAL_TEXTURES)
    {
        renderer::throw_invalid_usage(renderer::RendererSubsystem::SCENE, OPERATION,
                                      std::format("{} UDIM sets: a material slot names one of at most {}", description.maximum_udim_sets,
                                                  renderer::RENDERER_MAXIMUM_VIRTUAL_TEXTURES),
                                      "keep TexturePageSourceDescription::maximum_udim_sets between 1 and RENDERER_MAXIMUM_VIRTUAL_TEXTURES");
    }
    const std::uint64_t set_words = std::uint64_t{renderer::RENDERER_UDIM_TABLE_HEADER_WORDS} +
                                    std::uint64_t{description.maximum_udim_sets} * renderer::RENDERER_UDIM_SET_WORDS + 1 + description.maximum_udim_cells;
    for (std::uint32_t copy = 0; copy < description.frames_in_flight + 1; ++copy)
    {
        state.set_tables.push_back({.buffer = device.create_buffer({.size = set_words * 4,
                                                                    .usage = BufferUsage::STORAGE,
                                                                    .location = MemoryLocation::HOST_UPLOAD,
                                                                    .debug_name = "virtual textures: UDIM sets"})});
    }
    state.sets.reserve(description.maximum_udim_sets);
}

TexturePageSource::~TexturePageSource() = default;

auto
TexturePageSource::add_texture(const assets::VirtualTextureView& view) -> std::expected<assets::VirtualTextureHandle, assets::AssetError>
{
    State& state = *m_state;
    auto added = state.provider().add_texture(view);
    if (added)
    {
        state.textures.push_back({.handle = *added, .view = &view});
    }
    return added;
}

void
TexturePageSource::remove_texture(assets::VirtualTextureHandle texture) noexcept
{
    State& state = *m_state;
    const auto found = std::ranges::find(state.textures, texture, &State::Texture::handle);
    if (found == state.textures.end())
    {
        return;
    }
    state.provider().remove_texture(texture);
    state.textures.erase(found);
    for (State::Set& set : state.sets)
    {
        for (assets::VirtualTextureHandle& cell : set.cells)
        {
            if (cell == texture)
            {
                cell = {};
                ++state.sets_version;
            }
        }
    }
}

auto
TexturePageSource::add_udim_set(const UdimSetDescription& description) -> UdimSetHandle
{
    State& state = *m_state;
    constexpr std::string_view OPERATION_NAME = "TexturePageSource::add_udim_set";
    // Every problem at once.
    std::vector<std::string> problems{};
    const std::uint64_t cells = std::uint64_t{description.columns} * description.rows;
    if (cells == 0)
    {
        problems.push_back(std::format("a grid of {} × {} cells holds none", description.columns, description.rows));
    }
    if (description.cells.size() != cells)
    {
        problems.push_back(std::format("{} cells given for a grid of {} × {}", description.cells.size(), description.columns, description.rows));
    }
    const assets::VirtualTextureView* first = nullptr;
    for (std::size_t index = 0; index < description.cells.size(); ++index)
    {
        const assets::VirtualTextureHandle cell = description.cells[index];
        if (!cell.is_valid())
        {
            continue;
        }
        const State::Texture* texture = state.find(cell);
        if (texture == nullptr)
        {
            problems.push_back(std::format("cell {} names {}, not a texture of this source", index, cell));
            continue;
        }
        if (first == nullptr)
        {
            first = texture->view;
        }
        else if (texture->view->width() != first->width() || texture->view->height() != first->height() ||
                 texture->view->layer_count() != first->layer_count())
        {
            problems.push_back(std::format("cell {} is {} × {} texels of {} layers, the first texture {} × {} of {}", index, texture->view->width(),
                                           texture->view->height(), texture->view->layer_count(), first->width(), first->height(), first->layer_count()));
        }
    }
    if (first == nullptr && cells != 0)
    {
        problems.emplace_back("every cell is missing");
    }
    const auto live = static_cast<std::size_t>(std::ranges::count(state.sets, true, &State::Set::live));
    if (live >= state.description.maximum_udim_sets)
    {
        problems.push_back(std::format("the source holds {} UDIM sets, its maximum", live));
    }
    if (state.set_cells + cells > state.description.maximum_udim_cells)
    {
        problems.push_back(std::format("{} more cells pass the source's {} (its sets hold {})", cells, state.description.maximum_udim_cells, state.set_cells));
    }
    if (!problems.empty())
    {
        std::string text = "the UDIM set is refused:";
        for (const std::string& problem : problems)
        {
            text += std::format(" {};", problem);
        }
        text.pop_back();
        renderer::throw_invalid_usage(renderer::RendererSubsystem::SCENE, OPERATION_NAME, std::move(text),
                                      "give columns × rows cells of this source's textures (invalid handles for missing cells), of one size and layer count");
    }

    // The first dead slot, else a new one.
    const auto dead = std::ranges::find(state.sets, false, &State::Set::live);
    const auto slot = static_cast<std::uint32_t>(dead - state.sets.begin());
    if (dead == state.sets.end())
    {
        state.sets.emplace_back();
    }
    State::Set& set = state.sets[slot];
    set.generation = set.generation == 0xFFU ? 1U : set.generation + 1;
    set.live = true;
    set.columns = description.columns;
    set.rows = description.rows;
    set.layers = first->layer_count();
    set.cells.assign(description.cells.begin(), description.cells.end());
    state.set_cells += static_cast<std::uint32_t>(cells);
    ++state.sets_version;
    return UdimSetHandle::create(handle_key(), slot, set.generation);
}

void
TexturePageSource::remove_udim_set(UdimSetHandle set) noexcept
{
    State& state = *m_state;
    if (!set.is_valid() || set.index(handle_key()) >= state.sets.size())
    {
        return;
    }
    State::Set& slot = state.sets[set.index(handle_key())];
    if (!slot.live || slot.generation != set.generation(handle_key()))
    {
        return;
    }
    slot.live = false;
    state.set_cells -= slot.columns * slot.rows;
    slot.cells.clear();
    ++state.sets_version;
}

auto
TexturePageSource::material_texture(assets::VirtualTextureHandle texture,
                                    std::uint32_t layer,
                                    const renderer::TextureTransform& transform) const -> renderer::MaterialTexture
{
    const State& state = *m_state;
    const auto found = std::ranges::find(state.textures, texture, &State::Texture::handle);
    const std::optional<assets::VirtualTextureInformation> information =
        found != state.textures.end() ? state.provider().information(texture) : std::nullopt;
    if (!information)
    {
        renderer::throw_invalid_usage(renderer::RendererSubsystem::SCENE, "TexturePageSource::material_texture",
                                      std::format("{} is not a texture of this source", texture),
                                      "use a handle add_texture() returned and not removed since");
    }
    if (layer >= found->view->layer_count())
    {
        renderer::throw_invalid_usage(renderer::RendererSubsystem::SCENE, "TexturePageSource::material_texture",
                                      std::format("{} has {} layers: layer {} does not exist", texture, found->view->layer_count(), layer),
                                      "name a layer below its layer count");
    }
    return {.sampler = state.sampler->bindless_index(),
            .transform = transform,
            .virtual_texture = {.texture = information->index, .layer = layer}};
}

auto
TexturePageSource::material_texture(UdimSetHandle set,
                                    std::uint32_t layer,
                                    const renderer::TextureTransform& transform) const -> renderer::MaterialTexture
{
    const State& state = *m_state;
    const bool known = set.is_valid() && set.index(handle_key()) < state.sets.size() && state.sets[set.index(handle_key())].live &&
                       state.sets[set.index(handle_key())].generation == set.generation(handle_key());
    if (!known)
    {
        renderer::throw_invalid_usage(renderer::RendererSubsystem::SCENE, "TexturePageSource::material_texture",
                                      std::format("{} is not a UDIM set of this source", set), "use a handle add_udim_set() returned and not removed since");
    }
    const State::Set& slot = state.sets[set.index(handle_key())];
    if (layer >= slot.layers)
    {
        renderer::throw_invalid_usage(renderer::RendererSubsystem::SCENE, "TexturePageSource::material_texture",
                                      std::format("{}'s textures have {} layers: layer {} does not exist", set, slot.layers, layer),
                                      "name a layer below its textures' layer count");
    }
    return {.sampler = state.sampler->bindless_index(),
            .transform = transform,
            .virtual_texture = {.texture = set.index(handle_key()), .layer = layer, .udim = true}};
}

void
TexturePageSource::update(RenderGraph& graph)
{
    State& state = *m_state;
    const std::uint64_t frame = graph.frame();

    // The page-table copy this update rewrites was read last copies() frames ago, the set table's last frames in flight + 1 frames ago:
    // those frames must be done.
    const std::uint64_t copies = std::max<std::uint64_t>(state.provider().copies(), state.set_tables.size());
    if (frame > copies)
    {
        graph.wait_for_frame(frame - copies);
    }

    // The tiles finished frames wanted (the feedback read once a frame, whichever source asks first).
    state.feedback->collect(graph);
    const std::span<const assets::VirtualTextureFeedback> tiles = state.feedback->texture_tiles();
    state.statistics.feedback_tiles += tiles.size();
    if (!tiles.empty())
    {
        state.provider().submit_feedback(tiles);
    }
    state.provider().update(frame);
}

auto
TexturePageSource::declare_frame(RenderGraph& graph) -> renderer::VirtualTextureFrame
{
    State& state = *m_state;
    const assets::GpuBufferHandle table = state.provider().current_page_table();
    if (!table.is_valid())
    {
        return {};
    }
    ++state.statistics.frames;
    static_cast<void>(state.feedback->buffer(graph)); // imported and cleared before the views

    // The frame's copy of the UDIM set table, rewritten when older than the sets (the frame that read it last is done: update()).
    State::SetTable& sets = state.set_tables[graph.frame() % state.set_tables.size()];
    if (sets.version != state.sets_version)
    {
        const std::span<std::byte> bytes = sets.buffer->mapped_memory();
        const std::span<std::uint32_t> words{reinterpret_cast<std::uint32_t*>(bytes.data()), bytes.size() / 4};
        state.write_sets(words);
        sets.buffer->flush_mapped_range();
        sets.version = state.sets_version;
    }
    return {.page_table = state.description.sink->shader_index(table), .sets = sets.buffer->bindless_index().value(), .feedback = true};
}

auto
TexturePageSource::feedback(RenderGraph& graph) -> GraphBuffer
{
    return m_state->feedback->buffer(graph);
}

void
TexturePageSource::feedback_written(RenderGraph& graph,
                                    GraphBuffer version)
{
    m_state->feedback->wrote(graph, version);
}

void
TexturePageSource::finish_frame(RenderGraph& graph)
{
    m_state->feedback->declare_readback(graph);
}

auto
TexturePageSource::sampler() const noexcept -> SamplerIndex
{
    return m_state->sampler->bindless_index();
}

auto
TexturePageSource::streaming_feedback() noexcept -> StreamingFeedback&
{
    return *m_state->feedback;
}

auto
TexturePageSource::statistics() const noexcept -> const TexturePageSourceStatistics&
{
    return m_state->statistics;
}

} // namespace gfx::renderer_assets
