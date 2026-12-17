/// @file world_streaming_example.cpp
/// @brief gfx_world_streaming_example: a city cooked into a world of cells, streamed around a flying camera.
///
/// On its first run the example writes a glTF city — a ground tile per cell, buildings each with a mesh of its own, bushes
/// sharing one, a facade texture per district of 4 × 4 cells — whose sidecar asks for a world (`"scene": {"world":
/// {"cell_size": 64}}`), and cooks it: a WorldAsset, a manifest per cell, and a pack in which every cell reads the assets only
/// it needs in one run (inspect_world_pack() reports it). A WorldStreamer loads and activates the cells around the camera — a
/// streaming source with its velocity and view direction — through the AssetManager; the example's activator turns a cell's
/// instances into draws within the update's activation budget, and drops them when the cell is deactivated. The HUD maps the
/// world's cells by state around the camera, and shows the streamer's transitions, latencies and activation time, fast
/// travel, and a GPU budget whose pressure makes the streamer's memory guard shrink its radii.
///
///   gfx_world_streaming_example [common options: see asset_examples.application] [--cells <4..64>] [--speed <m/s>]
///
/// --script fast travels to the loop's start, flies one lap of the city (no cell entered before it is ACTIVE; cells behind
/// released), fast travels to the far corner, then sets a GPU budget half of what the manager holds (the radii shrink, cells
/// are released, the memory comes down) and lifts it (the radii grow back).
import std;
import asset_examples.application;
import asset_examples.content;
import asset_examples.mesh_renderer;
import asset_examples.font;
import gfx.core.jobs;

namespace
{

namespace assets = gfx::assets;
using namespace gfx::assets::literals;
using asset_examples::DrawnMaterial;
using asset_examples::ExampleFrame;

/// Written into the content's stamp with the city's size: content of another version or size is written again.
constexpr std::string_view CONTENT_VERSION = "world streaming 1";

constexpr assets::AssetGuid CITY_GUID = "6a1e9c3b-2f74-4b8d-a5c6-1d2e3f4a5b01"_guid;

/// A cell's side in meters, and the cells of a district (its facade texture) along each axis.
constexpr float CELL_SIZE = 64.0F;
constexpr std::uint32_t DISTRICT_CELLS = 4;
/// Meters of road along each cell's edges, and of sidewalk inside them.
constexpr float ROAD = 8.0F;
constexpr float SIDEWALK = 2.0F;

/// The streamer's radii (meters) and how quickly its memory guard relaxes.
constexpr float LOAD_RADIUS = 176.0F;
constexpr float UNLOAD_RADIUS = 240.0F;
constexpr std::uint32_t RELAX_UPDATES = 30;

/// How high the camera flies along the loop, and how far down it looks.
constexpr float FLIGHT_HEIGHT = 55.0F;
constexpr float FLIGHT_PITCH = -0.32F;

/// The scripted run's clock: a frame is this long whatever the real frame rate (the lap is the same on any machine).
constexpr double SCRIPT_FRAME_SECONDS = 1.0 / 60.0;
/// Under --script, the work per instance a cell's activation stands for: a cell of seven instances then takes longer than the
/// update's activation budget (WORLD_ACTIVATION_BUDGET, 1 ms), so every activation outside a fast travel is sliced.
constexpr float SCRIPT_ACTIVATION_COST_MICROSECONDS = 200.0F;
/// Under --script, the request-to-ACTIVE latency (99th percentile) the lap allows, in its frames (of SCRIPT_FRAME_SECONDS at
/// least: see the check).
constexpr double LATENCY_FRAMES = 120.0;

/// The sources, relative to the source directory.
const std::array<std::string, 1> SOURCES{"city.gltf"};

/// How the city's textures cook: BC7, quickly.
constexpr assets::TextureCookSettings TEXTURE_COOK{.encoding = assets::TextureEncoding::BC7, .quality = assets::BlockCompressionQuality::FAST};

// ================================================================================================= The city's sources

/// A small deterministic generator (the city is the same on every machine).
class Random
{
public:
    explicit Random(std::uint64_t seed) noexcept
        : m_state{seed * 0x9E3779B97F4A7C15ULL + 1}
    {
    }

    /// A value in [0, 1).
    auto unit() noexcept -> float
    {
        m_state ^= m_state << 13U;
        m_state ^= m_state >> 7U;
        m_state ^= m_state << 17U;
        return static_cast<float>(m_state >> 40U) / static_cast<float>(1ULL << 24U);
    }

