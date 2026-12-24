/// @file scene.cppm
/// @brief The render graph examples' scene: procedural meshes in two storage buffers (written once), a few animated
///        instances and the cameras looking at them, and the frame's constants in the layout the shaders read
///        (shaders/include/examples.glsl). Everything is a function of the frame number: the same frame gives the same
///        image, which the screenshot tests rely on.
export module render_graph_examples.scene;

import std;
import gfx;
import gfx.camera;

export namespace render_graph_examples
{

/// @brief Words of a view's constants (examples.glsl's VIEW_WORDS).
inline constexpr std::uint32_t VIEW_WORDS = 64;

/// @brief Views one frame's constants hold.
inline constexpr std::uint32_t MAXIMUM_VIEWS = 4;

/// @brief Words of an instance's constants.
inline constexpr std::uint32_t INSTANCE_WORDS = 48;

/// @brief Word where the instances start.
inline constexpr std::uint32_t INSTANCES_WORD = VIEW_WORDS * MAXIMUM_VIEWS;

/// @brief Seconds between two frames (the animation does not follow the wall clock: frame N is always the same picture).
inline constexpr float FRAME_SECONDS = 1.0F / 60.0F;

/// @brief Floats per vertex in the vertex buffer (position, normal).
inline constexpr std::uint32_t VERTEX_FLOATS = 6;

/// @brief The meshes of the geometry buffers.
enum class MeshKind : std::uint8_t
{
    PLANE,  ///< A unit square in XZ, facing +Y.
    CUBE,   ///< A cube of half-size 1.
    SPHERE, ///< A sphere of radius 1.
    TORUS,  ///< A torus about +Y: radius 1, tube radius 0.35.
};

/// @brief Where a mesh's indices are.
struct SceneMesh
{
    std::uint32_t first_index = 0; ///< First index in the index buffer.
    std::uint32_t index_count = 0; ///< Indices (three per triangle).
};

/// @brief The meshes' vertices (VERTEX_FLOATS floats each) and indices, in host-visible storage buffers written once.
class SceneGeometry
{
public:
    /// @brief Builds the meshes and writes them into two buffers of @p device.
    explicit SceneGeometry(gfx::Device& device);

    /// @brief The vertex buffer.
    [[nodiscard]] auto vertices() noexcept -> gfx::Buffer&
    {
        return *m_vertices;
    }

    /// @brief The index buffer.
    [[nodiscard]] auto indices() noexcept -> gfx::Buffer&
    {
        return *m_indices;
    }

    /// @brief Where mesh @p kind is.
    [[nodiscard]] auto mesh(MeshKind kind) const noexcept -> SceneMesh
    {
        return m_meshes[std::to_underlying(kind)];
    }

private:
    std::unique_ptr<gfx::Buffer> m_vertices;
    std::unique_ptr<gfx::Buffer> m_indices;
    std::array<SceneMesh, 4> m_meshes{};
};

/// @brief An instance: its transform this frame and last frame, its color and material.
struct SceneInstance
{
    gfx::Matrix4 model{};          ///< Object to world.
    gfx::Matrix4 previous_model{}; ///< Last frame's.
    gfx::Vector4 color{};          ///< Albedo (rgb) and emission (a: emitted = albedo × a).
    gfx::Vector4 material{};       ///< x dissolve threshold (< 0: none), y checker density (0: none), z shininess (0: none).
    SceneMesh mesh{};              ///< Its mesh.
};

/// @brief A view of the scene: the camera this frame and last frame, and the size of the image it is rendered into.
struct SceneView
{
    gfx::camera::CameraDescription camera{};   ///< This frame's camera.
    gfx::camera::CameraDescription previous{}; ///< Last frame's.
    gfx::Extent extent{};                      ///< Pixels of the image.
};

/// @brief One frame of the scene.
struct SceneFrame
{
    std::uint64_t frame = 0;                       ///< The frame number (0 = the first).
    float time = 0.0F;                             ///< Seconds since the first frame.
    std::vector<SceneInstance> instances{};        ///< What the scene passes draw (surface instances first).
    std::uint32_t surface_count = 0;               ///< Instances the scene pass draws (the rest are volumes).
    std::uint32_t haze_instance = 0;               ///< The heat haze's volume (an instance past surface_count).
    std::array<SceneView, MAXIMUM_VIEWS> views{};  ///< The views (view 0 the main one).
    std::uint32_t view_count = 1;                  ///< Views used.
    gfx::Vector3 emitter{};                        ///< Where the particles are born (the glowing sphere's top).
    float emitter_radius = 0.0F;                   ///< How far from it.
    gfx::Vector3 fast_sphere{};                    ///< The fast sphere's center (the chase view follows it).
    gfx::Vector4 sky{};                            ///< The sky's color (rgb, also the background) and the ambient light's strength (a).
    float light_intensity = 0.0F;                  ///< The sun's.
};

/// @brief What the frame shows besides the defaults.
struct SceneOptions
{
    bool dissolve = false;   ///< The cube and the torus dissolve (with a glowing edge).
    bool multi_view = false; ///< Four views: orbit, top, side, chase.
    bool dusk = false;       ///< A dark sky and a low sun (emitted light stands out).
};

/// @brief The scene at frame @p frame (and last frame's transforms), for images of @p extent; @p frame_data keeps its storage.
void animate_scene(SceneFrame& frame_data,
                   std::uint64_t frame,
                   gfx::Extent extent,
                   const SceneGeometry& geometry,
                   const SceneOptions& options);

/// @brief Bytes of the constants of @p frame_data.
[[nodiscard]] auto constants_bytes(const SceneFrame& frame_data) noexcept -> std::uint64_t;

/// @brief Writes the constants of @p frame_data into @p memory (constants_bytes() long at least).
void write_constants(const SceneFrame& frame_data,
                     std::span<std::byte> memory);

} // namespace render_graph_examples
