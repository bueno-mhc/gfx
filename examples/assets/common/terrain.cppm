/// @file terrain.cppm
/// @brief The asset examples' terrain (module asset_examples.terrain): a height field 2 km across of five waves (evaluated with
///        its slopes here and again in terrain.glsl), its colors cooked from a procedural tiled source into one virtual texture,
///        and the renderer drawing it as a grid whose fragments sample the texture through gfx/assets/virtual_texture.glsl and
///        write the tiles they want as feedback. The programs that list it compile terrain.vert and terrain.frag.
export module asset_examples.terrain;

export import gfx;
export import gfx.camera;
export import gfx.assets.import;

import std;

export namespace asset_examples
{

/// The terrain texture's head; its tile data is the GUID derived from it (as the cooker names it).
constexpr gfx::assets::AssetGuid TERRAIN_GUID = *gfx::assets::AssetGuid::parse("7d4c2b1a-9e8f-4a6b-8c3d-2e1f0a9b8c01");

/// The terrain: meters across (centered on the origin) and the water's surface.
constexpr float TERRAIN_SIZE = 2048.0F;
constexpr float WATER_LEVEL = -28.0F;

/// The ground's height at a point and its slopes along x and z.
struct TerrainPoint
{
    float height = 0.0F;
    float slope_x = 0.0F;
    float slope_z = 0.0F;
};

/// @brief The height field of terrain.glsl's terrain_height() at (@p x, @p z) with its derivatives.
[[nodiscard]] auto terrain(float x,
                           float z) noexcept -> TerrainPoint;

/// @brief Where a camera may be above the ground at (@p x, @p z): the ground or the water, whichever is higher.
[[nodiscard]] auto surface_height(float x,
                                  float z) noexcept -> float;

/// What the terrain texture's content is (its stamp) and what cooking it did (the HUDs).
struct TerrainContent
{
    std::uint32_t size = 8192;                                                ///< Texels along each side.
    gfx::assets::TextureEncoding encoding = gfx::assets::TextureEncoding::BC1; ///< The tiles' encoding.
    double seconds = 0.0;                                                     ///< Cooking took (0: cooked by an earlier run).
    std::uint32_t tiles = 0;                                                  ///< Tiles cooked.
    std::uint64_t data_bytes = 0;                                             ///< The tile data's bytes.
    std::uint64_t pack_bytes = 0;                                             ///< The pack's size.
    std::uint64_t peak_row_bytes = 0;                                         ///< The most row bytes the cooker held at once.
};

/// @brief The pack `<root>/terrain.gfxpack` holding the terrain's texture (head TERRAIN_GUID), cooked when it is missing, holds
///        another size or encoding, or @p regenerate asks: rows of the terrain's colors made on a scheduler of their own, the
///        tiles encoded on @p jobs, the head compressed and the tile data stored as it is.
/// @throws std::runtime_error when the texture does not cook.
[[nodiscard]] auto prepare_terrain_texture(const std::filesystem::path& root,
                                           TerrainContent content,
                                           bool regenerate,
                                           gfx::JobScheduler& jobs) -> TerrainContent;

/// What the terrain shows.
enum class TerrainView : std::uint8_t
{
    TEXTURE,   ///< The texture.
    LEVELS,    ///< The level each pixel reads, a color each.
    FALLBACKS, ///< Where a coarser tile stands in for the one wanted.
};

/// The views' names (a HUD's combo).
constexpr std::array<std::string_view, 3> TERRAIN_VIEW_NAMES{"Texture", "Levels read", "Fallbacks"};

/// What TerrainRenderer::draw() draws with.
struct TerrainDraw
{
    std::uint32_t table = 0;          ///< The page-table copy this frame reads (its storage-buffer index).
    std::uint32_t texture = 0;        ///< The texture's index in the provider.
    std::uint32_t feedback = 0;       ///< This frame's feedback buffer (its storage-buffer index).
    std::uint64_t frame = 0;          ///< The frame (its feedback turn).
    std::uint32_t grid = 512;         ///< Cells along each side.
    TerrainView view = TerrainView::TEXTURE;
    bool write_feedback = true;       ///< One pixel of each 8 x 8 square writes the tile it wanted.
};

/// The terrain's pipeline (no vertex buffer: the grid comes from the vertex index) and the pools' sampler.
class TerrainRenderer
{
public:
    /// @brief Its pipeline, for color attachments of @p color_format and the examples' depth format.
    TerrainRenderer(gfx::Device& device,
                    gfx::Format color_format);

    /// @brief Draws the grid seen by @p camera, sampling the texture through the page table.
    void draw(gfx::RenderingCommands& commands,
              const gfx::camera::Camera& camera,
              const TerrainDraw& what) const;

private:
    bool m_encode_srgb = false;
    std::unique_ptr<gfx::ShaderModule> m_vertex{};
    std::unique_ptr<gfx::ShaderModule> m_fragment{};
    std::unique_ptr<gfx::GraphicsPipeline> m_pipeline{};
    std::unique_ptr<gfx::Sampler> m_sampler{};
};

} // namespace asset_examples