    /// A value in [low, high).
    auto between(float low,
                 float high) noexcept -> float
    {
        return low + (high - low) * unit();
    }

private:
    std::uint64_t m_state;
};

/// RGBA texels of a ground tile: a road along every edge with a dashed line where tiles meet, a sidewalk, grass inside.
auto
ground_image() -> std::vector<std::byte>
{
    constexpr std::uint32_t SIZE = 256;
    constexpr float TEXELS_PER_METER = static_cast<float>(SIZE) / CELL_SIZE;
    std::vector<std::byte> texels(std::size_t{SIZE} * SIZE * 4);
    Random random{7};
    for (std::uint32_t y = 0; y < SIZE; ++y)
    {
        for (std::uint32_t x = 0; x < SIZE; ++x)
        {
            // Meters from the nearest edge, and along it.
            const float u = (static_cast<float>(x) + 0.5F) / TEXELS_PER_METER;
            const float v = (static_cast<float>(y) + 0.5F) / TEXELS_PER_METER;
            const float edge = std::min({u, v, CELL_SIZE - u, CELL_SIZE - v});
            const float along = (edge == u || edge == CELL_SIZE - u) ? v : u;
            const float noise = random.between(-0.04F, 0.04F);
            std::array<float, 3> color{};
            if (edge < 0.25F && std::fmod(along, 6.0F) < 3.0F)
            {
                color = {0.85F, 0.82F, 0.70F}; // the dashed line between two lanes
            }
            else if (edge < ROAD)
            {
                color = {0.20F + noise, 0.21F + noise, 0.23F + noise}; // asphalt
            }
            else if (edge < ROAD + SIDEWALK)
            {
                color = {0.58F + noise, 0.57F + noise, 0.54F + noise}; // sidewalk
            }
            else
            {
                color = {0.24F + noise, 0.42F + noise, 0.18F + noise}; // grass
            }
            const std::size_t at = (std::size_t{y} * SIZE + x) * 4;
            for (std::size_t channel = 0; channel < 3; ++channel)
            {
                texels[at + channel] = std::byte{static_cast<std::uint8_t>(std::clamp(color[channel], 0.0F, 1.0F) * 255.0F + 0.5F)};
            }
            texels[at + 3] = std::byte{255};
        }
    }
    return texels;
}

/// RGBA texels of a district's facade (8 m of wall a tile): its wall color, three floors of four windows, some lit.
auto
facade_image(std::uint32_t district) -> std::vector<std::byte>
{
    constexpr std::uint32_t SIZE = 128;
    Random random{1000 + district};
    // The district's wall: a hue of its own, light or dark.
    const float hue = random.unit() * 6.2832F;
    const float light = random.between(0.35F, 0.75F);
    const std::array<float, 3> wall{light * (0.80F + 0.20F * std::cos(hue)), light * (0.80F + 0.20F * std::cos(hue - 2.09F)),
                                    light * (0.80F + 0.20F * std::cos(hue + 2.09F))};
    std::array<bool, 12> lit{};
    for (bool& window : lit)
    {
        window = random.unit() < 0.3F;
    }
    std::vector<std::byte> texels(std::size_t{SIZE} * SIZE * 4);
    for (std::uint32_t y = 0; y < SIZE; ++y)
    {
        for (std::uint32_t x = 0; x < SIZE; ++x)
        {
            // Windows: four columns of 32 texels, three floors of about 43, each window inset in its bay.
            const std::uint32_t column = x / 32;
            const std::uint32_t floor = std::min(y * 3 / SIZE, 2U);
            const std::uint32_t bay_x = x % 32;
            const std::uint32_t bay_y = y - floor * SIZE / 3;
            const bool window = bay_x >= 7 && bay_x < 25 && bay_y >= 10 && bay_y < 34;
            std::array<float, 3> color = wall;
            if (window)
            {
                color = lit[floor * 4 + column] ? std::array{0.95F, 0.85F, 0.55F} : std::array{0.12F, 0.16F, 0.22F};
            }
            const std::size_t at = (std::size_t{y} * SIZE + x) * 4;
            for (std::size_t channel = 0; channel < 3; ++channel)
            {
                texels[at + channel] = std::byte{static_cast<std::uint8_t>(std::clamp(color[channel], 0.0F, 1.0F) * 255.0F + 0.5F)};
            }
            texels[at + 3] = std::byte{255};
        }
    }
    return texels;
}

/// What the city's sources hold.
struct CityContent
{
    std::uint32_t cells = 0;     ///< Cells along each axis.
    std::uint32_t meshes = 0;    ///< Meshes of the scene.
    std::uint32_t nodes = 0;     ///< Nodes (instances).
    std::uint32_t districts = 0; ///< Facade textures.
};

/// Whether cell (@p x, @p z) is a park (bushes, no building).
auto
is_park(std::uint32_t x,
        std::uint32_t z) -> bool
{
    return ((x * 7U + z * 13U) % 9U) == 4U;
}

/// Writes the city of @p cells² cells and its sidecar into @p directory.
auto
generate_city(const std::filesystem::path& directory,
              std::uint32_t cells) -> CityContent
{
    using asset_examples::GeneratedMaterial;
    using asset_examples::GeneratedMesh;
    using asset_examples::GeneratedNode;
    const std::uint32_t districts_per_side = (cells + DISTRICT_CELLS - 1) / DISTRICT_CELLS;
    const std::uint32_t districts = districts_per_side * districts_per_side;

    // Materials: the ground, the bushes, then a facade per district.
    std::vector<GeneratedMaterial> materials;
    materials.push_back({.name = "ground", .base_color_image = "textures/ground.png", .roughness = 0.95F});
    materials.push_back({.name = "bush", .base_color = {0.10F, 0.30F, 0.08F, 1.0F}, .roughness = 0.9F});
    asset_examples::write_file(directory / "textures" / "ground.png", asset_examples::encode_png(256, 256, 4, ground_image()));
    for (std::uint32_t district = 0; district < districts; ++district)
    {
        const std::string image = std::format("textures/facade_{}.png", district);
        asset_examples::write_file(directory / image, asset_examples::encode_png(128, 128, 4, facade_image(district)));
        materials.push_back({.name = std::format("facade_{}", district), .base_color_image = image, .roughness = 0.7F});
    }

    // Meshes: the ground tile and the bush shared by every cell, a building each.
    std::vector<GeneratedMesh> meshes;
    meshes.push_back(asset_examples::plane_mesh("ground", CELL_SIZE, 1, 1.0F));
    meshes.back().material = 0;
    meshes.push_back(asset_examples::sphere_mesh("bush", 1.0F, 12, 8));
    meshes.back().material = 1;
    std::vector<GeneratedNode> nodes;
    const float middle = static_cast<float>(cells) * CELL_SIZE * 0.5F;
    for (std::uint32_t z = 0; z < cells; ++z)
    {
        for (std::uint32_t x = 0; x < cells; ++x)
        {
            Random random{(std::uint64_t{z} << 32U) | x};
            const float corner_x = static_cast<float>(x) * CELL_SIZE;
            const float corner_z = static_cast<float>(z) * CELL_SIZE;
            nodes.push_back({.name = std::format("ground_{}_{}", x, z), .mesh = 0, .translation = {corner_x + CELL_SIZE * 0.5F, 0.0F, corner_z + CELL_SIZE * 0.5F}});
            const float inner = ROAD + SIDEWALK;
            if (is_park(x, z))
            {
                for (std::uint32_t bush = 0; bush < 7; ++bush)
                {
                    const float scale = random.between(1.4F, 3.0F);
                    nodes.push_back({.name = std::format("bush_{}_{}_{}", x, z, bush),
                                     .mesh = 1,
                                     .translation = {corner_x + random.between(inner + 3.0F, CELL_SIZE - inner - 3.0F), scale * 0.8F,
                                                     corner_z + random.between(inner + 3.0F, CELL_SIZE - inner - 3.0F)},
                                     .scale = scale});
                }
                continue;
            }
            // Four lots, a building each: taller toward the middle of the city.
            const float dx = (corner_x + CELL_SIZE * 0.5F - middle) / middle;
            const float dz = (corner_z + CELL_SIZE * 0.5F - middle) / middle;
            const float centrality = std::max(0.0F, 1.0F - std::sqrt(dx * dx + dz * dz));
            const std::uint32_t district = (z / DISTRICT_CELLS) * districts_per_side + x / DISTRICT_CELLS;
            const float lot = (CELL_SIZE - 2.0F * inner) * 0.5F;
            for (std::uint32_t building = 0; building < 4; ++building)
            {
                const float lot_x = corner_x + inner + lot * (static_cast<float>(building % 2) + 0.5F);
                const float lot_z = corner_z + inner + lot * (static_cast<float>(building / 2) + 0.5F);
                const float half_x = random.between(5.0F, lot * 0.5F - 1.5F);
                const float half_z = random.between(5.0F, lot * 0.5F - 1.5F);
                const float height = 8.0F + 70.0F * centrality * centrality * random.between(0.4F, 1.0F) + random.between(0.0F, 10.0F);
                meshes.push_back(asset_examples::box_mesh(std::format("building_{}_{}_{}", x, z, building), {half_x, height * 0.5F, half_z}, 1.0F / 8.0F));
                meshes.back().material = static_cast<std::int32_t>(2 + district);
                nodes.push_back({.name = std::format("building_{}_{}_{}", x, z, building),
                                 .mesh = static_cast<std::uint32_t>(meshes.size() - 1),
                                 .translation = {lot_x + random.between(-1.0F, 1.0F), height * 0.5F, lot_z + random.between(-1.0F, 1.0F)}});
            }
            // Two bushes on the sidewalk's corners.
            for (std::uint32_t bush = 0; bush < 2; ++bush)
            {
                const float at = bush == 0 ? inner - 1.0F : CELL_SIZE - inner + 1.0F;
                nodes.push_back({.name = std::format("bush_{}_{}_{}", x, z, bush), .mesh = 1, .translation = {corner_x + at, 0.9F, corner_z + at}, .scale = 1.1F});
            }
        }
    }
    asset_examples::write_file(directory / "city.gltf", asset_examples::gltf_text(meshes, materials, nodes));
    // The sidecar: the scene cooked as a world of 64 m cells (its meshes, materials and textures too).
    asset_examples::write_sidecar(directory / "city.gltf",
                                  {.guid = CITY_GUID, .cook = TEXTURE_COOK, .scene_world = assets::SceneWorldSettings{.cell_size = CELL_SIZE}});
    return {.cells = cells, .meshes = static_cast<std::uint32_t>(meshes.size()), .nodes = static_cast<std::uint32_t>(nodes.size()), .districts = districts};
}

/// The pack's layout as inspect_world_pack() reports it.
struct LayoutSummary
{
    std::uint32_t cells = 0;
    std::uint32_t cells_in_one_run = 0; ///< Cells whose own entries make one run.
    std::uint64_t seeks = 0;
    std::uint64_t own_seeks = 0;
    double mean_entries = 0.0;
    double mean_kib = 0.0;
};

/// What prepare_content() did.
struct PreparedContent
{
    CityContent city{};
    asset_examples::CookReport cooked{};
    LayoutSummary layout{};
};

/// The content: the city written when missing (or of another version or size, or asked), cooked into the pack, its layout read.
auto
prepare_content(const std::filesystem::path& root,
                std::uint32_t cells,
                bool regenerate,
                gfx::JobScheduler& jobs) -> PreparedContent
{
    PreparedContent prepared{};
    const std::filesystem::path stamp = root / "content_version.txt";
    const std::string key = std::format("{}, {} cells", CONTENT_VERSION, cells);
    std::string written{};
    std::string counts{};
    if (std::ifstream file{stamp}; file)
    {
        std::getline(file, written);
        std::getline(file, counts);
    }
    if (regenerate || written != key)
    {
        std::println("writing the city's sources ({0} x {0} cells) into {1}", cells, asset_examples::path_text(root / "source"));
        std::filesystem::remove_all(root / "source");
        prepared.city = generate_city(root / "source", cells);
        asset_examples::write_file(stamp, std::format("{}\n{} {} {}\n", key, prepared.city.meshes, prepared.city.nodes, prepared.city.districts));
    }
    else
    {
        prepared.city.cells = cells;
        std::istringstream numbers{counts};
        numbers >> prepared.city.meshes >> prepared.city.nodes >> prepared.city.districts;
    }
    prepared.cooked = asset_examples::cook_pack(root / "source", SOURCES, root / "city.gfxpack", root / "cache", &jobs);
    std::println("cooked {} assets into city.gfxpack ({} bytes): {} cooked, {} from the cache, {:.2f} s", prepared.cooked.assets, prepared.cooked.bytes,
                 prepared.cooked.cooked, prepared.cooked.cached, prepared.cooked.seconds);

    // How each cell reads the pack.
    std::vector<std::byte> bytes(static_cast<std::size_t>(std::filesystem::file_size(root / "city.gfxpack")));
    std::ifstream pack{root / "city.gfxpack", std::ios::binary};
    pack.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    const std::expected<assets::WorldPackLayout, assets::ImportError> layout = assets::inspect_world_pack(bytes);
    if (!layout)
    {
        throw std::runtime_error{std::format("the pack's world cannot be inspected: {}", layout.error().message)};
    }
    LayoutSummary& summary = prepared.layout;
    summary.cells = static_cast<std::uint32_t>(layout->cells.size());
    summary.seeks = layout->seeks;
    summary.own_seeks = layout->own_seeks;
    for (const assets::WorldCellLayout& cell : layout->cells)
    {
        summary.cells_in_one_run += cell.own_runs <= 1 ? 1U : 0U;
        summary.mean_entries += cell.entries;
        summary.mean_kib += static_cast<double>(cell.bytes) / 1024.0;
    }
    summary.mean_entries /= std::max(1U, summary.cells);
    summary.mean_kib /= std::max(1U, summary.cells);
    std::println("the pack's layout: {} cells, {} of them reading their own entries in one run; {} seeks in all ({} between own entries)", summary.cells,
                 summary.cells_in_one_run, summary.seeks, summary.own_seeks);
    return prepared;
}

// ================================================================================================= The drawing activator

/// An instance as drawn.
struct DrawnInstance
{
    assets::AssetHandle<assets::MeshAsset> mesh{};
    gfx::Transform pose{};
    float scale = 1.0F;
};

/// A cell's draws.
struct CellDrawing
{
    std::vector<DrawnInstance> instances{};
    gfx::Vector3 minimum{}; ///< Its bounds, relative to the origin.
    gfx::Vector3 maximum{};
    std::uint32_t next = 0; ///< Instances of the manifest gone through.
    bool active = false;
};

/// The world's drawing activator: a cell's instances become draws (their meshes' handles and poses relative to the origin),
/// a few at a time within the update's budget; @p cost of work per instance stands for what a renderer would do (draw records,
/// transforms uploaded).
class DrawingActivator final : public assets::CellActivator
{
public:
    DrawingActivator(const assets::AssetManager& manager,
                     std::chrono::nanoseconds cost)
        : m_manager{&manager}
        , m_cost{cost}
    {
    }

