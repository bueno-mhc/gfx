/// @file virtual_geometry_example.cpp
/// @brief gfx_virtual_geometry_example: a field of high-polygon meshes drawn as clusters chosen on the GPU each frame, their
///        pages streamed by a GeometryPageProvider.
///
/// On its first run the example makes two meshes — a rock (a sphere displaced by noise, 1 048 576 triangles by default) and a
/// knot (a bumpy tube along a torus knot, 524 288 triangles) — and cooks each into virtualized geometry (cook_geometry():
/// clusters, groups simplified level by level, pages of whole groups, a hierarchy over them) written into a pack, the heads
/// compressed, the page data stored as it is. The AssetManager loads the heads; a GeometryPageProvider streams pages into a pool
/// of slots on the GPU with a page table. Each frame a compute traversal (gfx/assets/geometry.glsl, the CPU's decisions operation
/// for operation) walks every instance's hierarchy from the camera brought into the instance's coordinates, skips what the
/// frustum leaves out, reports the pages it wants as feedback, and lists the clusters to draw — from resident pages only: a group
/// whose page is missing is drawn from its coarser version, so there is never a hole — then one indirect draw pulls their
/// triangles from the pool. The feedback is read back two frames later and turned into loads on jobs. The HUD shows the clusters
/// and triangles drawn against the meshes' own, the residency, the feedback, the level-of-detail bias; views color clusters,
/// levels or pages; the level of detail and culling can be frozen to see them from elsewhere; a GPU budget puts the provider
/// under pressure (it evicts and coarsens the cut).
///
///   gfx_virtual_geometry_example [common options: see asset_examples.application] [--detail <4..9>] [--pixel-error <pixels>]
///
/// --script: the field from afar, then close to a rock, then a budget, then the budget lifted; checks that the pages wanted become
/// resident, that the triangles drawn stay a small share of the meshes' and grow close up, and that pressure coarsens the cut.
import std;
import asset_examples.application;
import asset_examples.content;
import asset_examples.font;
import asset_examples.shaders;
import gfx.core.jobs;

namespace
{

namespace assets = gfx::assets;
using namespace gfx::assets::literals;
using asset_examples::ExampleFrame;

/// Written into the content's stamp with the detail: content of another version is cooked again.
constexpr std::string_view CONTENT_VERSION = "virtual geometry 1";

constexpr assets::AssetGuid ROCK_GUID = "4e2a9c71-0b3d-4f58-a6e1-9d8c7b6a5f01"_guid;
constexpr assets::AssetGuid KNOT_GUID = "4e2a9c71-0b3d-4f58-a6e1-9d8c7b6a5f02"_guid;
constexpr std::array GEOMETRY_GUIDS{ROCK_GUID, KNOT_GUID};
constexpr std::array<std::string_view, 2> GEOMETRY_NAMES{"rock", "knot"};

/// The field: instances on a grid of this many a side, this far apart.
constexpr std::uint32_t FIELD_SIDE = 9;
constexpr float FIELD_SPACING = 14.0F;

/// Entries of each traversal list.
constexpr std::uint32_t LIST_CAPACITY = 1U << 18U;

/// Scratch words (clusters.glsl): counts, dispatch arguments, the draw's arguments, then four lists of two words an entry.
constexpr std::uint32_t COUNT_NODES_0 = 0;
constexpr std::uint32_t COUNT_NODES_1 = 1;
constexpr std::uint32_t COUNT_GROUPS = 2;
constexpr std::uint32_t COUNT_CLUSTERS = 3;
constexpr std::uint32_t COUNT_TRIANGLES = 4;
constexpr std::uint32_t COUNT_NODES_VISITED = 5;
constexpr std::uint32_t COUNT_GROUPS_VISITED = 6;
constexpr std::uint32_t LEVEL_TRIANGLES = 8;
constexpr std::uint32_t COUNTED_LEVELS = 8;
constexpr std::uint32_t STATISTICS_WORDS = 16;
constexpr std::uint32_t ARGUMENTS = 16;
constexpr std::uint32_t DRAW_ARGUMENTS = 112;
constexpr std::uint32_t LISTS = 128;
constexpr std::uint64_t SCRATCH_WORDS = LISTS + 4ULL * LIST_CAPACITY * 2;

/// Feedback entries a frame's traversal writes at most (each page once a frame).
constexpr std::uint32_t FEEDBACK_CAPACITY = 1U << 16U;

// ================================================================================================= The meshes

/// A mesh to cook.
struct SourceMesh
{
    std::vector<std::array<float, 3>> positions{};
    std::vector<std::array<float, 3>> normals{};
    std::vector<std::array<float, 2>> uvs{};
    std::vector<std::uint32_t> indices{};
};

/// A value of [0, 1] at each integer point of space.
auto
lattice(std::int32_t x,
        std::int32_t y,
        std::int32_t z) noexcept -> float
{
    std::uint32_t hash = static_cast<std::uint32_t>(x) * 374761393U + static_cast<std::uint32_t>(y) * 668265263U + static_cast<std::uint32_t>(z) * 2147483647U;
    hash = (hash ^ (hash >> 13U)) * 1274126177U;
    return static_cast<float>((hash ^ (hash >> 16U)) & 0xFFFFFFU) / 16777215.0F;
}

/// Value noise in space: the lattice interpolated smoothly.
auto
value_noise(float x,
            float y,
            float z) noexcept -> float
{
    const std::array<float, 3> floors{std::floor(x), std::floor(y), std::floor(z)};
    const std::array<std::int32_t, 3> cell{static_cast<std::int32_t>(floors[0]), static_cast<std::int32_t>(floors[1]), static_cast<std::int32_t>(floors[2])};
    std::array<float, 3> t{x - floors[0], y - floors[1], z - floors[2]};
    for (float& value : t)
    {
        value = value * value * (3.0F - 2.0F * value);
    }
    const auto at = [&](std::int32_t dx, std::int32_t dy, std::int32_t dz) { return lattice(cell[0] + dx, cell[1] + dy, cell[2] + dz); };
    const float x00 = std::lerp(at(0, 0, 0), at(1, 0, 0), t[0]);
    const float x10 = std::lerp(at(0, 1, 0), at(1, 1, 0), t[0]);
    const float x01 = std::lerp(at(0, 0, 1), at(1, 0, 1), t[0]);
    const float x11 = std::lerp(at(0, 1, 1), at(1, 1, 1), t[0]);
    return std::lerp(std::lerp(x00, x10, t[1]), std::lerp(x01, x11, t[1]), t[2]);
}

/// Octaves of value noise (about 0 to 1).
auto
fractal_noise(float x,
              float y,
              float z,
              std::uint32_t octaves) noexcept -> float
{
    float sum = 0.0F;
    float amplitude = 0.5F;
    for (std::uint32_t octave = 0; octave < octaves; ++octave)
    {
        sum += amplitude * value_noise(x, y, z);
        x = x * 2.03F + 17.0F;
        y = y * 2.03F + 31.0F;
        z = z * 2.03F + 47.0F;
        amplitude *= 0.5F;
    }
    return sum;
}

/// Unit normals of @p mesh's vertices: its triangles' normals weighted by their areas.
void
compute_normals(SourceMesh& mesh)
{
    std::vector<std::array<double, 3>> sums(mesh.positions.size(), {0.0, 0.0, 0.0});
    for (std::size_t triangle = 0; triangle + 2 < mesh.indices.size(); triangle += 3)
    {
        const auto& a = mesh.positions[mesh.indices[triangle]];
        const auto& b = mesh.positions[mesh.indices[triangle + 1]];
        const auto& c = mesh.positions[mesh.indices[triangle + 2]];
        const std::array<double, 3> u{b[0] - a[0], b[1] - a[1], b[2] - a[2]};
        const std::array<double, 3> v{c[0] - a[0], c[1] - a[1], c[2] - a[2]};
        const std::array<double, 3> n{u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};
        for (std::size_t corner = 0; corner < 3; ++corner)
        {
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                sums[mesh.indices[triangle + corner]][axis] += n[axis];
            }
        }
    }
    mesh.normals.resize(mesh.positions.size());
    for (std::size_t vertex = 0; vertex < sums.size(); ++vertex)
    {
        const auto& s = sums[vertex];
        const double length = std::sqrt(s[0] * s[0] + s[1] * s[1] + s[2] * s[2]);
        mesh.normals[vertex] = length > 0.0 ? std::array{static_cast<float>(s[0] / length), static_cast<float>(s[1] / length), static_cast<float>(s[2] / length)}
                                            : std::array{0.0F, 1.0F, 0.0F};
    }
}

