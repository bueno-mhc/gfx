/// @file mesh_renderer.cppm
/// @brief The asset examples' mesh renderer (module asset_examples.mesh_renderer): cooked meshes drawn from the buffers the
///        asset manager uploaded (GraphicsGpuSink), their vertices pulled by the vertex shader from the vertex buffer's bindless
///        index whatever attributes the cooker kept, each submesh with its material's base color and base color texture,
///        lit by one directional light. No vertex input, no descriptor set but the bindless table: one push-constant block
///        and one indexed draw per submesh. Also the debug views' line renderer (LineRenderer).
export module asset_examples.mesh_renderer;

export import gfx;
export import gfx.assets.graphics;

import std;

export namespace asset_examples
{

/// No texture (DrawnMaterial::texture).
constexpr std::uint32_t NO_DRAWN_TEXTURE = 0xFFFFFFFFU;

/// What a submesh is drawn with.
struct DrawnMaterial
{
    std::array<float, 4> base_color{1.0F, 1.0F, 1.0F, 1.0F}; ///< Linear RGBA factor.
    std::uint32_t texture = NO_DRAWN_TEXTURE;                ///< The base color texture's sampled-image index (or none).
};

/// @brief @p material as drawn: its factor, and its base color texture when that dependency is READY and uploaded.
[[nodiscard]] auto drawn_material(const gfx::assets::AssetManager& manager,
                                  const gfx::assets::GpuSink& sink,
                                  const gfx::assets::MaterialAsset& material) -> DrawnMaterial;

/// @brief The materials of @p mesh's slots as drawn (READY materials; a slot not ready yet is white).
void drawn_materials(const gfx::assets::AssetManager& manager,
                     const gfx::assets::GpuSink& sink,
                     const gfx::assets::MeshAsset& mesh,
                     std::vector<DrawnMaterial>& out);

/// What one frame drew.
struct MeshRendererStatistics
{
    std::uint32_t meshes = 0;    ///< Meshes drawn.
    std::uint32_t draws = 0;     ///< Draw calls (one per submesh).
    std::uint64_t triangles = 0; ///< Triangles.
    std::uint32_t skipped = 0;   ///< Meshes not drawn (not uploaded yet).
    std::uint32_t instances = 0; ///< Instances drawn by draw_instances() (each mesh drawn once for all of them).
};

/// One instance of MeshRenderer::draw_instances(): the mesh scaled per axis, then placed at @p pose, tinted.
struct MeshInstance
{
    gfx::Transform pose{};
    std::array<float, 3> scale{1.0F, 1.0F, 1.0F};
    std::array<float, 4> tint{1.0F, 1.0F, 1.0F, 1.0F}; ///< Linear RGBA, multiplied with the material's color.
};

/// @brief The renderer (see the file's description).
class MeshRenderer
{
public:
    /// @param device       The device the sink's buffers and textures belong to.
    /// @param color_format The scene pass's color format (sRGB: shaders write linear colors).
    /// @param sink         The asset manager's sink (resolves the meshes' index buffers).
    /// @param maximum_instances Instances draw_instances() can place in a frame (64 bytes each, per frame in flight).
    MeshRenderer(gfx::Device& device,
                 gfx::Format color_format,
                 const gfx::assets::GraphicsGpuSink& sink,
                 std::uint32_t maximum_instances = 16384);
    ~MeshRenderer();

    MeshRenderer(const MeshRenderer&) = delete;
    auto operator=(const MeshRenderer&) -> MeshRenderer& = delete;

    /// @brief Starts a frame's drawing: the camera's @p view_projection, light coming from @p light_direction (toward the
    ///        light, unit), statistics cleared.
    void begin(const gfx::Matrix4& view_projection,
               gfx::Vector3 light_direction = {.x = 0.4F, .y = 0.8F, .z = 0.45F});

    /// @brief begin() for frame @p gpu_frame (ExampleFrame::gpu_frame): needed by draw_instances(), whose records go into
    ///        that frame's region of a buffer (reused FRAMES_IN_FLIGHT frames later, once the GPU is done with it).
    void begin(std::uint64_t gpu_frame,
               const gfx::Matrix4& view_projection,
               gfx::Vector3 light_direction = {.x = 0.4F, .y = 0.8F, .z = 0.45F});