    /// The world position everything is drawn relative to.
    void set_origin(const assets::WorldPosition& origin,
                    float cell_size)
    {
        m_origin = origin;
        m_cell_size = cell_size;
    }

    auto activate(const assets::StreamedCell& cell,
                  const assets::ActivationBudget& budget) -> bool override
    {
        CellDrawing& drawing = m_cells[cell.index];
        const std::uint32_t count = cell.manifest != nullptr ? cell.manifest->instance_count() : 0;
        const gfx::Vector3 corner = assets::relative_position(cell.corner, m_origin, m_cell_size);
        if (drawing.next == 0)
        {
            const assets::WorldBounds bounds = cell.manifest != nullptr ? cell.manifest->bounds() : assets::WorldBounds{};
            drawing.minimum = corner + gfx::Vector3{.x = bounds.minimum[0], .y = bounds.minimum[1], .z = bounds.minimum[2]};
            drawing.maximum = corner + gfx::Vector3{.x = bounds.maximum[0], .y = bounds.maximum[1], .z = bounds.maximum[2]};
            drawing.instances.reserve(count);
        }
        while (drawing.next < count)
        {
            const assets::WorldInstance instance = cell.manifest->instance(drawing.next++);
            if (instance.asset < cell.assets.size())
            {
                const auto mesh = m_manager->handle_as<assets::MeshAsset>(cell.assets[instance.asset].handle());
                if (mesh.is_valid())
                {
                    const gfx::Vector3 translation{.x = instance.translation[0], .y = instance.translation[1], .z = instance.translation[2]};
                    drawing.instances.push_back(DrawnInstance{
                        .mesh = mesh,
                        .pose = {.position = corner + translation,
                                 .orientation = {.x = instance.rotation[0], .y = instance.rotation[1], .z = instance.rotation[2], .w = instance.rotation[3]}},
                        .scale = instance.scale[0]});
                }
            }
            work();
            if (budget.expired())
            {
                break;
            }
        }
        if (drawing.next < count)
        {
            ++m_sliced;
            return false;
        }
        drawing.active = true;
        return true;
    }