/// A rock: a sphere of @p segments around and @p rings down (one vertex per pole, the seam's vertices shared: closed),
/// displaced by noise.
auto
rock_mesh(std::uint32_t segments,
          std::uint32_t rings) -> SourceMesh
{
    SourceMesh mesh;
    const auto displaced = [](float x, float y, float z) {
        const float bumps = fractal_noise(x * 1.6F + 3.0F, y * 1.6F + 5.0F, z * 1.6F + 7.0F, 7);
        const float ridges = 1.0F - std::abs(2.0F * value_noise(x * 5.0F, y * 5.0F, z * 5.0F) - 1.0F);
        const float radius = 0.72F + 0.55F * bumps + 0.05F * ridges;
        return std::array{x * radius, y * radius * 0.8F, z * radius};
    };
    mesh.positions.push_back(displaced(0.0F, 1.0F, 0.0F));
    mesh.uvs.push_back({0.5F, 0.0F});
    for (std::uint32_t ring = 1; ring < rings; ++ring)
    {
        const float theta = std::numbers::pi_v<float> * static_cast<float>(ring) / static_cast<float>(rings);
        for (std::uint32_t segment = 0; segment < segments; ++segment)
        {
            const float phi = 2.0F * std::numbers::pi_v<float> * static_cast<float>(segment) / static_cast<float>(segments);
            mesh.positions.push_back(displaced(std::sin(theta) * std::cos(phi), std::cos(theta), std::sin(theta) * std::sin(phi)));
            mesh.uvs.push_back({static_cast<float>(segment) / static_cast<float>(segments), static_cast<float>(ring) / static_cast<float>(rings)});
        }
    }
    mesh.positions.push_back(displaced(0.0F, -1.0F, 0.0F));
    mesh.uvs.push_back({0.5F, 1.0F});
    const auto ring_vertex = [segments](std::uint32_t ring, std::uint32_t segment) { return 1 + (ring - 1) * segments + segment % segments; };
    const std::uint32_t south = static_cast<std::uint32_t>(mesh.positions.size() - 1);
    for (std::uint32_t segment = 0; segment < segments; ++segment)
    {
        mesh.indices.insert(mesh.indices.end(), {0U, ring_vertex(1, segment + 1), ring_vertex(1, segment)});
        mesh.indices.insert(mesh.indices.end(), {south, ring_vertex(rings - 1, segment), ring_vertex(rings - 1, segment + 1)});
    }
    for (std::uint32_t ring = 1; ring + 1 < rings; ++ring)
    {
        for (std::uint32_t segment = 0; segment < segments; ++segment)
        {
            const std::uint32_t a = ring_vertex(ring, segment);
            const std::uint32_t b = ring_vertex(ring, segment + 1);
            const std::uint32_t c = ring_vertex(ring + 1, segment);
            const std::uint32_t d = ring_vertex(ring + 1, segment + 1);
            mesh.indices.insert(mesh.indices.end(), {a, b, c, c, b, d});
        }
    }
    compute_normals(mesh);
    return mesh;
}

/// A knot: a bumpy tube of @p around segments along a (2, 3) torus knot, @p sides around the tube (closed both ways).
auto
knot_mesh(std::uint32_t around,
          std::uint32_t sides) -> SourceMesh
{
    SourceMesh mesh;
    const auto curve = [](float t) {
        const float r = 2.0F + std::cos(3.0F * t);
        return std::array{r * std::cos(2.0F * t), std::sin(3.0F * t), r * std::sin(2.0F * t)};
    };
    for (std::uint32_t step = 0; step < around; ++step)
    {
        const float t = 2.0F * std::numbers::pi_v<float> * static_cast<float>(step) / static_cast<float>(around);
        const float h = 1e-3F;
        const auto p = curve(t);
        const auto ahead = curve(t + h);
        const auto behind = curve(t - h);
        std::array<float, 3> tangent{ahead[0] - behind[0], ahead[1] - behind[1], ahead[2] - behind[2]};
        std::array<float, 3> bend{ahead[0] - 2.0F * p[0] + behind[0], ahead[1] - 2.0F * p[1] + behind[1], ahead[2] - 2.0F * p[2] + behind[2]};
        const auto normalize = [](std::array<float, 3>& v) {
            const float length = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            for (float& component : v)
            {
                component /= length;
            }
        };
        normalize(tangent);
        // The Frenet frame (the knot's curvature never vanishes): normal toward the bend, binormal across.
        const float along = bend[0] * tangent[0] + bend[1] * tangent[1] + bend[2] * tangent[2];
        std::array<float, 3> normal{bend[0] - along * tangent[0], bend[1] - along * tangent[1], bend[2] - along * tangent[2]};
        normalize(normal);
        const std::array<float, 3> binormal{tangent[1] * normal[2] - tangent[2] * normal[1], tangent[2] * normal[0] - tangent[0] * normal[2],
                                            tangent[0] * normal[1] - tangent[1] * normal[0]};
        for (std::uint32_t side = 0; side < sides; ++side)
        {
            const float angle = 2.0F * std::numbers::pi_v<float> * static_cast<float>(side) / static_cast<float>(sides);
            const float radius = 0.42F * (1.0F + 0.12F * std::sin(9.0F * angle) * std::sin(60.0F * t) + 0.05F * std::sin(240.0F * t + 3.0F * angle));
            const float c = std::cos(angle) * radius;
            const float s = std::sin(angle) * radius;
            mesh.positions.push_back({p[0] + c * normal[0] + s * binormal[0], p[1] + c * normal[1] + s * binormal[1], p[2] + c * normal[2] + s * binormal[2]});
            mesh.uvs.push_back({static_cast<float>(step) / static_cast<float>(around), static_cast<float>(side) / static_cast<float>(sides)});
        }
    }
    for (std::uint32_t step = 0; step < around; ++step)
    {
        for (std::uint32_t side = 0; side < sides; ++side)
        {
            const std::uint32_t a = step * sides + side;
            const std::uint32_t b = step * sides + (side + 1) % sides;
            const std::uint32_t c = ((step + 1) % around) * sides + side;
            const std::uint32_t d = ((step + 1) % around) * sides + (side + 1) % sides;
            mesh.indices.insert(mesh.indices.end(), {a, c, b, b, c, d});
        }
    }
    compute_normals(mesh);
    return mesh;
}

