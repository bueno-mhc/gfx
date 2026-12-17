/// @file virtual_world.cppm
/// @brief The asset examples' virtualized world (module asset_examples.virtual_world): a world whose every piece of geometry —
///        the ground included — is virtualized geometry, colored by a virtual texture, streamed in cells. No level-of-detail
///        system of its own: each cell's terrain is a patch of a meter's grid with its relief, each rock, tree and wall the
///        full-detail mesh it was modeled as; the clusters a compute traversal chooses each frame are the level of detail, and the
///        pages streamed are what that cut needs, so a cell far away costs a few clusters and a few pages, not a mesh of its own.
///
/// Content (written and cooked on a first run, or when its settings change): one glTF scene of the whole world — a terrain
/// patch per cell (65 x 65 vertices, its borders shared exactly with its neighbors' and locked by the cooker: the patches meet
/// at every level), three rocks, a tree (a trunk and a crown), a stone wall, each a mesh shared by its instances — with a sidecar
/// asking for a world of cells of 64 m (`"scene": {"world": ...}`), every mesh as virtualized geometry in pages of 16 KiB
/// (`"geometry": {"minimum_triangles": 1, ...}`) and, for the open-world example's physics, triangle-mesh collision shapes
/// (`"collision": "TRIANGLE_MESH"`); and the terrain's virtual texture (asset_examples.terrain). A village stands near the
/// middle: a plateau, an alley between two rows of walls, a plaza.
///
/// Run time: VirtualWorld owns an AssetManager over both packs, a GraphicsGpuSink, a VirtualTextureProvider (the terrain's
/// fragments write feedback), a GeometryPageProvider (the traversal writes feedback), the cluster renderer, a WorldStreamer and
/// the activator turning a cell's instances into cluster instances — adding each geometry to the provider when a cell first
/// uses it, removing it when the last cell using it goes, the cell ACTIVE once its geometries are drawable — and a
/// ResidencyGovernor holding them all under one GPU budget. More activators (the physics') and streaming sources can be added.
export module asset_examples.virtual_world;

export import gfx;
export import gfx.camera;
export import gfx.assets;
export import gfx.assets.graphics;
export import gfx.assets.import;
export import asset_examples.application;
export import asset_examples.clusters;
export import asset_examples.content;
export import asset_examples.terrain;

import std;