    auto deactivate(const assets::StreamedCell& cell,
                    const assets::ActivationBudget&) -> bool override
    {
        m_cells.erase(cell.index);
        return true;
    }

    /// The cells being drawn or activated.
    [[nodiscard]] auto cells() const noexcept -> const std::unordered_map<std::uint32_t, CellDrawing>&
    {
        return m_cells;
    }

    /// Activations that ran out of budget (continued at the next update).
    [[nodiscard]] auto sliced() const noexcept -> std::uint64_t
    {
        return m_sliced;
    }

    /// Work per instance.
    void set_cost(std::chrono::nanoseconds cost) noexcept
    {
        m_cost = cost;
    }

    [[nodiscard]] auto cost() const noexcept -> std::chrono::nanoseconds
    {
        return m_cost;
    }

private:
    void work() const
    {
        const auto end = std::chrono::steady_clock::now() + m_cost;
        while (std::chrono::steady_clock::now() < end)
        {
        }
    }

    const assets::AssetManager* m_manager = nullptr;
    std::chrono::nanoseconds m_cost{};
    assets::WorldPosition m_origin{};
    float m_cell_size = CELL_SIZE;
    std::unordered_map<std::uint32_t, CellDrawing> m_cells{};
    std::uint64_t m_sliced = 0;
};

// ================================================================================================= The flight

/// A closed path around the city's middle (a square with rounded corners), followed at a speed.
class LoopPath
{
public:
    explicit LoopPath(float extent)
    {
        const float low = extent * 0.18F;
        const float high = extent * 0.82F;
        m_points = {{low, low}, {high, low}, {high, high}, {low, high}};
        for (std::size_t index = 0; index < m_points.size(); ++index)
        {
            const auto& [ax, az] = m_points[index];
            const auto& [bx, bz] = m_points[(index + 1) % m_points.size()];
            m_lengths.push_back(std::hypot(bx - ax, bz - az));
        }
        m_length = std::accumulate(m_lengths.begin(), m_lengths.end(), 0.0F);
    }

    /// Its length in meters.
    [[nodiscard]] auto length() const noexcept -> float
    {
        return m_length;
    }

    /// Where it is @p along meters from its start (on the ground), and its direction there (blended near the corners).
    [[nodiscard]] auto at(double along) const -> std::pair<gfx::Vector3, gfx::Vector3>
    {
        double left = std::fmod(along, static_cast<double>(m_length));
        for (std::size_t index = 0;; index = (index + 1) % m_points.size())
        {
            if (left <= m_lengths[index])
            {
                const auto& [ax, az] = m_points[index];
                const auto& [bx, bz] = m_points[(index + 1) % m_points.size()];
                const auto& [cx, cz] = m_points[(index + 2) % m_points.size()];
                const float t = static_cast<float>(left) / m_lengths[index];
                const gfx::Vector3 here{.x = ax + (bx - ax) * t, .z = az + (bz - az) * t};
                const gfx::Vector3 direction = gfx::normalized(gfx::Vector3{.x = bx - ax, .z = bz - az});
                const gfx::Vector3 next = gfx::normalized(gfx::Vector3{.x = cx - bx, .z = cz - bz});
                // Turn over the last 60 m of a side.
                const float turn = std::clamp((static_cast<float>(left) - (m_lengths[index] - 60.0F)) / 60.0F, 0.0F, 1.0F) * 0.5F;
                return {here, gfx::normalized(direction * (1.0F - turn) + next * turn)};
            }
            left -= m_lengths[index];
        }
    }

private:
    std::vector<std::array<float, 2>> m_points{};
    std::vector<float> m_lengths{};
    float m_length = 0.0F;
};

/// The yaw that looks along @p direction (forward is -Z at yaw 0).
auto
yaw_of(gfx::Vector3 direction) -> float
{
    return std::atan2(-direction.x, -direction.z);
}

// ================================================================================================= The example

/// The colors of WorldCellState (the map).
constexpr std::array<gfx::ui::Color, 6> STATE_COLORS{
    gfx::ui::Color::from_rgba8(46, 48, 54),    // UNLOADED
    gfx::ui::Color::from_rgba8(70, 110, 210),  // REQUESTED
    gfx::ui::Color::from_rgba8(60, 180, 220),  // LOADING
    gfx::ui::Color::from_rgba8(230, 200, 60),  // LOADED
    gfx::ui::Color::from_rgba8(70, 190, 90),   // ACTIVE
    gfx::ui::Color::from_rgba8(220, 80, 60)};  // DEACTIVATING
constexpr std::array<std::string_view, 6> STATE_NAMES{"unloaded", "requested", "loading", "loaded", "active", "deactivating"};
/// The legend's color of unloaded cells (theirs on the map is too dark to read as text).
constexpr gfx::ui::Color UNLOADED_TEXT_COLOR = gfx::ui::Color::from_rgba8(150, 154, 162);

enum class Phase : std::uint8_t
{
    LOADING,     ///< Until the world is READY and the fast travel to the loop's start ended.
    FLYING,      ///< One lap of the loop.
    FAST_TRAVEL, ///< To the far corner: until its cells are ACTIVE.
    PRESSURE,    ///< A GPU budget half of what the manager holds: until the radii shrank and the memory came down.
    RELAX,       ///< The budget lifted: until the radii are whole again and as many cells are active as before.
    DONE,
};

struct Example
{
    asset_examples::ExampleApplication& app;
    PreparedContent content;
    gfx::ThreadJobScheduler jobs;
    assets::GraphicsGpuSink sink;
    asset_examples::MountedPack pack;
    assets::AssetManager manager;
    asset_examples::MeshRenderer renderer;
    assets::ResidencyGovernor governor;
    DrawingActivator drawing;
    LoopPath loop;
    assets::AssetReference<assets::WorldAsset> world{};
    std::optional<assets::WorldStreamer> streamer{};
    assets::StreamingSourceHandle source{};