// ================================================================================================= The content

/// What the content holds and what cooking it did.
struct GeometryContent
{
    std::uint32_t detail = 9;                                  ///< The meshes' detail (triangles × 4 a step).
    std::array<std::uint64_t, 2> triangles{};                  ///< Each mesh's triangles.
    std::array<assets::GeometryCookStatistics, 2> statistics{}; ///< Each cook's (when cooked now).
    double seconds = 0.0;                                      ///< Cooking took (0: cooked by an earlier run).
    std::uint64_t pack_bytes = 0;
};

auto
content_key(const GeometryContent& content) -> std::string
{
    return std::format("{}, detail {}", CONTENT_VERSION, content.detail);
}

/// The rock and the knot of @p detail: the rock 2^(detail+1) × 2^detail quads, the knot 2^(detail+1) × 2^(detail-1).
auto
make_meshes(std::uint32_t detail) -> std::array<SourceMesh, 2>
{
    return {rock_mesh(2U << detail, 1U << detail), knot_mesh(2U << detail, 1U << (detail - 1))};
}

/// The pack of the two geometries, cooked when missing or of another detail (or when asked).
auto
prepare_content(const std::filesystem::path& root,
                GeometryContent content,
                bool regenerate,
                gfx::JobScheduler& jobs) -> GeometryContent
{
    const std::filesystem::path pack = root / "geometry.gfxpack";
    const std::filesystem::path stamp = root / "content_version.txt";
    std::string written{};
    std::string numbers{};
    if (std::ifstream file{stamp}; file)
    {
        std::getline(file, written);
        std::getline(file, numbers);
    }
    if (!regenerate && written == content_key(content) && std::filesystem::exists(pack))
    {
        std::istringstream line{numbers};
        line >> content.triangles[0] >> content.triangles[1];
        content.pack_bytes = std::filesystem::file_size(pack);
        std::println("geometry.gfxpack holds the meshes ({} bytes)", content.pack_bytes);
        return content;
    }
    std::println("making and cooking the meshes (detail {}) into {}", content.detail, asset_examples::path_text(pack));
    const auto start = std::chrono::steady_clock::now();
    std::filesystem::create_directories(root);
    assets::PackWriter writer{pack};
    std::array<SourceMesh, 2> meshes = make_meshes(content.detail);
    for (std::size_t index = 0; index < meshes.size(); ++index)
    {
        const SourceMesh& mesh = meshes[index];
        content.triangles[index] = mesh.indices.size() / 3;
        const std::array sources{assets::GeometryMeshSource{.positions = mesh.positions, .normals = mesh.normals, .uvs = mesh.uvs, .indices = mesh.indices}};
        const assets::AssetGuid pages_guid = assets::derive_asset_guid(GEOMETRY_GUIDS[index], assets::GEOMETRY_PAGES_KEY);
        std::expected<assets::CookedGeometry, assets::ImportError> cooked =
            assets::cook_geometry(sources, {}, assets::AssetKey{.guid = pages_guid}, &jobs, &content.statistics[index]);
        if (!cooked)
        {
            throw std::runtime_error{std::format("the {} did not cook: {}", GEOMETRY_NAMES[index], cooked.error().message)};
        }
        std::println("  {}: {} triangles, {} clusters in {} levels, {} pages", GEOMETRY_NAMES[index], content.triangles[index],
                     content.statistics[index].clusters, content.statistics[index].levels, content.statistics[index].pages);
        // The head compressed whole; the page data stored as it is (the provider reads pages by ranges).
        writer.add(assets::PackEntryDescription{.guid = GEOMETRY_GUIDS[index],
                                                .type = assets::AssetTypeId::from_name(assets::GEOMETRY_ASSET_TYPE_NAME),
                                                .version = assets::GEOMETRY_FORMAT_VERSION,
                                                .path = GEOMETRY_NAMES[index],
                                                .bytes = cooked->head});
        writer.add(assets::PackEntryDescription{.guid = pages_guid,
                                                .type = assets::AssetTypeId::from_name(assets::GEOMETRY_PAGES_TYPE_NAME),
                                                .version = assets::GEOMETRY_FORMAT_VERSION,
                                                .compression = assets::CompressionKind::NONE,
                                                .bytes = cooked->pages});
    }
    static_cast<void>(writer.finish());
    content.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    content.pack_bytes = std::filesystem::file_size(pack);
    asset_examples::write_file(stamp, std::format("{}\n{} {}\n", content_key(content), content.triangles[0], content.triangles[1]));
    std::println("cooked in {:.2f} s ({} bytes)", content.seconds, content.pack_bytes);
    return content;
}

// ================================================================================================= The GPU side

/// The frame's view (clusters.glsl's ViewData).
struct ViewData
{
    gfx::Matrix4 view_projection{};
    std::array<float, 4> camera{};
    std::array<float, 4> lod_camera{};
    std::array<std::array<float, 4>, 6> planes{};
    std::array<float, 4> light{};
};

/// An instance (clusters.glsl's Instance).
struct InstanceData
{
    std::array<float, 4> position_scale{};
    std::array<float, 4> rotation{};
    std::array<std::uint32_t, 4> geometry{};
};
static_assert(sizeof(InstanceData) == 48);

/// traversal.comp's push constants.
struct TraversalPush
{
    std::uint32_t table = 0;
    std::uint32_t scratch = 0;
    std::uint32_t instances = 0;
    std::uint32_t requests = 0;
    std::uint32_t view = 0;
    std::uint32_t feedback = 0;
    std::uint32_t marks = 0;
    std::uint32_t frame = 0;
    std::uint32_t mode = 0;
    std::uint32_t request_count = 0;
    std::uint32_t source = 0;
    std::uint32_t destination = 0;
    std::uint32_t arguments = 0;
    std::uint32_t list_capacity = LIST_CAPACITY;
    std::uint32_t cluster_triangles = 0;
};

/// cluster.vert's and cluster.frag's push constants.
struct ClusterPush
{
    std::uint32_t table = 0;
    std::uint32_t scratch = 0;
    std::uint32_t instances = 0;
    std::uint32_t view = 0;
    std::uint32_t list_capacity = LIST_CAPACITY;
    std::uint32_t mode = 0;
    std::uint32_t flags = 0;
};

/// What the clusters show.
constexpr std::array<std::string_view, 4> VIEW_NAMES{"Shaded", "Clusters", "Levels", "Pages"};

