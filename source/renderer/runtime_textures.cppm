/// @file runtime_textures.cppm
/// @brief Runtime virtual textures (render-design.md R9c): textures too large to keep whose tiles the GPU renders when a view asks
///        for them, kept in a pool, and rendered again where the application says the content changed. The Renderer owns them
///        (Renderer::add_runtime_texture()); a RuntimeTileProducer declares the passes rendering the tiles; materials sample them
///        through the renderer's page table (the layout of gfx/renderer/virtual_texture.glsl, as streamed virtual textures are), by
///        their texture coordinates or the world's x and z (TextureCoordinates::WORLD_XZ: a terrain's layers blended once, decals
///        baked into the ground).
///
/// @code
/// class Ground final : public gfx::renderer::RuntimeTileProducer
/// {
///     auto produce(RenderGraph& graph, std::span<const RuntimeTile> tiles, const RuntimeTexturePool& pool) -> GraphTexture override
///     {
///         // one compute pass writing each tile's stored texels (pass.read_write(pool.texture, ...), pool.storage)
///     }
/// };
/// Ground ground;
/// const RuntimeTextureHandle texture = renderer.add_runtime_texture({.width = 16384, .height = 16384, .producer = &ground});
/// material.textures[std::to_underlying(TextureSlot::BASE_COLOR)] = renderer.runtime_material_texture(
///     texture, {.scale = {.x = 1.0F / 2048.0F, .y = 1.0F / 2048.0F}}, TextureCoordinates::WORLD_XZ);
/// // a road painted: that part rendered again
/// renderer.invalidate_runtime_texture(texture, {.x = 0.25F, .y = 0.5F}, {.x = 0.26F, .y = 0.52F});
/// @endcode
///
/// The tiles the views' resolves sample are reported to the renderer (one pixel of each RENDERER_FEEDBACK_PERIOD square a frame) and
/// read back once their frame is done; the next frames render the missing ones coarse first (a tile only while its parent is resident,
/// so that every texel has a resident ancestor to fall back to), at most `tiles_per_frame` a frame, evicting the least recently used
/// tiles none of whose children are resident. Everything runs on the graphics queue in the frame's render graph: a tile rendered in a
/// frame is sampled by that frame's views, and a slot is overwritten only after every earlier frame's reads.
export module gfx.renderer:runtime_textures;

import std;
import gfx.core.math;
import gfx.core.types;
import gfx.enums;
import gfx.handles;
import gfx.interface;
import gfx.render_graph;
import gfx.renderer.enums;
import gfx.renderer.handles;

export namespace gfx::renderer
{

/// @brief A tile a RuntimeTileProducer renders: its place in the texture and in the pool.
struct RuntimeTile
{
    RuntimeTextureHandle texture{}; ///< The texture.
    std::uint32_t level = 0;        ///< The level of detail (0: the finest).
    std::uint32_t x = 0;            ///< The tile's column at that level.
    std::uint32_t y = 0;            ///< The tile's row at that level.
    std::uint32_t level_width = 0;  ///< The level's texels across (max(1, width >> level)).
    std::uint32_t level_height = 0; ///< The level's texels down.
    std::int32_t first_x = 0;       ///< The level's texel column of the first stored texel (the border starts left of the tile).
    std::int32_t first_y = 0;       ///< The level's texel row of the first stored texel.
    std::uint32_t stored_size = 0;  ///< Texels a side the producer writes: the tile's and RENDERER_VIRTUAL_TEXTURE_BORDER on each side.
    Offset pool_offset{};           ///< The pool layer's texel receiving the first stored texel.
    std::uint32_t pool_layer = 0;   ///< The pool's array layer.
    bool wrap = false;              ///< The texture repeats (texels past the level's edge are the opposite edge's; else the edge's).
};

/// @brief A runtime virtual texture's pool, as a producer writes it.
struct RuntimeTexturePool
{
    render_graph::GraphTexture texture{}; ///< The pool as the frame left it (a 2D array texture): write it with read_write().
    StorageImageIndex storage{};          ///< A storage view of every layer (a 2D array view; valid with ImageUsage::STORAGE).
    Format format = Format::UNDEFINED;    ///< Its format.
    Extent extent{};                      ///< A layer's extent.
    std::uint32_t layers = 0;             ///< Its array layers.
};

/// @brief Renders a runtime virtual texture's tiles. For each tile, texel (pool_offset.x + i, pool_offset.y + j) of layer pool_layer
///        (i, j < stored_size) receives the level's texel (first_x + i, first_y + j), whose center lies at texture coordinates
///        ((first_x + i + ½) / level_width, (first_y + j + ½) / level_height); texels past the level's edge take the address mode's
///        (wrap: the opposite edge's, else the nearest edge texel's). The pool holds the texture's other tiles: write it with
///        PassBuilder::read_write(), not write() (which discards its contents), on the graphics queue. A texture's levels are
///        pictures of one content (level l + 1 the average of level l's 2 × 2 texels, or the content sampled at the level's texel
///        centers): trilinear sampling blends them. Called during Renderer::declare(), before the views' passes.
class RuntimeTileProducer
{
public:
    virtual ~RuntimeTileProducer() = default;