export namespace asset_examples
{

/// The world's scene (its world asset, cells and parts are GUIDs derived from it).
constexpr gfx::assets::AssetGuid VIRTUAL_WORLD_GUID = *gfx::assets::AssetGuid::parse("5e2d8c4a-7b1f-4a3e-9d6c-1f0e3b2a4c01");
/// The props' scene (VirtualWorldSettings::props): plain meshes, not virtualized — what moves is drawn with MeshRenderer.
constexpr gfx::assets::AssetGuid VIRTUAL_WORLD_PROPS_GUID = *gfx::assets::AssetGuid::parse("5e2d8c4a-7b1f-4a3e-9d6c-1f0e3b2a4c02");

/// The props' meshes (mesh/<index> of the props' scene): a cylinder of radius 1 from y = -0.5 to 0.5, a sphere of radius 1, a
/// box of side 1 — all centered on their origin, scaled by the draw.
enum class PropMesh : std::uint8_t
{
    CYLINDER,
    SPHERE,
    BOX,
};

/// @brief The GUID of the props' mesh @p mesh.
[[nodiscard]] auto prop_mesh_guid(PropMesh mesh) -> gfx::assets::AssetGuid;

/// A cell's side, and the terrain patches' grid spacing (a patch has WORLD_PATCH_QUADS quads a side).
constexpr float WORLD_CELL_SIZE = 64.0F;
constexpr std::uint32_t WORLD_PATCH_QUADS = 64;

/// The decoded size of the geometry's pages (the cooker's page size; the provider's slots).
constexpr std::uint32_t WORLD_PAGE_BYTES = 16U * 1024U;

/// The village: its plateau's radius (flat within, blending into the terrain out to the outer radius), the alley's walls.
constexpr float VILLAGE_INNER_RADIUS = 34.0F;
constexpr float VILLAGE_OUTER_RADIUS = 72.0F;
constexpr float WALL_LENGTH = 8.0F;    ///< A wall segment: meters along it.
constexpr float WALL_HEIGHT = 3.0F;    ///< Above the ground (1.5 m more below it).
constexpr float WALL_THICKNESS = 0.7F;
constexpr float ALLEY_HALF_WIDTH = 3.6F; ///< From the alley's axis to each row's inner face.
constexpr std::uint32_t ALLEY_SEGMENTS = 5;

/// What the world's meshes are.
enum class WorldPiece : std::uint8_t
{
    TERRAIN, ///< A cell's ground: colored by the virtual texture.
    ROCK,
    TRUNK,
    CROWN,
    WALL,
};

/// The pieces' names.
constexpr std::array<std::string_view, 5> WORLD_PIECE_NAMES{"terrain", "rocks", "trunks", "crowns", "walls"};

/// What the world holds.
struct VirtualWorldSettings
{
    std::uint32_t cells = 16;                                                  ///< Cells along each side (4 to 32).
    std::uint32_t detail = 7;                                                  ///< The rocks' detail (5: 8k triangles, 9: 1M).
    std::uint32_t texture_size = 8192;                                         ///< The terrain texture's texels a side.
    gfx::assets::TextureEncoding encoding = gfx::assets::TextureEncoding::BC1; ///< Its tiles' encoding.
    bool collision = false;                                                    ///< Triangle-mesh collision shapes for every mesh.
    bool props = false;                                                        ///< Cook the props' meshes too (PropMesh).
    bool regenerate = false;                                                   ///< Write and cook it again.
};

/// A placed piece of the world (its mesh's origin at the position, turned about Y).
struct Placement
{
    std::uint32_t mesh = 0; ///< The scene's mesh.
    gfx::Vector3 position{};
    float yaw = 0.0F;
};

/// Where the world's things are: the same for the same settings (a fixed seed).
struct WorldPlan
{
    std::uint32_t cells = 0;
    float extent = 0.0F;                         ///< Meters along each side (centered on the origin).
    gfx::Vector3 village{};                      ///< The plateau's center, on the ground.
    gfx::Vector3 alley_start{};                  ///< The alley's axis (along X), on the ground.
    gfx::Vector3 alley_end{};
    gfx::Vector3 plaza{};                        ///< The plaza's center (south of the alley), on the ground.
    std::vector<Placement> placements{};         ///< Every placed mesh but the terrain patches.
    std::vector<WorldPiece> mesh_pieces{};       ///< What each mesh of the scene is.
    std::vector<std::uint64_t> mesh_triangles{}; ///< Each mesh's triangles.
    std::uint32_t rocks = 0;
    std::uint32_t trees = 0;
    std::uint32_t walls = 0;
};

/// @brief The world's plan for @p settings (cells and detail).
[[nodiscard]] auto plan_virtual_world(const VirtualWorldSettings& settings) -> WorldPlan;

/// @brief The ground's height at (@p x, @p z): the terrain's, its relief (a few decimeters), the village's plateau.
[[nodiscard]] auto ground_height(float x,
                                 float z) noexcept -> float;

/// What preparing the content did.
struct VirtualWorldContent
{
    WorldPlan plan{};
    TerrainContent texture{};       ///< The terrain's texture.
    CookReport world{};             ///< world.gfxpack (cooked now, or its size when it was there).
    bool cooked = false;            ///< The world was cooked by this run.
    std::uint64_t triangles = 0;    ///< Triangles of every instance at full detail.
    std::uint32_t instances = 0;    ///< Instances, terrain patches included.
};

/// @brief world.gfxpack and terrain.gfxpack in @p root, written and cooked when missing, made for other settings or asked to;
///        cooking on @p jobs.
/// @throws std::runtime_error when they do not cook.
[[nodiscard]] auto prepare_virtual_world(const std::filesystem::path& root,
                                         const VirtualWorldSettings& settings,
                                         gfx::JobScheduler& jobs) -> VirtualWorldContent;

/// What the world shows.
enum class WorldView : std::uint8_t
{
    SHADED,            ///< Lit, the terrain textured.
    CLUSTERS,          ///< A color per cluster.
    LEVELS,            ///< A color per cluster level.
    PAGES,             ///< A color per page.
    TEXTURE_LEVELS,    ///< The terrain texture's level each pixel reads.
    TEXTURE_FALLBACKS, ///< Where a coarser tile stands in for the one wanted.
};

/// The views' names (a HUD's combo).
constexpr std::array<std::string_view, 6> WORLD_VIEW_NAMES{"Shaded", "Clusters", "Cluster levels", "Pages", "Texture levels", "Texture fallbacks"};

/// What VirtualWorld needs.
struct VirtualWorldDescription
{
    gfx::Device* device = nullptr;
    gfx::Format color_format = gfx::Format::B8G8R8A8_SRGB;
    std::filesystem::path content{};                              ///< Where the packs are.
    const VirtualWorldContent* prepared = nullptr;                ///< Its plan and texture (kept alive by the caller).
    gfx::JobScheduler* jobs = nullptr;                            ///< The manager's and the providers' jobs.
    std::vector<gfx::assets::CellActivator*> activators{};        ///< Activators after the drawing one (the physics').
    std::function<void(gfx::assets::AssetManager&)> register_types{}; ///< Registers more asset types before the first request.
    float load_radius = 320.0F;                                   ///< The streamer's radii.
    float unload_radius = 400.0F;
    std::uint32_t geometry_slots = 8192;                          ///< The geometry pool's pages (WORLD_PAGE_BYTES each).
};

/// The world's numbers (a HUD).
struct VirtualWorldStatistics
{
    std::uint32_t geometries = 0;      ///< Geometries the provider streams now.
    std::uint64_t geometries_added = 0;
    std::uint64_t geometries_removed = 0;
    std::uint64_t geometries_refused = 0; ///< Geometries the provider refused (a page larger than its slots, no room).
    std::uint32_t instances = 0;       ///< Instances drawn (the active cells').
    std::uint64_t full_triangles = 0;  ///< Their triangles at full detail.
    std::array<std::uint32_t, 5> pieces{}; ///< Instances drawn per WorldPiece.
};

/// @brief The world streamed around one or more sources and drawn (see the file's description).
class VirtualWorld
{
public:
    /// @brief Mounts the packs and starts loading the world and the texture's head.
    /// @throws std::runtime_error when a pack cannot be mounted.
    explicit VirtualWorld(const VirtualWorldDescription& description);
    ~VirtualWorld();
    VirtualWorld(const VirtualWorld&) = delete;
    auto operator=(const VirtualWorld&) -> VirtualWorld& = delete;