    std::uint64_t pumps = 0;
    std::vector<DrawnMaterial> materials{};
    bool flying = false;
    float speed = 60.0F;
    double along = 0.0;
    gfx::Vector3 last_position{};
    bool budgeted = false;
    float budget_mebibytes = 16.0F;
    float activation_cost_microseconds = 20.0F;

    // What the last frame drew.
    std::uint32_t cells_drawn = 0;
    std::uint32_t cells_culled = 0;
    std::uint32_t instances_drawn = 0;
    std::deque<float> active_history{};

    // The script.
    Phase phase = Phase::LOADING;
    double phase_started = 0.0;
    std::uint64_t phase_frame = 0;
    double flown = 0.0;
    std::uint32_t most_active = 0;
    std::uint32_t active_before_pressure = 0;
    std::uint64_t usage_before_pressure = 0;
    std::uint64_t budget_bytes = 0;
    std::uint64_t done_frames = 0;

    Example(asset_examples::ExampleApplication& application,
            const std::filesystem::path& root,
            PreparedContent prepared,
            float flight_speed)
        : app{application}
        , content{prepared}
        , jobs{std::clamp(std::thread::hardware_concurrency() / 2, 2U, 8U)}
        , sink{{.device = &application.device(), .queue_type = gfx::QueueType::TRANSFER, .debug_name = "world streaming"}}
        , pack{root / "city.gfxpack"}
        // Two pumps a frame: memory reused only after the GPU finished every frame in flight (FRAMES_IN_FLIGHT + 1 frames).
        , manager{{.configuration = {.reclamation_frames = 2 * (asset_examples::FRAMES_IN_FLIGHT + 1)},
                   .source = &pack.source(),
                   .jobs = &jobs,
                   .gpu = &sink}}
        , renderer{application.device(), application.color_format(), sink}
        , governor{assets::ResidencyGovernorDescription{}}
        , drawing{manager, std::chrono::microseconds{20}}
        , loop{static_cast<float>(prepared.city.cells) * CELL_SIZE}
        , speed{flight_speed}
    {
        manager.register_type<assets::MeshAsset>();
        manager.register_type<assets::MaterialAsset>();
        manager.register_type<assets::TextureAsset>();
        manager.register_type<assets::WorldAsset>();
        manager.register_type<assets::WorldCellAsset>();
        world = manager.request<assets::WorldAsset>(assets::derive_asset_guid(CITY_GUID, assets::WORLD_KEY), {.priority = assets::RequestPriority::CRITICAL});
        drawing.set_origin(assets::world_position(std::array{0.0, 0.0, 0.0}, CELL_SIZE), CELL_SIZE);
        if (app.options().script)
        {
            activation_cost_microseconds = SCRIPT_ACTIVATION_COST_MICROSECONDS;
            drawing.set_cost(std::chrono::nanoseconds{static_cast<std::int64_t>(activation_cost_microseconds * 1000.0F)});
        }
    }

    ~Example()
    {
        // The streamer's cells go back to the manager before either is destroyed.
        if (streamer)
        {
            streamer->deactivate_all();
        }
    }

    Example(const Example&) = delete;
    auto operator=(const Example&) -> Example& = delete;

    /// The streamer, once the world is READY: the camera its source, the drawing activator, the memory guard first among the
    /// governor's providers (then the manager, which evicts what the cells released).
    void start_streaming()
    {
        streamer.emplace(assets::WorldStreamerDescription{.manager = &manager,
                                                          .world = world,
                                                          .activators = {&drawing},
                                                          .load_radius = LOAD_RADIUS,
                                                          .unload_radius = UNLOAD_RADIUS,
                                                          .fast_travel_radius = CELL_SIZE,
                                                          .relax_updates = RELAX_UPDATES});
        governor.add(*streamer);
        governor.add(manager);
        const auto [start, direction] = loop.at(0.0);
        const gfx::Vector3 eye = start + gfx::Vector3{.y = FLIGHT_HEIGHT};
        app.place(eye, yaw_of(direction), FLIGHT_PITCH);
        last_position = eye;
        source = streamer->add_source(source_at(eye, {}, direction));
        streamer->fast_travel(source, position_of(eye));
    }

    [[nodiscard]] static auto position_of(gfx::Vector3 point) -> assets::WorldPosition
    {
        return assets::world_position(std::array{double{point.x}, double{point.y}, double{point.z}}, CELL_SIZE);
    }

    [[nodiscard]] static auto source_at(gfx::Vector3 eye,
                                        gfx::Vector3 velocity,
                                        gfx::Vector3 view) -> assets::StreamingSource
    {
        return {.position = position_of(eye), .velocity = {velocity.x, velocity.y, velocity.z}, .view_direction = {view.x, view.y, view.z}};
    }

    /// The frame: the flight, pump, the streamer's update, pump, the governor.
    auto update(const ExampleFrame& frame,
                gfx::ui::UiFrame& ui) -> bool
    {
        const bool script = app.options().script;
        const double step = script ? SCRIPT_FRAME_SECONDS : static_cast<double>(frame.seconds);
        gfx::Vector3 velocity{};
        if (streamer && flying)
        {
            along += speed * step;
            flown += speed * step;
            const auto [ground, direction] = loop.at(along);
            const gfx::Vector3 eye = ground + gfx::Vector3{.y = FLIGHT_HEIGHT};
            app.place(eye, yaw_of(direction), FLIGHT_PITCH);
            velocity = direction * speed;
        }
        manager.pump(++pumps);
        if (!streamer && manager.state(world) == assets::AssetState::READY)
        {
            start_streaming();
        }
        if (streamer)
        {
            // The source: where the camera is (placed this frame when flying), how fast it goes, where it looks.
            const gfx::Vector3 eye = app.camera().position();
            if (!flying && step > 0.0)
            {
                velocity = (eye - last_position) * static_cast<float>(1.0 / step);
            }
            last_position = eye;
            streamer->update_source(source, source_at(eye, velocity, app.camera().forward()));
            streamer->update(frame.index);
        }
        manager.pump(++pumps);
        static_cast<void>(governor.update());
        if (streamer)
        {
            active_history.push_back(static_cast<float>(streamer->statistics().cells[std::to_underlying(assets::WorldCellState::ACTIVE)]));
            if (active_history.size() > 240)
            {
                active_history.pop_front();
            }
        }
        if (script)
        {
            advance_script(frame);
        }
        interface(ui);
        return phase != Phase::DONE || done_frames++ < 30;
    }

