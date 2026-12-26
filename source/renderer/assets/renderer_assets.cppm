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

/// @brief Describes a StreamingFeedback.
struct StreamingFeedbackDescription
{
    std::uint32_t frames_in_flight = 2;                 ///< The render graph's frames in flight (entries are read back that many frames later).
    std::uint32_t capacity = 1U << 16U;                 ///< Entries a frame holds (more are counted and dropped).
    std::string_view debug_name = "streaming feedback"; ///< Prefix of its passes and buffers.
};

/// @brief What a StreamingFeedback read back.
struct StreamingFeedbackStatistics
{
    std::uint64_t frames = 0;         ///< Frames read back.
    std::uint64_t texture_tiles = 0;  ///< Virtual-texture tiles they asked for.
    std::uint64_t geometry_pages = 0; ///< Pages of virtualized geometry they asked for.
    std::uint64_t dropped = 0;        ///< Entries past the capacity.
};

/// @brief The frame's feedback of every streamed resource in one buffer, read back once a frame (render-design.md R9a): the tiles of
///        virtual textures the views' resolves want and the pages of virtualized geometry their selections want, told apart by
///        RENDERER_FEEDBACK_GEOMETRY_TAG. A TexturePageSource and a GeometryPageSource given the same one share it; each makes its own
///        otherwise. A buffer per frame in flight and one more, each with a host copy read once its frame is done.
class StreamingFeedback
{
public:
    /// @throws InvalidUsageError for frames in flight or a capacity of 0.
    StreamingFeedback(Device& device,
                      const StreamingFeedbackDescription& description);
    ~StreamingFeedback();
    StreamingFeedback(const StreamingFeedback&) = delete;
    auto operator=(const StreamingFeedback&) -> StreamingFeedback& = delete;

    /// @brief The frame's buffer as its last writer left it: imported and cleared by the frame's first call (a transfer pass).
    [[nodiscard]] auto buffer(render_graph::RenderGraph& graph) -> render_graph::GraphBuffer;

    /// @brief The version a pass appending to the frame's buffer left (the next writer reads it).
    void wrote(render_graph::RenderGraph& graph,
               render_graph::GraphBuffer version);

    /// @brief Declares the copy of the frame's entries to the host (once a frame, after every writer; nothing when nothing asked for
    ///        the buffer this frame).
    void declare_readback(render_graph::RenderGraph& graph);

    /// @brief Reads the entries of frames the graph says finished and not read yet (the first call of a graph frame; the next ones do
    ///        nothing), split by kind into texture_tiles() and geometry_pages().
    void collect(render_graph::RenderGraph& graph);

    /// @brief Virtual-texture tiles the last collect() read.
    [[nodiscard]] auto texture_tiles() const noexcept -> std::span<const assets::VirtualTextureFeedback>;

    /// @brief Pages of virtualized geometry the last collect() read (the tag cleared).
    [[nodiscard]] auto geometry_pages() const noexcept -> std::span<const assets::GeometryFeedback>;

    /// @brief Entries a frame holds.
    [[nodiscard]] auto capacity() const noexcept -> std::uint32_t;

    /// @brief What it read back.
    [[nodiscard]] auto statistics() const noexcept -> const StreamingFeedbackStatistics&;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

/// @brief Describes a GeometryPageSource.
struct GeometryPageSourceDescription
{
    assets::GeometryPageProvider* provider = nullptr; ///< Streams the pages (outlives the source).
    assets::GraphicsGpuSink* sink = nullptr;          ///< The provider's sink (its page tables, pool and heads; outlives the source).
    std::uint32_t frames_in_flight = 2;               ///< The render graph's frames in flight (feedback is read back that many frames later).
    std::uint32_t list_capacity = 1U << 16U;          ///< Hierarchy nodes, and groups, a view's traversal holds per level (more are dropped).
    std::uint32_t feedback_capacity = 1U << 14U;      ///< Entries of the source's own feedback (without a shared one; more are dropped).
    StreamingFeedback* feedback = nullptr;            ///< Feedback shared with a TexturePageSource (outlives the source; nullptr: its own).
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

