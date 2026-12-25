/// @file scene.cppm
/// @brief What the renderer draws: meshes (geometry in the renderer's pool), materials and instances. A Scene is CPU state only;
///        the Renderer uploads what changed each frame (records through a scatter pass, geometry through copies) within the
///        budgets of its description.
///
/// @code
/// Scene& scene = renderer.scene();
/// const MeshHandle cube = scene.add_mesh({.vertices = vertices, .indices = indices, .debug_name = "cube"});
/// const MaterialHandle red = scene.add_material({.base_color = {.x = 0.8F, .y = 0.1F, .z = 0.1F, .w = 1.0F}});
/// const InstanceHandle box = scene.add_instance({.mesh = cube, .material = red, .transform = {.translation = {.x = 3.0}}});
/// scene.set_transform(box, {.translation = {.x = 3.5}}); // drawn there from the next frame, with last frame's place kept
/// @endcode
///
/// Steady frames allocate nothing: every list is reserved to its capacity when the scene is made. Adding a mesh copies its
/// vertices until they are uploaded. A Scene is not thread-safe: change it from one thread, between frames.
export module gfx.renderer:scene;

import std;
import gfx.core.math;
import gfx.core.types;
import gfx.renderer.enums;
import gfx.renderer.handles;
import :records;

export namespace gfx::renderer
{

/// @brief A vertex as applications give it.
struct MeshVertex
{
    Vector3 position{};          ///< Position in the mesh's space.
    Vector3 normal{.y = 1.0F};   ///< Unit normal.
    Vector2 uv{};                ///< Texture coordinates.
};

/// @brief Describes a mesh: triangles indexing vertices.
struct MeshDescription
{
    std::span<const MeshVertex> vertices{};    ///< The vertices (copied until uploaded).
    std::span<const std::uint32_t> indices{};  ///< Three per triangle, counter-clockwise seen from the front, each below the vertex count.
    std::string_view debug_name = "mesh";      ///< Named in errors.
};

/// @brief Describes a material (R4: the values R5's physically based shading reads; the preview shading uses base color and
///        emission).
struct MaterialDescription
{
    Vector4 base_color{.x = 1.0F, .y = 1.0F, .z = 1.0F, .w = 1.0F}; ///< Linear base color and opacity.
    Vector3 emissive{};                                              ///< Emitted radiance (linear).
    float metallic = 0.0F;                                           ///< Metalness in [0, 1].
    float roughness = 0.5F;                                          ///< Perceptual roughness in [0, 1].
};

/// @brief Describes an instance: a mesh drawn with a material.
struct InstanceDescription
{
    MeshHandle mesh{};              ///< What is drawn.
    MaterialHandle material{};      ///< How it looks.
    InstanceTransform transform{};  ///< Where.
    InstanceFlag flags = InstanceFlag::NONE; ///< Properties.
};

/// @brief Capacities of a scene.
struct SceneDescription
{
    std::uint32_t maximum_instances = DEFAULT_MAXIMUM_INSTANCES; ///< Instances at once.
    std::uint32_t maximum_meshes = DEFAULT_MAXIMUM_MESHES;       ///< Meshes at once.
    std::uint32_t maximum_materials = DEFAULT_MAXIMUM_MATERIALS; ///< Materials at once.
    std::uint32_t maximum_vertices = DEFAULT_MAXIMUM_VERTICES;   ///< Vertices of every mesh together.
    std::uint32_t maximum_indices = DEFAULT_MAXIMUM_INDICES;     ///< Indices of every mesh together.
};

/// @brief The bounds of a mesh, in its space.
struct MeshBounds
{
    Vector3 box_minimum{}; ///< Smallest corner of the bounding box.
    Vector3 box_maximum{}; ///< Largest corner.
    Vector3 center{};      ///< Center of the bounding sphere (the box's center).
    float radius = 0.0F;   ///< Radius of the bounding sphere.
};

/// @brief What a scene holds.
struct SceneStatistics
{
    std::uint32_t meshes = 0;           ///< Live meshes.
    std::uint32_t meshes_pending = 0;   ///< Meshes whose geometry is not uploaded whole yet.
    std::uint32_t materials = 0;        ///< Live materials.
    std::uint32_t instances = 0;        ///< Live instances.
    std::uint32_t instance_slots = 0;   ///< Instance slots in use (the high-water mark the culling covers).
    std::uint32_t vertices = 0;         ///< Vertices of the live meshes.
    std::uint32_t indices = 0;          ///< Indices of the live meshes.
    std::uint32_t dirty_records = 0;    ///< Records waiting to be uploaded.
};

/// @brief A copy of a frame's geometry upload: elements of the vertex or index buffer from the staging buffer.
struct GeometryCopy
{
    bool indices = false;               ///< Into the index buffer (else the vertex buffer).
    std::uint64_t staging_offset = 0;   ///< First byte in the staging buffer.
    std::uint64_t destination_offset = 0; ///< First byte in the destination buffer.
    std::uint64_t size = 0;             ///< Bytes.
};

/// @brief Where a frame's record upload put each kind of record: tables of (slot, record words) entries.
struct RecordUploads
{
    std::uint32_t mesh_word = 0;        ///< First word of the mesh table.
    std::uint32_t mesh_count = 0;       ///< Mesh entries.
    std::uint32_t material_word = 0;    ///< First word of the material table.
    std::uint32_t material_count = 0;   ///< Material entries.
    std::uint32_t instance_word = 0;    ///< First word of the instance table.
    std::uint32_t instance_count = 0;   ///< Instance entries.
    std::uint64_t bytes = 0;            ///< Bytes written.
};

/// @brief Meshes, materials and instances (see the module's documentation).
class Scene : private HandleIssuer
{
public:
    /// @param description Its capacities (zero capacities are refused).
    explicit Scene(const SceneDescription& description = {});
    ~Scene();

