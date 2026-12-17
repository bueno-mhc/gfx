/// @file clusters.cppm
/// @brief The asset examples' cluster renderer (module asset_examples.clusters): instances of virtualized geometry drawn from the
///        clusters a compute traversal chooses each frame (traversal.comp over gfx/assets/geometry.glsl: the CPU's decisions
///        operation for operation), from resident pages only, with one indirect draw pulling the clusters' triangles from a
///        GeometryPageProvider's pool; the traversal reports the pages it wants as feedback. The programs that list it compile
///        traversal.comp, cluster.vert and cluster.frag.
export module asset_examples.clusters;

export import gfx;
export import gfx.camera;
export import gfx.assets.graphics;

import std;
import asset_examples.application;

export namespace asset_examples
{

/// Levels the traversal counts triangles of (the last: that level or coarser).
constexpr std::uint32_t CLUSTER_COUNTED_LEVELS = 8;

/// An instance of a geometry (clusters.glsl's Instance): 48 bytes.
struct ClusterInstance
{
    std::array<float, 4> position_scale{};                ///< Where it is (xyz) and its uniform scale (w).
    std::array<float, 4> rotation{0.0F, 0.0F, 0.0F, 1.0F}; ///< A unit quaternion (x, y, z, w).
    std::array<std::uint32_t, 4> geometry{};              ///< The geometry's index in the provider, its meshes, a packed RGBA8 color,
                                                          ///< its material (bits 0-7: 0 its color, 1 the terrain's texture; bits
                                                          ///< 8-31: a seed varying its color).
};
static_assert(sizeof(ClusterInstance) == 48);

/// A traversal request: an instance's mesh, whose hierarchy the traversal walks from its root.
struct ClusterRequest
{
    std::uint32_t instance = 0;
    std::uint32_t mesh = 0;
};

/// The traversal's counts of a frame, read back.
struct TraversalCounts
{
    std::uint32_t clusters = 0;
    std::uint64_t triangles = 0;
    std::uint32_t nodes = 0;
    std::uint32_t groups = 0;
    std::array<std::uint32_t, CLUSTER_COUNTED_LEVELS> level_triangles{}; ///< Triangles drawn per level (the last: that level or coarser).
    bool overflowed = false;                                              ///< A list ran out of room (the cut drawn is partial).

    /// @brief The share of the triangles drawn from the finest level.
    [[nodiscard]] auto finest_share() const noexcept -> double;

    /// @brief The level of the triangles drawn, on average (0 = the finest; the last counted level stands for the coarser ones).
    [[nodiscard]] auto mean_level() const noexcept -> double;
};

/// What the clusters show.
enum class ClusterView : std::uint8_t
{
    SHADED,   ///< Lit, in the instance's color.
    CLUSTERS, ///< A color per cluster.
    LEVELS,   ///< A color per level.
    PAGES,    ///< A color per page.
};

/// The views' names (a HUD's combo).
constexpr std::array<std::string_view, 4> CLUSTER_VIEW_NAMES{"Shaded", "Clusters", "Levels", "Pages"};

/// How the traversal chooses.
struct ClusterSettings
{
    float pixel_error = 1.5F; ///< The screen error a cluster may have, in pixels.
    bool cull = true;         ///< Leave out what the frustum leaves out.
    bool frozen = false;      ///< Keep the camera and frustum of the last frame not frozen (to look at a cut from elsewhere).
};

/// What instances of the terrain's material (material 1) sample: a virtual texture over the world's X and Z through its
/// provider's page table, their fragments writing the tiles they want as feedback; and the distance fog every instance gets.
struct ClusterMaterial
{
    std::uint32_t texture_table = 0; ///< The texture provider's page-table copy this frame reads (its storage-buffer index).
    std::uint32_t texture = 0;       ///< The texture's index in its provider.
    std::uint32_t feedback = 0;      ///< This frame's texture feedback buffer (its storage-buffer index).
    std::uint64_t frame = 0;         ///< The frame (its feedback turn).
    std::uint32_t texture_view = 0;  ///< 0: the texture; 1: the level each pixel reads; 2: where a coarser tile stands in.
    bool write_feedback = true;      ///< One pixel of each 8 x 8 square writes the tile it wanted.
    float terrain_size = 2048.0F;    ///< Meters the texture covers, centered on the origin.
    float water_level = -1.0e30F;    ///< The terrain below it is drawn at it (flat water).
    std::array<float, 4> fog{};      ///< The fog's linear color and density per meter: exp(-(density × distance)²) (0: none).
};

/// The cluster renderer: its pipelines, the instances and requests, and per frame in flight the traversal's lists, view,
/// feedback marks and counts.
class ClusterRenderer
{
public:
    /// @brief Its pipelines (color attachments of @p color_format, the examples' depth format) and per-frame buffers holding
    ///        up to @p maximum_instances instances and @p maximum_requests requests.
    ClusterRenderer(gfx::Device& device,
                    gfx::Format color_format,
                    std::uint32_t maximum_instances = 4096,
                    std::uint32_t maximum_requests = 16384);