    /// @brief Draws @p mesh at @p pose scaled by @p scale, its submeshes with @p materials (by slot; missing ones white),
    ///        tinted by @p tint (linear RGBA, multiplied). A mesh not uploaded yet is skipped (counted).
    void draw(gfx::RenderingCommands& commands,
              const gfx::assets::MeshAsset& mesh,
              std::span<const DrawnMaterial> materials,
              const gfx::Transform& pose,
              float scale = 1.0F,
              std::array<float, 4> tint = {1.0F, 1.0F, 1.0F, 1.0F});

    /// @brief draw() with a scale per axis of the mesh (before @p pose): normals are only rotated, so the scale should keep
    ///        them (a cylinder along Y scaled along Y and alike along X and Z, a box).
    void draw(gfx::RenderingCommands& commands,
              const gfx::assets::MeshAsset& mesh,
              std::span<const DrawnMaterial> materials,
              const gfx::Transform& pose,
              std::array<float, 3> scale,
              std::array<float, 4> tint = {1.0F, 1.0F, 1.0F, 1.0F});

    /// @brief Draws @p mesh once per instance of @p instances — one draw per submesh for all of them (a few commands instead of
    ///        a few per instance: what a frame's command count, and the validation layers' cost, scale with). Needs the
    ///        begin() taking the frame; a mesh not uploaded yet is skipped (counted).
    /// @throws gfx::OutOfMemoryError when the frame's instances exceed the renderer's maximum_instances.
    void draw_instances(gfx::RenderingCommands& commands,
                        const gfx::assets::MeshAsset& mesh,
                        std::span<const DrawnMaterial> materials,
                        std::span<const MeshInstance> instances);

    /// @brief What the frame drew so far.
    [[nodiscard]] auto statistics() const noexcept -> MeshRendererStatistics;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

/// @brief An end of a debug line (LineRenderer): a world position and a color packed as RGBA8, red in the lowest byte,
///        sRGB-encoded (gfx::physics::DebugColor::packed()'s layout).
struct LineVertex
{
    gfx::Vector3 position{};
    std::uint32_t color = 0xFFFFFFFFU;
};

/// What a frame's lines drew.
struct LineRendererStatistics
{
    std::uint32_t lines = 0;   ///< Segments drawn.
    std::uint32_t skipped = 0; ///< Segments past the frame's room (not drawn).
    std::uint32_t draws = 0;   ///< Draw calls.
};

/// @brief The debug views' lines: segments of two LineVertex each, depth tested against the scene but not written (lines
///        behind surfaces hidden), one draw per call, their vertices pulled by the vertex shader from this frame's region of a
///        host-visible buffer through the bindless table.
class LineRenderer
{
public:
    /// @param device           The device.
    /// @param color_format     The scene pass's color format (sRGB: the lines' encoded colors are converted to linear).
    /// @param maximum_vertices Line vertices a frame can draw (16 bytes each, per frame in flight); more are skipped (counted).
    LineRenderer(gfx::Device& device,
                 gfx::Format color_format,
                 std::uint32_t maximum_vertices = 1U << 19U);
    ~LineRenderer();

    LineRenderer(const LineRenderer&) = delete;
    auto operator=(const LineRenderer&) -> LineRenderer& = delete;

    /// @brief Starts frame @p gpu_frame's lines (ExampleFrame::gpu_frame: its region is reused FRAMES_IN_FLIGHT frames later),
    ///        seen through @p view_projection; statistics cleared.
    void begin(std::uint64_t gpu_frame,
               const gfx::Matrix4& view_projection);

    /// @brief Draws @p vertices as segments (two each; a last odd one ignored); those past the frame's room are skipped.
    void draw(gfx::RenderingCommands& commands,
              std::span<const LineVertex> vertices);

    /// @brief What the frame drew so far.
    [[nodiscard]] auto statistics() const noexcept -> LineRendererStatistics;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace asset_examples