/// The traversal's counts of a frame, read back.
struct TraversalCounts
{
    std::uint32_t clusters = 0;
    std::uint64_t triangles = 0;
    std::uint32_t nodes = 0;
    std::uint32_t groups = 0;
    std::array<std::uint32_t, COUNTED_LEVELS> level_triangles{}; ///< Triangles drawn per level (the last: that level or coarser).
    bool overflowed = false;

    /// @brief The share of the triangles drawn from the finest level.
    [[nodiscard]] auto finest_share() const noexcept -> double
    {
        return triangles == 0 ? 0.0 : static_cast<double>(level_triangles[0]) / static_cast<double>(triangles);
    }

    /// @brief The level of the triangles drawn, on average (0 = the finest; the last counted level stands for the coarser ones).
    [[nodiscard]] auto mean_level() const noexcept -> double
    {
        double sum = 0.0;
        double total = 0.0;
        for (std::size_t level = 0; level < level_triangles.size(); ++level)
        {
            sum += static_cast<double>(level) * static_cast<double>(level_triangles[level]);
            total += static_cast<double>(level_triangles[level]);
        }
        return total == 0.0 ? 0.0 : sum / total;
    }
};

/// Buffers of one frame in flight.
struct FrameBuffers
{
    std::unique_ptr<gfx::Buffer> scratch{};
    std::unique_ptr<gfx::Buffer> view{};
    std::unique_ptr<gfx::Buffer> marks{};
    std::unique_ptr<gfx::Buffer> counts{};
    bool recorded = false;
};

// ================================================================================================= The example

enum class Phase : std::uint8_t
{
    LOADING,   ///< Until both geometries are READY (their root pages resident in every copy).
    AFAR,      ///< The field from afar: until every page wanted is resident.
    CLOSE,     ///< Close to a rock: until every page wanted is resident.
    PRESSURE,  ///< A GPU budget half of what is resident: until the bias went up and the pool holds less.
    RELAX,     ///< The budget lifted: until the bias is 0 and every page wanted is resident again.
    DONE,
};

struct Example
{
    asset_examples::ExampleApplication& app;
    GeometryContent content;
    float pixel_error;
    gfx::ThreadJobScheduler jobs;
    asset_examples::MountedPack pack;
    assets::AssetManager manager;
    assets::GraphicsGpuSink sink;
    assets::ResidencyGovernor governor;
    assets::VirtualTextureFeedbackReadback feedback;
    std::optional<assets::GeometryPageProvider> provider{};

    std::array<assets::AssetReference<assets::GeometryAsset>, 2> heads{};
    std::array<assets::GeometryHandle, 2> geometries{};
    std::array<std::uint32_t, 2> geometry_indices{};
    std::uint32_t cluster_triangles = 0;

    std::unique_ptr<gfx::ShaderModule> traversal_module{};
    std::unique_ptr<gfx::ComputePipeline> traversal{};
    std::unique_ptr<gfx::ShaderModule> vertex_module{};
    std::unique_ptr<gfx::ShaderModule> fragment_module{};
    std::unique_ptr<gfx::GraphicsPipeline> clusters_pipeline{};
    std::unique_ptr<gfx::Buffer> instances{};
    std::unique_ptr<gfx::Buffer> requests{};
    std::uint32_t request_count = 0;
    std::uint32_t hierarchy_depth = 0;
    std::array<FrameBuffers, asset_examples::FRAMES_IN_FLIGHT> frames{};
    bool encode_srgb = false;

    std::uint64_t pumps = 0;
    std::optional<std::uint64_t> first_frame{};
    double ready_at = -1.0;
    TraversalCounts counts{};
    std::uint64_t source_triangles = 0;
    std::deque<float> triangles_history{};

    // Controls.
    std::size_t view_mode = 0;
    bool cull = true;
    bool frozen = false;
    gfx::Vector3 frozen_camera{};
    std::array<std::array<float, 4>, 6> frozen_planes{};
    bool budgeted = false;
    float budget_mebibytes = 8.0F;

    // The script.
    Phase phase = Phase::LOADING;
    double phase_started = 0.0;
    std::uint64_t phase_frame = 0;
    double afar_mean_level = 0.0;
    double close_mean_level = 0.0;
    gfx::Vector3 close_target{};
    float close_distance = 10.0F;
    std::uint64_t budget_bytes = 0;
    std::uint64_t usage_before_budget = 0;
    std::uint64_t done_frames = 0;

    Example(asset_examples::ExampleApplication& application,
            const std::filesystem::path& root,
            GeometryContent cooked,
            float error_pixels)
        : app{application}
        , content{cooked}
        , pixel_error{error_pixels}
        , jobs{std::clamp(std::thread::hardware_concurrency() / 2, 2U, 8U)}
        , pack{root / "geometry.gfxpack"}
        , manager{{.source = &pack.source(), .jobs = &jobs}}
        , sink{{.device = &application.device(), .queue_type = gfx::QueueType::TRANSFER, .frames_in_flight = asset_examples::FRAMES_IN_FLIGHT, .debug_name = "virtual geometry"}}
        , governor{assets::ResidencyGovernorDescription{}}
        , feedback{{.device = &application.device(), .capacity = FEEDBACK_CAPACITY, .frames_in_flight = asset_examples::FRAMES_IN_FLIGHT, .debug_name = "geometry feedback"}}
        , encode_srgb{gfx::format_properties(application.color_format()).numeric_type != gfx::FormatNumericType::SRGB}
    {
        source_triangles = 0;
        manager.register_type<assets::GeometryAsset>();
        for (std::size_t index = 0; index < heads.size(); ++index)
        {
            heads[index] = manager.request<assets::GeometryAsset>(GEOMETRY_GUIDS[index], {.priority = assets::RequestPriority::HIGH});
        }

        // The pipelines: the traversal, the clusters (no vertex buffer, culled from behind? no: both sides lit).
        gfx::Device& device = application.device();
        traversal_module = device.create_shader_module(asset_examples::shaders::traversal_comp);
        traversal = device.create_compute_pipeline({.shader = traversal_module->handle(), .debug_name = "geometry traversal"});
        vertex_module = device.create_shader_module(asset_examples::shaders::cluster_vert);
        fragment_module = device.create_shader_module(asset_examples::shaders::cluster_frag);
        const std::array formats{application.color_format()};
        clusters_pipeline = device.create_graphics_pipeline(
            {.vertex_shader = vertex_module->handle(),
             .fragment_shader = fragment_module->handle(),
             .color_formats = formats,
             .depth_format = asset_examples::DEPTH_FORMAT,
             .state = {.rasterization = {.cull_mode = gfx::CullMode::NONE},
                       .depth_stencil = {.depth_test = true, .depth_write = true, .depth_compare = gfx::CompareOperation::GREATER_OR_EQUAL},
                       .debug_name = "geometry clusters"}});
        for (FrameBuffers& frame : frames)
        {
            frame.scratch = device.create_buffer({.size = SCRATCH_WORDS * 4,
                                                  .usage = gfx::BufferUsage::STORAGE | gfx::BufferUsage::INDIRECT | gfx::BufferUsage::TRANSFER_DESTINATION |
                                                           gfx::BufferUsage::TRANSFER_SOURCE,
                                                  .debug_name = "traversal lists"});
            frame.view = device.create_buffer({.size = sizeof(ViewData), .usage = gfx::BufferUsage::STORAGE, .location = gfx::MemoryLocation::HOST_UPLOAD, .debug_name = "view"});
            frame.counts = device.create_buffer({.size = STATISTICS_WORDS * 4, .usage = gfx::BufferUsage::TRANSFER_DESTINATION, .location = gfx::MemoryLocation::HOST_READBACK,
                                                 .bindless = false, .debug_name = "traversal counts"});
        }
    }

