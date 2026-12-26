/// @file runtime_textures.cpp
/// @brief Runtime virtual textures (render-design.md R9c): the page table (the layout of gfx/renderer/virtual_texture.glsl, one copy a
///        frame in flight and one more, host-written), each texture's pool and residency, the feedback the resolves write.
module gfx.renderer;

import std;
import gfx.core.math;
import gfx.core.types;
import gfx.interface;
import gfx.render_graph;
import gfx.renderer.enums;
import gfx.renderer.errors;
import gfx.renderer.handles;

namespace gfx::renderer
{

using render_graph::GraphBuffer;
using render_graph::GraphTexture;
using render_graph::ImportedBuffer;
using render_graph::ImportedTexture;
using render_graph::PassBuilder;
using render_graph::PassContext;
using render_graph::RenderGraph;
using render_graph::TextureRange;

namespace
{

constexpr std::uint32_t NO_SLOT = 0xFFFFFFFFU;
constexpr std::uint32_t NO_TILE = 0xFFFFFFFFU;

// Header words of the page table (docs/asset-formats.md "Virtual-texture page tables").
constexpr std::uint32_t HEADER_TEXTURES = 0;
constexpr std::uint32_t HEADER_POOLS = 1;
constexpr std::uint32_t HEADER_POOL_RECORDS = 2;
constexpr std::uint32_t HEADER_TEXTURE_RECORDS = 3;
constexpr std::uint32_t HEADER_ENTRIES = 4;
constexpr std::uint32_t HEADER_COPIES = 6;

[[nodiscard]] auto
tile_level_size(std::uint32_t size,
           std::uint32_t level) noexcept -> std::uint32_t
{
    return level >= 32 ? 1U : std::max(1U, size >> level);
}

[[nodiscard]] auto
tile_level_count(std::uint32_t size,
            std::uint32_t tile_size,
            std::uint32_t level) noexcept -> std::uint32_t
{
    return (tile_level_size(size, level) + tile_size - 1) / tile_size;
}

/// Floor of @p value / @p divisor for a positive divisor.
[[nodiscard]] auto
floor_division(std::int64_t value,
               std::int64_t divisor) noexcept -> std::int64_t
{
    const std::int64_t quotient = value / divisor;
    return value % divisor != 0 && value < 0 ? quotient - 1 : quotient;
}

} // namespace

struct RuntimeTextures::State : private HandleIssuer
{
    struct Tile
    {
        std::uint32_t level{0};
        std::uint32_t x{0};
        std::uint32_t y{0};
        std::uint32_t parent{NO_TILE};
        std::uint32_t slot{NO_SLOT};
        std::uint32_t resident_children{0};
        std::uint64_t used{0};      // the last frame that sampled it (or produced it)
        std::uint64_t requested{0}; // the last frame whose feedback asked for it
        std::uint32_t demand{0};    // feedback entries asking for it since it was listed
        bool listed{false};         // in `requested`
        bool invalid{false};        // resident, to be produced again
    };

    struct Level
    {
        std::uint32_t first{0}; // index of its first tile
        std::uint32_t across{0};
        std::uint32_t down{0};
    };

    struct Texture
    {
        bool live{false};
        std::uint32_t generation{0};
        RuntimeTextureDescription description{};
        std::string name{};
        std::string clear_name{};
        std::unique_ptr<Image> image{};
        std::unique_ptr<ImageView> view{};
        Extent pool_extent{};
        std::uint32_t across{0};
        std::uint32_t down{0};
        std::uint32_t layers{0};
        std::uint32_t stored{0};
        std::uint32_t first_entry{0};
        std::vector<Level> levels{};
        std::vector<Tile> tiles{};
        std::vector<std::uint32_t> slot_tiles{};
        std::vector<std::uint32_t> free_slots{};
        std::vector<std::uint32_t> requested{};
        std::vector<std::uint32_t> invalid{};
        std::vector<std::uint32_t> order{};
        std::vector<RuntimeTile> producing{};
        std::uint32_t resident{0};
        bool cleared{false};
        RuntimeTextureStatistics statistics{};

        [[nodiscard]] auto tail() const noexcept -> std::uint32_t
        {
            return static_cast<std::uint32_t>(tiles.size()) - 1;
        }

        [[nodiscard]] auto entry(std::uint32_t tile) const noexcept -> std::uint32_t
        {
            return first_entry + tile;
        }
    };

    struct Range
    {
        std::uint32_t first{0};
        std::uint32_t count{0};
    };

    State(Device& owner,
          std::uint32_t texture_count,
          std::uint32_t entries,
          std::uint32_t capacity,
          std::uint32_t frames)
        : device{owner}
        , maximum_textures{texture_count}
        , maximum_entries{entries}
        , feedback_capacity{capacity}
        , frames_in_flight{frames}
        , copies{frames + 1}
    {
    }

    Device& device;
    std::uint32_t maximum_textures{0};
    std::uint32_t maximum_entries{0};
    std::uint32_t feedback_capacity{0};
    std::uint32_t frames_in_flight{0};
    std::uint32_t copies{0};
    std::unique_ptr<Sampler> sampler{};

    // The page table: the CPU's words, the copies, what each copy lacks of them ([low, high) words).
    std::uint32_t records_first{0};
    std::uint32_t entries_first{0};
    std::vector<std::uint32_t> mirror{};
    std::vector<std::unique_ptr<Buffer>> tables{};
    std::vector<std::array<std::uint32_t, 2>> stale{};
    std::uint32_t changed_low{0xFFFFFFFFU};
    std::uint32_t changed_high{0};

    // The feedback read back: a host copy per frame in flight and one more.
    std::uint64_t feedback_bytes{0};
    std::vector<std::unique_ptr<Buffer>> readbacks{};
    std::vector<std::uint64_t> readback_frames{};
    std::uint64_t last_read_frame{0};
    std::string feedback_name{};
    std::string feedback_clear_name{};
    std::string feedback_copy_name{};