    Scene(const Scene&) = delete;
    auto operator=(const Scene&) -> Scene& = delete;
    Scene(Scene&&) noexcept;
    auto operator=(Scene&&) noexcept -> Scene&;

    /// @brief Adds a mesh; its geometry is uploaded over the next frames, and instances of it are drawn once it is whole.
    /// @throws InvalidUsageError for an empty mesh, an index count not a multiple of 3, an index past the vertices, a position
    ///         that is not finite, or a full pool (meshes, vertices or indices).
    auto add_mesh(const MeshDescription& description) -> MeshHandle;

    /// @brief Removes a mesh. @throws InvalidUsageError while instances draw it; InvalidHandleError for a removed mesh.
    void remove_mesh(MeshHandle mesh);

    /// @brief The bounds of @p mesh.
    [[nodiscard]] auto mesh_bounds(MeshHandle mesh) const -> MeshBounds;

    /// @brief Whether @p mesh's geometry is uploaded whole (its instances are drawn).
    [[nodiscard]] auto mesh_resident(MeshHandle mesh) const -> bool;

    /// @brief Adds a material. @throws InvalidUsageError when the material table is full or a value is out of range.
    auto add_material(const MaterialDescription& description) -> MaterialHandle;

    /// @brief Changes a material (drawn so from the next frame).
    void update_material(MaterialHandle material,
                         const MaterialDescription& description);

    /// @brief Removes a material. @throws InvalidUsageError while instances use it.
    void remove_material(MaterialHandle material);

    /// @brief Adds an instance. @throws InvalidUsageError when the instance table is full or the scale is not positive.
    auto add_instance(const InstanceDescription& description) -> InstanceHandle;

    /// @brief Moves an instance. With @p teleport, last frame's place is forgotten (no motion between the two).
    void set_transform(InstanceHandle instance,
                       const InstanceTransform& transform,
                       bool teleport = false);

    /// @brief Changes an instance's flags.
    void set_flags(InstanceHandle instance,
                   InstanceFlag flags);

    /// @brief Changes an instance's material.
    void set_material(InstanceHandle instance,
                      MaterialHandle material);

    /// @brief Removes an instance.
    void remove_instance(InstanceHandle instance);

    /// @brief Whether @p instance names a live instance.
    [[nodiscard]] auto contains(InstanceHandle instance) const noexcept -> bool;

    /// @brief Whether @p mesh names a live mesh.
    [[nodiscard]] auto contains(MeshHandle mesh) const noexcept -> bool;

    /// @brief Whether @p material names a live material.
    [[nodiscard]] auto contains(MaterialHandle material) const noexcept -> bool;

    /// @brief An instance's transform.
    [[nodiscard]] auto transform(InstanceHandle instance) const -> const InstanceTransform&;

    /// @brief The slot of @p instance in the GPU's instance records (the visibility buffer names it plus one).
    [[nodiscard]] auto slot(InstanceHandle instance) const -> std::uint32_t;

    /// @brief The slot of @p mesh in the GPU's mesh records.
    [[nodiscard]] auto slot(MeshHandle mesh) const -> std::uint32_t;

    /// @brief The slot of @p material in the GPU's material records.
    [[nodiscard]] auto slot(MaterialHandle material) const -> std::uint32_t;

    /// @brief The scene's capacities.
    [[nodiscard]] auto description() const noexcept -> const SceneDescription&;

    /// @brief What the scene holds.
    [[nodiscard]] auto statistics() const noexcept -> SceneStatistics;

    // ------------------------------------------------------------------------------------- what the renderer uploads

    /// @brief Instance slots in use: the culling covers slots [0, instance_slots()).
    [[nodiscard]] auto instance_slots() const noexcept -> std::uint32_t;

    /// @brief Marks every live instance to be uploaded again (the frame's origin moved).
    void mark_instances_dirty() noexcept;

    /// @brief Plans this frame's geometry upload: copies of up to @p staging.size() bytes, written into @p staging, appended to
    ///        @p copies. A mesh whose geometry is planned whole gets its record uploaded (drawn) in the same frame.
    void plan_geometry(std::span<std::byte> staging,
                       std::vector<GeometryCopy>& copies);

    /// @brief Writes this frame's record uploads into @p destination (mesh, material, then instance tables, up to its size;
    ///        what does not fit stays for the next frame), instances relative to @p origin. Allocates nothing.
    auto write_records(std::span<std::byte> destination,
                       const WorldPoint& origin) -> RecordUploads;

    /// @brief The GPU record of @p instance relative to @p origin as this frame uploads it (tests compare culling with it).
    [[nodiscard]] auto instance_record(InstanceHandle instance,
                                       const WorldPoint& origin) const -> GpuInstance;

    /// @brief The GPU record of @p mesh.
    [[nodiscard]] auto mesh_record(MeshHandle mesh) const -> GpuMesh;

private:
    struct State;
    std::unique_ptr<State> m_state;
};

} // namespace gfx::renderer