    /// The provider, once both heads are READY: a pool of slots as large as the largest decoded page, both geometries added,
    /// the field's instances and the feedback marks.
    void start_streaming()
    {
        std::uint32_t slot_bytes = 0;
        std::uint32_t pages = 0;
        for (const auto& head : heads)
        {
            const assets::GeometryView& view = manager.get(head).view;
            slot_bytes = std::max(slot_bytes, view.page_bytes());
            pages += view.page_count();
            hierarchy_depth = std::max(hierarchy_depth, view.hierarchy_depth());
            cluster_triangles = std::max(cluster_triangles, view.maximum_cluster_triangles());
        }
        provider.emplace(assets::GeometryPageProviderDescription{.filesystem = &pack.filesystem(),
                                                                 .sink = &sink,
                                                                 .scheduler = &jobs,
                                                                 .slot_bytes = slot_bytes,
                                                                 .slots = 2048,
                                                                 .maximum_geometries = 4,
                                                                 .page_table_entries = pages + 64,
                                                                 .loads_per_frame = 32});
        governor.add(*provider);
        for (std::size_t index = 0; index < heads.size(); ++index)
        {
            const std::expected<assets::GeometryHandle, assets::AssetError> added = provider->add_geometry(manager.get(heads[index]).view);
            if (!added)
            {
                throw std::runtime_error{std::format("the {} cannot stream: {}", GEOMETRY_NAMES[index], added.error().message)};
            }
            geometries[index] = *added;
            geometry_indices[index] = provider->information(*added)->index;
        }

        // The field: rocks and knots in turn, turned, scaled and colored by a seeded generator.
        std::mt19937 generator{20261206};
        std::uniform_real_distribution<float> unit{0.0F, 1.0F};
        std::vector<InstanceData> field;
        std::vector<std::array<std::uint32_t, 2>> mesh_requests;
        constexpr std::array<std::array<float, 3>, 2> COLORS{std::array{0.55F, 0.50F, 0.44F}, std::array{0.80F, 0.45F, 0.20F}};
        for (std::uint32_t z = 0; z < FIELD_SIDE; ++z)
        {
            for (std::uint32_t x = 0; x < FIELD_SIDE; ++x)
            {
                const std::uint32_t kind = (x + z) % 2;
                const float scale = kind == 0 ? 2.5F + 3.0F * unit(generator) : 1.2F + 0.8F * unit(generator);
                const gfx::Quaternion rotation = gfx::Quaternion::from_axis_angle(
                    gfx::normalized(gfx::Vector3{.x = unit(generator) - 0.5F, .y = 1.0F, .z = unit(generator) - 0.5F}), 6.28F * unit(generator));
                const float offset = (static_cast<float>(FIELD_SIDE) - 1.0F) * 0.5F;
                const float shade = 0.8F + 0.4F * unit(generator);
                const auto channel = [&](float value) { return static_cast<std::uint32_t>(std::clamp(value * shade, 0.0F, 1.0F) * 255.0F + 0.5F); };
                const std::uint32_t color = channel(COLORS[kind][0]) | (channel(COLORS[kind][1]) << 8U) | (channel(COLORS[kind][2]) << 16U) | (255U << 24U);
                const std::uint32_t meshes = manager.get(heads[kind]).view.mesh_count();
                field.push_back({.position_scale = {(static_cast<float>(x) - offset) * FIELD_SPACING, scale * 0.9F, (static_cast<float>(z) - offset) * FIELD_SPACING, scale},
                                 .rotation = {rotation.x, rotation.y, rotation.z, rotation.w},
                                 .geometry = {geometry_indices[kind], meshes, color, 0}});
                for (std::uint32_t mesh = 0; mesh < meshes; ++mesh)
                {
                    mesh_requests.push_back({static_cast<std::uint32_t>(field.size() - 1), mesh});
                }
                if (x == FIELD_SIDE / 2 && z == FIELD_SIDE / 2)
                {
                    close_target = {.x = field.back().position_scale[0], .y = field.back().position_scale[1], .z = field.back().position_scale[2]};
                    close_distance = 3.0F * scale;
                }
                source_triangles += content.triangles[kind];
            }
        }
        request_count = static_cast<std::uint32_t>(mesh_requests.size());
        gfx::Device& device = app.device();
        const auto upload = [&](std::span<const std::byte> bytes, std::string_view name) {
            std::unique_ptr<gfx::Buffer> buffer =
                device.create_buffer({.size = bytes.size(), .usage = gfx::BufferUsage::STORAGE, .location = gfx::MemoryLocation::HOST_UPLOAD, .debug_name = name});
            std::ranges::copy(bytes, buffer->mapped_memory().begin());
            buffer->flush_mapped_range();
            return buffer;
        };
        instances = upload(std::as_bytes(std::span{field}), "instances");
        requests = upload(std::as_bytes(std::span{mesh_requests}), "traversal requests");
        const std::uint64_t mark_bytes = std::uint64_t{provider->page_table_words().size()} * 4;
        for (FrameBuffers& frame : frames)
        {
            frame.marks = device.create_buffer({.size = mark_bytes, .usage = gfx::BufferUsage::STORAGE | gfx::BufferUsage::TRANSFER_DESTINATION, .debug_name = "feedback marks"});
        }
    }

    /// Whether both geometries are READY.
    [[nodiscard]] auto streaming() const -> bool
    {
        return provider && std::ranges::all_of(geometries, [&](assets::GeometryHandle geometry) { return provider->state(geometry) == assets::GeometryState::READY; });
    }

    auto update(const ExampleFrame& frame,
                gfx::ui::UiFrame& ui) -> bool
    {
        manager.pump(++pumps);
        manager.pump(++pumps);
        if (!provider && std::ranges::all_of(heads, [&](const auto& head) { return manager.state(head) == assets::AssetState::READY; }))
        {
            start_streaming();
        }
        if (ready_at < 0.0 && streaming())
        {
            ready_at = frame.time;
        }
        if (app.options().script)
        {
            advance_script(frame);
        }
        interface(ui);
        return phase != Phase::DONE || done_frames++ < 30;
    }

