/// @file mesh_renderer.cppm
/// @brief The asset examples' mesh renderer (module asset_examples.mesh_renderer): cooked meshes drawn from the buffers the
///        asset manager uploaded (GraphicsGpuSink), their vertices pulled by the vertex shader from the vertex buffer's bindless
///        index whatever attributes the cooker kept, each submesh with its material's base color and base color texture,
///        lit by one directional light. No vertex input, no descriptor set but the bindless table: one push-constant block
///        and one indexed draw per submesh.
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
};

/// @brief The renderer (see the file's description).
class MeshRenderer
{
public:
    /// @param device       The device the sink's buffers and textures belong to.
    /// @param color_format The scene pass's color format (sRGB: shaders write linear colors).
    /// @param sink         The asset manager's sink (resolves the meshes' index buffers).
    MeshRenderer(gfx::Device& device,
                 gfx::Format color_format,
                 const gfx::assets::GraphicsGpuSink& sink);
    ~MeshRenderer();

    MeshRenderer(const MeshRenderer&) = delete;
    auto operator=(const MeshRenderer&) -> MeshRenderer& = delete;

    /// @brief Starts a frame's drawing: the camera's @p view_projection, light coming from @p light_direction (toward the
    ///        light, unit), statistics cleared.
    void begin(const gfx::Matrix4& view_projection,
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

    /// @brief What the frame drew so far.
    [[nodiscard]] auto statistics() const noexcept -> MeshRendererStatistics;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace asset_examples