    /// The active cells' instances inside the view (a cell culled whole by its bounds).
    void draw(gfx::RenderingCommands& commands)
    {
        renderer.begin(app.camera().view_projection(), gfx::normalized(gfx::Vector3{.x = 0.35F, .y = 0.85F, .z = 0.4F}));
        const gfx::physics::Frustum frustum = app.camera().frustum();
        cells_drawn = 0;
        cells_culled = 0;
        instances_drawn = 0;
        for (const auto& [index, cell] : drawing.cells())
        {
            if (!cell.active)
            {
                continue;
            }
            // Outside when the box's corner farthest along a side's normal is behind it (the far plane is infinite: skipped).
            bool outside = false;
            for (std::size_t plane = 0; plane < 5 && !outside; ++plane)
            {
                const gfx::physics::Plane& side = frustum.planes[plane];
                const gfx::Vector3 farthest{.x = side.normal.x >= 0.0F ? cell.maximum.x : cell.minimum.x,
                                            .y = side.normal.y >= 0.0F ? cell.maximum.y : cell.minimum.y,
                                            .z = side.normal.z >= 0.0F ? cell.maximum.z : cell.minimum.z};
                outside = side.signed_distance(farthest) < 0.0F;
            }
            if (outside)
            {
                ++cells_culled;
                continue;
            }
            ++cells_drawn;
            for (const DrawnInstance& instance : cell.instances)
            {
                const assets::MeshAsset& mesh = manager.get(instance.mesh);
                asset_examples::drawn_materials(manager, sink, mesh, materials);
                renderer.draw(commands, mesh, materials, instance.pose, instance.scale);
                ++instances_drawn;
            }
        }
    }