    /// The camera the traversal uses (frozen or the view's) and its frustum's planes (inside: dot(n, p) + w ≥ 0).
    void write_view(FrameBuffers& buffers,
                    const gfx::Extent& extent)
    {
        const gfx::camera::Camera& camera = app.camera();
        const gfx::Vector3 eye = camera.position();
        std::array<std::array<float, 4>, 6> planes{};
        const gfx::physics::Frustum frustum = camera.frustum();
        for (std::size_t index = 0; index < 6; ++index)
        {
            const gfx::physics::Plane& plane = frustum.planes[index];
            planes[index] = {plane.normal.x, plane.normal.y, plane.normal.z, -plane.distance};
        }
        planes[5] = {0.0F, 0.0F, 0.0F, 1.0F}; // no far plane
        if (!frozen)
        {
            frozen_camera = eye;
            frozen_planes = planes;
        }
        const float height = static_cast<float>(std::max(extent.height, 1U));
        const float lod_scale = assets::geometry_lod_scale(std::abs(camera.projection_matrix().element(1, 1)), height, pixel_error);
        const gfx::Vector3 light = gfx::normalized(gfx::Vector3{.x = -0.45F, .y = 0.80F, .z = -0.40F});
        const ViewData data{.view_projection = camera.view_projection(),
                            .camera = {eye.x, eye.y, eye.z, 0.05F},
                            .lod_camera = {frozen_camera.x, frozen_camera.y, frozen_camera.z, lod_scale},
                            .planes = frozen_planes,
                            .light = {light.x, light.y, light.z, cull ? 1.0F : 0.0F}};
        std::memcpy(buffers.view->mapped_memory().data(), &data, sizeof(ViewData));
        buffers.view->flush_mapped_range();
    }

    /// Before the scene's pass: the counts and feedback of the frame FRAMES_IN_FLIGHT ago, the provider's update, the view,
    /// then the traversal's passes.
    void prepare(gfx::GraphicsRecorder& recorder,
                 const ExampleFrame& frame)
    {
        if (!provider)
        {
            return;
        }
        FrameBuffers& buffers = frames[frame.gpu_frame % frames.size()];
        if (buffers.recorded)
        {
            const std::uint64_t read = frame.gpu_frame - frames.size();
            buffers.counts->invalidate_mapped_range();
            const std::span<const std::uint32_t> words = buffers.counts->mapped_elements<std::uint32_t>();
            counts = {.clusters = words[COUNT_CLUSTERS],
                      .triangles = words[COUNT_TRIANGLES],
                      .nodes = words[COUNT_NODES_VISITED],
                      .groups = words[COUNT_GROUPS_VISITED],
                      .overflowed = std::max({words[COUNT_NODES_0], words[COUNT_NODES_1], words[COUNT_GROUPS], words[COUNT_CLUSTERS]}) > LIST_CAPACITY};
            std::ranges::copy(words.subspan(LEVEL_TRIANGLES, COUNTED_LEVELS), counts.level_triangles.begin());
            provider->submit_feedback(feedback.geometry_entries(read));
            triangles_history.push_back(static_cast<float>(counts.triangles));
            if (triangles_history.size() > 240)
            {
                triangles_history.pop_front();
            }
        }
        static_cast<void>(governor.update());
        provider->update(frame.gpu_frame);
        write_view(buffers, frame.extent);

        // The passes: lists cleared, START, per hierarchy level COUNT + NODES, COUNT + GROUPS, ARGUMENTS.
        TraversalPush push{.table = sink.shader_index(provider->current_page_table()),
                           .scratch = buffers.scratch->bindless_index().value(),
                           .instances = instances->bindless_index().value(),
                           .requests = requests->bindless_index().value(),
                           .view = buffers.view->bindless_index().value(),
                           .feedback = feedback.shader_index(frame.gpu_frame),
                           .marks = buffers.marks->bindless_index().value(),
                           .frame = static_cast<std::uint32_t>(frame.gpu_frame),
                           .request_count = request_count,
                           .cluster_triangles = cluster_triangles};
        constexpr gfx::GlobalMemoryBarrier BEFORE{.source_stages = gfx::PipelineStage::TRANSFER,
                                                  .source_access = gfx::MemoryAccess::TRANSFER_WRITE,
                                                  .destination_stages = gfx::PipelineStage::COMPUTE_SHADER,
                                                  .destination_access = gfx::MemoryAccess::SHADER_STORAGE_READ | gfx::MemoryAccess::SHADER_STORAGE_WRITE};
        constexpr gfx::GlobalMemoryBarrier BETWEEN{.source_stages = gfx::PipelineStage::COMPUTE_SHADER,
                                                   .source_access = gfx::MemoryAccess::SHADER_STORAGE_WRITE,
                                                   .destination_stages = gfx::PipelineStage::DRAW_INDIRECT | gfx::PipelineStage::COMPUTE_SHADER,
                                                   .destination_access = gfx::MemoryAccess::INDIRECT_COMMAND_READ | gfx::MemoryAccess::SHADER_STORAGE_READ |
                                                                         gfx::MemoryAccess::SHADER_STORAGE_WRITE};
        constexpr gfx::GlobalMemoryBarrier TO_DRAW{.source_stages = gfx::PipelineStage::COMPUTE_SHADER,
                                                   .source_access = gfx::MemoryAccess::SHADER_STORAGE_WRITE,
                                                   .destination_stages = gfx::PipelineStage::DRAW_INDIRECT | gfx::PipelineStage::VERTEX_SHADER,
                                                   .destination_access = gfx::MemoryAccess::INDIRECT_COMMAND_READ | gfx::MemoryAccess::SHADER_STORAGE_READ};
        const auto barrier = [&recorder](const gfx::GlobalMemoryBarrier& memory) { recorder.barrier({.memory_barriers = std::span{&memory, 1}}); };
        std::uint32_t argument_set = 0;
        const auto pass = [&](std::uint32_t mode, std::uint32_t source, std::uint32_t destination, bool indirect, std::uint32_t groups) {
            if (mode == 1)
            {
                ++argument_set;
            }
            push.mode = mode;
            push.source = source;
            push.destination = destination;
            push.arguments = ARGUMENTS + 3 * argument_set;
            recorder.push_constants(push);
            if (indirect)
            {
                recorder.dispatch_indirect(buffers.scratch->handle(), std::uint64_t{push.arguments} * 4);
            }
            else
            {
                recorder.dispatch(groups);
            }
            barrier(BETWEEN);
        };
        feedback.record_reset(recorder, frame.gpu_frame);
        if (!buffers.recorded)
        {
            // The marks start at 0: no frame has reported a page.
            recorder.fill_buffer(buffers.marks->handle(), 0, buffers.marks->size(), 0);
        }
        recorder.fill_buffer(buffers.scratch->handle(), 0, LISTS * 4, 0);
        barrier(BEFORE);
        recorder.bind_pipeline(traversal->handle());
        pass(0, 0, 0, false, (request_count + 63) / 64);
        std::uint32_t source = COUNT_NODES_0;
        std::uint32_t destination = COUNT_NODES_1;
        for (std::uint32_t level = 0; level < hierarchy_depth; ++level)
        {
            pass(1, source, destination, false, 1);
            pass(2, source, destination, true, 0);
            std::swap(source, destination);
        }
        pass(1, COUNT_GROUPS, COUNT_CLUSTERS, false, 1);
        pass(3, 0, 0, true, 0);
        pass(4, 0, 0, false, 1);
        barrier(TO_DRAW);
    }