    /// @brief The frame's streaming: a pump, the providers and the streamer started once their assets are READY, the camera's
    ///        source moved (@p eye, @p velocity, @p view), the streamer's update, a pump, the cluster instances rebuilt when cells
    ///        came or went. Its first call with a streamer fast travels the camera's source to @p eye.
    void update(std::uint64_t frame,
                gfx::Vector3 eye,
                gfx::Vector3 velocity,
                gfx::Vector3 view);

    /// @brief Before the scene's pass: the feedback of the frame FRAMES_IN_FLIGHT ago given to the providers, the governor, the
    ///        providers' updates, the feedback buffers cleared, the traversal.
    void prepare(gfx::GraphicsRecorder& recorder,
                 const ExampleFrame& frame,
                 const gfx::camera::Camera& camera,
                 const ClusterSettings& settings);

    /// @brief In the scene's pass: the clusters, the terrain textured (its fragments writing feedback); with @p wireframe,
    ///        their triangles' edges over them (ClusterRenderer::draw_wireframe()).
    void draw(gfx::RenderingCommands& commands,
              const ExampleFrame& frame,
              WorldView view,
              bool wireframe = false) const;

    /// @brief After the passes: the feedback and the traversal's counts copied for the CPU.
    void finish(gfx::GraphicsRecorder& recorder,
                const ExampleFrame& frame);

    /// @brief The frame's submission waits for the sink's copies.
    void synchronize(std::vector<gfx::TimelineSemaphoreWait>& waits) const;

    /// @brief Whether the texture is READY, the streamer started, no fast travel going on and every active cell drawable.
    [[nodiscard]] auto ready() const noexcept -> bool;

    /// @brief Moves the camera's source to @p destination at once: its cells loaded and activated before anything else
    ///        (fast_travel_progress() tells when). False before the streamer started.
    auto fast_travel(gfx::Vector3 destination) -> bool;

    /// @brief Another streaming source (e.g. where simulated characters live): its cells kept active like the camera's.
    ///        Null before the streamer started.
    [[nodiscard]] auto add_source(gfx::Vector3 position,
                                  float radius_scale = 1.0F) -> std::optional<gfx::assets::StreamingSourceHandle>;

    /// @brief Whether the cell holding @p point is ACTIVE.
    [[nodiscard]] auto active_at(gfx::Vector3 point) const noexcept -> bool;

    [[nodiscard]] auto manager() noexcept -> gfx::assets::AssetManager&;
    [[nodiscard]] auto sink() noexcept -> gfx::assets::GraphicsGpuSink&;
    [[nodiscard]] auto governor() noexcept -> gfx::assets::ResidencyGovernor&;
    [[nodiscard]] auto streamer() const noexcept -> const gfx::assets::WorldStreamer*;
    [[nodiscard]] auto streamer() noexcept -> gfx::assets::WorldStreamer*;
    [[nodiscard]] auto textures() const noexcept -> const gfx::assets::VirtualTextureProvider*;
    [[nodiscard]] auto geometry() const noexcept -> const gfx::assets::GeometryPageProvider&;
    [[nodiscard]] auto clusters() const noexcept -> const ClusterRenderer&;
    [[nodiscard]] auto world_view() const noexcept -> const gfx::assets::WorldView*;
    [[nodiscard]] auto statistics() const noexcept -> VirtualWorldStatistics;
    [[nodiscard]] auto plan() const noexcept -> const WorldPlan&;

    /// @brief The world asset (another streamer can stream it too: a physics one of smaller radii, say).
    [[nodiscard]] auto world_asset() const noexcept -> const gfx::assets::AssetReference<gfx::assets::WorldAsset>&;
    [[nodiscard]] auto load_radius() const noexcept -> float;
    [[nodiscard]] auto unload_radius() const noexcept -> float;

    /// @brief The world position of @p point (cells of WORLD_CELL_SIZE).
    [[nodiscard]] static auto position_of(gfx::Vector3 point) -> gfx::assets::WorldPosition;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

/// @brief Draws the world's cells (colored by their streaming state) around the camera's position @p eye looking along
///        @p forward, with the radii, in a square of @p side UI units; a legend below.
void draw_cell_map(gfx::ui::UiFrame& ui,
                   const VirtualWorld& world,
                   gfx::Vector3 eye,
                   gfx::Vector3 forward,
                   float side = 232.0F);

} // namespace asset_examples