    std::vector<Texture> textures{};
    std::vector<std::uint32_t> free_indices{};
    std::vector<Range> free_ranges{};
    std::uint32_t live{0};

    RuntimeTextureFrame frame{};
    std::uint64_t declared_frame{~0ULL};
    bool read_back{false};

    [[nodiscard]] static auto make(std::uint32_t index,
                                   std::uint32_t generation) noexcept -> RuntimeTextureHandle
    {
        return RuntimeTextureHandle::create(handle_key(), index, generation);
    }

    [[nodiscard]] auto protection() const noexcept -> std::uint64_t
    {
        // A tile produced in frame N is sampled by it; that frame's feedback is read some frames in flight later.
        return std::uint64_t{RENDERER_RUNTIME_PROTECTED_FRAMES} + frames_in_flight + 1;
    }

    void set_word(std::uint32_t word,
                  std::uint32_t value) noexcept
    {
        if (mirror[word] != value)
        {
            mirror[word] = value;
            changed_low = std::min(changed_low, word);
            changed_high = std::max(changed_high, word + 1);
        }
    }

    auto resolve(RuntimeTextureHandle handle,
                 std::string_view operation) const -> std::uint32_t
    {
        if (!handle.is_valid())
        {
            throw_invalid_handle(RendererSubsystem::TEXTURES, operation, RuntimeTextureTag::NAME, "the handle is null");
        }
        const std::uint32_t index = handle.index(handle_key());
        if (index >= textures.size() || !textures[index].live || textures[index].generation != handle.generation(handle_key()))
        {
            throw_invalid_handle(RendererSubsystem::TEXTURES, operation, RuntimeTextureTag::NAME,
                                 std::format("{} names no live runtime texture of this renderer (removed, or made by another renderer)", handle));
        }
        return index;
    }

    /// Entry @p value written for @p tile and every tile below it (its descendants map to it, or to its parent once it is evicted).
    void remap(Texture& texture,
               std::uint32_t tile,
               std::uint32_t value) noexcept
    {
        const Tile& top = texture.tiles[tile];
        const Level& top_level = texture.levels[top.level];
        for (std::uint32_t level = top.level + 1; level-- > 0;)
        {
            const Level& below = texture.levels[level];
            const std::uint32_t shift = top.level - level;
            const auto range = [&](std::uint32_t coordinate, std::uint32_t top_count, std::uint32_t count)
            {
                const std::uint32_t low = coordinate << shift;
                const std::uint32_t high = coordinate + 1 == top_count ? count - 1 : std::min(((coordinate + 1) << shift) - 1, count - 1);
                return std::array{low, high};
            };
            const std::array columns = range(top.x, top_level.across, below.across);
            const std::array rows = range(top.y, top_level.down, below.down);
            for (std::uint32_t y = rows[0]; y <= rows[1] && rows[0] <= rows[1]; ++y)
            {
                for (std::uint32_t x = columns[0]; x <= columns[1] && columns[0] <= columns[1]; ++x)
                {
                    set_word(texture.entry(below.first + y * below.across + x), value);
                }
            }
        }
    }

    void make_resident(Texture& texture,
                       std::uint32_t tile,
                       std::uint32_t slot,
                       std::uint64_t now) noexcept
    {
        Tile& made = texture.tiles[tile];
        made.slot = slot;
        made.used = now;
        made.invalid = false;
        texture.slot_tiles[slot] = tile;
        if (made.parent != NO_TILE)
        {
            ++texture.tiles[made.parent].resident_children;
        }
        ++texture.resident;
        remap(texture, tile, RENDERER_VIRTUAL_PAGE_VALID | made.level << RENDERER_VIRTUAL_PAGE_LEVEL_SHIFT | slot);
    }

    auto evict(Texture& texture,
               std::uint32_t tile) noexcept -> std::uint32_t
    {
        Tile& evicted = texture.tiles[tile];
        const std::uint32_t slot = evicted.slot;
        remap(texture, tile, mirror[texture.entry(evicted.parent)]);
        --texture.tiles[evicted.parent].resident_children;
        evicted.slot = NO_SLOT;
        evicted.invalid = false;
        texture.slot_tiles[slot] = NO_TILE;
        --texture.resident;
        ++texture.statistics.total_evicted;
        return slot;
    }

    /// A free slot, or the slot of the least recently used tile none of whose children are resident (not the coarsest, not sampled
    /// recently); NO_SLOT when every slot is protected.
    auto take_slot(Texture& texture,
                   std::uint64_t now) noexcept -> std::uint32_t
    {
        if (!texture.free_slots.empty())
        {
            const std::uint32_t slot = texture.free_slots.back();
            texture.free_slots.pop_back();
            return slot;
        }
        std::uint32_t best = NO_TILE;
        for (const std::uint32_t tile : texture.slot_tiles)
        {
            if (tile == NO_TILE || tile == texture.tail())
            {
                continue;
            }
            const Tile& candidate = texture.tiles[tile];
            if (candidate.resident_children != 0 || now - candidate.used <= protection())
            {
                continue;
            }
            if (best == NO_TILE || candidate.used < texture.tiles[best].used || (candidate.used == texture.tiles[best].used && tile < best))
            {
                best = tile;
            }
        }
        return best == NO_TILE ? NO_SLOT : evict(texture, best);
    }

