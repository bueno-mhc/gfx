/// @file renderer_assets.cppm
/// @brief `import gfx.renderer.assets;` — the renderer's bridge to the asset manager (render-design.md §1). R8 builds its part for
///        virtualized geometry: GeometryPageSource, the renderer's VirtualGeometrySource over a GeometryPageProvider.
///
/// @code
/// gfx::renderer_assets::GeometryPageSource source{device, {.provider = &provider, .sink = &sink, .frames_in_flight = 2}};
/// const GeometryHandle rock = *source.add_geometry(view);            // the provider streams its pages
/// const MeshHandle mesh = renderer.scene().add_virtualized_mesh(source.mesh_description(rock, 0));
/// renderer.scene().add_instance({.mesh = mesh, .material = stone});
/// renderer.set_virtual_geometry_source(&source);
/// // every frame
/// graph.begin_frame(...);
/// source.update(graph);              // the pages earlier frames wanted, to the provider; the provider's uploads
/// renderer.declare(graph);            // each view's selection traverses the geometry on the GPU
/// graph.execute({.waits = std::array{sink.submissions_wait()}, .frame_signal = ...});
/// @endcode
///
/// The selection runs on the GPU, a pass per hierarchy level (gfx/assets/geometry.glsl's decisions, the CPU's
/// select_geometry_clusters() operation for operation): every live instance of a virtualized mesh, from each view's camera, its
/// clusters fine enough at that distance whose pages are resident. Pages a view wants are written to the frame's feedback, read
/// back once the frame's GPU work is done and handed to the provider by update().
export module gfx.renderer.assets;

export import gfx.renderer;
export import gfx.assets.graphics;
import std;
import gfx.interface;
import gfx.render_graph;

export namespace gfx::renderer_assets
{

/// @brief Describes a GeometryPageSource.
struct GeometryPageSourceDescription
{
    assets::GeometryPageProvider* provider = nullptr; ///< Streams the pages (outlives the source).
    assets::GraphicsGpuSink* sink = nullptr;          ///< The provider's sink (its page tables, pool and heads; outlives the source).
    std::uint32_t frames_in_flight = 2;               ///< The render graph's frames in flight (feedback is read back that many frames later).
    std::uint32_t list_capacity = 1U << 16U;          ///< Hierarchy nodes, and groups, a view's traversal holds per level (more are dropped).
    std::uint32_t feedback_capacity = 1U << 14U;      ///< Pages a frame reports at most (more are dropped and counted).
    std::string_view debug_name = "geometry pages";   ///< Prefix of its passes and buffers.
};

/// @brief A virtualized mesh's ray-tracing proxy (GeometryPageSource::proxy_mesh()): an ordinary mesh of one level of its clusters,
///        their vertices welded (closed where the geometry is).
struct GeometryProxy
{
    std::vector<renderer::MeshVertex> vertices{}; ///< Positions, normals and texture coordinates as decoded (tangents left to the scene).
    std::vector<std::uint32_t> indices{};         ///< Three per triangle.
    std::uint32_t level = 0;                      ///< The level of detail it was made of (0: the finest).
    float error = 0.0F;                           ///< Its largest deviation from the source, in the geometry's space.
};

/// @brief What a GeometryPageSource did.
struct GeometryPageSourceStatistics
{
    std::uint64_t selections = 0;        ///< Views selected.
    std::uint64_t feedback_frames = 0;   ///< Frames whose feedback was read back.
    std::uint64_t feedback_pages = 0;    ///< Pages reported by them (each once a frame).
    std::uint64_t feedback_dropped = 0;  ///< Reports past the feedback's capacity.
    std::uint32_t hierarchy_depth = 0;   ///< Levels the traversal walks (the deepest geometry's).
};

/// @brief The renderer's VirtualGeometrySource over a GeometryPageProvider (see the module's documentation).
class GeometryPageSource final : public renderer::VirtualGeometrySource
{
public:
    /// @throws InvalidUsageError for a missing provider or sink, or capacities of 0.
    GeometryPageSource(Device& device,
                       const GeometryPageSourceDescription& description);
    ~GeometryPageSource() override;
    GeometryPageSource(const GeometryPageSource&) = delete;
    auto operator=(const GeometryPageSource&) -> GeometryPageSource& = delete;

    /// @brief Adds @p view to the provider (whose pages it streams; @p view stays the caller's, until remove_geometry()).
    [[nodiscard]] auto add_geometry(const assets::GeometryView& view) -> std::expected<assets::GeometryHandle, assets::AssetError>;

    /// @brief Removes a geometry (the renderer's meshes of it must be removed first).
    void remove_geometry(assets::GeometryHandle geometry) noexcept;

    /// @brief The scene's description of mesh @p mesh of @p geometry (Scene::add_virtualized_mesh()): its page-table index, the
    ///        mesh, its box and sphere. @throws InvalidUsageError for an unknown geometry or mesh.
    [[nodiscard]] auto mesh_description(assets::GeometryHandle geometry,
                                        std::uint32_t mesh) const -> renderer::VirtualizedMeshDescription;

    /// @brief A ray-tracing proxy of mesh @p mesh of @p geometry: the finest level of detail of at most @p maximum_triangles
    ///        triangles (else the coarsest level), its pages read through @p data (assets::FilesystemGeometryPageReader: the page data
    ///        in its pack); without @p data, the finest such level held by the root pages alone (in the head: nothing is read), which
    ///        may be much coarser. CORRUPT when a page cannot be read or does not decode. @throws InvalidUsageError for an unknown
    ///        geometry or mesh.
    [[nodiscard]] auto proxy_mesh(assets::GeometryHandle geometry,
                                  std::uint32_t mesh,
                                  std::uint32_t maximum_triangles = renderer::DEFAULT_PROXY_TRIANGLES,
                                  assets::GeometryPageReader* data = nullptr) const -> std::expected<GeometryProxy, assets::AssetError>;

    /// @brief Hands the provider the pages frames whose GPU work finished wanted, then updates it for @p graph's frame (its loads,
    ///        uploads and the frame's page-table copy, once the frame that read that copy last finished). Call once a frame, after
    ///        the graph's begin_frame() and before the renderer declares the frame; the frame's execution must wait for the sink's
    ///        submissions (GraphicsGpuSink::submissions_wait()).
    void update(render_graph::RenderGraph& graph);

    /// @brief VirtualGeometrySource: the traversal's passes for one view.
    auto declare_selection(render_graph::RenderGraph& graph,
                           const renderer::VirtualGeometrySelection& selection) -> render_graph::GraphBuffer override;

    /// @brief What it did.
    [[nodiscard]] auto statistics() const noexcept -> const GeometryPageSourceStatistics&;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace gfx::renderer_assets