    /// @brief The provider whose pool and page table it reads: the feedback marks are sized by its page table.
    void set_provider(const gfx::assets::GeometryPageProvider& provider);

    /// @brief The instances and requests drawn from the next recorded frame on (copied), and the deepest hierarchy and largest
    ///        cluster among their geometries.
    /// @throws std::length_error past the maxima.
    void set_instances(std::span<const ClusterInstance> instances,
                       std::span<const ClusterRequest> requests,
                       std::uint32_t hierarchy_depth,
                       std::uint32_t cluster_triangles);

    /// @brief Reads the counts of the frame recorded FRAMES_IN_FLIGHT before @p gpu_frame (it completed: the frame timeline waited
    ///        for it); false while no such frame was recorded. Its feedback is then valid too.
    auto read_counts(std::uint64_t gpu_frame) -> bool;

    /// @brief Before the scene's pass: this frame's instances, requests and view written, its lists cleared, the traversal's
    ///        passes recorded (reading page-table copy @p table, appending feedback to buffer @p feedback).
    void record_traversal(gfx::GraphicsRecorder& recorder,
                          std::uint64_t gpu_frame,
                          std::uint32_t table,
                          std::uint32_t feedback,
                          const gfx::camera::Camera& camera,
                          gfx::Extent extent,
                          const ClusterSettings& settings);

    /// @brief In the scene's pass: the clusters of this frame's traversal, one indirect draw; instances of the terrain's
    ///        material textured by @p material (nullptr: in their color, no fog).
    void draw(gfx::RenderingCommands& commands,
              std::uint64_t gpu_frame,
              std::uint32_t table,
              ClusterView view,
              const ClusterMaterial* material = nullptr) const;

    /// @brief In the scene's pass, after draw(): the same clusters' triangle edges over them (a debug view), dark lines tested
    ///        against the depth they wrote, pulled toward the camera so the edges win. Nothing when the device has no
    ///        DeviceFeature::FILL_MODE_NON_SOLID (has_wireframe()).
    void draw_wireframe(gfx::RenderingCommands& commands,
                        std::uint64_t gpu_frame,
                        std::uint32_t table) const;

    /// @brief Whether draw_wireframe() draws (the device draws polygons as lines).
    [[nodiscard]] auto has_wireframe() const noexcept -> bool
    {
        return m_wireframe != nullptr;
    }

    /// @brief After the passes: this frame's counts copied for the CPU.
    void record_counts(gfx::GraphicsRecorder& recorder,
                       std::uint64_t gpu_frame);

    /// @brief The counts read last.
    [[nodiscard]] auto counts() const noexcept -> const TraversalCounts&
    {
        return m_counts;
    }

    /// @brief The instances set.
    [[nodiscard]] auto instance_count() const noexcept -> std::uint32_t
    {
        return static_cast<std::uint32_t>(m_instances.size());
    }

private:
    struct FrameBuffers
    {
        std::unique_ptr<gfx::Buffer> scratch{};
        std::unique_ptr<gfx::Buffer> view{};
        std::unique_ptr<gfx::Buffer> marks{};
        std::unique_ptr<gfx::Buffer> counts{};
        std::unique_ptr<gfx::Buffer> instances{};
        std::unique_ptr<gfx::Buffer> requests{};
        bool recorded = false;
    };

    void write_view(FrameBuffers& buffers,
                    const gfx::camera::Camera& camera,
                    gfx::Extent extent,
                    const ClusterSettings& settings);

    gfx::Device* m_device = nullptr;
    std::uint32_t m_maximum_instances = 0;
    std::uint32_t m_maximum_requests = 0;
    bool m_encode_srgb = false;
    std::unique_ptr<gfx::ShaderModule> m_traversal_module{};
    std::unique_ptr<gfx::ComputePipeline> m_traversal{};
    std::unique_ptr<gfx::ShaderModule> m_vertex_module{};
    std::unique_ptr<gfx::ShaderModule> m_fragment_module{};
    std::unique_ptr<gfx::GraphicsPipeline> m_pipeline{};
    std::unique_ptr<gfx::GraphicsPipeline> m_wireframe{};
    std::unique_ptr<gfx::Sampler> m_sampler{};
    std::array<FrameBuffers, FRAMES_IN_FLIGHT> m_frames{};
    std::vector<ClusterInstance> m_instances{};
    std::vector<ClusterRequest> m_requests{};
    std::uint32_t m_hierarchy_depth = 0;
    std::uint32_t m_cluster_triangles = 0;
    gfx::Vector3 m_frozen_camera{};
    std::array<std::array<float, 4>, 6> m_frozen_planes{};
    TraversalCounts m_counts{};
};

} // namespace asset_examples