    void produce(Texture& texture,
                 std::uint32_t index,
                 std::uint32_t tile)
    {
        const Tile& made = texture.tiles[tile];
        const RuntimeTextureDescription& description = texture.description;
        const std::uint32_t per_layer = texture.across * texture.down;
        const std::uint32_t within = made.slot % per_layer;
        const auto border = static_cast<std::int32_t>(RENDERER_VIRTUAL_TEXTURE_BORDER);
        texture.producing.push_back({
            .texture = make(index, texture.generation),
            .level = made.level,
            .x = made.x,
            .y = made.y,
            .level_width = tile_level_size(description.width, made.level),
            .level_height = tile_level_size(description.height, made.level),
            .first_x = static_cast<std::int32_t>(made.x * description.tile_size) - border,
            .first_y = static_cast<std::int32_t>(made.y * description.tile_size) - border,
            .stored_size = texture.stored,
            .pool_offset = {.x = static_cast<std::int32_t>(within % texture.across * texture.stored),
                            .y = static_cast<std::int32_t>(within / texture.across * texture.stored),
                            .z = 0},
            .pool_layer = made.slot / per_layer,
            .wrap = description.wrap,
        });
        ++texture.statistics.total_produced;
    }

    /// The tiles @p texture renders this frame: its coarsest tile while it is missing, tiles invalidated, then tiles asked for whose
    /// parent is resident, coarse first and the most asked for first, within its tiles a frame and the slots not protected.
    void select(Texture& texture,
                std::uint32_t index,
                std::uint64_t now)
    {
        texture.producing.clear();
        std::uint32_t budget = texture.description.tiles_per_frame;
        const std::uint32_t tail = texture.tail();
        if (texture.tiles[tail].slot == NO_SLOT)
        {
            make_resident(texture, tail, take_slot(texture, now), now);
            produce(texture, index, tail);
            --budget;
        }

        // Invalidated tiles, coarse first, in place.
        std::erase_if(texture.invalid, [&texture](std::uint32_t tile) { return !texture.tiles[tile].invalid || texture.tiles[tile].slot == NO_SLOT; });
        std::ranges::sort(texture.invalid, [&texture](std::uint32_t first, std::uint32_t second)
                          {
                              const Tile& a = texture.tiles[first];
                              const Tile& b = texture.tiles[second];
                              return a.level != b.level ? a.level > b.level : first < second;
                          });
        std::uint32_t taken = 0;
        for (; taken < texture.invalid.size() && budget != 0; ++taken, --budget)
        {
            const std::uint32_t tile = texture.invalid[taken];
            texture.tiles[tile].invalid = false;
            texture.tiles[tile].used = now;
            produce(texture, index, tile);
        }
        texture.invalid.erase(texture.invalid.begin(), texture.invalid.begin() + taken);

        // Requests: those resident or no longer asked for leave the list; those whose parent is resident are candidates.
        std::erase_if(texture.requested,
                      [&](std::uint32_t tile)
                      {
                          Tile& asked = texture.tiles[tile];
                          if (asked.slot != NO_SLOT || now - asked.requested > RENDERER_RUNTIME_REQUEST_FRAMES)
                          {
                              asked.listed = false;
                              asked.demand = 0;
                              return true;
                          }
                          return false;
                      });
        texture.order.clear();
        for (const std::uint32_t tile : texture.requested)
        {
            const Tile& asked = texture.tiles[tile];
            if (asked.parent == NO_TILE || texture.tiles[asked.parent].slot != NO_SLOT)
            {
                texture.order.push_back(tile);
            }
        }
        std::ranges::sort(texture.order, [&texture](std::uint32_t first, std::uint32_t second)
                          {
                              const Tile& a = texture.tiles[first];
                              const Tile& b = texture.tiles[second];
                              if (a.level != b.level)
                              {
                                  return a.level > b.level;
                              }
                              return a.demand != b.demand ? a.demand > b.demand : first < second;
                          });
        // Every candidate's parent is protected first: evictions for one candidate must not take another's parent.
        const std::size_t considered = std::min<std::size_t>(texture.order.size(), budget);
        for (std::size_t candidate = 0; candidate < considered; ++candidate)
        {
            texture.tiles[texture.tiles[texture.order[candidate]].parent].used = now;
        }
        for (std::size_t candidate = 0; candidate < considered; ++candidate)
        {
            const std::uint32_t tile = texture.order[candidate];
            const std::uint32_t slot = take_slot(texture, now);
            if (slot == NO_SLOT)
            {
                break;
            }
            make_resident(texture, tile, slot, now);
            Tile& made = texture.tiles[tile];
            made.listed = false;
            made.demand = 0;
            produce(texture, index, tile);
        }
        std::erase_if(texture.requested, [&texture](std::uint32_t tile) { return !texture.tiles[tile].listed; });
        texture.statistics.produced = static_cast<std::uint32_t>(texture.producing.size());
    }

    /// One feedback entry of frame @p written: the tile asked for, or the coarsest missing tile above it whose parent is resident.
    void request(std::uint32_t index,
                 std::uint32_t level,
                 std::uint32_t x,
                 std::uint32_t y,
                 std::uint64_t written,
                 std::uint64_t now) noexcept
    {
        if (index >= textures.size() || !textures[index].live)
        {
            return;
        }
        Texture& texture = textures[index];
        if (level >= texture.levels.size() || x >= texture.levels[level].across || y >= texture.levels[level].down)
        {
            return;
        }
        ++texture.statistics.feedback_entries;
        std::uint32_t tile = texture.levels[level].first + y * texture.levels[level].across + x;
        if (texture.tiles[tile].slot != NO_SLOT)
        {
            texture.tiles[tile].used = std::max(texture.tiles[tile].used, written);
            return;
        }
        while (texture.tiles[tile].parent != NO_TILE && texture.tiles[texture.tiles[tile].parent].slot == NO_SLOT)
        {
            tile = texture.tiles[tile].parent;
        }
        Tile& asked = texture.tiles[tile];
        if (asked.parent != NO_TILE)
        {
            // The resident parent is sampled in its place.
            Tile& parent = texture.tiles[asked.parent];
            parent.used = std::max(parent.used, written);
        }
        ++asked.demand;
        asked.requested = now;
        if (!asked.listed && texture.requested.size() < texture.requested.capacity())
        {
            asked.listed = true;
            texture.requested.push_back(tile);
        }
    }