    /// @brief VirtualGeometrySource: the feedback's read-back (once a frame, after every view).
    void finish_frame(render_graph::RenderGraph& graph) override;

    /// @brief What it did.
    [[nodiscard]] auto statistics() const noexcept -> const GeometryPageSourceStatistics&;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

/// @brief A UDIM set's tag (TexturePageSource::add_udim_set()).
struct UdimSetTag
{
    static constexpr std::string_view NAME = "UdimSet";
};

/// @brief A UDIM set of a TexturePageSource.
using UdimSetHandle = Handle<UdimSetTag>;

/// @brief A UDIM set: a grid of virtual textures a material samples by the integer part of its texture coordinates (cell (u, v) =
///        (⌊u⌋, ⌊v⌋), clamped to the grid), the rest sampling the cell's texture. Its textures have one size and one layer count.
struct UdimSetDescription
{
    std::uint32_t columns = 10;                            ///< Cells across (the UDIM numbering's 10).
    std::uint32_t rows = 1;                                ///< Cells down.
    std::span<const assets::VirtualTextureHandle> cells{}; ///< columns × rows, row after row (cell (u, v) at v × columns + u); an invalid
                                                           ///< handle: a missing cell (it samples 0).
};

/// @brief The cell of UDIM tile @p number (1001 + u + 10 v) in a set of 10 columns: (u, v).
[[nodiscard]] constexpr auto
udim_cell(std::uint32_t number) noexcept -> std::pair<std::uint32_t, std::uint32_t>
{
    return {(number - 1001U) % 10U, (number - 1001U) / 10U};
}

/// @brief Describes a TexturePageSource.
struct TexturePageSourceDescription
{
    assets::VirtualTextureProvider* provider = nullptr; ///< Streams the tiles (outlives the source).
    assets::GraphicsGpuSink* sink = nullptr;            ///< The provider's sink (its page tables and pools; outlives the source).
    std::uint32_t frames_in_flight = 2;                 ///< The render graph's frames in flight.
    std::uint32_t feedback_capacity = 1U << 16U;        ///< Entries of the source's own feedback (without a shared one; more are dropped).
    StreamingFeedback* feedback = nullptr;              ///< Feedback shared with a GeometryPageSource (outlives the source; nullptr: its own).
    std::uint32_t maximum_udim_sets = 256;              ///< UDIM sets at most (at most RENDERER_MAXIMUM_VIRTUAL_TEXTURES).
    std::uint32_t maximum_udim_cells = 4096;            ///< Cells of every UDIM set together at most.
    std::string_view debug_name = "virtual textures";   ///< Prefix of its passes and objects.
};

/// @brief What a TexturePageSource did.
struct TexturePageSourceStatistics
{
    std::uint64_t frames = 0;         ///< Frames declared.
    std::uint64_t feedback_tiles = 0; ///< Tiles handed to the provider.
};

/// @brief The renderer's VirtualTextureSource over a VirtualTextureProvider (render-design.md R9a): materials name its textures
///        (material_texture()), the views' resolves sample them through the provider's page table, the tiles they want come back by
///        the feedback and are handed to the provider by update().
///
/// @code
/// gfx::renderer_assets::TexturePageSource textures{device, {.provider = &provider, .sink = &sink}};
/// const VirtualTextureHandle ground = *textures.add_texture(view);
/// renderer::MaterialDescription material{};
/// material.textures[std::to_underlying(renderer::TextureSlot::BASE_COLOR)] = textures.material_texture(ground);
/// renderer.set_virtual_texture_source(&textures);
/// // every frame: graph.begin_frame(...); textures.update(graph); renderer.declare(graph);
/// //              graph.execute({.waits = std::array{sink.submissions_wait()}, ...});
/// @endcode
class TexturePageSource final : public renderer::VirtualTextureSource, private HandleIssuer
{
public:
    /// @throws InvalidUsageError for a missing provider or sink, frames in flight or a capacity of 0, or more UDIM sets than a slot names.
    TexturePageSource(Device& device,
                      const TexturePageSourceDescription& description);
    ~TexturePageSource() override;
    TexturePageSource(const TexturePageSource&) = delete;
    auto operator=(const TexturePageSource&) -> TexturePageSource& = delete;