    void draw(gfx::RenderingCommands& commands,
              const ExampleFrame& frame)
    {
        if (!provider)
        {
            return;
        }
        FrameBuffers& buffers = frames[frame.gpu_frame % frames.size()];
        const ClusterPush push{.table = sink.shader_index(provider->current_page_table()),
                               .scratch = buffers.scratch->bindless_index().value(),
                               .instances = instances->bindless_index().value(),
                               .view = buffers.view->bindless_index().value(),
                               .mode = static_cast<std::uint32_t>(view_mode),
                               .flags = encode_srgb ? 1U : 0U};
        commands.bind_pipeline(clusters_pipeline->handle());
        commands.push_constants(push);
        commands.draw_indirect({.buffer = buffers.scratch->handle(), .offset = std::uint64_t{DRAW_ARGUMENTS} * 4});
    }

    void finish(gfx::GraphicsRecorder& recorder,
                const ExampleFrame& frame)
    {
        if (!provider)
        {
            return;
        }
        FrameBuffers& buffers = frames[frame.gpu_frame % frames.size()];
        feedback.record_readback(recorder, frame.gpu_frame);
        const std::array regions{gfx::BufferCopyRegion{.size = STATISTICS_WORDS * 4}};
        const std::array before{gfx::buffer_barrier(buffers.scratch->handle(), gfx::ResourceState::COMPUTE_SHADER_STORAGE_WRITE, gfx::ResourceState::TRANSFER_SOURCE)};
        recorder.barrier({.buffer_barriers = before});
        recorder.copy_buffer(buffers.scratch->handle(), buffers.counts->handle(), regions);
        const std::array after{gfx::buffer_barrier(buffers.counts->handle(), gfx::ResourceState::TRANSFER_DESTINATION, gfx::ResourceState::HOST_READ)};
        recorder.barrier({.buffer_barriers = after});
        buffers.recorded = true;
    }

    void advance_script(const ExampleFrame& frame);
    void interface(gfx::ui::UiFrame& ui);
};

void
Example::advance_script(const ExampleFrame& frame)
{
    asset_examples::ScriptChecks& checks = app.checks();
    const double elapsed = frame.time - phase_started;
    const std::uint64_t frames_in_phase = frame.index - phase_frame;
    const auto next = [&](Phase phase_now) {
        phase = phase_now;
        phase_started = frame.time;
        phase_frame = frame.index;
    };
    if (!provider)
    {
        if (elapsed > 120.0)
        {
            checks.check(false, "the geometries' heads load");
            next(Phase::DONE);
        }
        return;
    }
    const assets::GeometryStreamingStatistics& statistics = provider->statistics();
    const bool settled = frames_in_phase > 8 && statistics.unique_pages > 0 && statistics.misses == 0 && statistics.loads_in_flight == 0;
    switch (phase)
    {
        case Phase::LOADING:
            if (streaming() || elapsed > 120.0)
            {
                checks.check(streaming(), std::format("both geometries are READY, their root pages in every copy ({:.0f} ms)", elapsed * 1000.0));
                app.aim({.x = 0.0F, .y = 0.0F, .z = 0.0F}, 150.0F, 0.7F, -0.55F);
                next(Phase::AFAR);
            }
            break;
        case Phase::AFAR:
            if (settled || elapsed > 60.0)
            {
                checks.check(settled, std::format("from afar every page the traversal wants is resident ({} pages fed back)", statistics.unique_pages));
                checks.check(!counts.overflowed && counts.clusters > 0 && counts.triangles < source_triangles / 2,
                             std::format("{} clusters, {} triangles drawn of the field's {}", counts.clusters, counts.triangles, source_triangles));
                checks.check(counts.finest_share() < 0.5, std::format("from afar most triangles come from coarser levels ({:.1f} % from the finest, mean level {:.2f})",
                                                                      counts.finest_share() * 100.0, counts.mean_level()));
                afar_mean_level = counts.mean_level();
                // Close to the rock in the middle of the field, three of its scales away.
                app.aim(close_target, close_distance, 0.4F, -0.2F);
                next(Phase::CLOSE);
            }
            break;
        case Phase::CLOSE:
            if (settled || elapsed > 60.0)
            {
                checks.check(settled, std::format("close up every page the traversal wants is resident ({} pages fed back)", statistics.unique_pages));
                checks.check(!counts.overflowed && counts.triangles > 0 && counts.mean_level() + 1.0 < afar_mean_level,
                             std::format("close up the rock is drawn from finer levels (mean level {:.2f}, {:.2f} from afar; {:.1f} % from the finest)",
                                         counts.mean_level(), afar_mean_level, counts.finest_share() * 100.0));
                close_mean_level = counts.mean_level();
                // A budget half of what is resident (the pinned root pages and heads may hold more: the provider then evicts what
                // it can and raises its bias).
                usage_before_budget = provider->usage(assets::MemoryTier::GPU);
                budget_bytes = usage_before_budget / 2;
                budgeted = true;
                budget_mebibytes = static_cast<float>(budget_bytes) / (1024.0F * 1024.0F);
                governor.set_budget(assets::MemoryTier::GPU, budget_bytes);
                next(Phase::PRESSURE);
            }
            break;
        case Phase::PRESSURE:
        {
            const std::uint64_t held = provider->usage(assets::MemoryTier::GPU);
            const bool shrunk = statistics.total_evicted > 0 && held < usage_before_budget;
            if ((statistics.lod_bias > 0 && shrunk && frames_in_phase > 8) || elapsed > 60.0)
            {
                checks.check(statistics.lod_bias > 0, std::format("under a budget of {:.2f} MiB the level-of-detail bias went up to {}", budget_mebibytes, statistics.lod_bias));
                checks.check(shrunk, std::format("pages were evicted ({}): {:.2f} MiB held, {:.2f} MiB before", statistics.total_evicted,
                                                 static_cast<double>(held) / (1024.0 * 1024.0),
                                                 static_cast<double>(usage_before_budget) / (1024.0 * 1024.0)));
                checks.check(counts.mean_level() > close_mean_level,
                             std::format("the cut is coarser: mean level {:.2f} (was {:.2f})", counts.mean_level(), close_mean_level));
                budgeted = false;
                governor.set_budget(assets::MemoryTier::GPU, 0);
                next(Phase::RELAX);
            }
            break;
        }
        case Phase::RELAX:
            if ((statistics.lod_bias == 0 && settled) || elapsed > 300.0)
            {
                checks.check(statistics.lod_bias == 0, std::format("the budget lifted, the bias is back to 0 after {} frames", frames_in_phase));
                checks.check(settled, "every page wanted is resident again");
                checks.check(statistics.total_failures == 0 && statistics.quarantined_pages == 0, "no page failed to load");
                next(Phase::DONE);
            }
            break;
        case Phase::DONE:
            break;
    }
}