    /// The feedback of frames finished and not read yet.
    void collect(RenderGraph& graph,
                 std::uint64_t now)
    {
        const std::uint64_t completed = graph.completed_frame();
        for (std::size_t slot = 0; slot < readbacks.size(); ++slot)
        {
            const std::uint64_t written = readback_frames[slot];
            if (written == 0 || written <= last_read_frame || written > completed)
            {
                continue;
            }
            Buffer& readback = *readbacks[slot];
            readback.invalidate_mapped_range();
            const std::span<const std::byte> bytes = readback.mapped_memory();
            std::array<std::uint32_t, RENDERER_FEEDBACK_HEADER_WORDS> header{};
            std::memcpy(header.data(), bytes.data(), sizeof(header));
            const std::uint32_t entries = std::min({header[0], header[1], feedback_capacity});
            for (std::uint32_t entry = 0; entry < entries; ++entry)
            {
                std::array<std::uint32_t, 2> words{};
                std::memcpy(words.data(), bytes.data() + (std::size_t{RENDERER_FEEDBACK_HEADER_WORDS} + 2 * std::size_t{entry}) * 4, sizeof(words));
                request(words[0] & 0xFFFFU, (words[0] >> 16) & 0xFFU, words[1] & 0xFFFFU, words[1] >> 16, written, now);
            }
        }
        last_read_frame = std::max(last_read_frame, completed);
    }
};

RuntimeTextures::RuntimeTextures(Device& device,
                                 std::uint32_t maximum_textures,
                                 std::uint32_t maximum_entries,
                                 std::uint32_t feedback_capacity,
                                 std::uint32_t frames_in_flight)
    : m_state{std::make_unique<State>(device, maximum_textures, maximum_entries, feedback_capacity, frames_in_flight)}
{
    State& state = *m_state;
    state.sampler = device.create_sampler({.mipmap_mode = SamplerMipmapMode::NEAREST,
                                           .address_mode_u = SamplerAddressMode::CLAMP_TO_EDGE,
                                           .address_mode_v = SamplerAddressMode::CLAMP_TO_EDGE,
                                           .address_mode_w = SamplerAddressMode::CLAMP_TO_EDGE,
                                           .maximum_level_of_detail = 0.0F,
                                           .debug_name = "renderer: runtime texture pools"});

    // The page table: header, a pool record and a texture record a texture (pool i is texture i's), the entries.
    state.records_first = RENDERER_VIRTUAL_TEXTURE_TABLE_HEADER_WORDS + maximum_textures * RENDERER_VIRTUAL_TEXTURE_POOL_WORDS;
    state.entries_first = state.records_first + maximum_textures * RENDERER_VIRTUAL_TEXTURE_RECORD_WORDS;
    state.mirror.assign(std::size_t{state.entries_first} + maximum_entries, 0);
    state.mirror[HEADER_TEXTURES] = maximum_textures;
    state.mirror[HEADER_POOLS] = maximum_textures;
    state.mirror[HEADER_POOL_RECORDS] = RENDERER_VIRTUAL_TEXTURE_TABLE_HEADER_WORDS;
    state.mirror[HEADER_TEXTURE_RECORDS] = state.records_first;
    state.mirror[HEADER_ENTRIES] = state.entries_first;
    state.mirror[HEADER_COPIES] = state.copies;
    for (std::uint32_t copy = 0; copy < state.copies; ++copy)
    {
        state.tables.push_back(device.create_buffer({.size = state.mirror.size() * 4,
                                                     .usage = BufferUsage::STORAGE,
                                                     .location = MemoryLocation::HOST_UPLOAD,
                                                     .debug_name = "renderer: runtime texture page table"}));
        std::memcpy(state.tables.back()->mapped_memory().data(), state.mirror.data(), state.mirror.size() * 4);
    }
    state.stale.assign(state.copies, {0xFFFFFFFFU, 0});

    // Feedback: a header and two words an entry.
    state.feedback_bytes = (std::uint64_t{RENDERER_FEEDBACK_HEADER_WORDS} + 2 * std::uint64_t{feedback_capacity}) * 4;
    for (std::uint32_t copy = 0; copy < state.copies; ++copy)
    {
        state.readbacks.push_back(device.create_buffer({.size = state.feedback_bytes,
                                                        .usage = BufferUsage::TRANSFER_DESTINATION,
                                                        .location = MemoryLocation::HOST_READBACK,
                                                        .debug_name = "renderer: runtime texture feedback read back"}));
    }
    state.readback_frames.assign(state.copies, 0);
    state.feedback_name = "renderer: runtime texture feedback";
    state.feedback_clear_name = "renderer: runtime texture feedback cleared";
    state.feedback_copy_name = "renderer: runtime texture feedback read back";

    state.textures.resize(maximum_textures);
    state.free_indices.reserve(maximum_textures);
    for (std::uint32_t index = maximum_textures; index-- > 0;)
    {
        state.free_indices.push_back(index); // index 0 taken first
    }
    state.free_ranges.reserve(std::size_t{maximum_textures} + 1);
    state.free_ranges.push_back({.first = state.entries_first, .count = maximum_entries});
    state.frame.pools.assign(maximum_textures, GraphTexture{});
}

RuntimeTextures::~RuntimeTextures() = default;

auto
RuntimeTextures::add(const RuntimeTextureDescription& description) -> RuntimeTextureHandle
{
    constexpr std::string_view OPERATION = "Renderer::add_runtime_texture";
    State& state = *m_state;

    // Every problem at once.
    std::vector<std::string> problems{};
    if (description.producer == nullptr)
    {
        problems.emplace_back("no producer renders its tiles");
    }
    if (description.width == 0 || description.height == 0 || description.width > RENDERER_MAXIMUM_RUNTIME_TEXTURE_SIZE ||
        description.height > RENDERER_MAXIMUM_RUNTIME_TEXTURE_SIZE)
    {
        problems.push_back(std::format("its size {} x {} is not within 1 and {} texels a side", description.width, description.height,
                                       RENDERER_MAXIMUM_RUNTIME_TEXTURE_SIZE));
    }
    if (description.tile_size < RENDERER_MINIMUM_RUNTIME_TILE_SIZE || description.tile_size > RENDERER_MAXIMUM_RUNTIME_TILE_SIZE)
    {
        problems.push_back(std::format("its tile size {} is not within {} and {}", description.tile_size, RENDERER_MINIMUM_RUNTIME_TILE_SIZE,
                                       RENDERER_MAXIMUM_RUNTIME_TILE_SIZE));
    }
    if (description.format == Format::UNDEFINED)
    {
        problems.emplace_back("it has no format");
    }
    if (description.usage == ImageUsage::NONE || (description.usage & ~(ImageUsage::STORAGE | ImageUsage::COLOR_ATTACHMENT)) != ImageUsage::NONE)
    {
        problems.push_back(std::format("its usage {} is not STORAGE, COLOR_ATTACHMENT or both", description.usage));
    }
    if (description.tiles_per_frame == 0)
    {
        problems.emplace_back("it renders no tile a frame (tiles_per_frame 0)");
    }

    // Its levels: down to the first one a single tile covers.
    std::vector<State::Level> levels{};
    std::uint32_t tile_count = 0;
    if (description.width != 0 && description.height != 0 && description.tile_size >= RENDERER_MINIMUM_RUNTIME_TILE_SIZE &&
        description.tile_size <= RENDERER_MAXIMUM_RUNTIME_TILE_SIZE && description.width <= RENDERER_MAXIMUM_RUNTIME_TEXTURE_SIZE &&
        description.height <= RENDERER_MAXIMUM_RUNTIME_TEXTURE_SIZE)
    {
        for (std::uint32_t level = 0;; ++level)
        {
            const State::Level made{.first = tile_count,
                                    .across = tile_level_count(description.width, description.tile_size, level),
                                    .down = tile_level_count(description.height, description.tile_size, level)};
            levels.push_back(made);
            tile_count += made.across * made.down;
            if (made.across == 1 && made.down == 1)
            {
                break;
            }
        }
        const std::uint32_t most_levels = RENDERER_VIRTUAL_TEXTURE_RECORD_WORDS - RENDERER_VIRTUAL_TEXTURE_LEVELS_WORD;
        if (levels.size() > most_levels)
        {
            problems.push_back(std::format("it has {} levels of detail, more than a record holds ({}): raise its tile size", levels.size(), most_levels));
        }
        if (description.slots < levels.size())
        {
            problems.push_back(std::format("its pool holds {} tiles, fewer than its {} levels (a tile and every ancestor)", description.slots,
                                           levels.size()));
        }
    }
    std::size_t range = state.free_ranges.size();
    for (std::size_t candidate = 0; candidate < state.free_ranges.size(); ++candidate)
    {
        if (state.free_ranges[candidate].count >= tile_count)
        {
            range = candidate;
            break;
        }
    }
    if (tile_count != 0 && range == state.free_ranges.size())
    {
        problems.push_back(std::format("its {} tiles do not fit in the page table's free entries", tile_count));
    }
    if (state.free_indices.empty())
    {
        problems.push_back(std::format("the renderer holds its {} runtime textures already", state.maximum_textures));
    }
    if (!problems.empty())
    {
        std::string text{};
        for (const std::string& problem : problems)
        {
            text += text.empty() ? problem : "; " + problem;
        }
        throw_invalid_usage(RendererSubsystem::TEXTURES, OPERATION, std::move(text),
                            "describe a texture within the limits, or raise RendererDescription::maximum_runtime_textures / runtime_texture_entries");
    }

    // The pool: slots of stored tiles in rows and layers.
    const std::uint32_t index = state.free_indices.back();
    State::Texture& texture = state.textures[index];
    const std::uint32_t generation = texture.generation; // advanced by the last remove()
    texture = {};
    texture.generation = generation == 0 ? 1U : generation;
    texture.description = description;
    texture.name = std::string{description.debug_name};
    texture.clear_name = std::format("renderer: {} cleared", description.debug_name);
    texture.stored = description.tile_size + 2 * RENDERER_VIRTUAL_TEXTURE_BORDER;
    const std::uint32_t per_side = RENDERER_RUNTIME_POOL_SIZE / texture.stored;
    texture.across = std::min(description.slots, per_side);
    texture.down = std::min((description.slots + texture.across - 1) / texture.across, per_side);
    texture.layers = (description.slots + texture.across * texture.down - 1) / (texture.across * texture.down);
    texture.pool_extent = {.width = texture.across * texture.stored, .height = texture.down * texture.stored, .depth = 1};
    texture.image = state.device.create_image({.format = description.format,
                                               .extent = texture.pool_extent,
                                               .array_layer_count = texture.layers,
                                               .usage = ImageUsage::SAMPLED | ImageUsage::TRANSFER_DESTINATION | description.usage,
                                               .debug_name = texture.name});
    texture.view = state.device.create_image_view(
        {.image = texture.image->handle(), .type = ImageViewType::TWO_DIMENSIONAL_ARRAY, .debug_name = texture.name});
    state.free_indices.pop_back();

    // Its entries and tiles.
    State::Range& free = state.free_ranges[range];
    texture.first_entry = free.first;
    free.first += tile_count;
    free.count -= tile_count;
    texture.levels = std::move(levels);
    texture.tiles.resize(tile_count);
    for (std::uint32_t level = 0; level < texture.levels.size(); ++level)
    {
        const State::Level& at = texture.levels[level];
        for (std::uint32_t y = 0; y < at.down; ++y)
        {
            for (std::uint32_t x = 0; x < at.across; ++x)
            {
                State::Tile& tile = texture.tiles[at.first + y * at.across + x];
                tile.level = level;
                tile.x = x;
                tile.y = y;
                if (level + 1 < texture.levels.size())
                {
                    const State::Level& above = texture.levels[level + 1];
                    tile.parent = above.first + std::min(y >> 1, above.down - 1) * above.across + std::min(x >> 1, above.across - 1);
                }
            }
        }
    }
    texture.slot_tiles.assign(description.slots, NO_TILE);
    texture.free_slots.reserve(description.slots);
    for (std::uint32_t slot = description.slots; slot-- > 0;)
    {
        texture.free_slots.push_back(slot); // slot 0 taken first
    }
    texture.requested.reserve(tile_count);
    texture.invalid.reserve(tile_count);
    texture.order.reserve(tile_count);
    texture.producing.reserve(description.tiles_per_frame);
    texture.statistics.levels = static_cast<std::uint32_t>(texture.levels.size());
    texture.statistics.tiles = tile_count;
    texture.statistics.slots = description.slots;
    texture.live = true;
    ++state.live;

    // Its records.
    const std::uint32_t record = state.records_first + index * RENDERER_VIRTUAL_TEXTURE_RECORD_WORDS;
    state.set_word(record + 0, description.width);
    state.set_word(record + 1, description.height);
    state.set_word(record + 2, description.tile_size);
    state.set_word(record + 3, static_cast<std::uint32_t>(texture.levels.size()));
    state.set_word(record + 4, index);
    state.set_word(record + 5, description.wrap ? RENDERER_VIRTUAL_TEXTURE_ADDRESS_WRAP : 0U);
    for (std::uint32_t level = 0; level < texture.levels.size(); ++level)
    {
        state.set_word(record + RENDERER_VIRTUAL_TEXTURE_LEVELS_WORD + level, texture.first_entry + texture.levels[level].first);
    }
    const std::uint32_t pool = RENDERER_VIRTUAL_TEXTURE_TABLE_HEADER_WORDS + index * RENDERER_VIRTUAL_TEXTURE_POOL_WORDS;
    state.set_word(pool + 0, texture.across);
    state.set_word(pool + 1, texture.down);
    state.set_word(pool + 2, texture.layers);
    state.set_word(pool + 3, texture.stored);
    state.set_word(pool + 4, description.tile_size);
    state.set_word(pool + 5, 1);
    state.set_word(pool + 6, texture.pool_extent.width);
    state.set_word(pool + 7, texture.pool_extent.height);
    state.set_word(pool + RENDERER_VIRTUAL_TEXTURE_POOL_IMAGES_WORD, texture.view->sampled_index().value());
    return State::make(index, texture.generation);
}

void
RuntimeTextures::remove(RuntimeTextureHandle handle)
{
    State& state = *m_state;
    const std::uint32_t index = state.resolve(handle, "Renderer::remove_runtime_texture");
    State::Texture& texture = state.textures[index];

    // Its words cleared (frames in flight read their own copies), its entries given back (merged with their neighbors).
    const std::uint32_t record = state.records_first + index * RENDERER_VIRTUAL_TEXTURE_RECORD_WORDS;
    for (std::uint32_t word = 0; word < RENDERER_VIRTUAL_TEXTURE_RECORD_WORDS; ++word)
    {
        state.set_word(record + word, 0);
    }
    const std::uint32_t pool = RENDERER_VIRTUAL_TEXTURE_TABLE_HEADER_WORDS + index * RENDERER_VIRTUAL_TEXTURE_POOL_WORDS;
    for (std::uint32_t word = 0; word < RENDERER_VIRTUAL_TEXTURE_POOL_WORDS; ++word)
    {
        state.set_word(pool + word, 0);
    }
    const auto tile_count = static_cast<std::uint32_t>(texture.tiles.size());
    for (std::uint32_t entry = 0; entry < tile_count; ++entry)
    {
        state.set_word(texture.first_entry + entry, 0);
    }
    State::Range given{.first = texture.first_entry, .count = tile_count};
    const auto after = std::ranges::find_if(state.free_ranges, [&given](const State::Range& free) { return free.first > given.first; });
    auto inserted = state.free_ranges.insert(after, given);
    if (inserted + 1 != state.free_ranges.end() && inserted->first + inserted->count == (inserted + 1)->first)
    {
        inserted->count += (inserted + 1)->count;
        state.free_ranges.erase(inserted + 1);
    }
    if (inserted != state.free_ranges.begin() && (inserted - 1)->first + (inserted - 1)->count == inserted->first)
    {
        (inserted - 1)->count += inserted->count;
        state.free_ranges.erase(inserted);
    }

    // The pool's objects go once the GPU is done with them (the device defers their destruction).
    const std::uint32_t generation = texture.generation;
    texture = {};
    texture.generation = generation >= MAXIMUM_HANDLE_GENERATION ? 1U : generation + 1U;
    state.free_indices.push_back(index);
    --state.live;
}

void
RuntimeTextures::invalidate(RuntimeTextureHandle handle,
                            Vector2 minimum,
                            Vector2 maximum)
{
    constexpr std::string_view OPERATION = "Renderer::invalidate_runtime_texture";
    State& state = *m_state;
    const std::uint32_t index = state.resolve(handle, OPERATION);
    if (!std::isfinite(minimum.x) || !std::isfinite(minimum.y) || !std::isfinite(maximum.x) || !std::isfinite(maximum.y) || maximum.x < minimum.x ||
        maximum.y < minimum.y)
    {
        throw_invalid_usage(RendererSubsystem::TEXTURES, OPERATION,
                            std::format("the region ({}, {}) to ({}, {}) is not finite or not ordered", minimum.x, minimum.y, maximum.x, maximum.y),
                            "give the smallest and the largest texture coordinates of the region that changed");
    }
    State::Texture& texture = state.textures[index];
    const RuntimeTextureDescription& description = texture.description;
    const auto border = static_cast<std::int64_t>(RENDERER_VIRTUAL_TEXTURE_BORDER);
    const auto tile_size = static_cast<std::int64_t>(description.tile_size);

    // An axis's region in [0, 1] (clamped), or one turn of it (wrapped: a region a turn wide or more is all of it).
    const auto axis = [&description](float low, float high) -> std::array<double, 2>
    {
        if (!description.wrap)
        {
            return {std::clamp(double{low}, 0.0, 1.0), std::clamp(double{high}, 0.0, 1.0)};
        }
        if (double{high} - double{low} >= 1.0)
        {
            return {0.0, 1.0};
        }
        const double start = double{low} - std::floor(double{low});
        return {start, start + (double{high} - double{low})};
    };
    const std::array u = axis(minimum.x, maximum.x);
    const std::array v = axis(minimum.y, maximum.y);

    // A level's tiles whose stored texels (their borders included) read a changed texel: through the address mode.
    const auto tiles_of = [&](const std::array<double, 2>& region, std::uint32_t size, std::uint32_t count, std::uint32_t& low_out,
                              std::uint32_t& high_out)
    {
        const auto texels = static_cast<std::int64_t>(size);
        const auto first = static_cast<std::int64_t>(std::floor(region[0] * static_cast<double>(size)));
        const std::int64_t last = std::max(first + 1, static_cast<std::int64_t>(std::ceil(region[1] * static_cast<double>(size))));
        std::int64_t low = std::numeric_limits<std::int64_t>::max();
        std::int64_t high = std::numeric_limits<std::int64_t>::min();
        const auto add = [&](std::int64_t from, std::int64_t to)
        {
            low = std::min(low, std::clamp<std::int64_t>(floor_division(from - border, tile_size), 0, count - 1));
            high = std::max(high, std::clamp<std::int64_t>(floor_division(to + border - 1, tile_size), 0, count - 1));
        };
        if (!description.wrap)
        {
            add(first, last);
        }
        else if (texels <= 2 * border)
        {
            add(0, static_cast<std::int64_t>(count) * tile_size);
        }
        else
        {
            for (std::int64_t turn = -1; turn <= 1; ++turn)
            {
                const std::int64_t from = first + turn * texels;
                const std::int64_t to = last + turn * texels;
                if (to + border > 0 && from - border < static_cast<std::int64_t>(count) * tile_size)
                {
                    add(from, to);
                }
            }
        }
        low_out = static_cast<std::uint32_t>(low);
        high_out = static_cast<std::uint32_t>(high);
    };
    for (std::uint32_t level = 0; level < texture.levels.size(); ++level)
    {
        const State::Level& at = texture.levels[level];
        std::array<std::uint32_t, 2> columns{};
        std::array<std::uint32_t, 2> rows{};
        tiles_of(u, tile_level_size(description.width, level), at.across, columns[0], columns[1]);
        tiles_of(v, tile_level_size(description.height, level), at.down, rows[0], rows[1]);
        for (std::uint32_t y = rows[0]; y <= rows[1]; ++y)
        {
            for (std::uint32_t x = columns[0]; x <= columns[1]; ++x)
            {
                const std::uint32_t tile = at.first + y * at.across + x;
                State::Tile& reached = texture.tiles[tile];
                if (reached.slot != NO_SLOT && !reached.invalid)
                {
                    reached.invalid = true;
                    texture.invalid.push_back(tile);
                    ++texture.statistics.total_invalidated;
                }
            }
        }
    }
}

auto
RuntimeTextures::index_of(RuntimeTextureHandle handle,
                          std::string_view operation) const -> std::uint32_t
{
    return m_state->resolve(handle, operation);
}

auto
RuntimeTextures::wraps(RuntimeTextureHandle handle) const -> bool
{
    return m_state->textures[m_state->resolve(handle, "Renderer::runtime_material_texture")].description.wrap;
}

auto
RuntimeTextures::statistics(RuntimeTextureHandle handle) const -> RuntimeTextureStatistics
{
    const State& state = *m_state;
    const State::Texture& texture = state.textures[state.resolve(handle, "Renderer::runtime_texture_statistics")];
    RuntimeTextureStatistics statistics = texture.statistics;
    statistics.resident_tiles = texture.resident;
    statistics.requests = static_cast<std::uint32_t>(texture.requested.size());
    statistics.invalid_tiles = static_cast<std::uint32_t>(
        std::ranges::count_if(texture.invalid, [&texture](std::uint32_t tile) { return texture.tiles[tile].invalid && texture.tiles[tile].slot != NO_SLOT; }));
    return statistics;
}

auto
RuntimeTextures::words() const noexcept -> std::span<const std::uint32_t>
{
    return m_state->mirror;
}

auto
RuntimeTextures::sampler() const noexcept -> SamplerIndex
{
    return m_state->sampler->bindless_index();
}

auto
RuntimeTextures::live() const noexcept -> std::uint32_t
{
    return m_state->live;
}

void
RuntimeTextures::declare_frame(RenderGraph& graph)
{
    State& state = *m_state;
    const std::uint64_t now = graph.frame();
    if (state.declared_frame == now)
    {
        return;
    }
    state.declared_frame = now;
    state.read_back = false;
    state.frame.table = NO_TEXTURE;
    state.frame.feedback = {};
    std::ranges::fill(state.frame.pools, GraphTexture{});
    if (state.live == 0)
    {
        return;
    }

    // What the views asked for, then what each texture renders (the page table's words follow).
    state.collect(graph, now);
    for (std::uint32_t index = 0; index < state.textures.size(); ++index)
    {
        if (state.textures[index].live)
        {
            state.select(state.textures[index], index, now);
        }
    }

    // The frame's copy: the frame that read it last is done; it receives every word it lacks.
    const auto copy = static_cast<std::uint32_t>(now % state.copies);
    if (now >= state.copies)
    {
        graph.wait_for_frame(now - state.copies);
    }
    if (state.changed_low < state.changed_high)
    {
        for (std::array<std::uint32_t, 2>& stale : state.stale)
        {
            stale = {std::min(stale[0], state.changed_low), std::max(stale[1], state.changed_high)};
        }
        state.changed_low = 0xFFFFFFFFU;
        state.changed_high = 0;
    }
    std::array<std::uint32_t, 2>& stale = state.stale[copy];
    if (stale[0] < stale[1])
    {
        std::memcpy(state.tables[copy]->mapped_memory().data() + std::size_t{stale[0]} * 4, state.mirror.data() + stale[0],
                    std::size_t{stale[1] - stale[0]} * 4);
        stale = {0xFFFFFFFFU, 0};
    }
    state.frame.table = state.tables[copy]->bindless_index().value();

    // Each pool imported, cleared before its first tiles, written by its producer.
    for (std::uint32_t index = 0; index < state.textures.size(); ++index)
    {
        State::Texture& texture = state.textures[index];
        if (!texture.live)
        {
            continue;
        }
        ImportedTexture imported = ImportedTexture::of(*texture.image, texture.view->handle());
        imported.sampled_index = texture.view->sampled_index();
        imported.initial_state = texture.cleared ? ResourceState::SHADER_SAMPLED_READ : ResourceState::UNDEFINED;
        imported.final_state = ResourceState::SHADER_SAMPLED_READ;
        GraphTexture pool = graph.import_texture(imported);
        if (!texture.cleared)
        {
            struct Clear
            {
                GraphTexture pool{};
            };
            const Clear& cleared = graph.add_compute_pass<Clear>(
                texture.clear_name,
                [&](PassBuilder& pass, Clear& data) { data.pool = pass.write(pool, ResourceState::TRANSFER_DESTINATION, TextureRange::all()); },
                [](const Clear& data, PassContext& context, ComputeRecorder& recorder)
                { recorder.clear_color_image(context.image(data.pool), ImageLayout::TRANSFER_DESTINATION, {0.0F, 0.0F, 0.0F, 0.0F}); });
            pool = cleared.pool;
            texture.cleared = true;
        }
        if (!texture.producing.empty())
        {
            const RuntimeTexturePool written{.texture = pool,
                                             .storage = texture.view->storage_index(),
                                             .format = texture.description.format,
                                             .extent = texture.pool_extent,
                                             .layers = texture.layers};
            pool = texture.description.producer->produce(graph, texture.producing, written);
            if (!pool.is_valid())
            {
                throw_invalid_usage(RendererSubsystem::TEXTURES, "RuntimeTileProducer::produce",
                                    std::format("the producer of '{}' returned no version of the pool", texture.name),
                                    "return the version of the pool its passes left (PassBuilder::read_write's result)");
            }
        }
        state.frame.pools[index] = pool;
    }

    // The frame's feedback, cleared: no entry, the capacity.
    struct Clear
    {
        GraphBuffer feedback{};
        std::uint32_t capacity{0};
    };
    const GraphBuffer feedback = graph.create_buffer({.size = state.feedback_bytes, .debug_name = state.feedback_name});
    const Clear& cleared = graph.add_transfer_pass<Clear>(
        state.feedback_clear_name,
        [&](PassBuilder& pass, Clear& data)
        {
            data.capacity = state.feedback_capacity;
            data.feedback = pass.write(feedback, ResourceState::TRANSFER_DESTINATION);
        },
        [](const Clear& data, PassContext& context, TransferRecorder& recorder)
        {
            recorder.fill_buffer(context.buffer(data.feedback), 0, 4, 0);
            recorder.fill_buffer(context.buffer(data.feedback), 4, 4, data.capacity);
            recorder.fill_buffer(context.buffer(data.feedback), 8, 8, 0);
        });
    state.frame.feedback = cleared.feedback;
}

auto
RuntimeTextures::frame() const noexcept -> const RuntimeTextureFrame&
{
    return m_state->frame;
}

void
RuntimeTextures::feedback_written(GraphBuffer version) noexcept
{
    if (version.is_valid())
    {
        m_state->frame.feedback = version;
    }
}

void
RuntimeTextures::finish_frame(RenderGraph& graph)
{
    State& state = *m_state;
    const std::uint64_t now = graph.frame();
    if (state.declared_frame != now || state.read_back || !state.frame.feedback.is_valid())
    {
        return;
    }
    state.read_back = true;
    const auto slot = static_cast<std::size_t>(now % state.copies);
    ImportedBuffer readback = ImportedBuffer::of(*state.readbacks[slot]);
    readback.initial_state = ResourceState::UNDEFINED;
    readback.final_state = ResourceState::HOST_READ;
    const GraphBuffer host = graph.import_buffer(readback);
    state.readback_frames[slot] = now;
    struct Copy
    {
        GraphBuffer feedback{};
        GraphBuffer host{};
        std::uint64_t bytes{0};
    };
    const Copy& copied = graph.add_transfer_pass<Copy>(
        state.feedback_copy_name,
        [&](PassBuilder& pass, Copy& data)
        {
            data.bytes = state.feedback_bytes;
            data.feedback = state.frame.feedback;
            pass.read(state.frame.feedback, ResourceState::TRANSFER_SOURCE);
            data.host = pass.write(host, ResourceState::TRANSFER_DESTINATION);
        },
        [](const Copy& data, PassContext& context, TransferRecorder& recorder)
        {
            const std::array regions{BufferCopyRegion{.source_offset = 0, .destination_offset = 0, .size = data.bytes}};
            recorder.copy_buffer(context.buffer(data.feedback), context.buffer(data.host), regions);
        });
    static_cast<void>(copied);
}

} // namespace gfx::renderer