    void advance_script(const ExampleFrame& frame);
    void interface(gfx::ui::UiFrame& ui);
    void map(gfx::ui::UiFrame& ui);
};

void
Example::advance_script(const ExampleFrame& frame)
{
    // Each phase waits for what it expects, within a time limit; a phase that times out fails its check and moves on. The limits
    // count the script's frames (the flight's clock), not real time: a window presented slowly (a locked workstation paces it at
    // a few frames a second) gets as many frames as a fast one.
    asset_examples::ScriptChecks& checks = app.checks();
    const std::uint64_t frames_in_phase = frame.index - phase_frame;
    const double elapsed = static_cast<double>(frames_in_phase) * SCRIPT_FRAME_SECONDS;
    const double real_elapsed = frame.time - phase_started;
    const auto next = [&](Phase phase_now) {
        phase = phase_now;
        phase_started = frame.time;
        phase_frame = frame.index;
    };
    if (!streamer)
    {
        if (elapsed > 120.0)
        {
            checks.check(false, "the world loads");
            next(Phase::DONE);
        }
        return;
    }
    const assets::WorldStreamerStatistics statistics = streamer->statistics();
    const std::uint32_t active = statistics.cells[std::to_underlying(assets::WorldCellState::ACTIVE)];
    const assets::FastTravelProgress travel = streamer->fast_travel_progress();
    switch (phase)
    {
        case Phase::LOADING:
            if ((!travel.travelling && active > 0) || elapsed > 120.0)
            {
                checks.check(!travel.travelling && active > 0, std::format("the cells around the loop's start are ACTIVE ({} cells, {:.0f} ms)", active, real_elapsed * 1000.0));
                flying = true;
                flown = 0.0;
                next(Phase::FLYING);
            }
            break;
        case Phase::FLYING:
            most_active = std::max(most_active, active);
            if (flown >= loop.length() || elapsed > 300.0)
            {
                checks.check(flown >= loop.length(), std::format("one lap of {:.0f} m flown at {:.0f} m/s in {} frames", loop.length(), speed, frames_in_phase));
                checks.check(statistics.entered_not_ready == 0, std::format("no cell entered before it was ACTIVE ({} cells activated)", statistics.activated));
                checks.check(statistics.deactivated > 0 && statistics.cells[std::to_underlying(assets::WorldCellState::UNLOADED)] > 0,
                             std::format("cells left behind were released ({} deactivated)", statistics.deactivated));
                const double reach = UNLOAD_RADIUS + CELL_SIZE * 1.5;
                const auto bound = static_cast<std::uint32_t>(std::numbers::pi * reach * reach / (CELL_SIZE * CELL_SIZE));
                checks.check(most_active <= bound, std::format("at most {} cells ACTIVE at once (the unload radius allows {})", most_active, bound));
                // The latencies in this flight's frames: a cell takes a few pumps (a frame each, two a frame here), so a window presented
                // slowly takes longer in real time. A window presented faster than the script's frames of 1/60 s (a 240 Hz display:
                // 4.7 ms) gives the reads and the decoding on the jobs less real time a frame than the flight stands for — the Debug
                // build's p99 came to 153 such frames (721 ms) —, so the limit counts frames of 1/60 s at least.
                const double frame_milliseconds = real_elapsed * 1000.0 / static_cast<double>(std::max<std::uint64_t>(frames_in_phase, 1));
                const double judged_milliseconds = std::max(frame_milliseconds, SCRIPT_FRAME_SECONDS * 1000.0);
                const double p50 = std::chrono::duration<double, std::milli>(statistics.to_active.p50).count();
                const double p99 = std::chrono::duration<double, std::milli>(statistics.to_active.p99).count();
                checks.check(statistics.to_active.count > 0 && p99 < LATENCY_FRAMES * judged_milliseconds,
                             std::format("cells ACTIVE {:.1f} ms after their request (median), {:.1f} ms (99th percentile): {:.0f} and {:.0f} frames of {:.1f} ms "
                                         "(limit {:.0f} ms)",
                                         p50, p99, p50 / frame_milliseconds, p99 / frame_milliseconds, frame_milliseconds, LATENCY_FRAMES * judged_milliseconds));
                // To the corner farthest from where the lap ended.
                flying = false;
                const float extent = static_cast<float>(content.city.cells) * CELL_SIZE;
                const gfx::Vector3 eye = app.camera().position();
                const gfx::Vector3 destination{.x = eye.x < extent * 0.5F ? extent * 0.92F : extent * 0.08F,
                                               .y = FLIGHT_HEIGHT,
                                               .z = eye.z < extent * 0.5F ? extent * 0.92F : extent * 0.08F};
                const gfx::Vector3 toward_middle = gfx::normalized(gfx::Vector3{.x = extent * 0.5F - destination.x, .z = extent * 0.5F - destination.z});
                app.place(destination, yaw_of(toward_middle), FLIGHT_PITCH);
                last_position = destination;
                streamer->fast_travel(source, position_of(destination));
                next(Phase::FAST_TRAVEL);
            }
            break;
        case Phase::FAST_TRAVEL:
            if ((!travel.travelling && frames_in_phase > 2) || elapsed > 60.0)
            {
                checks.check(!travel.travelling, std::format("the fast travel to the far corner ended: its {} cells ACTIVE in {:.0f} ms", travel.total, real_elapsed * 1000.0));
                checks.check(statistics.entered_not_ready == 0, "still no cell entered before it was ACTIVE");
                next(Phase::PRESSURE);
            }
            break;
        case Phase::PRESSURE:
            if (frames_in_phase == 30)
            {
                // Settled after the travel: a budget half of what the manager holds on the GPU.
                active_before_pressure = active;
                usage_before_pressure = manager.usage(assets::MemoryTier::GPU);
                budget_bytes = usage_before_pressure / 2;
                budgeted = true;
                budget_mebibytes = static_cast<float>(budget_bytes) / (1024.0F * 1024.0F);
                governor.set_budget(assets::MemoryTier::GPU, budget_bytes);
            }
            else if (frames_in_phase > 30)
            {
                const std::uint64_t usage = manager.usage(assets::MemoryTier::GPU);
                // Down to the budget, or as far as the radii go: the shared assets and the cells within half the radii stay.
                const bool at_floor = statistics.radius_factor <= assets::WORLD_MINIMUM_RADIUS_FACTOR + 1.0e-3F;
                const auto count = [&](assets::WorldCellState state) { return statistics.cells[std::to_underlying(state)]; };
                const bool quiet = count(assets::WorldCellState::REQUESTED) == 0 && count(assets::WorldCellState::LOADING) == 0 &&
                                   count(assets::WorldCellState::DEACTIVATING) == 0;
                const bool came_down = usage < usage_before_pressure && (usage <= budget_bytes || at_floor);
                if ((statistics.radius_factor < 1.0F && active < active_before_pressure && came_down && quiet) || elapsed > 60.0)
                {
                    checks.check(statistics.radius_factor < 1.0F, std::format("under a GPU budget of {:.2f} MiB the radii shrank to {:.2f} of theirs", budget_mebibytes,
                                                                              statistics.radius_factor));
                    checks.check(active < active_before_pressure, std::format("{} cells ACTIVE (were {})", active, active_before_pressure));
                    checks.check(came_down, std::format("the memory came down: the manager holds {:.2f} MiB on the GPU (held {:.2f} MiB; budget {:.2f} MiB)",
                                                        static_cast<double>(usage) / (1024.0 * 1024.0),
                                                        static_cast<double>(usage_before_pressure) / (1024.0 * 1024.0), budget_mebibytes));
                    budgeted = false;
                    governor.set_budget(assets::MemoryTier::GPU, 0);
                    next(Phase::RELAX);
                }
            }
            break;
        case Phase::RELAX:
            if ((statistics.radius_factor == 1.0F && active >= active_before_pressure && frames_in_phase > 8) || elapsed > 120.0)
            {
                checks.check(statistics.radius_factor == 1.0F, std::format("the budget lifted, the radii are whole again after {} frames", frames_in_phase));
                checks.check(active >= active_before_pressure, std::format("{} cells ACTIVE again", active));
                checks.check(statistics.entered_not_ready == 0 && statistics.failed_manifests == 0 && manager.statistics().failed == 0,
                             "no cell entered early, no manifest or asset failed");
                checks.check(drawing.sliced() > 0, std::format("activations were sliced across updates ({} times)", drawing.sliced()));
                next(Phase::DONE);
            }
            break;
        case Phase::DONE:
            break;
    }
}

void
Example::map(gfx::ui::UiFrame& ui)
{
    // The world's cells, a square each colored by its state, the camera and its view, the radii as circles.
    const assets::WorldView& view = manager.get(world).view;
    const float side = 232.0F;
    const float extent = static_cast<float>(content.city.cells) * CELL_SIZE;
    const float scale = side / extent;
    const gfx::Vector2 origin = ui.cursor_screen_position();
    gfx::ui::DrawList& list = ui.window_draw_list();
    list.add_rectangle_filled({.left = origin.x, .top = origin.y, .right = origin.x + side, .bottom = origin.y + side}, gfx::ui::Color::from_rgba8(20, 22, 26));
    const float cell_pixels = CELL_SIZE * scale;
    for (std::uint32_t index = 0; index < view.cell_count(); ++index)
    {
        const assets::WorldCell cell = view.cell(index);
        const float left = origin.x + static_cast<float>(cell.coordinates.x) * cell_pixels;
        const float top = origin.y + static_cast<float>(cell.coordinates.z) * cell_pixels;
        const gfx::ui::Color color = STATE_COLORS[std::to_underlying(streamer->cell_state(index))];
        list.add_rectangle_filled({.left = left + 0.5F, .top = top + 0.5F, .right = left + cell_pixels - 0.5F, .bottom = top + cell_pixels - 0.5F}, color);
    }
    const gfx::Vector3 eye = app.camera().position();
    const gfx::Vector3 forward = app.camera().forward();
    const gfx::Vector2 at{.x = origin.x + eye.x * scale, .y = origin.y + eye.z * scale};
    const float factor = streamer->statistics().radius_factor;
    list.add_circle(at, LOAD_RADIUS * factor * scale, gfx::ui::Color::from_rgba8(255, 255, 255, 200));
    list.add_circle(at, UNLOAD_RADIUS * factor * scale, gfx::ui::Color::from_rgba8(255, 255, 255, 90));
    const gfx::Vector2 flat = gfx::Vector2{.x = forward.x, .y = forward.z};
    const float length = std::max(std::sqrt(flat.x * flat.x + flat.y * flat.y), 1e-6F);
    list.add_line(at, {.x = at.x + flat.x / length * 14.0F, .y = at.y + flat.y / length * 14.0F}, gfx::ui::Color::from_rgba8(255, 255, 255), 2.0F);
    list.add_circle_filled(at, 3.5F, gfx::ui::Color::from_rgba8(255, 255, 255));
    ui.dummy({.x = side, .y = side});
    for (std::size_t state = 0; state < STATE_NAMES.size(); ++state)
    {
        if (state % 3 != 0)
        {
            ui.same_line();
        }
        ui.text_colored(state == 0 ? UNLOADED_TEXT_COLOR : STATE_COLORS[state], "{} {}", STATE_NAMES[state], streamer->statistics().cells[state]);
    }
}

void
Example::interface(gfx::ui::UiFrame& ui)
{
    ui.set_next_window_position({.x = 12.0F, .y = 12.0F}, gfx::ui::UiCondition::ONCE);
    ui.set_next_window_background_alpha(0.85F);
    if (ui.begin_window("World streaming", gfx::ui::UiWindowFlag::ALWAYS_AUTO_RESIZE))
    {
        const auto mib = [](std::uint64_t bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0); };
        const auto ms = [](std::chrono::nanoseconds value) { return std::chrono::duration<double, std::milli>(value).count(); };
        ui.text("City: {0} x {0} cells of {1:.0f} m, {2} meshes, {3} instances, {4} districts", content.city.cells, CELL_SIZE, content.city.meshes,
                content.city.nodes, content.city.districts);
        ui.text("Pack: {} assets, {:.1f} MiB ({} cooked, {} from the cache, {:.1f} s)", content.cooked.assets, mib(content.cooked.bytes), content.cooked.cooked,
                content.cooked.cached, content.cooked.seconds);
        ui.text("Each cell: {:.1f} entries, {:.1f} KiB; {} of {} cells read their own in one run", content.layout.mean_entries, content.layout.mean_kib,
                content.layout.cells_in_one_run, content.layout.cells);
        if (!streamer)
        {
            ui.text("Loading the world: {}", manager.state(world));
        }
        else
        {
            const assets::WorldStreamerStatistics statistics = streamer->statistics();
            if (ui.collapsing_header("Cells", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
            {
                map(ui);
                const std::vector<float> history{active_history.begin(), active_history.end()};
                ui.plot_lines("active cells", history, {.minimum = 0.0F});
            }
            if (ui.collapsing_header("Streamer", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
            {
                ui.text("{} requested, {} loaded, {} activated, {} deactivated", statistics.requested, statistics.loaded, statistics.activated, statistics.deactivated);
                ui.text("{} cancelled, {} reversed, {} prefetched ({} hits)", statistics.cancelled, statistics.reversed, statistics.prefetched, statistics.prefetch_hits);
                ui.text("Entered before ACTIVE: {}", statistics.entered_not_ready);
                ui.text("Request to ACTIVE: {:.1f} ms median, {:.1f} ms 99th percentile", ms(statistics.to_active.p50), ms(statistics.to_active.p99));
                ui.text("Activation: {:.2f} ms this update, {:.2f} ms at most; {} activations sliced", ms(statistics.activation_time), ms(statistics.maximum_activation_time),
                        drawing.sliced());
                ui.text("Radii {:.0f} m / {:.0f} m (factor {:.2f})", LOAD_RADIUS * statistics.radius_factor, UNLOAD_RADIUS * statistics.radius_factor, statistics.radius_factor);
            }
            if (ui.collapsing_header("Drawn", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
            {
                const asset_examples::MeshRendererStatistics drawn = renderer.statistics();
                ui.text("{} cells drawn, {} culled; {} instances, {} triangles", cells_drawn, cells_culled, instances_drawn, drawn.triangles);
                ui.text("Manager: {:.1f} MiB on the GPU, {:.1f} MiB on the CPU, {} live assets", mib(manager.usage(assets::MemoryTier::GPU)),
                        mib(manager.usage(assets::MemoryTier::CPU)), manager.statistics().live_assets);
            }
            if (ui.collapsing_header("Controls", gfx::ui::TreeNodeFlag::DEFAULT_OPEN))
            {
                ui.checkbox("Fly the loop", flying);
                ui.slider("Speed (m/s)", speed, 5.0F, 400.0F, "{:.0f}");
                if (ui.slider("Activation work per instance (us)", activation_cost_microseconds, 0.0F, 500.0F, "{:.0f}"))
                {
                    drawing.set_cost(std::chrono::nanoseconds{static_cast<std::int64_t>(activation_cost_microseconds * 1000.0F)});
                }
                const assets::FastTravelProgress travel = streamer->fast_travel_progress();
                if (travel.travelling)
                {
                    ui.progress_bar(travel.total == 0 ? 0.0F : static_cast<float>(travel.active) / static_cast<float>(travel.total), {.x = 300.0F},
                                    std::format("fast travel: {} / {} cells", travel.active, travel.total));
                }
                else if (ui.button("Fast travel somewhere else"))
                {
                    // A cell far from here.
                    const float extent = static_cast<float>(content.city.cells) * CELL_SIZE;
                    const gfx::Vector3 eye = app.camera().position();
                    const gfx::Vector3 destination{.x = std::fmod(eye.x + extent * 0.5F, extent), .y = FLIGHT_HEIGHT, .z = std::fmod(eye.z + extent * 0.37F, extent)};
                    flying = false;
                    app.place(destination, app.camera().yaw_pitch_roll().yaw, FLIGHT_PITCH);
                    last_position = destination;
                    streamer->fast_travel(source, position_of(destination));
                }
                if (ui.checkbox("GPU budget", budgeted))
                {
                    governor.set_budget(assets::MemoryTier::GPU, budgeted ? static_cast<std::uint64_t>(budget_mebibytes * 1024.0F * 1024.0F) : 0);
                }
                if (ui.slider("MiB", budget_mebibytes, 1.0F, 256.0F, "{:.1f}") && budgeted)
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
        std::uint32_t cells = 24;
        if (const std::optional<std::string> text = asset_examples::take_option(options->extra, "--cells"))
        {
            const auto parsed = std::from_chars(text->data(), text->data() + text->size(), cells);
            if (parsed.ec != std::errc{} || cells < 4 || cells > 64)
            {
                std::println(std::cerr, "--cells takes 4 to 64, not '{}'", *text);
                return 2;
            }
        }
        float speed = 60.0F;
        if (const std::optional<std::string> text = asset_examples::take_option(options->extra, "--speed"))
        {
            const auto parsed = std::from_chars(text->data(), text->data() + text->size(), speed);
            if (parsed.ec != std::errc{} || !(speed >= 1.0F && speed <= 1000.0F))
            {
                std::println(std::cerr, "--speed takes 1 to 1000 m/s, not '{}'", *text);
                return 2;
            }
        }
        if (!options->extra.empty())
        {
            std::println(std::cerr, "unknown option '{}'", options->extra.front());
            return 2;
        }
        const std::filesystem::path root = options->content;
        PreparedContent content{};
        {
            gfx::ThreadJobScheduler cook_jobs{std::clamp(std::thread::hardware_concurrency() / 2, 2U, 8U)};
            content = prepare_content(root, cells, options->regenerate, cook_jobs);
        }
        const float extent = static_cast<float>(cells) * CELL_SIZE;
        asset_examples::ExampleApplication app{{.title = "gfx world streaming",
                                                .font = asset_examples::example_font,
                                                .font_size = 13.0F,
                                                .orbit = {.target = {.x = extent * 0.5F, .y = 0.0F, .z = extent * 0.5F},
                                                          .distance = 300.0F,
                                                          .yaw = 0.6F,
                                                          .pitch = -0.6F,
                                                          .minimum_distance = 5.0F,
                                                          .maximum_distance = 4000.0F},
                                                .fly_speed = 40.0F},
                                               std::move(*options)};
        Example example{app, root, content, speed};
        return app.run({.update = [&](const ExampleFrame& frame, gfx::ui::UiFrame& ui) { return example.update(frame, ui); },
                        .draw = [&](gfx::RenderingCommands& commands, const ExampleFrame&) { example.draw(commands); },
                        .synchronize = [&](const ExampleFrame&, std::vector<gfx::TimelineSemaphoreWait>& waits, std::vector<gfx::TimelineSemaphoreSignal>&)
                        { waits.push_back(example.sink.uploads_wait()); }});
    }
    catch (const asset_examples::ExampleSkipped& skipped)
    {
        std::println("{}", skipped.what());
        return 77;
    }
    catch (const std::exception& error)
    {
        std::println(std::cerr, "gfx_world_streaming_example: {}", error.what());
        return 1;
    }
}