    /// @brief Adds @p view to the provider (@p view stays the caller's until remove_texture()).
    [[nodiscard]] auto add_texture(const assets::VirtualTextureView& view) -> std::expected<assets::VirtualTextureHandle, assets::AssetError>;

    /// @brief Removes a texture (materials naming it must be removed or changed first; the UDIM sets naming it lose that cell).
    void remove_texture(assets::VirtualTextureHandle texture) noexcept;

    /// @brief Adds a UDIM set of this source's textures.
    ///        @throws InvalidUsageError for an empty grid, cells that are not columns × rows, a texture not of this source, textures of
    ///        different sizes or layer counts, no texture at all, or more sets or cells than the description allows.
    [[nodiscard]] auto add_udim_set(const UdimSetDescription& description) -> UdimSetHandle;

    /// @brief Removes a UDIM set (materials naming it must be removed or changed first).
    void remove_udim_set(UdimSetHandle set) noexcept;

    /// @brief Layer @p layer of @p texture as a material's texture (its index, the source's sampler), with @p transform.
    ///        @throws InvalidUsageError for an unknown texture or a layer it does not have.
    [[nodiscard]] auto material_texture(assets::VirtualTextureHandle texture,
                                        std::uint32_t layer = 0,
                                        const renderer::TextureTransform& transform = {}) const -> renderer::MaterialTexture;

    /// @brief Layer @p layer of UDIM set @p set as a material's texture, with @p transform (whose result's integer part picks the cell).
    ///        @throws InvalidUsageError for an unknown set or a layer its textures do not have.
    [[nodiscard]] auto material_texture(UdimSetHandle set,
                                        std::uint32_t layer = 0,
                                        const renderer::TextureTransform& transform = {}) const -> renderer::MaterialTexture;

    /// @brief Hands the provider the tiles finished frames wanted, then updates it for @p graph's frame (once the frame that read the
    ///        page-table copy it rewrites finished). Call once a frame after the graph's begin_frame(), before the renderer declares
    ///        the frame; the frame's execution must wait for the sink's submissions.
    void update(render_graph::RenderGraph& graph);

    /// @brief VirtualTextureSource: the page table and the frame's feedback.
    auto declare_frame(render_graph::RenderGraph& graph) -> renderer::VirtualTextureFrame override;

    /// @brief VirtualTextureSource: the frame's feedback as its last writer left it.
    auto feedback(render_graph::RenderGraph& graph) -> render_graph::GraphBuffer override;

    /// @brief VirtualTextureSource: the version a resolve left.
    void feedback_written(render_graph::RenderGraph& graph,
                          render_graph::GraphBuffer version) override;

    /// @brief VirtualTextureSource: the feedback's read-back.
    void finish_frame(render_graph::RenderGraph& graph) override;

    /// @brief The sampler the pools are read with (linear, clamped, one level).
    [[nodiscard]] auto sampler() const noexcept -> SamplerIndex;

    /// @brief The feedback it writes into (its own or the shared one).
    [[nodiscard]] auto streaming_feedback() noexcept -> StreamingFeedback&;

    /// @brief What it did.
    [[nodiscard]] auto statistics() const noexcept -> const TexturePageSourceStatistics&;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace gfx::renderer_assets

// One instantiation of each handle for every importer (see .claude/CLAUDE.md §6, defect 13).
template class gfx::Handle<gfx::renderer_assets::UdimSetTag>;