void
Example::interface(gfx::ui::UiFrame& ui)
{
    ui.set_next_window_position({.x = 12.0F, .y = 12.0F}, gfx::ui::UiCondition::ONCE);
    ui.set_next_window_background_alpha(0.85F);
    if (ui.begin_window("Virtual geometry", gfx::ui::UiWindowFlag::ALWAYS_AUTO_RESIZE))
    {
        ui.text("Rock {} triangles, knot {}; {} instances on a {} x {} field", content.triangles[0], content.triangles[1], FIELD_SIDE * FIELD_SIDE, FIELD_SIDE, FIELD_SIDE);
        ui.text("Pack: {:.1f} MiB{}", static_cast<double>(content.pack_bytes) / (1024.0 * 1024.0),
                content.seconds > 0.0 ? std::format(", cooked in {:.1f} s", content.seconds) : std::string{" (cooked by an earlier run)"});
        if (!provider)
        {
            ui.text("Loading the heads: {}, {}", manager.state(heads[0]), manager.state(heads[1]));
        }
        else
        {
            const assets::GeometryStreamingStatistics& statistics = provider->statistics();
            ui.text("{}{}", streaming() ? "READY" : "LOADING", ready_at >= 0.0 ? std::format(" after {:.0f} ms", ready_at * 1000.0) : std::string{});
            if (ui.collapsing_header("Drawn", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
            {
                ui.text("{} clusters, {} triangles ({:.3f} % of the field's {})", counts.clusters, counts.triangles,
                        100.0 * static_cast<double>(counts.triangles) / static_cast<double>(std::max<std::uint64_t>(source_triangles, 1)), source_triangles);
                ui.text("Visited: {} nodes, {} groups{}", counts.nodes, counts.groups, counts.overflowed ? " (a list overflowed)" : "");
                std::array<float, COUNTED_LEVELS> levels{};
                std::ranges::transform(counts.level_triangles, levels.begin(), [](std::uint32_t value) { return static_cast<float>(value); });
                ui.plot_histogram("triangles per level (finest first)", levels, {.minimum = 0.0F});
                const std::vector<float> triangles{triangles_history.begin(), triangles_history.end()};
                ui.plot_lines("triangles drawn", triangles, {.minimum = 0.0F});
            }
            if (ui.collapsing_header("Residency", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
            {
                ui.progress_bar(statistics.capacity_pages == 0 ? 0.0F : static_cast<float>(statistics.resident_pages) / static_cast<float>(statistics.capacity_pages),
                                {.x = 360.0F},
                                std::format("{} of {} slots, {:.1f} MiB", statistics.resident_pages, statistics.capacity_pages,
                                            static_cast<double>(statistics.resident_bytes) / (1024.0 * 1024.0)));
                ui.text("Feedback: {} pages wanted, {} resident, {} missing (drawn coarser)", statistics.unique_pages, statistics.hits, statistics.misses);
                ui.text("This frame: {} uploaded, {} evicted; in all {} uploaded, {} evicted, {} failed", statistics.pages_uploaded, statistics.pages_evicted,
                        statistics.total_uploaded, statistics.total_evicted, statistics.total_failures);
                ui.text("{} reads running, {} pages waiting; level-of-detail bias {}", statistics.loads_in_flight, statistics.requests, statistics.lod_bias);
            }
            if (ui.collapsing_header("Controls", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
            {
                ui.combo("View", view_mode, VIEW_NAMES);
                ui.slider("Pixel error", pixel_error, 0.5F, 16.0F, "{:.1f}");
                ui.checkbox("Frustum culling", cull);
                ui.checkbox("Freeze the level of detail and culling", frozen);
                if (ui.checkbox("GPU budget", budgeted))
                {
                    governor.set_budget(assets::MemoryTier::GPU, budgeted ? static_cast<std::uint64_t>(budget_mebibytes * 1024.0F * 1024.0F) : 0);
                }
                if (ui.slider("MiB", budget_mebibytes, 0.25F, 64.0F, "{:.2f}") && budgeted)
                {
                    governor.set_budget(assets::MemoryTier::GPU, static_cast<std::uint64_t>(budget_mebibytes * 1024.0F * 1024.0F));
                }
                ui.text_wrapped("Right drag turns, middle drag pans, the wheel zooms; F flies (W A S D, Q E).");
            }
        }
    }
    ui.end_window();
}

} // namespace

auto
main(int argc,
     char** argv) -> int
{
    try
    {
        std::expected<asset_examples::ExampleOptions, std::string> options =
            asset_examples::parse_example_options(std::span<char* const>{argv, static_cast<std::size_t>(argc)}, GFX_ASSET_EXAMPLE_CONTENT);
        if (!options)
        {
            std::println(std::cerr, "{}", options.error());
            return 2;
        }
        GeometryContent content{};
        if (const std::optional<std::string> text = asset_examples::take_option(options->extra, "--detail"))
        {
            const auto parsed = std::from_chars(text->data(), text->data() + text->size(), content.detail);
            if (parsed.ec != std::errc{} || content.detail < 4 || content.detail > 9)
            {
                std::println(std::cerr, "--detail takes 4 to 9, not '{}'", *text);
                return 2;
            }
        }
        float pixel_error = 1.5F;
        if (const std::optional<std::string> text = asset_examples::take_option(options->extra, "--pixel-error"))
        {
            const auto parsed = std::from_chars(text->data(), text->data() + text->size(), pixel_error);
            if (parsed.ec != std::errc{} || !(pixel_error >= 0.25F && pixel_error <= 64.0F))
            {
                std::println(std::cerr, "--pixel-error takes 0.25 to 64 pixels, not '{}'", *text);
                return 2;
            }
        }
        if (!options->extra.empty())
        {
            std::println(std::cerr, "unknown option '{}'", options->extra.front());
            return 2;
        }
        const std::filesystem::path root = options->content;
        {
            gfx::ThreadJobScheduler cook_jobs{std::clamp(std::thread::hardware_concurrency() / 2, 2U, 8U)};
            content = prepare_content(root, content, options->regenerate, cook_jobs);
        }
        asset_examples::ExampleApplication app{{.title = "gfx virtual geometry",
                                                .font = asset_examples::example_font,
                                                .font_size = 13.0F,
                                                .orbit = {.target = {.x = 0.0F, .y = 0.0F, .z = 0.0F},
                                                          .distance = 90.0F,
                                                          .yaw = 0.7F,
                                                          .pitch = -0.45F,
                                                          .minimum_distance = 1.0F,
                                                          .maximum_distance = 1000.0F},
                                                .fly_speed = 20.0F},
                                               std::move(*options)};
        Example example{app, root, content, pixel_error};
        return app.run({.update = [&](const ExampleFrame& frame, gfx::ui::UiFrame& ui) { return example.update(frame, ui); },
                        .prepare = [&](gfx::GraphicsRecorder& recorder, const ExampleFrame& frame) { example.prepare(recorder, frame); },
                        .draw = [&](gfx::RenderingCommands& commands, const ExampleFrame& frame) { example.draw(commands, frame); },
                        .finish = [&](gfx::GraphicsRecorder& recorder, const ExampleFrame& frame) { example.finish(recorder, frame); },
                        .synchronize = [&](const ExampleFrame&, std::vector<gfx::TimelineSemaphoreWait>& waits, std::vector<gfx::TimelineSemaphoreSignal>&)
                        { waits.push_back(example.sink.submissions_wait()); }});
    }
    catch (const asset_examples::ExampleSkipped& skipped)
    {
        std::println("{}", skipped.what());
        return 77;
    }
    catch (const std::exception& error)
    {
        std::println(std::cerr, "gfx_virtual_geometry_example: {}", error.what());
        return 1;
    }
}