    /// @brief Declares on @p graph the passes rendering @p tiles into @p pool and returns the version of the pool they left.
    virtual auto produce(render_graph::RenderGraph& graph,
                         std::span<const RuntimeTile> tiles,
                         const RuntimeTexturePool& pool) -> render_graph::GraphTexture = 0;
};

/// @brief Describes a runtime virtual texture.
struct RuntimeTextureDescription
{
    std::uint32_t width = 4096;                ///< Texels across at level 0 (at most RENDERER_MAXIMUM_RUNTIME_TEXTURE_SIZE).
    std::uint32_t height = 4096;               ///< Texels down at level 0.
    std::uint32_t tile_size = 128;             ///< Texels a side of a tile (RENDERER_MINIMUM/MAXIMUM_RUNTIME_TILE_SIZE).
    Format format = Format::R8G8B8A8_UNORM;    ///< The pool's format: what the material reads (a UNORM pool holds linear values).
    ImageUsage usage = ImageUsage::STORAGE;    ///< How the producer writes the pool (STORAGE, COLOR_ATTACHMENT; sampled and cleared always).
    bool wrap = false;                         ///< The texture repeats (else its edges are clamped).
    std::uint32_t slots = 256;                 ///< Tiles kept at most (at least the levels: a tile with every ancestor).
    std::uint32_t tiles_per_frame = 16;        ///< Tiles rendered a frame at most (the coarsest tile and invalidated ones first).
    RuntimeTileProducer* producer = nullptr;   ///< Renders its tiles (outlives the texture).
    std::string_view debug_name = "runtime texture"; ///< Name of its pool.
};

/// @brief What a runtime virtual texture holds and did.
struct RuntimeTextureStatistics
{
    std::uint32_t levels = 0;            ///< Its levels of detail.
    std::uint32_t tiles = 0;             ///< Its tiles over every level.
    std::uint32_t slots = 0;             ///< Tiles its pool holds at most.
    std::uint32_t resident_tiles = 0;    ///< Tiles in the pool now.
    std::uint32_t requests = 0;          ///< Tiles asked for and not rendered yet.
    std::uint32_t invalid_tiles = 0;     ///< Resident tiles waiting to be rendered again.
    std::uint32_t produced = 0;          ///< Tiles rendered by the last frame.
    std::uint64_t total_produced = 0;    ///< Tiles rendered in all (again after an invalidation included).
    std::uint64_t total_evicted = 0;     ///< Tiles evicted to make room.
    std::uint64_t total_invalidated = 0; ///< Resident tiles an invalidation reached.
    std::uint64_t feedback_entries = 0;  ///< Feedback entries read back for it.
};

} // namespace gfx::renderer

namespace gfx::renderer
{

/// What a frame's views read and write of the runtime textures (RuntimeTextures::frame()).
struct RuntimeTextureFrame
{
    std::uint32_t table = NO_TEXTURE;                     // the frame's page-table copy's storage index (the views' constants)
    render_graph::GraphBuffer feedback{};                 // the frame's feedback, cleared (invalid: no texture)
    std::vector<render_graph::GraphTexture> pools{};      // every texture's pool as its tiles left it, by index (invalid: none)
};

/// The runtime virtual textures of a Renderer: their pools, page table, residency and feedback (runtime_textures.cpp).
class RuntimeTextures
{
public:
    RuntimeTextures(Device& device,
                    std::uint32_t maximum_textures,
                    std::uint32_t maximum_entries,
                    std::uint32_t feedback_capacity,
                    std::uint32_t frames_in_flight);
    ~RuntimeTextures();
    RuntimeTextures(const RuntimeTextures&) = delete;
    auto operator=(const RuntimeTextures&) -> RuntimeTextures& = delete;

    auto add(const RuntimeTextureDescription& description) -> RuntimeTextureHandle;
    void remove(RuntimeTextureHandle texture);
    void invalidate(RuntimeTextureHandle texture,
                    Vector2 minimum,
                    Vector2 maximum);
    /// The texture's index in the page table (the material slot's).
    [[nodiscard]] auto index_of(RuntimeTextureHandle texture,
                                std::string_view operation) const -> std::uint32_t;
    [[nodiscard]] auto wraps(RuntimeTextureHandle texture) const -> bool;
    [[nodiscard]] auto statistics(RuntimeTextureHandle texture) const -> RuntimeTextureStatistics;
    /// The page table's words as the next frame's copy will hold them.
    [[nodiscard]] auto words() const noexcept -> std::span<const std::uint32_t>;
    [[nodiscard]] auto sampler() const noexcept -> SamplerIndex;
    [[nodiscard]] auto live() const noexcept -> std::uint32_t;

    /// The frame's feedback read back, its tiles rendered, the page table written, the feedback cleared (before the views).
    void declare_frame(render_graph::RenderGraph& graph);
    [[nodiscard]] auto frame() const noexcept -> const RuntimeTextureFrame&;
    /// The version of the frame's feedback a resolve left.
    void feedback_written(render_graph::GraphBuffer version) noexcept;
    /// The frame's feedback copied to the host (after the views).
    void finish_frame(render_graph::RenderGraph& graph);

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace gfx::renderer
