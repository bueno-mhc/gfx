/// @file content.cppm
/// @brief The asset examples' content (module asset_examples.content): sources an example generates on its first run — PNG
///        images, glTF scenes with their buffers inside, JSON — each with its sidecar, cooked by the asset cooker through a
///        derived-data cache into a pack, and the pack mounted for an AssetManager. Generated, not stored: the repository
///        holds no binary content, and the cooker, the sidecars and the packs are part of what each example shows.
export module asset_examples.content;

export import gfx.assets;
export import gfx.assets.graphics;
export import gfx.assets.import;

import std;

export namespace asset_examples
{

/// @brief @p samples (8 bits a channel, rows top first) as a PNG: zlib with stored (uncompressed) deflate blocks.
[[nodiscard]] auto encode_png(std::uint32_t width,
                              std::uint32_t height,
                              std::uint32_t channels,
                              std::span<const std::byte> samples) -> std::vector<std::byte>;

/// @brief Writes @p bytes to @p path (its directories made).
/// @throws std::runtime_error when it cannot.
void write_file(const std::filesystem::path& path,
                std::span<const std::byte> bytes);

/// @brief Writes @p text to @p path (its directories made).
/// @throws std::runtime_error when it cannot.
void write_file(const std::filesystem::path& path,
                std::string_view text);

/// @brief Writes @p meta as the sidecar of @p source (`<source>.meta`).
void write_sidecar(const std::filesystem::path& source,
                   const gfx::assets::AssetMeta& meta);

/// @brief A path as the asset libraries take it (UTF-8, '/' separators).
[[nodiscard]] auto path_text(const std::filesystem::path& path) -> std::string;

/// @brief A mesh: positions, normals, texture coordinates, triangles (counter-clockwise seen from outside).
struct GeneratedMesh
{
    std::string name{};
    std::vector<std::array<float, 3>> positions{};
    std::vector<std::array<float, 3>> normals{};
    std::vector<std::array<float, 2>> uvs{};
    std::vector<std::uint32_t> indices{};
    std::int32_t material = -1; ///< The scene's material (-1: the default one).
};

/// @brief A metallic-roughness material.
struct GeneratedMaterial
{
    std::string name{};
    std::array<float, 4> base_color{1.0F, 1.0F, 1.0F, 1.0F}; ///< Linear RGBA.
    std::string base_color_image{};                          ///< An image beside the scene (empty: none).
    float metallic = 0.0F;
    float roughness = 0.8F;
};

/// @brief A box of half sizes @p half, its texture coordinates in meters × @p uv_scale.
[[nodiscard]] auto box_mesh(std::string name,
                            std::array<float, 3> half,
                            float uv_scale = 1.0F) -> GeneratedMesh;

/// @brief A square in the XZ plane of side @p size facing +Y, @p cells cells a side, its texture repeated @p uv_repeat times.
[[nodiscard]] auto plane_mesh(std::string name,
                              float size,
                              std::uint32_t cells,
                              float uv_repeat) -> GeneratedMesh;

/// @brief A sphere of @p radius, @p rings rings of @p segments quads.
[[nodiscard]] auto sphere_mesh(std::string name,
                               float radius,
                               std::uint32_t segments,
                               std::uint32_t rings) -> GeneratedMesh;

/// @brief A torus around Y: ring @p major, tube @p minor.
[[nodiscard]] auto torus_mesh(std::string name,
                              float major,
                              float minor,
                              std::uint32_t segments,
                              std::uint32_t sides) -> GeneratedMesh;

/// @brief Unit normals of @p mesh's vertices: its triangles' normals weighted by their areas.
void compute_normals(GeneratedMesh& mesh);

/// @brief A rock: a sphere of @p segments around and @p rings down (one vertex per pole, the seam's vertices shared: closed),
///        displaced by fractal noise — about @p radius across its middle, flattened to 0.8 of that in height — its shape
///        chosen by @p seed; normals computed, texture coordinates by latitude and longitude, no material.
[[nodiscard]] auto rock_mesh(std::string name,
                             std::uint32_t segments,
                             std::uint32_t rings,
                             float radius = 1.0F,
                             std::uint32_t seed = 0) -> GeneratedMesh;

/// @brief A node of a scene: one of its meshes placed.
struct GeneratedNode
{
    std::string name{};
    std::uint32_t mesh = 0;                                ///< Its mesh (an index into the scene's meshes).
    std::array<float, 3> translation{};                    ///< Where it is.
    std::array<float, 4> rotation{0.0F, 0.0F, 0.0F, 1.0F}; ///< A unit quaternion (x, y, z, w).
    float scale = 1.0F;                                    ///< Its uniform scale.
};

/// @brief A glTF 2.0 scene as text, its buffer a base64 data URI: a mesh of one primitive per GeneratedMesh, the materials
///        (images by URI, beside the scene), a node per mesh at the origin.
[[nodiscard]] auto gltf_text(std::span<const GeneratedMesh> meshes,
                             std::span<const GeneratedMaterial> materials) -> std::string;

/// @brief The same scene with @p nodes placing its meshes (a mesh placed by several nodes, or by none): the scene's root nodes.
[[nodiscard]] auto gltf_text(std::span<const GeneratedMesh> meshes,
                             std::span<const GeneratedMaterial> materials,
                             std::span<const GeneratedNode> nodes) -> std::string;

/// @brief What cook_pack() did.
struct CookReport
{
    std::uint32_t assets = 0;  ///< Assets in the pack.
    std::uint64_t cooked = 0;  ///< Cooked now.
    std::uint64_t cached = 0;  ///< Found in the derived-data cache.
    std::uint64_t bytes = 0;   ///< The pack's size.
    double seconds = 0.0;      ///< Time taken.
};

/// @brief The cooker's description for the sources of @p directory with the derived-data cache @p cache.
[[nodiscard]] auto cooker_description(const std::filesystem::path& directory,
                                      gfx::assets::DerivedDataCache& cache,
                                      gfx::JobScheduler* scheduler) -> gfx::assets::CookerDescription;

/// @brief Cooks @p sources (paths relative to @p directory, each with its sidecar) into the pack @p pack through the cache in
///        @p cache_directory.
/// @throws std::runtime_error naming the source and the cooker's error when one does not cook.
[[nodiscard]] auto cook_pack(const std::filesystem::path& directory,
                             std::span<const std::string> sources,
                             const std::filesystem::path& pack,
                             const std::filesystem::path& cache_directory,
                             gfx::JobScheduler* scheduler) -> CookReport;

/// @brief A pack mounted for an AssetManager: the IO backend, the virtual filesystem and the pack source over them.
class MountedPack
{
public:
    /// @throws std::runtime_error when the pack cannot be mounted.
    explicit MountedPack(const std::filesystem::path& pack,
                         std::uint32_t io_threads = 2);

    MountedPack(const MountedPack&) = delete;
    auto operator=(const MountedPack&) -> MountedPack& = delete;

    /// @brief Mounts another pack beside the first (the manager reads both through one source).
    /// @throws std::runtime_error when the pack cannot be mounted.
    void mount(const std::filesystem::path& pack);

    /// @brief The virtual filesystem (hot reload mounts its patch packs there).
    [[nodiscard]] auto filesystem() noexcept -> gfx::assets::VirtualFilesystem&
    {
        return m_filesystem;
    }

    /// @brief The source an AssetManager reads.
    [[nodiscard]] auto source() noexcept -> gfx::assets::PackAssetSource&
    {
        return m_source;
    }

private:
    gfx::assets::ThreadPoolIoBackend m_io;
    gfx::assets::VirtualFilesystem m_filesystem;
    gfx::assets::PackAssetSource m_source;
};

} // namespace asset_examples
